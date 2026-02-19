/*
 * lc-error.c - Error domain registration for libreclaw
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/**
 * lc_error_quark:
 *
 * Gets the error quark for the libreclaw error domain.
 *
 * Returns: the #GQuark for the LC_ERROR domain
 */
GQuark
lc_error_quark(void)
{
    return g_quark_from_static_string("lc-error-quark");
}
