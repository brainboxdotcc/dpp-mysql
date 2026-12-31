/************************************************************************************
 * 
 * dpp-mysql - An asynchronous MySQL client for D++ bots
 *
 * Copyright 2020-2026 Craig Edwards <signing@dpp.dev>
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
#pragma once
#include <vector>
#include <map>
#include <string>
#include <variant>
#include <functional>
#include <cstdlib>
#include <type_traits>
#include <dpp/dpp.h>

/**
 * @brief Database abstraction layer
 * Non-blocking MySQL client, using the D++ socket engine and server-side prepared statements.
 */
namespace db {

/**
 * @brief Definition of a row in a result set
 */
struct row : std::map<std::string, std::string> {
	using std::map<std::string, std::string>::map;

	[[nodiscard]] std::string at(const std::string& index) const {
		auto it = find(index);
		return it != end() ? it->second : std::string();
	}

	template<typename T = long>
	[[nodiscard]] T number(const std::string& index) const {
		static_assert(std::is_same_v<T, long> || std::is_same_v<T, unsigned long> || std::is_same_v<T, bool>);
		if constexpr (std::is_unsigned_v<T>) {
			return std::strtoul(at(index).c_str(), nullptr, 10);
		} else {
			return std::strtol(at(index).c_str(), nullptr, 10);
		}
	}

	[[nodiscard]] bool boolean(const std::string& index) const {
		return number<bool>(index);
	}
};

/**
 * @brief Definition of a result set. Supports iteration and accessing its
 * rows via operator[] and at(). You can also insert new rows with emplace_back
 * and push_back().
 */
struct resultset {

	/**
	 * Row values
	 */
	std::vector<row> rows;

	/**
	 * Error message of last query or an empty string on success
	 */
	std::string error;

	/**
	 * Number of affected rows, if an UPDATE, DELETE, INSERT
	 */
	size_t affected_rows{};

	/** Last insert ID for INSERT. */
	size_t insert_id{0};

	/**
	 * Returns true if the query succeeded
	 * @return true if no error
	 */
	[[nodiscard]] inline bool ok() const {
		return error.empty();
	}

	/**
	 * Get a row by index
	 * @param index row to retrieve
	 * @return row, or an empty row if the index is invalid
	 */
	[[nodiscard]] inline const row& operator[] (size_t index) const {
		static const row empty_row{};
		return index < rows.size() ? rows[index] : empty_row;
	}

	/**
	 * Get a row by index
	 * @param index row to retrieve
	 * @return row, or an empty row if the index is invalid
	 */
	[[nodiscard]] inline const row& at(size_t index) const {
		return (*this)[index];
	}

	/**
	 * Emplace a new row
	 * @param r row
	 */
	inline void emplace_back(const row& r) {
		rows.emplace_back(r);
	}

	/**
	 * Push back a new row
	 * @param r row
	 */
	inline void push_back(const row& r) {
		rows.push_back(r);
	}

	/**
	 * Get the start iterator of the container,
	 * for iteration
	 * @return beginning of container
	 */
	[[nodiscard]] inline auto begin() const {
		return rows.begin();
	}

	/**
	 * Get the end iterator of the container,
	 * for iteration
	 * @return end of container
	 */
	[[nodiscard]] inline auto end() const {
		return rows.end();
	}

	/**
	 * True if the recordset is empty
	 * @return true if empty
	 */
	[[nodiscard]] inline bool empty() const {
		return rows.empty();
	}

	/**
	 * Number of rows in the recordset
	 * @return row count
	 */
	[[nodiscard]] inline size_t size() const {
		return rows.size();
	}
};

/**
 * @brief A callback which happens when an asynchronous SQL query is completed
 */
using sql_query_callback = std::function<void(const resultset&)>;

/**
 * @brief Possible parameter types for SQL parameters
 */
using parameter_type = std::variant<float, std::string, uint64_t, int64_t, bool, int32_t, uint32_t, double>;

/**
 * @brief A list of database query parameters.
 * These will be translated into prepared statement arguments.
 */
using paramlist = std::vector<parameter_type>;

/**
 * @brief Initialise the database connection pool from the JSON configuration.
 * @note Call once before bot.start(). Connections authenticate when the reactor starts.
 * @param bot Creating D++ cluster
 */
void init (dpp::cluster& bot);

/**
 * @brief Initialise the database connection pool with explicit connection settings.
 *
 * @param bot Creating D++ cluster
 * @param host Database hostname
 * @param user Database username
 * @param pass Database password
 * @param db Database schema name
 * @param port Database TCP port (zero selects 3306)
 * @param socket Unix socket path, or empty to use TCP
 * @return True if the pool was initialised successfully
 * @note Call once before bot.start(). Connections authenticate when the reactor starts.
 */
bool init(dpp::cluster& bot, const std::string& host, const std::string& user, const std::string& pass, const std::string& db, int port = 3306, const std::string& socket = "");

/**
 * @brief Initialise the database connection pool using the cluster supplied to init().
 *
 * @param host Database hostname
 * @param user Database username
 * @param pass Database password
 * @param db Database schema name
 * @param port Database TCP port (zero selects 3306)
 * @param socket Unix socket path, or empty to use TCP
 * @return True if the pool was initialised successfully
 * @note The pool can only be initialised once. Prefer the init() overload accepting a cluster.
 */
bool connect(const std::string& host, const std::string& user, const std::string& pass, const std::string& db, int port = 3306, const std::string& socket = "");

/**
 * @brief Disconnect from database and free query cache
 *
 * @note Disconnection is scheduled on the D++ socket engine.
 * @return true once disconnection has been requested
 */
bool close();

/**
 * @brief Execute a server-side prepared statement asynchronously with bound parameters.
 *
 * @param format Format string, where each parameter should be indicated by a ? symbol
 * @param parameters Parameters to prepare into the query in place of the ?'s
 * @param cb Callback to call on completion of the query. The callback will be passed
 * the resultset as its parameter, on the D++ thread pool.
 *
 * The parameters given are a vector of supported variant values. You can instantiate this using "{}".
 * Queries are cached as prepared statements. Do not quote parameter placeholders.
 *
 * @note If you can you should use co_query instead to avoid callback hell. co_query uses this
 * internally, wrapping it with dpp::async<>.
 */
void query_callback(const std::string &format, const paramlist &parameters, const sql_query_callback& cb);

#ifdef DPP_CORO
/**
 * @brief Execute a server-side prepared statement asynchronously with bound parameters.
 * Completes its dpp::async on the D++ thread pool once the socket engine
 * has received the full query result.
 *
 * @param format Format string, where each parameter should be indicated by a ? symbol
 * @param parameters Parameters to prepare into the query in place of the ?'s
 * @return dpp::async which you can co_await to get the result set.
 *
 * The parameters given are a vector of supported variant values. You can instantiate this using "{}".
 * Queries are cached as prepared statements. Do not quote parameter placeholders.
 *
 * For example:
 *
 * ```cpp
 * 	auto rs = co_await db::co_query("SELECT * FROM bigtable WHERE bar = ?", { "baz" });
 * ```
 */
dpp::async<resultset> co_query(const std::string &format, const paramlist &parameters = {});

/**
 * @brief Asynchronously execute a stored procedure.
 * @param procedure Stored procedure name
 * @param parameters Parameters to pass to the stored procedure
 * @return Result of the stored procedure execution
 */
dpp::task<resultset> call_procedure(std::string procedure, paramlist parameters = {});
#endif

/**
 * @brief Generate a comma-separated list of SQL parameter placeholders.
 * @param parameters Parameter list to generate placeholders for
 * @return SQL placeholder list matching the number of parameters
 */
std::string placeholders(const paramlist& parameters);

/**
 * @brief Returns the size of the query cache
 * 
 * Prepared statement handles are stored in a std::map along with their metadata, so that
 * they don't have to be re-prepared if they are executed repeatedly. This is a diagnostic
 * and informational function which returns the size of that map.
 * 
 * @return size_t Cache size
 */
size_t cache_size();

/**
 * @brief Returns total number of queries executed since connection was established
 * 
 * @return size_t Query counter
 */
size_t query_count();

};
