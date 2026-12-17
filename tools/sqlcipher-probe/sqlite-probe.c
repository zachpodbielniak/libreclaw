/*
 * sqlite-probe.c - Which SQLite answers in this process, and what it can do
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * VENTURE #474.  matrix-glib's store needs SQLCipher; libreclaw and
 * clawtilla link plain SQLite; libsoup-3.0 NEEDs plain libsqlite3 itself.
 * Both libraries export the same unversioned sqlite3_* symbols, so the
 * dynamic linker binds every reference in the process to whichever of
 * them comes first in the global lookup scope.  This probe is built by
 * run.sh under several link orders and reports, for the one it was built
 * with:
 *
 *  - which shared object sqlite3_open_v2 and sqlite3_key resolved to
 *    (dladdr), which is the direct answer to "who won";
 *  - the library's version, source id, thread-safety mode and compile
 *    options, and whether it carries the SQLCipher codec;
 *  - PRAGMA cipher_version (answers only on SQLCipher);
 *  - on a fresh file opened WITHOUT a key -- what a mailbox or task
 *    store does -- whether WAL, FTS5 and JSON work, and whether the file
 *    on disk is plain SQLite (its first 16 bytes);
 *  - what a keyed open does when plain SQLite won: orm-glib's guard
 *    (sqlite3_compileoption_used("HAS_CODEC")) is reported, and the key
 *    is only applied when the codec is present, because keying a plain
 *    handle with SQLCipher's sqlite3_key is undefined behaviour.
 *
 * Plain C on purpose: it is a probe of the C library's symbol binding and
 * must not pull in anything (GLib, libsoup) that changes the link order
 * unless run.sh adds it deliberately.  Built with -DPROBE_HAS_KEY when it
 * is compiled against SQLCipher's header with -DSQLITE_HAS_CODEC, which is
 * what makes that header declare sqlite3_key (orm-glib builds the same way).
 *
 * Usage: sqlite-probe DIR      (DIR is scratch space for the test files)
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sqlite3.h>

/* The shared object a function pointer lives in, or "?" */
static const char *
object_of(void *fn)
{
	Dl_info info;

	if (fn == NULL)
		return "(not loaded)";
	if (dladdr(fn, &info) == 0 || info.dli_fname == NULL)
		return "?";
	return info.dli_fname;
}

/* Runs @sql, printing the first column of the first row, or the error. */
static void
show(sqlite3 *db, const char *label, const char *sql)
{
	sqlite3_stmt *stmt = NULL;
	int rc;

	rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		printf("%-22s ERROR %s\n", label, sqlite3_errmsg(db));
		return;
	}
	rc = sqlite3_step(stmt);
	if (rc == SQLITE_ROW && sqlite3_column_type(stmt, 0) != SQLITE_NULL)
		printf("%-22s %s\n", label,
		       (const char *)sqlite3_column_text(stmt, 0));
	else if (rc == SQLITE_ROW || rc == SQLITE_DONE)
		printf("%-22s (no answer)\n", label);
	else
		printf("%-22s ERROR %s\n", label, sqlite3_errmsg(db));
	sqlite3_finalize(stmt);
}

/* Runs @sql for effect, printing ok or the error. */
static void
run(sqlite3 *db, const char *label, const char *sql)
{
	char *err = NULL;

	if (sqlite3_exec(db, sql, NULL, NULL, &err) == SQLITE_OK)
		printf("%-22s ok\n", label);
	else
		printf("%-22s ERROR %s\n", label, err != NULL ? err : "?");
	sqlite3_free(err);
}

/* The first 16 bytes of @path, printable or as hex. */
static void
show_header(const char *path)
{
	unsigned char head[16];
	FILE *f = fopen(path, "rb");
	size_t n;
	size_t i;

	if (f == NULL) {
		printf("%-22s (cannot read)\n", "file header");
		return;
	}
	n = fread(head, 1, sizeof(head), f);
	fclose(f);
	if (n == 16 && memcmp(head, "SQLite format 3", 16) == 0) {
		printf("%-22s plaintext \"SQLite format 3\"\n", "file header");
		return;
	}
	printf("%-22s ", "file header");
	for (i = 0; i < n; i++)
		printf("%02x", head[i]);
	printf(" (not plain SQLite)\n");
}

int
main(int argc, char **argv)
{
	char plain_path[4096];
	char keyed_path[4096];
	sqlite3 *db = NULL;
	int i;
	const char *opt;

	if (argc != 2) {
		fprintf(stderr, "usage: %s DIR\n", argv[0]);
		return 2;
	}
	snprintf(plain_path, sizeof(plain_path), "%s/plain.db", argv[1]);
	snprintf(keyed_path, sizeof(keyed_path), "%s/keyed.db", argv[1]);
	remove(plain_path);
	remove(keyed_path);

	/* who won: the object each symbol was bound to */
	/*
	 * Looked up in the global scope rather than taken as &sqlite3_open_v2:
	 * in a PIE the address of an imported function is the executable's own
	 * PLT slot, which dladdr would name as the probe itself.
	 */
	printf("%-22s %s\n", "sqlite3_open_v2 from",
	       object_of(dlsym(RTLD_DEFAULT, "sqlite3_open_v2")));
	printf("%-22s %s\n", "sqlite3_key from",
	       object_of(dlsym(RTLD_DEFAULT, "sqlite3_key")));
	printf("%-22s %s\n", "libversion", sqlite3_libversion());
	printf("%-22s %.20s\n", "sourceid", sqlite3_sourceid());
	printf("%-22s %d\n", "threadsafe", sqlite3_threadsafe());
	printf("%-22s %s\n", "HAS_CODEC",
	       sqlite3_compileoption_used("HAS_CODEC") ? "yes" : "no");

	printf("compile options:");
	for (i = 0; (opt = sqlite3_compileoption_get(i)) != NULL; i++)
		printf(" %s", opt);
	printf("\n");

	/* a store opened without a key: what libreclaw and clawtilla do */
	if (sqlite3_open_v2(plain_path, &db,
	                    SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
	                    SQLITE_OPEN_FULLMUTEX, NULL) != SQLITE_OK) {
		printf("open without key: %s\n", sqlite3_errmsg(db));
		sqlite3_close(db);
		return 1;
	}
	show(db, "cipher_version", "PRAGMA cipher_version");
	show(db, "journal_mode=WAL", "PRAGMA journal_mode=WAL");
	run(db, "fts5", "CREATE VIRTUAL TABLE t5 USING fts5(body);"
	                "INSERT INTO t5 VALUES ('hello world');");
	show(db, "fts5 match", "SELECT count(*) FROM t5 WHERE t5 MATCH 'hello'");
	run(db, "fts4", "CREATE VIRTUAL TABLE t4 USING fts4(body)");
	show(db, "json", "SELECT json_extract('{\"a\":[1,2]}', '$.a[1]')");
	show(db, "json ->>", "SELECT '{\"a\":3}' ->> '$.a'");
	show(db, "jsonb (3.45+)", "SELECT json(jsonb('{\"a\":1}'))");
	run(db, "STRICT (3.37+)", "CREATE TABLE s (a INTEGER) STRICT");
	show(db, "RETURNING (3.35+)",
	     "INSERT INTO s(a) VALUES (7) RETURNING a");
	show(db, "concat (3.44+)", "SELECT concat('a','b')");
	run(db, "memdb attach", "ATTACH 'file:m?vfs=memdb' AS m");
	sqlite3_close(db);
	show_header(plain_path);

#ifdef PROBE_HAS_KEY
	/*
	 * A keyed open, as orm-glib does it -- and only when the library that
	 * answered has the codec.  orm-glib refuses the same way.
	 */
	if (!sqlite3_compileoption_used("HAS_CODEC")) {
		printf("%-22s refused: plain SQLite answered, sqlite3_key would "
		       "key a handle it does not own (orm-glib refuses here)\n",
		       "keyed open");
		return 0;
	}
	if (sqlite3_open_v2(keyed_path, &db,
	                    SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
	                    SQLITE_OPEN_FULLMUTEX, NULL) != SQLITE_OK ||
	    sqlite3_key(db, "x'000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f'",
	                67) != SQLITE_OK) {
		printf("%-22s ERROR %s\n", "keyed open", sqlite3_errmsg(db));
		sqlite3_close(db);
		return 1;
	}
	run(db, "keyed write", "CREATE TABLE k (v TEXT);"
	                       "INSERT INTO k VALUES ('secret')");
	sqlite3_close(db);
	show_header(keyed_path);
#else
	printf("%-22s (built against plain sqlite3.h: no sqlite3_key)\n",
	       "keyed open");
#endif
	return 0;
}
