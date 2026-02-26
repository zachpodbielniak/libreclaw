/*
 * lc-audit-log.h - Audit log for tracking all significant events
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcAuditLog wraps the #LcDatabase audit functions with a
 * fire-and-forget recording API and human-readable formatting.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_AUDIT_LOG (lc_audit_log_get_type())
G_DECLARE_FINAL_TYPE(LcAuditLog, lc_audit_log, LC, AUDIT_LOG, GObject)

/**
 * lc_audit_log_new:
 * @db: an #LcDatabase for persistence (borrowed, must outlive the log)
 *
 * Creates a new audit log backed by @db.
 *
 * Returns: (transfer full): a new #LcAuditLog
 */
LcAuditLog *
lc_audit_log_new(LcDatabase *db);

/**
 * lc_audit_log_record:
 * @self: an #LcAuditLog
 * @action: the action name (e.g. "message_received", "command_executed")
 * @channel: (nullable): the channel where the event occurred
 * @room: (nullable): the room where the event occurred
 * @sender: (nullable): the user who triggered the event
 * @session_key: (nullable): the session key involved
 * @detail: (nullable): extra detail string (freeform)
 *
 * Records an audit event. Fire-and-forget: errors are logged via
 * g_warning() but do not propagate.
 */
void
lc_audit_log_record(
    LcAuditLog  *self,
    const gchar *action,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *session_key,
    const gchar *detail
);

/**
 * lc_audit_log_query_formatted:
 * @self: an #LcAuditLog
 * @action: (nullable): filter by action type
 * @channel: (nullable): filter by channel
 * @sender: (nullable): filter by sender
 * @since: filter entries after this Unix timestamp (0 for no filter)
 * @limit: maximum entries to return (0 for default of 50)
 * @show_messages: whether to include message bodies (message_received detail)
 * @show_responses: whether to include response bodies (ai_response_sent detail)
 *
 * Queries the audit log and returns a human-readable formatted string.
 * By default, message and response bodies are omitted from the output.
 * Pass @show_messages=TRUE to include inbound message bodies, and/or
 * @show_responses=TRUE to include AI response bodies.
 *
 * Returns: (transfer full): formatted output. Free with g_free().
 */
gchar *
lc_audit_log_query_formatted(
    LcAuditLog  *self,
    const gchar *action,
    const gchar *channel,
    const gchar *sender,
    gint64       since,
    gint         limit,
    gboolean     show_messages,
    gboolean     show_responses
);

/**
 * lc_audit_log_add_hook:
 * @self: an #LcAuditLog
 * @hook: an object implementing #LcAuditHook (borrowed, must outlive @self)
 *
 * Registers a hook that will be notified of every audit event before it
 * is persisted to the database. Hooks are called in the order they are
 * registered. Typically called once during application setup after plugins
 * are loaded (see lc_plugin_manager_get_audit_hook_plugins()).
 *
 * The hook reference is borrowed — the audit log does not take ownership.
 */
void
lc_audit_log_add_hook(LcAuditLog *self, LcAuditHook *hook);

/**
 * lc_audit_log_get_database:
 * @self: an #LcAuditLog
 *
 * Returns the underlying database.
 *
 * Returns: (transfer none): the #LcDatabase
 */
LcDatabase *
lc_audit_log_get_database(LcAuditLog *self);

G_END_DECLS
