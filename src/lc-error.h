/*
 * lc-error.h - Error domain for libreclaw
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

/**
 * LC_ERROR:
 *
 * Error domain for libreclaw operations.
 */
#define LC_ERROR (lc_error_quark())

/**
 * LcError:
 * @LC_ERROR_CONFIG_PARSE: failed to parse configuration file
 * @LC_ERROR_CONFIG_INVALID: configuration is invalid or incomplete
 * @LC_ERROR_CONFIG_IO: I/O error reading configuration
 * @LC_ERROR_CHANNEL_CONNECTION: channel connection failed
 * @LC_ERROR_CHANNEL_SEND: failed to send message on channel
 * @LC_ERROR_CHANNEL_AUTH: channel authentication failed
 * @LC_ERROR_SESSION_LIMIT: maximum session count reached
 * @LC_ERROR_SESSION_TIMEOUT: session has expired
 * @LC_ERROR_AI_INVOCATION: failed to invoke AI provider
 * @LC_ERROR_AI_PARSE: failed to parse AI response
 * @LC_ERROR_CRON_SCHEDULE: invalid cron schedule
 * @LC_ERROR_AGENT_IDENTITY: failed to load agent identity files
 * @LC_ERROR_PLUGIN_LOAD: failed to load a plugin shared object
 * @LC_ERROR_PLUGIN_REGISTER: plugin registration function failed
 * @LC_ERROR_PLUGIN_ACTIVATE: plugin activation failed
 * @LC_ERROR_RATE_LIMITED: operation was rate-limited by the remote service
 * @LC_ERROR_MESSAGE_TOO_LARGE: message exceeds the channel's size limit
 * @LC_ERROR_UNSUPPORTED: requested feature is not supported by the channel
 * @LC_ERROR_PERMISSION_DENIED: authorization check failed
 * @LC_ERROR_NETWORK_TIMEOUT: network operation timed out
 * @LC_ERROR_DATABASE: database operation failed
 * @LC_ERROR_STT_FAILED: speech-to-text transcription failed
 * @LC_ERROR_TTS_FAILED: text-to-speech synthesis failed
 * @LC_ERROR_API_AUTH: API authentication failed
 * @LC_ERROR_API_RATE_LIMITED: API rate limit exceeded
 * @LC_ERROR_API_FORBIDDEN: API scope insufficient
 * @LC_ERROR_API_NOT_FOUND: API endpoint or resource not found
 * @LC_ERROR_API_BAD_REQUEST: malformed API request
 * @LC_ERROR_QUEUE_FULL: session message queue is at capacity
 * @LC_ERROR_STEERED: folded into the running turn (Since: 0.30.0)
 * @LC_ERROR_TASK_ENDED: the turn's task ended, so the turn did not run
 *   or was ended with it (Since: 0.32.3)
 * @LC_ERROR_BUDGET_EXCEEDED: the channel's or room's daily token limit is
 *   used up, so the turn did not run (Since: 0.47.0)
 *
 * Error codes for libreclaw operations.
 */
typedef enum {
    LC_ERROR_CONFIG_PARSE = 1,
    LC_ERROR_CONFIG_INVALID,
    LC_ERROR_CONFIG_IO,
    LC_ERROR_CHANNEL_CONNECTION,
    LC_ERROR_CHANNEL_SEND,
    LC_ERROR_CHANNEL_AUTH,
    LC_ERROR_SESSION_LIMIT,
    LC_ERROR_SESSION_TIMEOUT,
    LC_ERROR_AI_INVOCATION,
    LC_ERROR_AI_PARSE,
    LC_ERROR_CRON_SCHEDULE,
    LC_ERROR_AGENT_IDENTITY,
    LC_ERROR_PLUGIN_LOAD,
    LC_ERROR_PLUGIN_REGISTER,
    LC_ERROR_PLUGIN_ACTIVATE,
    LC_ERROR_RATE_LIMITED,
    LC_ERROR_MESSAGE_TOO_LARGE,
    LC_ERROR_UNSUPPORTED,
    LC_ERROR_PERMISSION_DENIED,
    LC_ERROR_NETWORK_TIMEOUT,
    LC_ERROR_DATABASE,
    LC_ERROR_STT_FAILED,
    LC_ERROR_TTS_FAILED,
    LC_ERROR_API_AUTH,           /* API authentication failed */
    LC_ERROR_API_RATE_LIMITED,   /* API rate limit exceeded */
    LC_ERROR_API_FORBIDDEN,      /* API scope insufficient */
    LC_ERROR_API_NOT_FOUND,      /* API endpoint/resource not found */
    LC_ERROR_API_BAD_REQUEST,    /* malformed API request */
    LC_ERROR_QUEUE_FULL,         /* session message queue is at capacity */
    LC_ERROR_STEERED,
    LC_ERROR_TASK_ENDED,
    LC_ERROR_BUDGET_EXCEEDED,
    /* The turn was not given to the CLI: it could not be recorded as
     * started, and the tracker row is kept (Since: 0.52.0). */
    LC_ERROR_RESUME_HELD
} LcError;

GQuark lc_error_quark(void);

G_END_DECLS
