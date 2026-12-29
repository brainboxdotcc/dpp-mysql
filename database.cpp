/************************************************************************************
 * 
 * dpp-mysql - An asynchronous MySQL database wrapper for D++ bots
 *
 * Copyright 2020-2024 Craig Edwards <signing@dpp.dev>
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 ************************************************************************************/

#include "database.h"
#include "config.h"
#include <mysql/mysql.h>
#include <fmt/format.h>
#include <mutex>
#include <array>
#include <atomic>
#include <queue>
#include <condition_variable>
#include <thread>
#include <cstring>
#include <algorithm>
#include <memory>
#include <type_traits>
#include <csignal>

#ifdef MARIADB_VERSION_ID
	#define CONNECT_STRING "SET @@SESSION.max_statement_time=3000"
#else
	#define CONNECT_STRING "SET @@SESSION.max_execution_time=3000"
#endif

namespace db {


/**
 * @brief Represents a cached prepared statement.
 * We need to store the MYSQL_STMT*, the bound variable pointers,
 * and the lengths, plus buffers for char* bound variables.
 */
struct cached_query {

	/**
	 * @brief The mysql statement handle
	 */
	MYSQL_STMT* st{nullptr};

	/**
	 * @brief C pointers to bound variables
	 */
	MYSQL_BIND* bindings{nullptr};

	/**
	 * @brief C pointers to bound variable lengths
	 */
	unsigned long* lengths{nullptr};

	/**
	 * @brief Used to represent a set of C string buffers
	 */
	std::vector<std::string> bufs;
};

/**
 * @brief Number of independent MySQL connections in the pool.
 * Each connection maintains its own prepared statement cache.
 */
constexpr size_t POOL_SIZE = 5;

struct sqlconn {
	/**
	 * @brief MySQL database connection
	 */
	MYSQL connection{};

	/**
	 * @brief Database mutex
	 * one connection may only be accessed by one thread at a time!
	 */
	std::mutex mutex;

	/**
	 * @brief Query cache, a map of cached_query
	 */
	std::map<std::string, cached_query> cached_queries;

	/**
	 * @brief Whether this connection is currently established
	 */
	bool connected{false};
};

/**
 * @brief Pool of independent database connections
 */
std::array<sqlconn, POOL_SIZE> connections;

/**
 * @brief Atomic round-robin starting index for connection selection
 */
std::atomic<size_t> curr_index{0};

/**
 * @brief Total number of queries since connection
 */
std::atomic<size_t> query_total{0};

/**
 * @brief Creating D++ cluster, used for logging
 */
dpp::cluster* creator{nullptr};


std::condition_variable sql_worker_cv;

/**
 * @brief Cached query result parameters
 */
struct cached_query_results {
	std::string format;
	paramlist parameters;
	sql_query_callback callback;
};

std::queue<cached_query_results> sql_query_queue;
std::mutex query_queue_mtx;

static resultset execute_query(const std::string& format, const paramlist& parameters);

size_t cache_size() {
	size_t total = 0;
	for (auto& conn : connections) {
		std::lock_guard<std::mutex> lock(conn.mutex);
		total += conn.cached_queries.size();
	}
	return total;
}

size_t query_count() {
	return query_total.load();
}

/**
 * @brief Release all prepared statements and their associated
 * binding allocations for a single database connection.
 *
 * Called when closing a connection or before reconnecting,
 * since prepared statement handles cannot survive reconnection.
 *
 * The caller must hold the connection mutex.
 */
void clear_statements(sqlconn& conn) {
	for (const auto& cc : conn.cached_queries) {
		mysql_stmt_close(cc.second.st);
		delete[] cc.second.bindings;
		delete[] cc.second.lengths;
	}
	conn.cached_queries.clear();
}

/**
 * @brief This is an internal connect function which has no locking, there is no public interface for this
 *
 * @param host hostname
 * @param user username
 * @param pass password
 * @param db database
 * @param port port
 * @param socket unix socket
 */
bool unsafe_connect(sqlconn& conn, const std::string& host, const std::string& user, const std::string& pass, const std::string& db, int port, const std::string& socket) {
	if (mysql_init(&conn.connection) == nullptr) {
		creator->log(dpp::ll_error, "SQL: mysql_init() failed");
		return false;
	}
	mysql_options(&conn.connection, MYSQL_INIT_COMMAND, CONNECT_STRING);
	int opts = CLIENT_PS_MULTI_RESULTS | CLIENT_MULTI_RESULTS | CLIENT_MULTI_STATEMENTS | CLIENT_REMEMBER_OPTIONS | CLIENT_IGNORE_SIGPIPE;
	conn.connected = mysql_real_connect(&conn.connection, host.c_str(), user.c_str(), pass.c_str(), db.c_str(), port, socket.empty() ? nullptr : socket.c_str(), opts) != nullptr;
	if (!conn.connected) {
		creator->log(dpp::ll_error, mysql_error(&conn.connection));
		mysql_close(&conn.connection);
	}
	return conn.connected;
}

bool connect(const std::string& host, const std::string& user, const std::string& pass, const std::string& db, int port, const std::string& socket) {
	for (auto& conn : connections) {
		std::lock_guard<std::mutex> lock(conn.mutex);
		if (!unsafe_connect(conn, host, user, pass, db, port, socket)) {
			return false;
		}
	}
	signal(SIGPIPE, SIG_IGN);
	return true;
}

struct selected_connection {
	sqlconn& conn;
	std::unique_lock<std::mutex> lock;
};

/**
 * @brief Select a database connection from the pool.
 *
 * Start at the next round-robin connection and attempt to acquire
 * an available connection without blocking. If all connections
 * are busy, wait for the originally selected connection.
 *
 * The returned object owns the connection lock, ensuring that
 * the connection and its prepared statements remain exclusively
 * accessible until the object goes out of scope.
 */
selected_connection select_connection() {
	const size_t start = curr_index.fetch_add(1, std::memory_order_relaxed) % POOL_SIZE;
	for (size_t i = 0; i < POOL_SIZE; ++i) {
		auto& conn = connections[(start + i) % POOL_SIZE];
		std::unique_lock<std::mutex> lock(conn.mutex, std::try_to_lock);
		if (lock.owns_lock()) {
			return {conn, std::move(lock)};
		}
	}
	auto& conn = connections[start];
	return {conn, std::unique_lock<std::mutex>(conn.mutex)};
}

void query_callback(const std::string &format, const paramlist &parameters, const sql_query_callback& cb) {
	{
		std::unique_lock<std::mutex> queue_lock(query_queue_mtx);
		sql_query_queue.emplace(std::move(cached_query_results{.format = format, .parameters = parameters, .callback = cb}));
	}
	sql_worker_cv.notify_one();
}

#ifdef DPP_CORO
dpp::async<resultset> co_query(const std::string &format, const paramlist &parameters) {
	return dpp::async<resultset>{ [format, parameters] <typename C> (C &&cc) { return query_callback(format, parameters, std::forward<C>(cc)); }};
}
dpp::task<resultset> call_procedure(std::string procedure, paramlist parameters) {
	if (procedure.empty() || procedure.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string::npos || (procedure.front() >= '0' && procedure.front() <= '9')) {
		resultset result;
		result.error = "Invalid stored procedure identifier";
		co_return result;
	}
	std::string sql = "CALL `" + procedure + "`(";
	for (size_t i = 0; i < parameters.size(); ++i) {
		if (i) {
			sql += ", ";
		}
		sql += '?';
	}
	sql += ')';
	co_return co_await co_query(sql, parameters);
}
#endif

void init (dpp::cluster& bot) {
	creator = &bot;
	const json& dbconf = config::get("database");
	if (!db::connect(dbconf["host"], dbconf["username"], dbconf["password"], dbconf["database"].get<std::string>(), dbconf["port"], dbconf.contains("socket") ? dbconf["socket"] : "")) {
		creator->log(dpp::ll_critical, fmt::format("Database connection error connecting to {}: {}", dbconf["database"].get<std::string>(), "See preceding SQL error"));
		exit(2);
	}
	for (size_t worker = 0; worker < POOL_SIZE; ++worker) {
		std::thread([&bot, worker]() {
			dpp::utility::set_thread_name("sql/coro/" + std::to_string(worker));
			while (true) {
				cached_query_results qr;
				{
					std::unique_lock<std::mutex> queue_lock(query_queue_mtx);
					sql_worker_cv.wait(queue_lock, [] {
						return !sql_query_queue.empty();
					});
					if (sql_query_queue.empty()) {
						continue;
					}
					qr = std::move(sql_query_queue.front());
					sql_query_queue.pop();
				}
				resultset results{};
				if (!qr.format.empty()) {
					results = execute_query(qr.format, qr.parameters);
				}
				if (qr.callback) {
					try {
						qr.callback(results);
					} catch (const std::exception& e) {
						bot.log(dpp::ll_warning, "Exception in SQL query callback: " + std::string(e.what()));
					}
				}
			}
		}).detach();
	}
	creator->log(dpp::ll_info, fmt::format("Connected to database: {}", dbconf["database"].get<std::string>()));
}

bool close() {
	for (auto& conn : connections) {
		std::lock_guard<std::mutex> lock(conn.mutex);
		clear_statements(conn);
		if (conn.connected) {
			mysql_close(&conn.connection);
			conn.connected = false;
		}
	}
	mysql_library_end();
	return true;
}

static void log_error(const std::string& format, const std::string& error) {
	creator->log(dpp::ll_error, format.empty() ? error : fmt::format("{} (query: {})", error, format));
}

static resultset execute_query(const std::string& format, const paramlist& parameters) {
	/**
	 * Select and lock a database connection for the entire query.
	 * Prepared statements and their bindings belong to that connection,
	 * so they must not be accessed concurrently.
	 *
	 * The lock is released automatically when the query returns.
	 */
	auto selected = select_connection();
	sqlconn& conn = selected.conn;
	MYSQL& connection = conn.connection;
	auto& cached_queries = conn.cached_queries;
	resultset rv;

	/**
	 * Reconnect only the selected connection if it has failed.
	 * Its cached prepared statements must be discarded because
	 * their handles belong to the previous MySQL session.
	 */
	if (!conn.connected || mysql_ping(&connection)) {
		creator->log(dpp::ll_error, "SQL: Connection has died, reconnecting...");
		clear_statements(conn);
		if (conn.connected) {
			mysql_close(&connection);
		}
		conn.connected = false;
		const json& dbconf = config::get("database");
		if (!unsafe_connect(conn, dbconf["host"], dbconf["username"], dbconf["password"], dbconf["database"], dbconf["port"], dbconf.contains("socket") ? dbconf["socket"] : "")) {
			creator->log(dpp::ll_critical, fmt::format("Database connection error connecting to {}: {}", dbconf["database"].get<std::string>(), "See preceding SQL error"));
			rv.error = "Database reconnection failed";
			return rv;
		}
	}

	++query_total;
	const double start = dpp::utility::time_f();

	/**
	 * Check for a cached query in the query cache, if one is found, we can use it,
	 * and we don't need to call mysql_stmt_init() and mysql_stmt_prepare().
	 */
	cached_query cc;
	auto f = cached_queries.find(format);
	if (f != cached_queries.end()) {
		/* Query already exists in prepared statement cache */
		cc = f->second;
	} else {

		/* Query doesn't exist yet, initialise a prepared statement and allocate char buffers */
		cc.st = mysql_stmt_init(&connection);
		if (mysql_stmt_prepare(cc.st, format.c_str(), format.length())) {
			log_error(format, mysql_stmt_error(cc.st));
			rv.error = mysql_stmt_error(cc.st);
			mysql_stmt_close(cc.st);
			return rv;
		}

		/* Check the parameter count provided matches that which MySQL expects */
		size_t expected_param_count = mysql_stmt_param_count(cc.st);
		if (parameters.size() != expected_param_count) {
			rv.error = "Incorrect number of parameters: " + format + " (" + std::to_string(parameters.size()) + " vs " + std::to_string(expected_param_count) + ")";
			log_error(format, rv.error);
			mysql_stmt_close(cc.st);
			return rv;
		}

		/* Allocate memory for awful C stuff 🐉 */
		cc.bindings = nullptr;
		cc.lengths = nullptr;
		if (expected_param_count) {
			cc.bindings = new MYSQL_BIND[expected_param_count];
			cc.lengths = new unsigned long[expected_param_count];
			memset(cc.lengths, 0, sizeof(unsigned long) * expected_param_count);
		}


		/* Store to cache */
		cached_queries.emplace(format, cc);
		creator->log(dpp::ll_debug, "SQL: New cached prepared statement: " + format);
	}

	if (parameters.size() != mysql_stmt_param_count(cc.st)) {
		rv.error = "Incorrect number of parameters";
		return rv;
	}

	if (parameters.size()) {

		/* Parameters are expected for this query, bind them to the prepared statement */
		memset(cc.bindings, 0, sizeof(*cc.bindings) * parameters.size());
		cc.bufs.clear();
		cc.bufs.reserve(parameters.size());
		int v = 0;
		for (const auto& param : parameters) {
			std::visit([&cc, &v](auto &&p) {
				using T = std::decay_t<decltype(p)>;
				if constexpr (std::is_same_v<T, std::string>) {
					cc.bufs.emplace_back(p);
				} else {
					cc.bufs.emplace_back(std::to_string(p));
				}
				cc.lengths[v] = cc.bufs[v].length();
				cc.bindings[v].buffer_type = MYSQL_TYPE_VAR_STRING;
				cc.bindings[v].buffer = const_cast<char*>(cc.bufs[v].c_str());
				cc.bindings[v].buffer_length = cc.bufs[v].length() + 1;
				cc.bindings[v].is_null = nullptr;
				cc.bindings[v].length = &cc.lengths[v];
				v++;
			}, param);
		}

		/* Bind parameters to statement */
		if (mysql_stmt_bind_param(cc.st, (MYSQL_BIND*)cc.bindings)) {
			log_error(format, mysql_stmt_error(cc.st));
			rv.error = mysql_stmt_error(cc.st);
			return rv;
		}
	}

	if (mysql_stmt_execute(cc.st)) {
		rv.error = mysql_stmt_error(cc.st);
		log_error(format, rv.error);
		return rv;
	}

	rv.insert_id = mysql_stmt_insert_id(cc.st);

	/* Inspect actual result metadata rather than guessing from the SQL prefix.
	 * CALL can produce several result sets; drain all of them before reuse.
	 * The public resultset represents the first row-producing result set.
	 */
	bool collected = false;
	int next = 0;
	do {
		MYSQL_RES* metadata = mysql_stmt_result_metadata(cc.st);
		if (metadata) {
			const auto count = mysql_num_fields(metadata);
			const auto fields = mysql_fetch_fields(metadata);
			std::vector<MYSQL_BIND> bindings(count);
			std::vector<unsigned long> lengths(count);
			using null_type = std::remove_pointer_t<decltype(MYSQL_BIND{}.is_null)>;
			auto nulls = std::make_unique<null_type[]>(count);
			std::vector<char> bytes(count);
			for (unsigned int i = 0; i < count; ++i) {
				bindings[i].buffer_type = MYSQL_TYPE_STRING;
				bindings[i].buffer = &bytes[i];
				bindings[i].buffer_length = 1;
				bindings[i].length = &lengths[i];
				bindings[i].is_null = &nulls[i];
			}
			if (mysql_stmt_bind_result(cc.st, bindings.data())) {
				rv.error = mysql_stmt_error(cc.st);
			} else {
				int status;
				while ((status = mysql_stmt_fetch(cc.st)) == 0 || status == MYSQL_DATA_TRUNCATED) {
					if (collected) {
						continue;
					}
					row record;
					for (unsigned int i = 0; i < count; ++i) {
						std::string value;
						if (!nulls[i] && lengths[i]) {
							value.resize(lengths[i]);
							MYSQL_BIND column{};
							column.buffer_type = MYSQL_TYPE_STRING;
							column.buffer = value.data();
							column.buffer_length = lengths[i];
							if (mysql_stmt_fetch_column(cc.st, &column, i, 0)) {
								rv.error = mysql_stmt_error(cc.st);
								break;
							}
						}
						record[fields[i].name ? fields[i].name : ""] = std::move(value);
					}
					if (!rv.error.empty()) {
						break;
					}
					rv.emplace_back(record);
				}
				if (status != MYSQL_NO_DATA && rv.error.empty()) {
					rv.error = mysql_stmt_error(cc.st);
				}
			}
			collected = true;
			mysql_free_result(metadata);
		} else {
			const auto affected = mysql_stmt_affected_rows(cc.st);
			if (affected != static_cast<my_ulonglong>(-1)) {
				rv.affected_rows = affected;
			}
		}
		mysql_stmt_free_result(cc.st);
		next = mysql_stmt_next_result(cc.st);
	} while (next == 0);
	if (next > 0 && rv.error.empty()) {
		rv.error = mysql_stmt_error(cc.st);
	}
	if (!rv.error.empty()) {
		log_error(format, rv.error);
	}

	if (dpp::utility::time_f() - start > 0.75) {
		creator->log(dpp::ll_warning, "Query took > 0.75 seconds: " + format);
	}
	return rv;
}
};
