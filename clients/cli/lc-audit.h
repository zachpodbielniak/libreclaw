/*
 * lc-audit.h - audit subcommand: query the audit log
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#include <glib.h>

/**
 * lc_audit_run:
 * @argc: argument count, with argv[0] being "audit"
 * @argv: argument vector, shifted so argv[0] == "audit"
 *
 * Entry point for the "libreclaw audit" subcommand. Parses audit-specific
 * options, opens the database from persist_dir, queries the audit log,
 * and prints the results.
 *
 * Returns: %EXIT_SUCCESS or %EXIT_FAILURE
 */
gint
lc_audit_run(
    gint    argc,
    gchar **argv
);
