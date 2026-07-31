/*
 * lc-audit.h - audit subcommand: query the audit log
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#include "libreclaw.h"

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

/**
 * lc_audit_resolve_config_path:
 * @override: (nullable): an explicit -c path, or %NULL
 *
 * Returns @override when given, else the default
 * `~/.libreclaw/config.yaml` when it exists.
 *
 * Shared with the `usage` subcommand so the two cannot disagree about
 * which config file they read.
 *
 * Returns: (transfer full) (nullable): the config path
 *
 * Since: 0.24.0
 */
gchar *
lc_audit_resolve_config_path(const gchar *override);

/**
 * lc_audit_open_database:
 * @config: a loaded #LcConfig
 * @tool: subcommand name, used only in error messages
 * @out_obj: (out): the owning #GObject, to unref after
 *   lc_database_close()
 * @error: return location for a #GError
 *
 * Opens the database described by the `database:` config section,
 * dispatching on provider.  Read-only by convention: the CLI never
 * writes.
 *
 * Returns: (transfer none) (nullable): the opened database
 *
 * Since: 0.24.0
 */
LcDatabase *
lc_audit_open_database(LcConfig     *config,
                       const gchar  *tool,
                       GObject     **out_obj,
                       GError      **error);
