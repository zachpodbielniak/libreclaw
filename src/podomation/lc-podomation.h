/*
 * lc-podomation.h - Podomation engine integration for libreclaw
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcPodomation embeds a PodEngine into the libreclaw application,
 * bridging libreclaw's GObject signals into podomation's DSL-driven
 * event pipeline. When enabled, it:
 *
 *   1. Creates and configures a PodEngine from libreclaw's config
 *   2. Registers the lc_event module (LcPodModule) for in-process
 *      event sourcing and handler dispatch
 *   3. Connects to libreclaw component signals (channel manager,
 *      session manager, cron scheduler, provider health, etc.)
 *   4. Provides in-flight message filtering that allows podomation
 *      DSL rules to block or modify messages before processing
 *   5. Starts/stops the engine with the application lifecycle
 *
 * C usage from LcApp:
 *   LcPodomation *pod = lc_podomation_new(config);
 *   lc_podomation_set_app(pod, app);
 *   lc_podomation_start(pod, &error);
 *   ...
 *   lc_podomation_stop(pod);
 *
 * DSL usage (in config.yaml under podomation.config.pods):
 *   pod lc = lc_event->new();
 *   lc->on_message where event->sender == "spambot"
 *       => lc_event->block_message("Blocked sender");
 *   lc->on_provider_unhealthy
 *       => lc_event->send_message("matrix", "!ops:server.com",
 *              "Provider {event->provider} is UNHEALTHY");
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/* Use the owning namespace definition for introspection. */
#include <podomation.h>

#define LC_TYPE_PODOMATION (lc_podomation_get_type())

G_DECLARE_FINAL_TYPE(LcPodomation, lc_podomation, LC, PODOMATION, GObject)

/**
 * lc_podomation_new:
 * @config: the #LcConfig to read podomation settings from
 *
 * Creates a new podomation integration instance. Does not start
 * the engine; call lc_podomation_set_app() then
 * lc_podomation_start() to begin event processing.
 *
 * The returned instance owns its own #PodEngine, created at
 * lc_podomation_start() time. If you want libreclaw to share an
 * externally-owned engine (for example, when embedded inside a
 * process that already hosts a podomation engine such as cmacs),
 * use lc_podomation_new_with_engine() instead.
 *
 * Returns: (transfer full): a new #LcPodomation
 */
LcPodomation *
lc_podomation_new(gpointer config);

/**
 * lc_podomation_new_with_engine:
 * @config: the #LcConfig to read podomation settings from
 * @external_engine: (transfer none) (nullable): a #PodEngine owned
 *   by the caller, or %NULL to create one internally (equivalent to
 *   lc_podomation_new())
 *
 * Like lc_podomation_new() but allows the caller to supply an
 * externally-owned podomation engine. When @external_engine is
 * non-%NULL, lc_podomation_start() will NOT call pod_engine_new(),
 * pod_engine_start_embedded(), or touch the engine's global config /
 * module search paths — the caller is assumed to have done all of
 * that already. lc_podomation_stop() will NOT call pod_engine_stop()
 * on the shared engine. The LcPodomation still takes a reference on
 * the engine and releases it in finalize.
 *
 * This is the entry point used by host processes that already run a
 * podomation engine (for example, Emacs via cmacs-libreclaw) and
 * want to consolidate on one engine rather than run two.
 *
 * Returns: (transfer full): a new #LcPodomation
 *
 * Since: 0.18.0
 */
LcPodomation *
lc_podomation_new_with_engine(gpointer config, PodEngine *external_engine);

/**
 * lc_podomation_set_app:
 * @self: an #LcPodomation
 * @app: the #LcApp instance (borrowed, not ref'd)
 *
 * Provides the application context needed to connect signals
 * and dispatch handler actions. Must be called before start().
 */
void
lc_podomation_set_app(LcPodomation *self, gpointer app);

/**
 * lc_podomation_start:
 * @self: an #LcPodomation
 * @error: (out) (optional): return location for a #GError
 *
 * Initialises the PodEngine, registers the lc_event module,
 * parses the DSL from config, connects libreclaw signals, and
 * starts the engine. After this call, podomation DSL rules are
 * live and will react to libreclaw events.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean
lc_podomation_start(LcPodomation *self, GError **error);

/**
 * lc_podomation_stop:
 * @self: an #LcPodomation
 *
 * Stops the PodEngine, disconnects all signal handlers, and
 * releases references to libreclaw components.
 */
void
lc_podomation_stop(LcPodomation *self);

/**
 * lc_podomation_is_running:
 * @self: an #LcPodomation
 *
 * Returns: %TRUE if the podomation engine is currently running
 */
gboolean
lc_podomation_is_running(LcPodomation *self);

/**
 * lc_podomation_filter_inbound:
 * @self: an #LcPodomation
 * @msg: the inbound message to filter
 *
 * Runs podomation's on_message event for a caller that cannot wait.
 * If any DSL handler calls block_message(), returns %NULL. If any handler
 * calls modify_message(), returns a new message with the modified
 * body. Otherwise returns a copy of the original message.
 *
 * A rule that waits for an answer is given up (Since 0.54.0): the message
 * was not filtered then, as when a rule fails or cannot be run, and
 * podomation.message_rules.on_unfiltered decides. Messages of the app's
 * channels do not come through here; they wait for their rules.
 *
 * Returns: (transfer full) (nullable): the filtered message,
 *   or %NULL if blocked, or not filtered with on_unfiltered "block"
 */
LcInboundMessage *
lc_podomation_filter_inbound(LcPodomation         *self,
                             const LcInboundMessage *msg);

/**
 * lc_podomation_filter_outbound:
 * @self: an #LcPodomation
 * @msg: the outbound message to filter
 *
 * Runs podomation's on_response event synchronously. Same
 * semantics as filter_inbound but for outbound messages.
 *
 * Returns: (transfer full) (nullable): the filtered message,
 *   or %NULL if blocked, or not filtered with on_unfiltered "block"
 */
LcOutboundMessage *
lc_podomation_filter_outbound(LcPodomation          *self,
                              const LcOutboundMessage *msg);

/**
 * lc_podomation_get_module:
 * @self: an #LcPodomation
 *
 * Returns the lc_event module instance for direct event emission
 * from libreclaw components.
 *
 * Returns: (transfer none) (nullable): the #LcPodModule, or %NULL
 *   if not yet started
 */
LcPodModule *
lc_podomation_get_module(LcPodomation *self);

gboolean lc_podomation_blocks_reply_parts(LcPodomation *self);

G_END_DECLS
