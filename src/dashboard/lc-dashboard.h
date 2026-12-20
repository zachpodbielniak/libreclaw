/*
 * lc-dashboard.h - Embedded web dashboard for monitoring
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcDashboard provides a lightweight HTTP server (via libsoup3) that
 * exposes JSON API endpoints and a single-page HTML dashboard for
 * monitoring active sessions, message stats, and the audit log.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_DASHBOARD (lc_dashboard_get_type())
G_DECLARE_FINAL_TYPE(LcDashboard, lc_dashboard, LC, DASHBOARD, GObject)

/**
 * lc_dashboard_new:
 * @database: (nullable): the #LcDatabase for queries
 * @session_manager: (nullable): the #LcSessionManager
 * @audit_log: (nullable): the #LcAuditLog
 * @config: (nullable): the #LcConfig for commands
 * @workspace: (nullable): agent workspace path for JSONL history
 *
 * Creates a new dashboard instance. The database, session manager,
 * audit log, and config are borrowed (not owned). The workspace
 * string is copied.
 *
 * Returns: (transfer full): a new #LcDashboard
 */
LcDashboard *
lc_dashboard_new(gpointer     database,
                 gpointer     session_manager,
                 gpointer     audit_log,
                 gpointer     config,
                 const gchar *workspace);

/**
 * lc_dashboard_start:
 * @self: an #LcDashboard
 * @bind_address: the address to bind to (e.g. "127.0.0.1")
 * @port: the port to listen on
 * @error: (nullable): return location for a #GError
 *
 * Starts the HTTP server. Returns %FALSE on failure.
 *
 * Returns: %TRUE on success
 */
gboolean
lc_dashboard_start(LcDashboard *self,
                   const gchar *bind_address,
                   guint        port,
                   GError     **error);

/**
 * lc_dashboard_stop:
 * @self: an #LcDashboard
 *
 * Stops the HTTP server and disconnects all listeners.
 */
void
lc_dashboard_stop(LcDashboard *self);

/**
 * lc_dashboard_is_running:
 * @self: an #LcDashboard
 *
 * Returns: %TRUE if the server is currently listening
 */
gboolean
lc_dashboard_is_running(LcDashboard *self);

/**
 * lc_dashboard_set_allowed_hosts:
 * @self: an #LcDashboard
 * @hosts: (array zero-terminated=1) (nullable): host names
 *
 * Names, besides any IP address and "localhost", that a request's Host
 * header may carry -- the name a reverse proxy forwards, say.  Any
 * other Host is refused (403), which is what stops a DNS-rebinding page
 * from reaching the dashboard.  Read from dashboard.allowed_hosts by
 * lc_dashboard_new(); this replaces that list.
 *
 * Since: 0.45.0
 */
void
lc_dashboard_set_allowed_hosts(LcDashboard         *self,
                               const gchar * const *hosts);

/**
 * lc_dashboard_set_visualizer_path:
 * @self: an #LcDashboard
 * @path: filesystem path to the directory containing visualizer/index.html
 *
 * Overrides the default visualizer path (which is derived from the binary
 * location). Call this before lc_dashboard_start() if the visualizer files
 * are installed in a non-default location (e.g. /usr/share/libreclaw/).
 */
void
lc_dashboard_set_visualizer_path(LcDashboard *self,
                                  const gchar *path);

/**
 * lc_dashboard_get_port:
 * @self: an #LcDashboard
 *
 * Returns the port number the dashboard HTTP server is listening on.
 * Returns 0 if the server is not running or the port cannot be determined.
 * When the server was started with port 0 (OS-assigned), this returns the
 * actual port assigned by the kernel.
 *
 * Returns: the listening port, or 0 on error
 */
guint
lc_dashboard_get_port(LcDashboard *self);

/**
 * lc_dashboard_attach_late_subsystems:
 * @self: an #LcDashboard
 * @skill_manager: (nullable) (transfer none): the #LcSkillManager
 * @subagent: (nullable) (transfer none): the #LcSubagent
 * @message_tracker: (nullable) (transfer none): the #LcMessageTracker
 *
 * Attaches subsystems that #LcApp builds *after* the dashboard, so the
 * Skills, Subagent and Messages pages have something to render.  All
 * three are borrowed; the pages render an empty state for any that is
 * still %NULL.
 *
 * Since: 0.24.0
 */
void
lc_dashboard_attach_late_subsystems(LcDashboard *self,
                                    gpointer     skill_manager,
                                    gpointer     subagent,
                                    gpointer     message_tracker);

G_END_DECLS
