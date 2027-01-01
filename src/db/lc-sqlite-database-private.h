/*
 * lc-sqlite-database-private.h - test seam for the SQLite connection lock.
 *
 * Not installed. Not part of the GIR. The archive-transaction pause
 * holds the connection mutex: a statement on another thread blocks
 * until COMMIT or ROLLBACK, so the test cannot call it on the thread
 * that is waiting for the pause.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#pragma once

#ifndef __GI_SCANNER__

#include <glib.h>

G_BEGIN_DECLS

void lc_sqlite_database_test_pause_archive_txn(gboolean pause);
void lc_sqlite_database_test_wait_archive_txn_paused(void);
void lc_sqlite_database_test_release_archive_txn(void);

/* 1: a thread is blocked on the connection mutex.
 * 2: a thread ran on the connection while the lock was disabled.
 * 0: timed out. */
gint lc_sqlite_database_test_wait_overlap(void);
void lc_sqlite_database_test_wait_outside_finished(void);
void lc_sqlite_database_test_note_finished_outside(void);
void lc_sqlite_database_test_reset_overlap(void);

/* Called with "token_usage" or "skill_run" before those writes take the
 * connection, on whatever thread makes them (VENTURE #804): a test
 * stalls it to show the write is not on the main loop.  NULL clears. */
void lc_sqlite_database_test_set_write_hook(void (*hook)(const gchar *what));

/* After the stall hook and before the statement.  TRUE fails the write
 * with a database error that is not a missing row.  NULL clears. */
void lc_sqlite_database_test_set_write_fail(gboolean (*fail)(const gchar *what));

/* Proof only. Committed tests leave the lock enabled. */
void lc_sqlite_database_test_set_connection_lock(gboolean enabled);

/* What PRAGMA secure_delete is on this connection.  The pragma is not
 * stored in the file. */
gboolean lc_sqlite_database_test_secure_delete(LcSqliteDatabase *self);

G_END_DECLS

#endif /* __GI_SCANNER__ */
