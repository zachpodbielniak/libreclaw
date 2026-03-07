/*
 * lc-app.h - Top-level application object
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

#define LC_TYPE_APP (lc_app_get_type())

G_DECLARE_FINAL_TYPE(LcApp, lc_app, LC, APP, GObject)

/**
 * lc_app_new:
 * @config_path: filesystem path to the YAML configuration file
 *
 * Creates a new application instance. The configuration file at
 * @config_path is loaded during construction. Use lc_app_run() to
 * start the main loop.
 *
 * Returns: (transfer full): a new #LcApp
 */
LcApp *
lc_app_new(const gchar *config_path);

/**
 * lc_app_run:
 * @self: an #LcApp
 *
 * Starts the application main loop. This call blocks until
 * lc_app_quit() is called or a termination signal is received.
 * Channels are connected, the cron scheduler is started, and
 * inbound messages begin routing to sessions.
 *
 * Returns: an exit status code (0 on clean shutdown)
 */
gint
lc_app_run(LcApp *self);

/**
 * lc_app_quit:
 * @self: an #LcApp
 *
 * Requests a graceful shutdown of the application. All channels are
 * disconnected, the cron scheduler is stopped, and the main loop
 * exits. lc_app_run() will return shortly after this call.
 */
void
lc_app_quit(LcApp *self);

/**
 * lc_app_skip_reply_context:
 * @body: message body that may contain a reply context prefix
 *
 * If @body begins with a reply context prefix of the form
 * "[reply to ...]\n\n", returns a pointer past the prefix.
 * Otherwise returns @body unchanged. If @body is %NULL,
 * returns %NULL.
 *
 * The returned pointer points into the original @body string;
 * no allocation is performed.
 *
 * Returns: (transfer none): pointer past the reply prefix, or @body
 */
const gchar *
lc_app_skip_reply_context(const gchar *body);

/**
 * lc_app_skip_mention_prefix:
 * @user_id: (nullable): the bot's fully-qualified Matrix user ID
 *   (e.g. "@bot:server.com"), or %NULL
 * @body: (nullable): message body that may begin with a bot mention
 *
 * If @body begins with @user_id (full), its @localpart portion
 * (the part before the first ":"), or the bare name (localpart
 * without the leading "@"), optionally followed by ":" and/or
 * whitespace, returns a pointer past that prefix.  Otherwise
 * returns @body unchanged.
 *
 * If @user_id or @body is %NULL, returns @body unchanged (or %NULL
 * when @body is %NULL).
 *
 * The returned pointer points into the original @body string; no
 * allocation is performed.
 *
 * Returns: (transfer none): pointer past the mention prefix, or @body
 */
const gchar *
lc_app_skip_mention_prefix(const gchar *user_id, const gchar *body);

/**
 * lc_app_parse_message_override:
 * @body: message body to scan for a $OVERRIDE directive; strip the reply
 *   context prefix first (lc_app_skip_reply_context()) to avoid matching
 *   quoted text from prior messages.
 * @stripped_body: (out): body with the $OVERRIDE(...) directive removed;
 *   text before and after are joined with surrounding whitespace trimmed.
 *   Only set when a non-NULL table is returned; caller owns the string.
 *
 * Scans @body for a "$OVERRIDE(key=val,...)" directive anywhere in the
 * text — it does not need to appear at position 0.  Keys and values are
 * trimmed of whitespace.
 *
 * Returns: (transfer full) (nullable): GHashTable of gchar*->gchar* pairs,
 *   or %NULL if the directive is absent or malformed.
 */
GHashTable *
lc_app_parse_message_override(const gchar *body, gchar **stripped_body);

/* ------------------------------------------------------------------ */
/* Component accessors (for podomation and plugin integration)         */
/* ------------------------------------------------------------------ */

LcConfig *
lc_app_get_config(LcApp *self);

LcChannelManager *
lc_app_get_channel_manager(LcApp *self);

LcSessionManager *
lc_app_get_session_manager(LcApp *self);

LcCronScheduler *
lc_app_get_cron_scheduler(LcApp *self);

LcCostBudget *
lc_app_get_cost_budget(LcApp *self);

LcProviderHealth *
lc_app_get_provider_health(LcApp *self);

G_END_DECLS
