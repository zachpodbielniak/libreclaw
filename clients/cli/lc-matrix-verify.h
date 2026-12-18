/*
 * lc-matrix-verify.h - `libreclaw matrix-verify`: verify an agent's
 *                      Matrix device from a terminal
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

#ifdef LC_HAVE_MATRIX_GLIB
/*
 * lc_matrix_verify_run:
 * @argc: arguments after the program name ("matrix-verify" first)
 * @argv: the arguments
 *
 * Runs the subcommand (VENTURE #595).  Only built with MATRIX_GLIB=1.
 *
 * Returns: the exit status
 */
gint
lc_matrix_verify_run(
    gint    argc,
    gchar **argv
);
#endif

G_END_DECLS
