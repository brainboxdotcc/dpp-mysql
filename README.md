# dpp-mysql

A lightweight, non-blocking MySQL and MariaDB client for [D++](https://dpp.dev/) bots. This library speaks the MySQL wire protocol directly, including server-side prepared statements, without libmysqlclient or MariaDB Connector/C.

Five independent connections share the D++ socket engine. Each maintains its own prepared statement cache, and completed queries are dispatched to the D++ thread pool. There are no dedicated database worker threads.

[API documentation](https://brainboxdotcc.github.io/dpp-mysql/)

## Using the library

Requires Linux, D++ 10.1, a C++20 compiler and OpenSSL (already a D++ dependency). Build D++ with coroutine support to use the coroutine API and query builder.

Add dpp-mysql to your project as a Git submodule or source directory, then link against its CMake target:

```cmake
add_subdirectory(dpp-mysql)
add_executable(mybot main.cpp)
target_link_libraries(mybot PRIVATE dpp-mysql::dpp-mysql)
```

The include directories and libraries are propagated by the CMake target. If D++ is already available as a CMake target, for example through `add_subdirectory(DPP)`, omit `find_package(dpp CONFIG REQUIRED)`.

## Executing queries

Initialise the database pool before starting the bot. The pool establishes and authenticates its connections on the D++ socket engine; queued queries run as connections become available.

```cpp
#include <dpp/dpp.h>
#include <dpp-mysql/database.h>
#include <iostream>

int main() {
	dpp::cluster bot("discord bot token");

	if (!db::init(bot, "localhost", "username", "password", "schema")) {
		return 1;
	}

	bot.on_ready([](const dpp::ready_t& event) -> dpp::task<void> {
		db::paramlist params{"baz"};
		auto rs = co_await db::co_query("SELECT * FROM bigtable WHERE bar = ?", params);
		if (!rs.ok()) {
			std::cerr << rs.error << "\n";
			co_return;
		}

		for (const auto& row : rs) {
			std::cout << row.at("bar") << "\n";
		}
	});

	bot.start(dpp::st_wait);
}
```

For a Unix socket connection, pass `0` as the port and the socket path as the final argument to `db::init()`. TCP connections use port 3306 by default. Both `mysql_native_password` and `caching_sha2_password` authentication are supported.

TCP connections are not encrypted by TLS. Use a Unix socket or a trusted, private connection to the database server.

### Callback-based queries

```cpp
db::query_callback("SELECT balance FROM accounts WHERE user_id = ?", {user_id}, [](const db::resultset& rs) {
	if (rs.ok() && !rs.empty()) {
		std::cout << rs[0].number<long>("balance") << "\n";
	}
});
```

Both APIs bind parameters to server-side prepared statements and return the same result type. Each result contains an error string, affected row count and last insert ID. Rows expose `at()`, `number()` and `boolean()`; SQL NULL and missing fields are represented by empty strings.

## Query builder

The C++20 query builder constructs SQL at compile time from table names, column names and typed operators, binding values at runtime.

```cpp
#include <dpp-mysql/query_builder.h>

using accounts = db::query_builder<"accounts">;
```

Inside a coroutine:

```cpp
auto rs = co_await accounts()
	.select<"user_id", "balance">()
	.where<"balance", db::gt>(0)
	.order_by<"balance", db::desc>()
	.limit<10>()
	.get();
```

Insert a row, or increment its balance atomically if it already exists:

```cpp
auto rs = co_await accounts()
	.set<"user_id">(user_id)
	.set<"balance">(100)
	.on_duplicate_key()
	.increment_from_insert<"balance">()
	.upsert();
```

Joins, aggregates, subqueries, grouped predicates and unions are also supported. Unfiltered updates and deletes require an explicit `allow_all()`. Use `to_sql()` to inspect a SELECT without executing it.

### Stored procedures

```cpp
auto rs = co_await db::call<"refresh_account">(user_id);
```

The first result set is returned and subsequent results are drained before the connection is reused. Use `db::call_procedure()` for a procedure name supplied at runtime.

Transactions belong to a connection, not a coroutine. Separate queries through a connection pool do not form a transaction. Use a stored procedure to execute a multi-statement transaction on a single connection.

## Existing applications

The coroutine and callback interfaces, result types and query builder remain available. Change your includes to `<dpp-mysql/database.h>` and `<dpp-mysql/query_builder.h>` and link against the CMake library instead of compiling the source files into your application.

The original `config::init()` and `db::init(bot)` configuration-file interface is still available through `<dpp-mysql/config.h>`. New applications can supply their own connection settings directly.

For the complete API, see the [Doxygen documentation](https://brainboxdotcc.github.io/dpp-mysql/). Run `doxygen` from the source directory to regenerate it locally.

No support is offered for this software at present.
