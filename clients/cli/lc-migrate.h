/*
 * lc-migrate.h - migrate subcommand: database migration tool
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#include <glib.h>

/**
 * lc_migrate_run:
 * @argc: argument count, with argv[0] being "migrate"
 * @argv: argument vector, shifted so argv[0] == "migrate"
 *
 * Entry point for the "libreclaw migrate" subcommand. Copies data
 * between SQLite and PostgreSQL database backends.
 *
 * Returns: %EXIT_SUCCESS or %EXIT_FAILURE
 */
gint
lc_migrate_run(
    gint    argc,
    gchar **argv
);
