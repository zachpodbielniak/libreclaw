/*
 * lc-hatch.h - hatch subcommand: agent workspace scaffolding wizard
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#include <glib.h>

/**
 * lc_hatch_run:
 * @argc: argument count, with argv[0] being "hatch"
 * @argv: argument vector, shifted so argv[0] == "hatch"
 *
 * Entry point for the "libreclaw hatch" subcommand.  Parses hatch-specific
 * options, performs workspace safety checks, copies any user-supplied
 * identity files, builds a scaffolding prompt, then runs an interactive
 * REPL loop against #AiClaudeCodeClient until the user exits.
 *
 * Returns: %EXIT_SUCCESS or %EXIT_FAILURE
 */
gint
lc_hatch_run(
    gint    argc,
    gchar **argv
);
