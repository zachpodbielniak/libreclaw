/*
 * lc-client-error.h - Error domain for the LibreClaw REST client library
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of liblc-client.
 */

#ifndef LC_CLIENT_ERROR_H
#define LC_CLIENT_ERROR_H

#include <glib.h>

G_BEGIN_DECLS

#define LC_CLIENT_ERROR (lc_client_error_quark ())

/**
 * LcClientError:
 * @LC_CLIENT_ERROR_CONNECTION: Could not reach the server.
 * @LC_CLIENT_ERROR_AUTH: 401 Unauthorized — bad or missing API key.
 * @LC_CLIENT_ERROR_FORBIDDEN: 403 Forbidden — insufficient scope or IP denied.
 * @LC_CLIENT_ERROR_NOT_FOUND: 404 Not Found.
 * @LC_CLIENT_ERROR_BAD_REQUEST: 400 Bad Request — missing or invalid fields.
 * @LC_CLIENT_ERROR_RATE_LIMITED: 429 Too Many Requests.
 * @LC_CLIENT_ERROR_SERVER: 5xx Server Error.
 * @LC_CLIENT_ERROR_PARSE: JSON parse failure.
 */
typedef enum {
    LC_CLIENT_ERROR_CONNECTION,
    LC_CLIENT_ERROR_AUTH,
    LC_CLIENT_ERROR_FORBIDDEN,
    LC_CLIENT_ERROR_NOT_FOUND,
    LC_CLIENT_ERROR_BAD_REQUEST,
    LC_CLIENT_ERROR_RATE_LIMITED,
    LC_CLIENT_ERROR_SERVER,
    LC_CLIENT_ERROR_PARSE
} LcClientError;

GQuark lc_client_error_quark (void);

G_END_DECLS

#endif /* LC_CLIENT_ERROR_H */
