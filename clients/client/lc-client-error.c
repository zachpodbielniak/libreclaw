/*
 * lc-client-error.c - Error domain for the LibreClaw REST client library
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of liblc-client.
 */

#include "lc-client-error.h"

/**
 * lc_client_error_quark:
 *
 * Returns the #GQuark for the %LC_CLIENT_ERROR error domain.
 *
 * Returns: the error domain quark.
 */
GQuark
lc_client_error_quark (void)
{
    return g_quark_from_static_string ("lc-client-error-quark");
}
