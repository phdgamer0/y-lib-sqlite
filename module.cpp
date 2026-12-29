// Sqlite for y--: Database, Statement and Transaction over the SQLite C library.
// A Statement and a Transaction share the connection with their Database. Closing the Database finalizes its
// statements (they then say "closed") and ends an open transaction with a rollback; an object that dies first just
// releases itself. A Transaction that was not committed rolls back when its object dies.
#include "ymmlib.hpp"
#include <set>
#include <sqlite3.h>
using namespace ymmlib;

namespace {

#define CELL "int | float | str | bytes | None"
#define ROW "dict[str, " CELL "]"
#define PCELL "int | float | str | bytes | bool | None"
#define PARAMS "list[" PCELL "] | dict[str, " PCELL "]"

struct StmtH;
struct Conn {
	sqlite3 *db = nullptr;
	std::set<StmtH *> stmts;
};
struct DbH {
	std::shared_ptr<Conn> c;
};
struct StmtH {
	std::shared_ptr<Conn> c;
	sqlite3_stmt *st = nullptr;
	bool hasRow = false;
};
struct TxH {
	std::shared_ptr<Conn> c;
	bool active = true;
};

Class *gStmt, *gTx;

const char *codeName(int rc) {
	switch (rc & 0xff) {
	case SQLITE_OK: return "SQLITE_OK";
	case SQLITE_ERROR: return "SQLITE_ERROR";
	case SQLITE_INTERNAL: return "SQLITE_INTERNAL";
	case SQLITE_PERM: return "SQLITE_PERM";
	case SQLITE_ABORT: return "SQLITE_ABORT";
	case SQLITE_BUSY: return "SQLITE_BUSY";
	case SQLITE_LOCKED: return "SQLITE_LOCKED";
	case SQLITE_NOMEM: return "SQLITE_NOMEM";
	case SQLITE_READONLY: return "SQLITE_READONLY";
	case SQLITE_INTERRUPT: return "SQLITE_INTERRUPT";
	case SQLITE_IOERR: return "SQLITE_IOERR";
	case SQLITE_CORRUPT: return "SQLITE_CORRUPT";
	case SQLITE_NOTFOUND: return "SQLITE_NOTFOUND";
	case SQLITE_FULL: return "SQLITE_FULL";
	case SQLITE_CANTOPEN: return "SQLITE_CANTOPEN";
	case SQLITE_PROTOCOL: return "SQLITE_PROTOCOL";
	case SQLITE_SCHEMA: return "SQLITE_SCHEMA";
	case SQLITE_TOOBIG: return "SQLITE_TOOBIG";
	case SQLITE_CONSTRAINT: return "SQLITE_CONSTRAINT";
	case SQLITE_MISMATCH: return "SQLITE_MISMATCH";
	case SQLITE_MISUSE: return "SQLITE_MISUSE";
	case SQLITE_AUTH: return "SQLITE_AUTH";
	case SQLITE_RANGE: return "SQLITE_RANGE";
	case SQLITE_NOTADB: return "SQLITE_NOTADB";
	default: return "SQLITE_?";
	}
}

// SQLite's message and codes; the kind of error follows the code (a busy database is a TimeoutError, a file that
// cannot be used an IOError, everything else a ValueError)
[[noreturn]] void fail(sqlite3 *db, int rc, const std::string &fn, int l, int c, const std::string &msg = "") {
	std::string m = msg.empty() ? (db ? sqlite3_errmsg(db) : sqlite3_errstr(rc)) : msg;
	std::string text = fn + ": " + m + " (" + codeName(rc) + ", code " + std::to_string(rc & 0xff) + ", extended " + std::to_string(rc) + ")";
	switch (rc & 0xff) {
	case SQLITE_BUSY:
	case SQLITE_LOCKED: throw TimeoutError(text, l, c);
	case SQLITE_CANTOPEN:
	case SQLITE_IOERR:
	case SQLITE_READONLY:
	case SQLITE_PERM:
	case SQLITE_FULL: throw IOError(text, l, c);
	default: throw ValueError(text, l, c);
	}
}

sqlite3 *dbOf(Conn &c, const std::string &fn, int l, int col) {
	if (!c.db)
		throw ValueError(fn + ": the Database is closed", l, col);
	return c.db;
}

void finalizeAll(Conn &c) {
	for (StmtH *s : c.stmts) {
		if (s->st)
			sqlite3_finalize(s->st);
		s->st = nullptr;
		s->hasRow = false;
	}
	c.stmts.clear();
}

Value cell(sqlite3_stmt *st, int i) {
	switch (sqlite3_column_type(st, i)) {
	case SQLITE_INTEGER: return Value::Int(sqlite3_column_int64(st, i));
	case SQLITE_FLOAT: return Value::Float(sqlite3_column_double(st, i));
	case SQLITE_TEXT: return Value::String(std::string((const char *)sqlite3_column_text(st, i), (size_t)sqlite3_column_bytes(st, i)));
	case SQLITE_BLOB: {
		const uint8_t *p = (const uint8_t *)sqlite3_column_blob(st, i);
		int n = sqlite3_column_bytes(st, i);
		return Value::Bytes(p ? std::vector<uint8_t>(p, p + n) : std::vector<uint8_t>());
	}
	default: return Value::None();
	}
}
Value rowDict(sqlite3_stmt *st) {
	ValueMap m;
	int n = sqlite3_column_count(st);
	for (int i = 0; i < n; i++)
		m[Value::String(sqlite3_column_name(st, i))] = cell(st, i);
	return Value::Dict(m);
}
Value rowList(sqlite3_stmt *st) {
	std::vector<Value> v;
	int n = sqlite3_column_count(st);
	for (int i = 0; i < n; i++)
		v.push_back(cell(st, i));
	return Value::List(v);
}

void bindOne(sqlite3 *db, sqlite3_stmt *st, int i, const Value &v, const std::string &fn, int l, int c) {
	int rc;
	switch (v.type) {
	case ValueType::NONE: rc = sqlite3_bind_null(st, i); break;
	case ValueType::BOOL: rc = sqlite3_bind_int64(st, i, v.asBool() ? 1 : 0); break;
	case ValueType::INT: rc = sqlite3_bind_int64(st, i, v.asInt()); break;
	case ValueType::FLOAT: rc = sqlite3_bind_double(st, i, v.asFloat()); break;
	case ValueType::STRING: {
		std::string s = v.asString();
		rc = sqlite3_bind_text64(st, i, s.data(), s.size(), SQLITE_TRANSIENT, SQLITE_UTF8);
		break;
	}
	case ValueType::BYTES: {
		const auto &d = static_cast<BytesObject *>(v.ref.get())->data;
		rc = sqlite3_bind_blob64(st, i, d.data(), d.size(), SQLITE_TRANSIENT);
		break;
	}
	case ValueType::BIGINT: throw OverflowError(fn + ": parameter " + std::to_string(i) + " does not fit SQLite's 64-bit integer", l, c);
	default: throw TypeError(fn + ": parameter " + std::to_string(i) + ": a " + typeOf(v) + " cannot be bound (use None, bool, int, float, str or bytes)", l, c);
	}
	if (rc != SQLITE_OK)
		fail(db, rc, fn, l, c);
}

// params: a list (by position) or a dict (by name, with or without the :, @ or $ prefix); the count must match
void bindAll(sqlite3 *db, sqlite3_stmt *st, const Value *params, const std::string &fn, int l, int c) {
	int n = sqlite3_bind_parameter_count(st);
	sqlite3_reset(st);
	sqlite3_clear_bindings(st);
	if (!params || params->type == ValueType::NONE) {
		if (n)
			throw ValueError(fn + ": the statement has " + std::to_string(n) + " parameter(s), none given", l, c);
		return;
	}
	if (params->type == ValueType::LIST || params->type == ValueType::TUPLE) {
		const auto &el = params->type == ValueType::LIST ? (const std::vector<Value> &)static_cast<ListObject *>(params->ref.get())->elements : static_cast<TupleObject *>(params->ref.get())->elements;
		if ((int)el.size() != n)
			throw ValueError(fn + ": the statement has " + std::to_string(n) + " parameter(s), " + std::to_string(el.size()) + " given", l, c);
		for (int i = 0; i < n; i++)
			bindOne(db, st, i + 1, el[(size_t)i], fn, l, c);
		return;
	}
	if (params->type != ValueType::DICT)
		throw TypeError(fn + ": parameters are a list or a dict, got " + typeOf(*params), l, c);
	const auto &items = static_cast<DictObject *>(params->ref.get())->items;
	std::set<std::string> used;
	for (int i = 1; i <= n; i++) {
		const char *nm = sqlite3_bind_parameter_name(st, i);
		if (!nm)
			throw ValueError(fn + ": parameter " + std::to_string(i) + " has no name; a dict binds named parameters (:name, @name, $name)", l, c);
		std::string full = nm, bare = full.substr(full[0] == '?' ? 0 : 1);
		const Value *found = nullptr;
		for (const auto &kv : items) {
			if (kv.first.type != ValueType::STRING)
				throw TypeError(fn + ": a parameter name must be a str, got " + typeOf(kv.first), l, c);
			const std::string &k = kv.first.asString();
			if (k == full || k == bare) {
				found = &kv.second;
				used.insert(k);
				break;
			}
		}
		if (!found)
			throw ValueError(fn + ": no value for the named parameter '" + full + "'", l, c);
		bindOne(db, st, i, *found, fn, l, c);
	}
	for (const auto &kv : items)
		if (!used.count(kv.first.asString()))
			throw ValueError(fn + ": '" + kv.first.asString() + "' names no parameter of the statement", l, c);
}

enum Mode { EXEC, ALL, ONE, SCALAR };

// prepare one statement; text after it must be only blanks or comments
sqlite3_stmt *prepare(sqlite3 *db, const std::string &sql, const std::string &fn, int l, int c, bool single = true) {
	sqlite3_stmt *st = nullptr;
	const char *tail = nullptr;
	int rc = sqlite3_prepare_v3(db, sql.c_str(), (int)sql.size(), 0, &st, &tail);
	if (rc != SQLITE_OK)
		fail(db, rc, fn, l, c);
	if (!st)
		throw ValueError(fn + ": the SQL text holds no statement", l, c);
	if (single && tail && *tail) {
		sqlite3_stmt *more = nullptr;
		const char *t2 = nullptr;
		int rc2 = sqlite3_prepare_v3(db, tail, -1, 0, &more, &t2);
		if (more)
			sqlite3_finalize(more);
		if (rc2 != SQLITE_OK) {
			sqlite3_finalize(st);
			fail(db, rc2, fn, l, c);
		}
		if (more) {
			sqlite3_finalize(st);
			throw ValueError(fn + ": more than one statement in the text (use execute_script)", l, c);
		}
	}
	return st;
}

// run a statement from its first row; returns the result of the mode
Value run(sqlite3 *db, sqlite3_stmt *st, Mode mode, const std::string &fn, int l, int c) {
	std::vector<Value> rows;
	Value first = Value::None();
	bool got = false;
	for (;;) {
		int rc = sqlite3_step(st);
		if (rc == SQLITE_DONE)
			break;
		if (rc != SQLITE_ROW)
			fail(db, rc, fn, l, c);
		if (mode == ALL)
			rows.push_back(rowDict(st));
		else if (mode == ONE && !got) {
			first = rowDict(st);
			got = true;
			break;
		} else if (mode == SCALAR && !got) {
			first = sqlite3_column_count(st) ? cell(st, 0) : Value::None();
			got = true;
			break;
		}
	}
	switch (mode) {
	case EXEC: return Value::Int(sqlite3_changes(db));
	case ALL: return Value::List(rows);
	default: return first;
	}
}

Value oneShot(Conn &cn, const std::string &sql, const Value *params, Mode mode, const std::string &fn, int l, int c) {
	sqlite3 *db = dbOf(cn, fn, l, c);
	sqlite3_stmt *st = prepare(db, sql, fn, l, c);
	struct Fin {
		sqlite3_stmt *s;
		~Fin() { sqlite3_finalize(s); }
	} fin{st};
	bindAll(db, st, params, fn, l, c);
	return run(db, st, mode, fn, l, c);
}

StmtH &live(Args &a, const std::string &fn) {
	StmtH &s = *a.handle<StmtH>();
	if (!s.st)
		throw ValueError(fn + ": the Statement is closed (its Database was closed)", a.line, a.col);
	return s;
}
sqlite3 *dbOfStmt(StmtH &s) { return s.c->db; }

const Value *paramArg(Args &a, size_t i) { return a.has(i) ? &a.v(i) : nullptr; }

TxH &openTx(Args &a, const std::string &fn) {
	TxH &t = *a.handle<TxH>();
	if (!t.active)
		throw ValueError(fn + ": the transaction has ended (committed or rolled back)", a.line, a.col);
	dbOf(*t.c, fn, a.line, a.col);
	return t;
}

void endTx(TxH &t, const char *sql, const std::string &fn, int l, int c) {
	sqlite3 *db = dbOf(*t.c, fn, l, c);
	char *err = nullptr;
	int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
	if (rc != SQLITE_OK) {
		std::string m = err ? err : "";
		sqlite3_free(err);
		if (std::string(sql) == "COMMIT") { // the transaction stays open: the program may retry or roll back
			fail(db, rc, fn, l, c, m);
		}
		t.active = false;
		fail(db, rc, fn, l, c, m);
	}
	t.active = false;
}

} // namespace

extern "C" void YlangLoadModule(std::shared_ptr<Env> env, const std::vector<std::string> &symbols) {
	Module m(env, symbols, "Sqlite", "SQLite databases: Database, Statement and Transaction objects.");
	m.version("0.1.0");

	m.enumeration("OpenFlag", "Flags for Database(path, ...): list the ones you want. Without any: READ_WRITE and CREATE.", {{"READ_ONLY", SQLITE_OPEN_READONLY}, {"READ_WRITE", SQLITE_OPEN_READWRITE}, {"CREATE", SQLITE_OPEN_CREATE}, {"URI", SQLITE_OPEN_URI}, {"MEMORY", SQLITE_OPEN_MEMORY}, {"NO_MUTEX", SQLITE_OPEN_NOMUTEX}, {"FULL_MUTEX", SQLITE_OPEN_FULLMUTEX}, {"NO_FOLLOW", SQLITE_OPEN_NOFOLLOW}});
	m.enumeration("TransactionMode", "How a transaction takes its lock (Database.begin).", {{"DEFERRED", 0}, {"IMMEDIATE", 1}, {"EXCLUSIVE", 2}});
	m.enumeration("ColumnType", "SQLite's storage class of a value (Statement.column_type).", {{"INTEGER", SQLITE_INTEGER}, {"FLOAT", SQLITE_FLOAT}, {"TEXT", SQLITE_TEXT}, {"BLOB", SQLITE_BLOB}, {"NULL", SQLITE_NULL}});
	m.enumeration("ErrorCode", "SQLite's primary result codes (Database.error_code() and 256).", {{"OK", SQLITE_OK}, {"ERROR", SQLITE_ERROR}, {"PERM", SQLITE_PERM}, {"ABORT", SQLITE_ABORT}, {"BUSY", SQLITE_BUSY}, {"LOCKED", SQLITE_LOCKED}, {"NOMEM", SQLITE_NOMEM}, {"READONLY", SQLITE_READONLY}, {"INTERRUPT", SQLITE_INTERRUPT}, {"IOERR", SQLITE_IOERR}, {"CORRUPT", SQLITE_CORRUPT}, {"FULL", SQLITE_FULL}, {"CANTOPEN", SQLITE_CANTOPEN}, {"CONSTRAINT", SQLITE_CONSTRAINT}, {"MISMATCH", SQLITE_MISMATCH}, {"MISUSE", SQLITE_MISUSE}, {"RANGE", SQLITE_RANGE}, {"NOTADB", SQLITE_NOTADB}});

	Class &D = m.cls("Database", "A connection to a database file or to memory (':memory:'). It closes itself when the last reference goes. Closing it finalizes its statements and rolls back an open transaction.");
	Class &S = m.cls("Statement", "A prepared statement. Bind values, then step through the rows or run it with execute/query. It is closed with its Database.");
	Class &T = m.cls("Transaction", "An open transaction. Commit it; one that is not committed rolls back when the object goes (or on close()).");
	gStmt = &S;
	gTx = &T;

	D.resource([](void *p) {
		auto *h = static_cast<DbH *>(p);
		if (h->c->db) {
			finalizeAll(*h->c);
			sqlite3_close_v2(h->c->db); // all statements are finalized: this closes and rolls back at once
			h->c->db = nullptr;
		}
		delete h;
	});
	D.ctor({{"path", "str"}, {"*flags", "OpenFlag"}}, "Open (or create) the database at path; ':memory:' is a private database in memory, '' a temporary one on disk.", [](Args &a) -> void * {
		int flags = (int)a.flags(1, "Sqlite.Database flags");
		if (a.size() <= 1)
			flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;
		else if (!(flags & (SQLITE_OPEN_READONLY | SQLITE_OPEN_READWRITE)))
			flags |= SQLITE_OPEN_READWRITE;
		sqlite3 *db = nullptr;
		int rc = sqlite3_open_v2(a.s(0).c_str(), &db, flags, nullptr);
		if (rc != SQLITE_OK) {
			std::string msg = db ? sqlite3_errmsg(db) : sqlite3_errstr(rc);
			int ext = db ? sqlite3_extended_errcode(db) : rc;
			sqlite3_close_v2(db);
			fail(nullptr, ext, "Sqlite.Database", a.line, a.col, msg + " (opening '" + a.s(0) + "')");
		}
		sqlite3_extended_result_codes(db, 1);
		auto *h = new DbH{std::make_shared<Conn>()};
		h->c->db = db;
		a.self()->fields["path"] = Value::String(a.s(0));
		return h;
	});
	D.property("path", "str", "The path the database was opened with.", true);
	auto conn = [](Args &a) -> Conn & { return *a.handle<DbH>()->c; };
	D.method("execute", {{"sql", "str"}, {"params?", PARAMS}}, "int", "Run one statement (rows it returns are dropped); the number of rows it changed. Parameters: a list for ?, ?1 or a dict for :name, @name, $name.", [conn](Args &a) {
		return oneShot(conn(a), a.s(0), paramArg(a, 1), EXEC, "Sqlite.Database.execute", a.line, a.col);
	});
	D.method("query", {{"sql", "str"}, {"params?", PARAMS}}, "list[" ROW "]", "Run one statement and return all its rows, each a dict of column name to value (int, float, str, bytes or None).", [conn](Args &a) {
		return oneShot(conn(a), a.s(0), paramArg(a, 1), ALL, "Sqlite.Database.query", a.line, a.col);
	});
	D.method("query_row", {{"sql", "str"}, {"params?", PARAMS}}, ROW " | None", "The first row of the result as a dict, or None when there is none.", [conn](Args &a) {
		return oneShot(conn(a), a.s(0), paramArg(a, 1), ONE, "Sqlite.Database.query_row", a.line, a.col);
	});
	D.method("scalar", {{"sql", "str"}, {"params?", PARAMS}}, CELL, "The first column of the first row; None when there is no row.", [conn](Args &a) {
		return oneShot(conn(a), a.s(0), paramArg(a, 1), SCALAR, "Sqlite.Database.scalar", a.line, a.col);
	});
	struct Sc { const char *name, *ret; int kind; };
	static const Sc scs[] = {{"scalar_int", "int", 0}, {"scalar_float", "float", 1}, {"scalar_str", "str", 2}};
	for (const Sc &sc : scs)
		D.method(sc.name, {{"sql", "str"}, {"params?", PARAMS}}, sc.ret, "Like scalar, but typed (an int is accepted for float only): TypeError for another kind of value, ValueError for no row or a NULL.", [conn, sc](Args &a) {
			std::string fn = std::string("Sqlite.Database.") + sc.name;
			Value v = oneShot(conn(a), a.s(0), paramArg(a, 1), SCALAR, fn, a.line, a.col);
			if (v.type == ValueType::NONE)
				throw ValueError(fn + ": the query gave no row, or a NULL", a.line, a.col);
			if (sc.kind == 0 && v.type == ValueType::INT) return v;
			if (sc.kind == 1 && (v.type == ValueType::FLOAT || v.type == ValueType::INT)) return Value::Float(v.type == ValueType::INT ? (double)v.asInt() : v.asFloat());
			if (sc.kind == 2 && v.type == ValueType::STRING) return v;
			throw TypeError(fn + ": the value is a " + typeOf(v) + ", not " + sc.ret, a.line, a.col);
		});
	D.method("execute_script", {{"sql", "str"}}, "None", "Run several statements separated by semicolons. No parameters, no results.", [conn](Args &a) {
		sqlite3 *db = dbOf(conn(a), "Sqlite.Database.execute_script", a.line, a.col);
		char *err = nullptr;
		int rc = sqlite3_exec(db, a.s(0).c_str(), nullptr, nullptr, &err);
		if (rc != SQLITE_OK) {
			std::string msg = err ? err : "";
			sqlite3_free(err);
			fail(db, rc, "Sqlite.Database.execute_script", a.line, a.col, msg);
		}
		return Value::None();
	});
	D.method("prepare", {{"sql", "str"}}, "Statement", "Compile one statement to run many times.", [conn](Args &a) {
		Conn &cn = conn(a);
		sqlite3_stmt *st = prepare(dbOf(cn, "Sqlite.Database.prepare", a.line, a.col), a.s(0), "Sqlite.Database.prepare", a.line, a.col);
		auto *h = new StmtH{a.handle<DbH>()->c, st, false};
		cn.stmts.insert(h);
		return gStmt->make(h);
	});
	D.method("begin", {{"mode?", "TransactionMode"}}, "Transaction", "Start a transaction (DEFERRED unless given). It rolls back unless you commit it.", [conn](Args &a) {
		Conn &cn = conn(a);
		sqlite3 *db = dbOf(cn, "Sqlite.Database.begin", a.line, a.col);
		const char *sql[] = {"BEGIN DEFERRED", "BEGIN IMMEDIATE", "BEGIN EXCLUSIVE"};
		char *err = nullptr;
		int rc = sqlite3_exec(db, sql[a.has(0) ? a.i(0) : 0], nullptr, nullptr, &err);
		if (rc != SQLITE_OK) {
			std::string msg = err ? err : "";
			sqlite3_free(err);
			fail(db, rc, "Sqlite.Database.begin", a.line, a.col, msg);
		}
		return gTx->make(new TxH{a.handle<DbH>()->c, true});
	});
	D.method("in_transaction", {}, "bool", "True while a transaction is open on the connection.", [conn](Args &a) {
		return Value::Bool(!sqlite3_get_autocommit(dbOf(conn(a), "Sqlite.Database.in_transaction", a.line, a.col)));
	});
	D.method("last_insert_rowid", {}, "int", "The rowid of the latest successful INSERT.", [conn](Args &a) {
		return Value::Int(sqlite3_last_insert_rowid(dbOf(conn(a), "Sqlite.Database.last_insert_rowid", a.line, a.col)));
	});
	D.method("changes", {}, "int", "Rows changed by the latest INSERT, UPDATE or DELETE.", [conn](Args &a) {
		return Value::Int(sqlite3_changes(dbOf(conn(a), "Sqlite.Database.changes", a.line, a.col)));
	});
	D.method("total_changes", {}, "int", "Rows changed since the connection was opened.", [conn](Args &a) {
		return Value::Int(sqlite3_total_changes(dbOf(conn(a), "Sqlite.Database.total_changes", a.line, a.col)));
	});
	D.method("error_code", {}, "int", "The extended result code of the latest failed call on this connection (0 when none).", [conn](Args &a) {
		return Value::Int(sqlite3_extended_errcode(dbOf(conn(a), "Sqlite.Database.error_code", a.line, a.col)));
	});
	D.method("error_message", {}, "str", "SQLite's message for the latest failed call ('not an error' when none).", [conn](Args &a) {
		return Value::String(sqlite3_errmsg(dbOf(conn(a), "Sqlite.Database.error_message", a.line, a.col)));
	});
	D.method("busy_timeout", {{"ms", "int"}}, "None", "Wait up to ms milliseconds for a lock before a call fails with TimeoutError (0: do not wait).", [conn](Args &a) {
		sqlite3_busy_timeout(dbOf(conn(a), "Sqlite.Database.busy_timeout", a.line, a.col), (int)a.i(0));
		return Value::None();
	});
	D.method("interrupt", {}, "None", "Make a running statement of this connection stop with an error.", [conn](Args &a) {
		sqlite3_interrupt(dbOf(conn(a), "Sqlite.Database.interrupt", a.line, a.col));
		return Value::None();
	});
	D.method("is_readonly", {}, "bool", "True when the main database was opened read-only.", [conn](Args &a) {
		return Value::Bool(sqlite3_db_readonly(dbOf(conn(a), "Sqlite.Database.is_readonly", a.line, a.col), "main") == 1);
	});
	D.method("tables", {}, "list[str]", "The names of the tables, sorted.", [conn](Args &a) {
		Value rows = oneShot(conn(a), "SELECT name FROM sqlite_schema WHERE type = 'table' AND name NOT LIKE 'sqlite_%' ORDER BY name", nullptr, ALL, "Sqlite.Database.tables", a.line, a.col);
		std::vector<Value> out;
		for (const auto &r : static_cast<ListObject *>(rows.ref.get())->elements)
			out.push_back(static_cast<DictObject *>(r.ref.get())->items.begin()->second);
		return Value::List(out);
	});
	D.method("backup", {{"path", "str"}}, "None", "Copy the whole database into the file at path (replaced), while it is in use.", [conn](Args &a) {
		sqlite3 *db = dbOf(conn(a), "Sqlite.Database.backup", a.line, a.col);
		sqlite3 *dest = nullptr;
		int rc = sqlite3_open_v2(a.s(0).c_str(), &dest, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
		if (rc == SQLITE_OK) {
			sqlite3_backup *b = sqlite3_backup_init(dest, "main", db, "main");
			if (b) {
				sqlite3_backup_step(b, -1);
				rc = sqlite3_backup_finish(b);
			} else
				rc = sqlite3_errcode(dest);
		}
		if (rc != SQLITE_OK) {
			std::string msg = dest ? sqlite3_errmsg(dest) : sqlite3_errstr(rc);
			sqlite3_close_v2(dest);
			fail(nullptr, rc, "Sqlite.Database.backup", a.line, a.col, msg);
		}
		sqlite3_close_v2(dest);
		return Value::None();
	});

	S.resource([](void *p) {
		auto *h = static_cast<StmtH *>(p);
		if (h->st)
			sqlite3_finalize(h->st);
		h->c->stmts.erase(h);
		delete h;
	});
	S.ctor({}, "A Statement comes from Database.prepare(sql).", [](Args &a) -> void * { throw TypeError("Sqlite.Statement: use Database.prepare(sql)", a.line, a.col); });
	S.method("bind", {{"params", PARAMS}}, "None", "Set the parameters (a list for ?, a dict for :name) and rewind the statement.", [](Args &a) {
		StmtH &s = live(a, "Sqlite.Statement.bind");
		bindAll(dbOfStmt(s), s.st, &a.v(0), "Sqlite.Statement.bind", a.line, a.col);
		s.hasRow = false;
		return Value::None();
	});
	// one parameter at a time, typed (a strict program cannot always build a list of mixed values): the parameter is a 0-based position or a name with its prefix (':id')
	struct Bd { const char *name, *type, *doc; int kind; };
	static const Bd binds[] = {{"bind_int", "int", "an integer", 0}, {"bind_float", "float", "a float", 1}, {"bind_str", "str", "text", 2}, {"bind_bytes", "bytes", "a blob", 3}, {"bind_null", "", "NULL", 4}};
	for (const Bd &b : binds) {
		std::vector<Param> ps = {{"param", "int | str"}};
		if (b.kind != 4)
			ps.push_back({"value", b.type});
		S.method(b.name, ps, "None", std::string("Bind ") + b.doc + " to one parameter and rewind the statement; the other parameters keep their values.", [=](Args &a) {
			std::string fn = std::string("Sqlite.Statement.") + b.name;
			StmtH &s = live(a, fn);
			sqlite3_reset(s.st);
			s.hasRow = false;
			int idx;
			if (a.v(0).type == ValueType::INT) {
				if (a.i(0) < 0 || a.i(0) >= sqlite3_bind_parameter_count(s.st))
					throw IndexError(fn + ": parameter " + std::to_string(a.i(0)) + " is outside " + std::to_string(sqlite3_bind_parameter_count(s.st)) + " parameter(s)", a.line, a.col);
				idx = (int)a.i(0) + 1;
			} else {
				idx = sqlite3_bind_parameter_index(s.st, a.s(0).c_str());
				if (!idx)
					throw KeyError(fn + ": the statement has no parameter '" + a.s(0) + "'", a.line, a.col);
			}
			bindOne(dbOfStmt(s), s.st, idx, b.kind == 4 ? Value::None() : a.v(1), fn, a.line, a.col);
			return Value::None();
		});
	}
	S.method("step", {}, "bool", "Move to the next row: true when there is one (read it with row(), values() or column()), false when the statement is done.", [](Args &a) {
		StmtH &s = live(a, "Sqlite.Statement.step");
		int rc = sqlite3_step(s.st);
		if (rc == SQLITE_ROW)
			return Value::Bool(s.hasRow = true);
		s.hasRow = false;
		if (rc != SQLITE_DONE)
			fail(dbOfStmt(s), rc, "Sqlite.Statement.step", a.line, a.col);
		return Value::Bool(false);
	});
	auto current = [](Args &a, const std::string &fn) -> StmtH & {
		StmtH &s = live(a, fn);
		if (!s.hasRow)
			throw InvalidStateError(fn + ": there is no current row (call step() first)", a.line, a.col);
		return s;
	};
	S.method("row", {}, ROW, "The current row as a dict.", [current](Args &a) { return rowDict(current(a, "Sqlite.Statement.row").st); });
	S.method("values", {}, "list[" CELL "]", "The current row as a list.", [current](Args &a) { return rowList(current(a, "Sqlite.Statement.values").st); });
	S.method("column", {{"index", "int"}}, CELL, "One value of the current row.", [current](Args &a) {
		StmtH &s = current(a, "Sqlite.Statement.column");
		if (a.i(0) < 0 || a.i(0) >= sqlite3_column_count(s.st))
			throw IndexError("Sqlite.Statement.column: index " + std::to_string(a.i(0)) + " is outside " + std::to_string(sqlite3_column_count(s.st)) + " columns", a.line, a.col);
		return cell(s.st, (int)a.i(0));
	});
	// typed reads: the column is an index or a name; NULL is an error (ask is_null first); SQLite converts int, float and text as it does itself
	auto colIndex = [](StmtH &s, const Value &v, const std::string &fn, int l, int c) -> int {
		int n = sqlite3_column_count(s.st);
		if (v.type == ValueType::INT) {
			if (v.asInt() < 0 || v.asInt() >= n)
				throw IndexError(fn + ": index " + std::to_string(v.asInt()) + " is outside " + std::to_string(n) + " columns", l, c);
			return (int)v.asInt();
		}
		for (int i = 0; i < n; i++)
			if (v.asString() == sqlite3_column_name(s.st, i))
				return i;
		throw KeyError(fn + ": the result has no column '" + v.asString() + "'", l, c);
	};
	struct Typed { const char *name, *ret, *doc; int kind; };
	static const Typed typed[] = {{"get_int", "int", "an integer", 0}, {"get_float", "float", "a float", 1}, {"get_str", "str", "text", 2}, {"get_bytes", "bytes", "a blob", 3}};
	for (const Typed &t : typed) {
		S.method(t.name, {{"column", "int | str"}}, t.ret, std::string("The column of the current row (index or name) as ") + t.doc + ". A NULL raises ValueError: test is_null first.", [=](Args &a) {
			std::string fn = std::string("Sqlite.Statement.") + t.name;
			StmtH &s = current(a, fn);
			int i = colIndex(s, a.v(0), fn, a.line, a.col);
			if (sqlite3_column_type(s.st, i) == SQLITE_NULL)
				throw ValueError(fn + ": column '" + sqlite3_column_name(s.st, i) + "' is NULL", a.line, a.col);
			switch (t.kind) {
			case 0: return Value::Int(sqlite3_column_int64(s.st, i));
			case 1: return Value::Float(sqlite3_column_double(s.st, i));
			case 2: return Value::String(std::string((const char *)sqlite3_column_text(s.st, i), (size_t)sqlite3_column_bytes(s.st, i)));
			default: {
				const uint8_t *p = (const uint8_t *)sqlite3_column_blob(s.st, i);
				int n = sqlite3_column_bytes(s.st, i);
				return Value::Bytes(p ? std::vector<uint8_t>(p, p + n) : std::vector<uint8_t>());
			}
			}
		});
	}
	S.method("is_null", {{"column", "int | str"}}, "bool", "True when the column of the current row is NULL.", [=](Args &a) {
		StmtH &s = current(a, "Sqlite.Statement.is_null");
		return Value::Bool(sqlite3_column_type(s.st, colIndex(s, a.v(0), "Sqlite.Statement.is_null", a.line, a.col)) == SQLITE_NULL);
	});
	S.method("column_type", {{"index", "int"}}, "ColumnType", "The storage class of a value of the current row.", [current](Args &a) {
		StmtH &s = current(a, "Sqlite.Statement.column_type");
		if (a.i(0) < 0 || a.i(0) >= sqlite3_column_count(s.st))
			throw IndexError("Sqlite.Statement.column_type: index " + std::to_string(a.i(0)) + " is outside " + std::to_string(sqlite3_column_count(s.st)) + " columns", a.line, a.col);
		return Value::Int(sqlite3_column_type(s.st, (int)a.i(0)));
	});
	S.method("column_names", {}, "list[str]", "The names of the result columns.", [](Args &a) {
		StmtH &s = live(a, "Sqlite.Statement.column_names");
		std::vector<Value> out;
		for (int i = 0; i < sqlite3_column_count(s.st); i++)
			out.push_back(Value::String(sqlite3_column_name(s.st, i)));
		return Value::List(out);
	});
	S.method("parameter_count", {}, "int", "How many parameters the statement takes.", [](Args &a) { return Value::Int(sqlite3_bind_parameter_count(live(a, "Sqlite.Statement.parameter_count").st)); });
	S.method("parameter_names", {}, "list[str]", "The names of the parameters in order ('?' for an unnamed one).", [](Args &a) {
		StmtH &s = live(a, "Sqlite.Statement.parameter_names");
		std::vector<Value> out;
		for (int i = 1; i <= sqlite3_bind_parameter_count(s.st); i++) {
			const char *n = sqlite3_bind_parameter_name(s.st, i);
			out.push_back(Value::String(n ? n : "?"));
		}
		return Value::List(out);
	});
	S.method("sql", {}, "str", "The SQL text the statement was made from.", [](Args &a) { return Value::String(sqlite3_sql(live(a, "Sqlite.Statement.sql").st)); });
	S.method("reset", {}, "None", "Rewind to before the first row; the parameters stay.", [](Args &a) {
		StmtH &s = live(a, "Sqlite.Statement.reset");
		sqlite3_reset(s.st);
		s.hasRow = false;
		return Value::None();
	});
	S.method("execute", {{"params?", PARAMS}}, "int", "Bind the parameters (when given; else the bound ones stay), run the statement to its end, return the rows it changed.", [](Args &a) {
		StmtH &s = live(a, "Sqlite.Statement.execute");
		if (a.has(0))
			bindAll(dbOfStmt(s), s.st, paramArg(a, 0), "Sqlite.Statement.execute", a.line, a.col);
		else
			sqlite3_reset(s.st); // no parameters given: the ones already bound stay
		s.hasRow = false;
		Value r = run(dbOfStmt(s), s.st, EXEC, "Sqlite.Statement.execute", a.line, a.col);
		sqlite3_reset(s.st);
		return r;
	});
	S.method("query", {{"params?", PARAMS}}, "list[" ROW "]", "Bind the parameters and return all rows as dicts.", [](Args &a) {
		StmtH &s = live(a, "Sqlite.Statement.query");
		if (a.has(0))
			bindAll(dbOfStmt(s), s.st, paramArg(a, 0), "Sqlite.Statement.query", a.line, a.col);
		else
			sqlite3_reset(s.st); // no parameters given: the ones already bound stay
		s.hasRow = false;
		Value r = run(dbOfStmt(s), s.st, ALL, "Sqlite.Statement.query", a.line, a.col);
		sqlite3_reset(s.st);
		return r;
	});

	T.resource([](void *p) {
		auto *h = static_cast<TxH *>(p);
		if (h->active && h->c->db)
			sqlite3_exec(h->c->db, "ROLLBACK", nullptr, nullptr, nullptr); // not committed: undo
		delete h;
	});
	T.ctor({}, "A Transaction comes from Database.begin().", [](Args &a) -> void * { throw TypeError("Sqlite.Transaction: use Database.begin()", a.line, a.col); });
	T.method("commit", {}, "None", "Make the changes permanent. If SQLite refuses (a deferred constraint, a lock), the transaction stays open and an error is raised.", [](Args &a) {
		endTx(openTx(a, "Sqlite.Transaction.commit"), "COMMIT", "Sqlite.Transaction.commit", a.line, a.col);
		return Value::None();
	});
	T.method("rollback", {}, "None", "Undo the changes.", [](Args &a) {
		endTx(openTx(a, "Sqlite.Transaction.rollback"), "ROLLBACK", "Sqlite.Transaction.rollback", a.line, a.col);
		return Value::None();
	});
	T.method("is_active", {}, "bool", "True until committed or rolled back.", [](Args &a) {
		TxH &t = *a.handle<TxH>();
		return Value::Bool(t.active && t.c->db);
	});
	T.method("execute", {{"sql", "str"}, {"params?", PARAMS}}, "int", "Database.execute inside this transaction.", [](Args &a) {
		TxH &t = openTx(a, "Sqlite.Transaction.execute");
		return oneShot(*t.c, a.s(0), paramArg(a, 1), EXEC, "Sqlite.Transaction.execute", a.line, a.col);
	});
	T.method("query", {{"sql", "str"}, {"params?", PARAMS}}, "list[" ROW "]", "Database.query inside this transaction.", [](Args &a) {
		TxH &t = openTx(a, "Sqlite.Transaction.query");
		return oneShot(*t.c, a.s(0), paramArg(a, 1), ALL, "Sqlite.Transaction.query", a.line, a.col);
	});
	T.method("scalar", {{"sql", "str"}, {"params?", PARAMS}}, CELL, "Database.scalar inside this transaction.", [](Args &a) {
		TxH &t = openTx(a, "Sqlite.Transaction.scalar");
		return oneShot(*t.c, a.s(0), paramArg(a, 1), SCALAR, "Sqlite.Transaction.scalar", a.line, a.col);
	});

	m.fn("version", {}, "str", "The version of the SQLite library, e.g. '3.55.0'.", [](Args &) { return Value::String(sqlite3_libversion()); });
	m.fn("version_number", {}, "int", "The SQLite version as one number (3055000).", [](Args &) { return Value::Int(sqlite3_libversion_number()); });
	m.fn("is_complete", {{"sql", "str"}}, "bool", "True when the text ends with a finished statement (a semicolon outside quotes and triggers).", [](Args &a) { return Value::Bool(sqlite3_complete(a.s(0).c_str()) != 0); });
	m.finish();
}
