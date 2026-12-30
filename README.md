# Sqlite: SQLite for y--

SQLite 3 for y--: `Database`, `Statement` and `Transaction` objects over the system SQLite library (3.35 or newer).

Install: `yenv install sqlite` (needs the SQLite development package: `libsqlite3-dev`, `sqlite-devel`, `sqlite`). On Windows nothing needs installing: the build downloads the SQLite 3.55.0 amalgamation and links it statically.

- **Database** `Sqlite.Database(path, *flags)`: a file, `":memory:"`, or `""` (temporary). Flags (`Sqlite.OpenFlag`): `READ_ONLY`, `READ_WRITE`, `CREATE`, `URI`, `MEMORY`, `NO_MUTEX`, `FULL_MUTEX`, `NO_FOLLOW`; without flags it is read-write and creates the file.
  `execute(sql, params?) -> int` (rows changed), `query` (list of dicts), `query_row` (dict or None), `scalar`, typed `scalar_int / scalar_float / scalar_str`, `execute_script`, `prepare`, `begin`, `tables`, `backup(path)`, `last_insert_rowid`, `changes`, `busy_timeout`, `interrupt`, `error_code`, `error_message`.
- **Parameters**: a list for `?` / `?1`, or a dict for `:name`, `@name`, `$name` (the key may leave out the prefix). A wrong count, a missing name or a name that matches nothing raises ValueError.
- **Values**: NULL is `None`, INTEGER `int`, REAL `float`, TEXT `str`, BLOB `bytes`; a `bool` binds as 0 or 1.
- **Statement** (`db.prepare(sql)`): `bind`, one at a time `bind_int / bind_float / bind_str / bind_bytes / bind_null`, `step`, `row`, `values`, `column`, typed `get_int / get_float / get_str / get_bytes / is_null` (by index or name), `execute`, `query`, `reset`, `column_names`, `parameter_names`.
- **Transaction** (`db.begin(mode?)`, `Sqlite.TransactionMode`): `commit`, `rollback`, `execute`, `query`, `scalar`. One that is not committed rolls back when its object dies, when an exception leaves its scope, or on `close()`.
- **Errors** carry SQLite's message and code: `... UNIQUE constraint failed: t.id (SQLITE_CONSTRAINT, code 19, extended 2067)`. A busy or locked database raises `TimeoutError`; a file that cannot be opened, written or is read-only raises `IOError`; every other SQL error `ValueError`. `db.error_code()` gives the extended code.
- **Lifetimes**: everything closes itself. Closing a Database (by `close()` or by its last reference going) finalizes its statements and rolls back an open transaction; they then raise `ValueError` ("closed") and are safe to release later.
- Strict programs import it. The typed accessors (`get_*`, `bind_*`, `scalar_*`) build natively with `ymm -t`; a program that holds the dict rows of `query` (a union-valued dict) runs on the VM only, today.

```ymm
import Sqlite

define function main(): {
    let db = Sqlite.Database(":memory:")
    db.execute_script("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)")
    db.execute("INSERT INTO t (name) VALUES (:n)", {"n": "ada"})
    let tx = db.begin()
    tx.execute("INSERT INTO t (name) VALUES (?)", ["grace"])
    tx.commit()
    println(db.query("SELECT * FROM t ORDER BY id"), db.scalar_int("SELECT count(*) FROM t"))
}
```

Tests: `bash ../y-lib-kit/libtest.sh . ../y---lang`.

## Code of other projects

On Windows, when no SQLite package is installed, the DLL contains SQLite 3.55.0 (the amalgamation), linked statically. On Linux and macOS it links the SQLite of the system and contains none.

- SQLite 3.55.0. Public domain: [SQLite Copyright](https://www.sqlite.org/copyright.html). The file `sqlite3.c` says the same in its header.

CMake downloads it from sqlite.org and checks its SHA-256.
