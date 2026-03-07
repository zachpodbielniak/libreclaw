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
 * Returns: (transfer full): a new #LcPodomation
 */
LcPodomation *
lc_podomation_new(gpointer config);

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
 * Runs podomation's on_message event synchronously. If any DSL
 * handler calls block_message(), returns %NULL. If any handler
 * calls modify_message(), returns a new message with the modified
 * body. Otherwise returns a copy of the original message.
 *
 * Returns: (transfer full) (nullable): the filtered message,
 *   or %NULL if blocked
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
 *   or %NULL if blocked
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

G_END_DECLS
