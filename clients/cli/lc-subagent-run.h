/*
 * lc-subagent-run.h - subagent-run subcommand: the prompt-job worker
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#include <glib.h>

/**
 * lc_subagent_run_run:
 * @argc: argument count with argv[0] == "subagent-run"
 * @argv: argument vector shifted so argv[0] == "subagent-run"
 *
 * Entry point for `libreclaw subagent-run`, the worker a prompt subagent
 * job execs.  Runs one turn through ai-glib using the same provider
 * resolution and client construction as a session, writes the reply to
 * stdout and the token usage to --usage-file.
 *
 * Not an operator command.  It is spawned by lc-subagent.c and its
 * stdout is captured verbatim into the job's .out file, which is why
 * every diagnostic here goes to stderr.
 *
 * Returns: %EXIT_SUCCESS or %EXIT_FAILURE
 *
 * Since: 0.25.9
 */
gint
lc_subagent_run_run(gint    argc,
                    gchar **argv);
