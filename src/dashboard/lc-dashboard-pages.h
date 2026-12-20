/*
 * lc-dashboard-pages.h - Server-rendered dashboard pages
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Private header.  Routing runs on htmx-glib's HtmxRouter, dispatched
 * from the dashboard's own SoupServer handler so the listening socket,
 * bind address and the visualizer's path-containment check stay where
 * they already are.
 */

#pragma once

#include <glib.h>
#include <libsoup/soup.h>

G_BEGIN_DECLS

typedef struct _LcDashPages LcDashPages;

/**
 * lc_dash_pages_new:
 * @database: (nullable): borrowed #LcDatabase
 * @session_manager: (nullable): borrowed #LcSessionManager
 * @skill_manager: (nullable): borrowed #LcSkillManager
 * @subagent: (nullable): borrowed #LcSubagent
 * @message_tracker: (nullable): borrowed #LcMessageTracker
 * @config: (nullable): borrowed #LcConfig
 * @start_time: process start, epoch seconds, for the uptime card
 *
 * Builds the page router.  Every subsystem is borrowed — #LcApp owns
 * them and outlives the dashboard.
 *
 * Returns: (transfer full): a new page router
 *
 * Since: 0.24.0
 */
LcDashPages *
lc_dash_pages_new(gpointer database,
                  gpointer session_manager,
                  gpointer skill_manager,
                  gpointer subagent,
                  gpointer message_tracker,
                  gpointer config,
                  gint64   start_time);

/**
 * lc_dash_pages_free:
 * @self: (nullable): an #LcDashPages
 *
 * Since: 0.24.0
 */
void
lc_dash_pages_free(LcDashPages *self);

/**
 * lc_dash_pages_set_csrf_token:
 * @self: the pages
 * @token: the dashboard's CSRF token
 *
 * The token every form the pages render carries as csrf_token
 * (VENTURE #762); the dashboard refuses a POST without it.
 */
void
lc_dash_pages_set_csrf_token(LcDashPages *self,
                             const gchar *token);

/**
 * lc_dash_pages_dispatch:
 * @self: an #LcDashPages
 * @msg: the incoming #SoupServerMessage
 *
 * Attempts to serve @msg from the page router.
 *
 * Returns: %TRUE when a page handled the request; %FALSE when no route
 *   matched, leaving the caller free to fall through to its own
 *   handlers (chat, commands, the JSON API).
 *
 * Since: 0.24.0
 */
gboolean
lc_dash_pages_dispatch(LcDashPages       *self,
                       SoupServerMessage *msg);

/**
 * lc_dash_pages_set_late_subsystems:
 * @self: an #LcDashPages
 * @skill_manager: (nullable): borrowed #LcSkillManager
 * @subagent: (nullable): borrowed #LcSubagent
 * @message_tracker: (nullable): borrowed #LcMessageTracker
 *
 * Since: 0.24.0
 */
void
lc_dash_pages_set_late_subsystems(LcDashPages *self,
                                  gpointer     skill_manager,
                                  gpointer     subagent,
                                  gpointer     message_tracker);

G_END_DECLS
