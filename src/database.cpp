/************************************************************************************
 * 
 * dpp-mysql - An asynchronous MySQL client for D++ bots
 *
 * Copyright 1993,2001,2023,2026 Craig Edwards <brain@ssod.org>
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

#include <dpp-mysql/database.h>
#include <dpp-mysql/config.h>
#include <dpp/json.h>
#include <cstdlib>
#include <dpp-mysql/mysql_wire.h>

namespace db {

/**
 * @brief Number of independent MySQL connections in the pool
 */
constexpr size_t POOL_SIZE = 5;

/**
 * @brief Creating D++ cluster, used to initialise the connection pool
 */
dpp::cluster* creator{nullptr};

bool connect(const std::string& host, const std::string& user, const std::string& pass, const std::string& db, int port, const std::string& socket) {
	return creator && mysql_wire::start(*creator, POOL_SIZE, user, pass, db, host, port, socket, "SET @@SESSION.max_execution_time=3000", "SET @@SESSION.max_statement_time=3");
}

bool init(dpp::cluster& bot, const std::string& host, const std::string& user, const std::string& pass, const std::string& db, int port, const std::string& socket) {
	creator = &bot;
	return connect(host, user, pass, db, port, socket);
}

void init(dpp::cluster& bot) {
	const dpp::json dbconf = config::get("database");
	const std::string socket = dbconf.value("socket", std::string());
	if (!init(bot, dbconf.value("host", std::string("localhost")), dbconf["username"], dbconf["password"], dbconf["database"], dbconf.value("port", 3306), socket)) {
		bot.log(dpp::ll_critical, "Cannot initialise MySQL connection pool");
		exit(2);
	}
}

bool close() {
	mysql_wire::stop();
	return true;
}

size_t cache_size() {
	return mysql_wire::cache_size();
}

size_t query_count() {
	return mysql_wire::query_count();
}

void query_callback(const std::string& format, const paramlist& parameters, const sql_query_callback& callback) {
	mysql_wire::submit(format, parameters, callback);
}

#ifdef DPP_CORO
dpp::async<resultset> co_query(const std::string &format, const paramlist &parameters) {
	return dpp::async<resultset>{ [format, parameters] <typename C> (C &&cc) { return query_callback(format, parameters, std::forward<C>(cc)); }};
}

#endif

std::string placeholders(const paramlist& parameters) {
	std::string result;
	for (size_t i = 0; i < parameters.size(); ++i) {
		if (i != 0) {
			result += ", ";
		}
		result += '?';
	}
	return result;
}

#ifdef DPP_CORO
dpp::task<resultset> call_procedure(std::string procedure, paramlist parameters) {
	for (size_t pos = 0; (pos = procedure.find('`', pos)) != std::string::npos; pos += 2) {
		procedure.insert(pos, 1, '`');
	}
	co_return co_await co_query("CALL `" + procedure + "`(" + placeholders(parameters) + ")", parameters);
}

#endif

};
