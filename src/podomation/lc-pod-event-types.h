/*
 * lc-pod-event-types.h - Event name constants and verdict types for
 *                         the podomation ↔ libreclaw bridge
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

#include <glib-object.h>

G_BEGIN_DECLS

/* ------------------------------------------------------------------ */
/* Event source names (libreclaw → podomation)                         */
/*                                                                     */
/* These are the event names emitted by the lc_event source module     */
/* and usable in podomation DSL bindings.                              */
/* ------------------------------------------------------------------ */

/** Inbound message received (before processing). Payload:
 *  sender, channel, room, body, thread_id, origin */
#define LC_POD_EVENT_MESSAGE_RECEIVED    "on_message"

/** AI response generated (before delivery). Payload:
 *  session_key, body, html_body, model, channel, room */
#define LC_POD_EVENT_RESPONSE_GENERATED  "on_response"

/** Message successfully delivered to channel. Payload:
 *  channel, room, body */
#define LC_POD_EVENT_MESSAGE_DELIVERED   "on_message_delivered"

/** Message delivery failed. Payload:
 *  channel, room, body, error */
#define LC_POD_EVENT_MESSAGE_FAILED      "on_message_failed"

/** Provider health transitioned to HEALTHY. Payload: provider */
#define LC_POD_EVENT_PROVIDER_HEALTHY    "on_provider_healthy"

/** Provider health transitioned to DEGRADED. Payload:
 *  provider, consecutive_failures */
#define LC_POD_EVENT_PROVIDER_DEGRADED   "on_provider_degraded"

/** Provider health transitioned to UNHEALTHY. Payload:
 *  provider, consecutive_failures */
#define LC_POD_EVENT_PROVIDER_UNHEALTHY  "on_provider_unhealthy"

/** New session created. Payload: session_key, model */
#define LC_POD_EVENT_SESSION_CREATED     "on_session_created"

/** Session destroyed (removed or expired). Payload: session_key */
#define LC_POD_EVENT_SESSION_DESTROYED   "on_session_destroyed"

/** Channel connected. Payload: channel_id */
#define LC_POD_EVENT_CHANNEL_CONNECTED   "on_channel_connected"

/** Channel disconnected. Payload: channel_id */
#define LC_POD_EVENT_CHANNEL_DISCONNECTED "on_channel_disconnected"

/** Channel error occurred. Payload: channel_id, error */
#define LC_POD_EVENT_CHANNEL_ERROR       "on_channel_error"

/** Configuration reloaded. Payload: config_path */
#define LC_POD_EVENT_CONFIG_RELOADED     "on_config_reloaded"

/** Hook execution failed. Payload:
 *  hook_point, channel, room, error, failed_count */
#define LC_POD_EVENT_HOOK_ERROR          "on_hook_error"

/** Cost budget exceeded. Payload:
 *  channel, room, limit, consumed */
#define LC_POD_EVENT_BUDGET_EXCEEDED     "on_budget_exceeded"

/** Loop detected. Payload: body, sender, room, count */
#define LC_POD_EVENT_LOOP_DETECTED       "on_loop_detected"

/** Cron job fired. Payload: job_name, schedule, payload_kind */
#define LC_POD_EVENT_CRON_FIRED          "on_cron_fired"

/** Session queue overflow (backpressure). Payload:
 *  session_key, queue_depth, overflow_behavior */
#define LC_POD_EVENT_QUEUE_OVERFLOW      "on_queue_overflow"

/** DLQ entry exhausted all retries. Payload:
 *  message_id, channel, room, attempt_count, last_error */
#define LC_POD_EVENT_DLQ_EXHAUSTED       "on_dlq_exhausted"

/** DLQ entry ready for retry. Payload:
 *  message_id, channel, room, attempt_count */
#define LC_POD_EVENT_DLQ_RETRY           "on_dlq_retry"

/* ------------------------------------------------------------------ */
/* Handler names (podomation → libreclaw)                              */
/*                                                                     */
/* These are the handler function names usable in podomation DSL       */
/* bindings to invoke actions on libreclaw.                            */
/* ------------------------------------------------------------------ */

/** Send a message to a channel/room. Args: channel, room, body */
#define LC_POD_HANDLER_SEND_MESSAGE      "send_message"

/** Send a system notice to a channel/room. Args: channel, room, body */
#define LC_POD_HANDLER_SEND_NOTICE       "send_notice"

/** Set the AI model for a session. Args: session_key, model */
#define LC_POD_HANDLER_SET_MODEL         "set_model"

/** Reset a session (clear conversation). Args: session_key */
#define LC_POD_HANDLER_SESSION_RESET     "session_reset"

/** Trigger a configuration reload. Args: (none) */
#define LC_POD_HANDLER_RELOAD_CONFIG     "reload_config"

/** Query budget usage percentage. Args: channel, room
 *  Returns: percent, used, remaining, limit */
#define LC_POD_HANDLER_GET_BUDGET        "get_budget"

/** Block the current in-flight message. Args: reason
 *  Only valid during on_message / on_response events. */
#define LC_POD_HANDLER_BLOCK_MESSAGE     "block_message"

/** Modify the current in-flight message body. Args: new_body
 *  Only valid during on_message / on_response events. */
#define LC_POD_HANDLER_MODIFY_MESSAGE    "modify_message"

/** Inject text into the session's system prompt. Args: session_key, text */
#define LC_POD_HANDLER_INJECT_SYSTEM     "inject_system_prompt"

/** Dump active sessions as JSON. Args: (none)
 *  Returns: sessions (JSON string) */
#define LC_POD_HANDLER_DUMP_SESSIONS     "dump_sessions"

/** Dump provider health as JSON. Args: (none)
 *  Returns: providers (JSON string) */
#define LC_POD_HANDLER_DUMP_PROVIDERS    "dump_providers"

/** Reset provider health state. Args: provider */
#define LC_POD_HANDLER_RESET_PROVIDER    "reset_provider"

/* ------------------------------------------------------------------ */
/* LcPodVerdict - In-flight message filtering verdict                  */
/* ------------------------------------------------------------------ */

/**
 * LcPodVerdict:
 * @LC_POD_VERDICT_ALLOW: Message passes through unmodified.
 * @LC_POD_VERDICT_BLOCK: Message is dropped; processing stops.
 * @LC_POD_VERDICT_MODIFY: Message body is replaced with the
 *   modified version set by the handler.
 *
 * Indicates the outcome of a podomation in-flight message filter.
 */
typedef enum {
	LC_POD_VERDICT_ALLOW,
	LC_POD_VERDICT_BLOCK,
	LC_POD_VERDICT_MODIFY
} LcPodVerdict;

GType lc_pod_verdict_get_type(void) G_GNUC_CONST;
#define LC_TYPE_POD_VERDICT (lc_pod_verdict_get_type())

/* ------------------------------------------------------------------ */
/* LcPodInterceptCtx - Shared context for in-flight interception       */
/* ------------------------------------------------------------------ */

/**
 * LcPodInterceptCtx:
 *
 * Mutable context structure shared between the message filter and
 * the podomation handler during synchronous event dispatch.
 * The filter sets up the context before emitting the event;
 * handlers update the verdict and modified body; the filter reads
 * the result after the signal returns.
 *
 * This is a boxed type for GType integration.
 */
typedef struct _LcPodInterceptCtx LcPodInterceptCtx;

struct _LcPodInterceptCtx {
	LcPodVerdict  verdict;
	gchar        *modified_body;    /* owned; NULL until MODIFY */
	gchar        *block_reason;     /* owned; NULL until BLOCK */
};

GType lc_pod_intercept_ctx_get_type(void) G_GNUC_CONST;
#define LC_TYPE_POD_INTERCEPT_CTX (lc_pod_intercept_ctx_get_type())

LcPodInterceptCtx *lc_pod_intercept_ctx_new  (void);
LcPodInterceptCtx *lc_pod_intercept_ctx_copy (const LcPodInterceptCtx *ctx);
void               lc_pod_intercept_ctx_free (LcPodInterceptCtx *ctx);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcPodInterceptCtx, lc_pod_intercept_ctx_free)

G_END_DECLS
