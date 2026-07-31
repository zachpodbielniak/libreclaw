/*
 * lc-usage.h - usage subcommand: token and cost reporting
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/**
 * lc_usage_run:
 * @argc: argument count
 * @argv: argument vector
 *
 * Entry point for the "libreclaw usage" subcommand.  Opens the database
 * read-only from the configured provider, aggregates the token_usage
 * table, and prints a spend report.
 *
 * Returns: %EXIT_SUCCESS or %EXIT_FAILURE
 *
 * Since: 0.24.0
 */
gint
lc_usage_run(
    gint    argc,
    gchar **argv
);

G_END_DECLS
