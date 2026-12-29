# An asynchronous MySQL wrapper for D++ bots

This wrapper is inspired by Eloquent and Entity Framework and is a slightly modified version of what is used in my own bots.

Simply take the source files and add them to your D++ bot project.

The wrapper provides coroutine and callback-based asynchronous queries. Queries use cached prepared statements with bound parameters to avoid repeatedly preparing the same SQL.

Queries are executed by five background workers using a pool of five independent MySQL connections. Each connection has its own mutex and prepared-statement cache. Workers select an available connection in round-robin order and wait if all connections are busy.

No support is offered for this software at present. Your mileage may vary. I have only ever used this wrapper on Linux.

**Detecting and linking the dependencies (libmysqlclient.so etc) is currently your responsibility. No package management or build script is provided.**

## Documentation

Run `doxygen` to generate API documentation from the current headers. 

## Dependencies

* libmysqlclient-dev
* D++
* fmtlib
* A C++20 compiler and D++ built with coroutine support for the query builder and asynchronous interface

## Using the wrapper

### Simple Queries

This is an example of using the asynchronous interface:

```cpp
#include <dpp/dpp.h>
#include "database.h"
#include "config.h"

int main(int argc, char const *argv[]) {
	config::init("config.json");
	dpp::cluster bot(config::get("token"));
	db::init(bot);

	bot.on_ready([&bot](const dpp::ready_t& event) -> dpp::task<void> {

		auto rs = co_await db::co_query("SELECT * FROM bigtable WHERE bar = ?", { "baz" });
		if (!rs.ok()) {
			std::cout << "SQL error: " << rs.error << "\n";
			co_return;
		}

		std::cout << "Number of rows returned: " << rs.size() << "\n";
		if (!rs.empty()) {
			std::cout << "First row 'bar' value: " << rs[0].at("bar") << "\n";
		}

		co_return;
	});

	bot.start(dpp::st_wait);
}
```


Also create a `config.json` file. To use unix sockets to connect, set the port value to `0` and the hostname value to `localhost`.

```json
{
    "token": "discord bot token",
    "database": {
        "host": "hostname",
        "username": "database username",
        "password": "database password",
        "database": "schema name",
        "port": 0,
        "socket": "/path/to/mysqld.sock"
    }
}
```

### Callback-based queries

Use `db::query_callback()` when a coroutine is not available. The callback runs on a database worker thread; keep it short and avoid blocking it.

```cpp
db::query_callback("SELECT * FROM accounts WHERE user_id = ?", {user_id}, [](const db::resultset& rs) {
	if (!rs.ok()) {
		std::cerr << rs.error << "\n";
		return;
	}
	std::cout << rs.size() << " rows returned\n";
});
```

For INSERT, UPDATE and DELETE statements, use `rs.affected_rows` to obtain the affected row count. Check `rs.ok()` before using the result.

### Compile-time query builder (C++20)

Include `query_builder.h` alongside `database.h`. The header-only builder generates SQL from compile-time identifiers and typed operators, and binds runtime values using the existing prepared-statement API. It returns the same `db::resultset` as `db::co_query()`. It is not an ORM and does not require entity classes.

```cpp
#include "query_builder.h"

using accounts = db::query_builder<"accounts">;

// Inside a coroutine:
auto rs = co_await accounts()
	.where<"user_id">(event.command.usr.id)
	.where<"balance", db::gt>(0)
	.get();
```

Equality is the default comparison. D++ snowflakes are accepted directly and normalised to unsigned 64-bit parameters. Table aliases are optional; `db::table<"accounts">()` is equivalent to constructing the alias above. Applications can keep their own aliases in a separate header.

```cpp
co_await accounts()
	.set<"user_id">(event.command.usr.id)
	.set<"balance">(100)
	.insert();

co_await accounts()
	.where<"user_id">(event.command.usr.id)
	.increment<"balance">(10)
	.update();

co_await accounts()
	.where<"user_id">(event.command.usr.id)
	.remove();
```

`set_now<"column">()` uses MySQL `NOW()`, not an integer Unix timestamp. Unfiltered updates and deletes require explicit `allow_all()`. The builder also supports projections, joins, aggregates, grouped predicates, subqueries, ordering, limits, offsets, upserts and UNION/UNION ALL.

Fixed-size `IN` lists use `where_in<"column">(std::array{1, 2, 3})`. Runtime-sized lists use `where_in_dynamic<"column">(values)`; empty dynamic lists throw `std::invalid_argument`. Dynamic lists are not supported inside subqueries or unions.

Use `co_await accounts().where<"user_id">(user_id).exists()` to check whether matching rows exist. This executes a `COUNT(*)` query and returns a `bool`. Use `count_rows()` to retrieve the count as a resultset.

Use `to_sql()` to inspect a SELECT without executing it. Identifiers are checked for valid syntax, not against the live database schema. For specialised SQL, continue to use `db::co_query()` directly.

### Result sets

Each result contains `error`, `affected_rows` and `insert_id`. Use `ok()` to check whether the query succeeded. Rows support `at()`, `number()` and `boolean()` for string, integer and boolean values. Missing fields return an empty string; an invalid row index returns an empty row.

### Stored procedures

```cpp
auto rs = co_await db::call<"refresh_account">(event.command.usr.id);
```

The procedure name is validated at compile time and arguments are bound as prepared-statement parameters. `db::call_procedure()` also accepts a runtime procedure name and a `db::paramlist`. The first row-producing result set is returned; subsequent result sets are drained, not exposed separately.

### Migrating from the previous version

#### Synchronous queries

The blocking `db::query()` overloads have been removed. Executing SQL on a D++ event thread can stall event processing while waiting for the connection mutex, network I/O or the database itself. Under load, this can delay unrelated interactions and exhaust available event threads.

Replace synchronous calls with `co_await db::co_query()` inside a coroutine:

```cpp
// Before:
auto rs = db::query("SELECT * FROM accounts WHERE user_id = ?", {user_id});

// After:
auto rs = co_await db::co_query("SELECT * FROM accounts WHERE user_id = ?", {user_id});
```

Use `db::query_callback()` in non-coroutine code. Do not block waiting for the callback: continue the dependent work inside it instead. The synchronous result-cache overload taking a lifetime has also been removed; applications requiring result caching must manage it separately. Prepared-statement caching remains available.

The global `db::error()` and `db::affected_rows()` accessors have been removed because another query can overwrite their values before the caller reads them. Use the returned resultset's `error`, `ok()` and `affected_rows` members instead.

#### Transactions

`db::transaction()` and `db::co_transaction()` have been removed because independent queries do not reserve a connection across a sequence of statements. MySQL transactions belong to a connection, not a coroutine or a callback. With a connection pool, successive statements may execute on different connections. Even on the same connection, another caller’s statements may enter an open transaction or commit or roll back its work.

Do not replace the removed helpers with separate `START TRANSACTION`, `COMMIT` or `ROLLBACK` calls through this wrapper. Where possible, express the operation as a single atomic SQL statement, such as an UPDATE or an upsert. For operations requiring multiple statements in a transaction, use a stored procedure that owns the entire transaction and handles rollback on error.
