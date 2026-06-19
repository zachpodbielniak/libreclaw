/*
 * lc-subagent-cli.h - subagent subcommand: dispatch/status/result/
 *                     list/reap of persistent-worker subagents.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#include <glib.h>

/**
 * lc_subagent_cli_run:
 * @argc: argument count with argv[0] == "subagent"
 * @argv: argument vector shifted so argv[0] == "subagent"
 *
 * Entry point for the `libreclaw subagent` subcommand family.
 * Returns nonzero when ai.subagent.enabled is false (opt-in gate).
 *
 * Returns: %EXIT_SUCCESS or %EXIT_FAILURE
 */
gint
lc_subagent_cli_run(gint    argc,
                    gchar **argv);
