/*
 * lc-sqlite-database.h - SQLite backend for LcDatabase interface
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcSqliteDatabase is a concrete implementation of #LcDatabase that
 * stores sessions, messages, and audit entries in a single SQLite
 * file.  WAL mode is on.  SQLITE_OPEN_FULLMUTEX serialises one API
 * call at a time; it does not keep a transaction to itself, because
 * the transaction belongs to the single shared connection.  The
 * object mutex is held across every statement and across a whole
 * BEGIN/COMMIT so another thread cannot join that transaction.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_SQLITE_DATABASE (lc_sqlite_database_get_type())
G_DECLARE_FINAL_TYPE(LcSqliteDatabase, lc_sqlite_database,
                     LC, SQLITE_DATABASE, GObject)

/**
 * lc_sqlite_database_new:
 *
 * Creates a new #LcSqliteDatabase. The database is not yet open;
 * call lc_database_open() to create or open the SQLite file.
 *
 * Returns: (transfer full): a new #LcSqliteDatabase
 */
LcSqliteDatabase *
lc_sqlite_database_new(void);

G_END_DECLS
