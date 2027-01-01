/*
 * lc-pod-module.h - Podomation module providing libreclaw events and handlers
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcPodModule is a PodModule subclass that implements both the
 * PodEventSource and PodEventHandler interfaces. It bridges libreclaw's
 * GObject signals into podomation's event pipeline and exposes
 * handler functions that operate on libreclaw's internal state.
 *
 * Event sources (libreclaw → podomation):
 *   on_message, on_response, on_message_delivered, on_message_failed,
 *   on_provider_healthy, on_provider_degraded, on_provider_unhealthy,
 *   on_session_created, on_session_destroyed,
 *   on_channel_connected, on_channel_disconnected, on_channel_error,
 *   on_config_reloaded, on_hook_error,
 *   on_budget_exceeded, on_loop_detected,
 *   on_cron_fired, on_queue_overflow,
 *   on_dlq_exhausted, on_dlq_retry
 *
 * Event handlers (podomation → libreclaw):
 *   send_message, send_notice, set_model, session_reset,
 *   reload_config, get_budget, block_message, modify_message,
 *   inject_system_prompt, dump_sessions, dump_providers,
 *   reset_provider
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>
#include <podomation.h>

G_BEGIN_DECLS

#define LC_TYPE_POD_MODULE (lc_pod_module_get_type())

G_DECLARE_FINAL_TYPE(LcPodModule, lc_pod_module, LC, POD_MODULE, PodModule)

/**
 * lc_pod_module_new:
 *
 * Creates a new lc_event podomation module. The module must be
 * configured with lc_pod_module_set_app() before activation.
 *
 * Returns: (transfer full): a new #LcPodModule
 */
LcPodModule *
lc_pod_module_new(void);

/**
 * lc_pod_module_set_app:
 * @self: an #LcPodModule
 * @app: the #LcApp instance to bridge
 *
 * Sets the application reference used to connect libreclaw signals
 * and invoke libreclaw APIs. Must be called before the module is
 * activated. The module does NOT take a reference on @app to
 * avoid circular ownership.
 */
void
lc_pod_module_set_app(LcPodModule *self, gpointer app);

/**
 * lc_pod_module_enable_emit:
 * @self: an #LcPodModule
 *
 * Enables event emission on this module instance. Call this on the
 * template module after the engine has started so that events emitted
 * via lc_pod_module_emit_event() are forwarded to per-pod instances.
 */
void
lc_pod_module_enable_emit(LcPodModule *self);

/**
 * lc_pod_module_emit_event:
 * @self: an #LcPodModule
 * @event_name: the event name (one of the LC_POD_EVENT_* constants)
 * @event_data: (transfer none): a GVariant dict with event payload
 *
 * Emits a podomation event synchronously. This fires the
 * "event-fired" signal on the PodEventSource interface, causing
 * the podomation engine to dispatch matching bindings.
 *
 * This function is safe to call from the main thread only.
 */
void
lc_pod_module_emit_event(LcPodModule *self,
                         const gchar *event_name,
                         GVariant    *event_data);

/**
 * lc_pod_module_get_intercept_ctx:
 * @self: an #LcPodModule
 *
 * Returns the context set with lc_pod_module_set_intercept_ctx(), or
 * %NULL.  The message filters do not set it: they tie their context to
 * the event they emit, so this is %NULL during a rule's dispatch.
 *
 * Returns: (transfer none) (nullable): the current intercept context
 */
LcPodInterceptCtx *
lc_pod_module_get_intercept_ctx(LcPodModule *self);

/**
 * lc_pod_module_set_intercept_ctx:
 * @self: an #LcPodModule
 * @ctx: (transfer none) (nullable): the intercept context to set
 *
 * Sets the context for block_message and modify_message handlers that a
 * caller invokes directly, with no event data.  A handler dispatched for
 * an event never uses it: the message filters tie their context to the
 * event's data.  The module does NOT take ownership of the context.
 */
void
lc_pod_module_set_intercept_ctx(LcPodModule       *self,
                                LcPodInterceptCtx *ctx);

/**
 * lc_pod_module_track_signal:
 * @self: an #LcPodModule
 * @instance: the GObject instance the signal is connected to
 * @handler_id: the handler ID returned by g_signal_connect()
 *
 * Registers a signal connection for automatic cleanup when the
 * module is deactivated. Called by the bridge layer when wiring
 * libreclaw signals to the podomation event pipeline.
 */
void
lc_pod_module_track_signal(LcPodModule *self,
                           gpointer     instance,
                           gulong       handler_id);

G_END_DECLS
