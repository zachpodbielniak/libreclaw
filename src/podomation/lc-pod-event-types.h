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

/**
 * LC_POD_EVENT_MESSAGE_RECEIVED:
 *
 * Inbound message received (before processing). Payload:
 *  sender, channel, room, body, thread_id, origin, sender_name,
 *  attachment_count, attachment_names, attachment_types, transcribed
 */
#define LC_POD_EVENT_MESSAGE_RECEIVED    "on_message"

/**
 * LC_POD_EVENT_RESPONSE_GENERATED:
 *
 * AI response generated (before delivery). Payload:
 *  session_key, body, html_body, model, channel, room, thread_id, origin
 */
#define LC_POD_EVENT_RESPONSE_GENERATED  "on_response"

/**
 * LC_POD_EVENT_MESSAGE_DELIVERED:
 *
 * Message successfully delivered to channel. Payload:
 *  channel, room, body
 */
#define LC_POD_EVENT_MESSAGE_DELIVERED   "on_message_delivered"

/**
 * LC_POD_EVENT_MESSAGE_FAILED:
 *
 * Message delivery failed. Payload:
 *  channel, room, body, error
 */
#define LC_POD_EVENT_MESSAGE_FAILED      "on_message_failed"

/**
 * LC_POD_EVENT_PROVIDER_HEALTHY:
 *
 * Provider health transitioned to HEALTHY. Payload: provider
 */
#define LC_POD_EVENT_PROVIDER_HEALTHY    "on_provider_healthy"

/**
 * LC_POD_EVENT_PROVIDER_DEGRADED:
 *
 * Provider health transitioned to DEGRADED. Payload:
 *  provider, consecutive_failures
 */
#define LC_POD_EVENT_PROVIDER_DEGRADED   "on_provider_degraded"

/**
 * LC_POD_EVENT_PROVIDER_UNHEALTHY:
 *
 * Provider health transitioned to UNHEALTHY. Payload:
 *  provider, consecutive_failures
 */
#define LC_POD_EVENT_PROVIDER_UNHEALTHY  "on_provider_unhealthy"

/**
 * LC_POD_EVENT_SESSION_CREATED:
 *
 * New session created. Payload: session_key, model
 */
#define LC_POD_EVENT_SESSION_CREATED     "on_session_created"

/**
 * LC_POD_EVENT_SESSION_DESTROYED:
 *
 * Session destroyed (removed or expired). Payload: session_key
 */
#define LC_POD_EVENT_SESSION_DESTROYED   "on_session_destroyed"

/**
 * LC_POD_EVENT_CHANNEL_CONNECTED:
 *
 * Channel connected. Payload: channel_id
 */
#define LC_POD_EVENT_CHANNEL_CONNECTED   "on_channel_connected"

/**
 * LC_POD_EVENT_CHANNEL_DISCONNECTED:
 *
 * Channel disconnected. Payload: channel_id
 */
#define LC_POD_EVENT_CHANNEL_DISCONNECTED "on_channel_disconnected"

/**
 * LC_POD_EVENT_CHANNEL_ERROR:
 *
 * Channel error occurred. Payload: channel_id, error
 */
#define LC_POD_EVENT_CHANNEL_ERROR       "on_channel_error"

/**
 * LC_POD_EVENT_CONFIG_RELOADED:
 *
 * Configuration reloaded. Payload: config_path
 */
#define LC_POD_EVENT_CONFIG_RELOADED     "on_config_reloaded"

/**
 * LC_POD_EVENT_HOOK_ERROR:
 *
 * Hook execution failed. Payload:
 *  hook_point, channel, room, error, failed_count
 */
#define LC_POD_EVENT_HOOK_ERROR          "on_hook_error"

/**
 * LC_POD_EVENT_BUDGET_EXCEEDED:
 *
 * Cost budget exceeded. Payload:
 *  channel, room, limit, consumed
 */
#define LC_POD_EVENT_BUDGET_EXCEEDED     "on_budget_exceeded"

/**
 * LC_POD_EVENT_LOOP_DETECTED:
 *
 * Loop detected. Payload: body, sender, room, count
 */
#define LC_POD_EVENT_LOOP_DETECTED       "on_loop_detected"

/**
 * LC_POD_EVENT_CRON_FIRED:
 *
 * Cron job fired. Payload: job_name, schedule, payload_kind
 */
#define LC_POD_EVENT_CRON_FIRED          "on_cron_fired"

/**
 * LC_POD_EVENT_QUEUE_OVERFLOW:
 *
 * Session queue overflow (backpressure). Payload:
 *  session_key, queue_depth, overflow_behavior
 */
#define LC_POD_EVENT_QUEUE_OVERFLOW      "on_queue_overflow"

/**
 * LC_POD_EVENT_DLQ_EXHAUSTED:
 *
 * DLQ entry exhausted all retries. Payload:
 *  message_id, channel, room, attempt_count, last_error
 */
#define LC_POD_EVENT_DLQ_EXHAUSTED       "on_dlq_exhausted"

/**
 * LC_POD_EVENT_DLQ_RETRY:
 *
 * DLQ entry ready for retry. Payload:
 *  message_id, channel, room, attempt_count
 */
#define LC_POD_EVENT_DLQ_RETRY           "on_dlq_retry"

/* ------------------------------------------------------------------ */
/* Handler names (podomation → libreclaw)                              */
/*                                                                     */
/* These are the handler function names usable in podomation DSL       */
/* bindings to invoke actions on libreclaw.                            */
/* ------------------------------------------------------------------ */

/**
 * LC_POD_HANDLER_SEND_MESSAGE:
 *
 * Send a message to a channel/room. Args: channel, room, body
 */
#define LC_POD_HANDLER_SEND_MESSAGE      "send_message"

/**
 * LC_POD_HANDLER_SEND_NOTICE:
 *
 * Send a system notice to a channel/room. Args: channel, room, body
 */
#define LC_POD_HANDLER_SEND_NOTICE       "send_notice"

/**
 * LC_POD_HANDLER_SET_MODEL:
 *
 * Set the AI model for a session. Args: session_key, model
 */
#define LC_POD_HANDLER_SET_MODEL         "set_model"

/**
 * LC_POD_HANDLER_SESSION_RESET:
 *
 * Reset a session (clear conversation). Args: session_key
 */
#define LC_POD_HANDLER_SESSION_RESET     "session_reset"

/**
 * LC_POD_HANDLER_RELOAD_CONFIG:
 *
 * Trigger a configuration reload. Args: (none)
 */
#define LC_POD_HANDLER_RELOAD_CONFIG     "reload_config"

/**
 * LC_POD_HANDLER_GET_BUDGET:
 *
 * Query budget usage percentage. Args: channel, room
 *  Returns: percent, used, remaining, limit
 */
#define LC_POD_HANDLER_GET_BUDGET        "get_budget"

/**
 * LC_POD_HANDLER_BLOCK_MESSAGE:
 *
 * Block the current in-flight message. Args: reason
 *  Only valid during on_message / on_response events.
 */
#define LC_POD_HANDLER_BLOCK_MESSAGE     "block_message"

/**
 * LC_POD_HANDLER_MODIFY_MESSAGE:
 *
 * Modify the current in-flight message body. Args: new_body
 *  Only valid during on_message / on_response events.
 */
#define LC_POD_HANDLER_MODIFY_MESSAGE    "modify_message"

/**
 * LC_POD_HANDLER_INJECT_SYSTEM:
 *
 * Inject text into the session's system prompt. Args: session_key, text
 */
#define LC_POD_HANDLER_INJECT_SYSTEM     "inject_system_prompt"

/**
 * LC_POD_HANDLER_DUMP_SESSIONS:
 *
 * Dump active sessions as JSON. Args: (none)
 *  Returns: sessions (JSON string)
 */
#define LC_POD_HANDLER_DUMP_SESSIONS     "dump_sessions"

/**
 * LC_POD_HANDLER_DUMP_PROVIDERS:
 *
 * Dump provider health as JSON. Args: (none)
 *  Returns: providers (JSON string)
 */
#define LC_POD_HANDLER_DUMP_PROVIDERS    "dump_providers"

/**
 * LC_POD_HANDLER_RESET_PROVIDER:
 *
 * Reset provider health state. Args: provider
 */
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
