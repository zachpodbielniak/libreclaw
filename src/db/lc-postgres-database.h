/*
 * lc-postgres-database.h - PostgreSQL backend for LcDatabase interface
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcPostgresDatabase is a concrete implementation of #LcDatabase that
 * stores sessions, messages, and audit entries in a PostgreSQL server.
 * All queries use parameterized statements ($1, $2, ...) for security.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_POSTGRES_DATABASE (lc_postgres_database_get_type())
G_DECLARE_FINAL_TYPE(LcPostgresDatabase, lc_postgres_database,
                     LC, POSTGRES_DATABASE, GObject)

/**
 * lc_postgres_database_new:
 *
 * Creates a new #LcPostgresDatabase. The database is not yet open;
 * call lc_database_open() with a libpq connection string to connect.
 *
 * Returns: (transfer full): a new #LcPostgresDatabase
 */
LcPostgresDatabase *
lc_postgres_database_new(void);

G_END_DECLS
