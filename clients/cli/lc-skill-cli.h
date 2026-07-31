/*
 * lc-skill-cli.h - skill subcommand: AI-guided skill scaffolding
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#include "libreclaw.h"

#include <glib.h>

G_BEGIN_DECLS

/**
 * lc_skill_cli_run:
 * @argc: argument count, with argv[0] being "skill"
 * @argv: argument vector, shifted so argv[0] == "skill"
 *
 * Entry point for the "libreclaw skill" subcommand.  Verbs:
 *
 *   list          — show the skills currently on disk
 *   new [DESC]    — open an AI session that drafts a new SKILL.md
 *
 * Returns: %EXIT_SUCCESS or %EXIT_FAILURE
 *
 * Since: 0.24.0
 */
gint
lc_skill_cli_run(
    gint    argc,
    gchar **argv
);

G_END_DECLS
