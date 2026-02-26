/*
 * lc-audit-hook.h - Interface for plugins to observe audit events
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Plugins implementing this interface receive a notification callback
 * for every event that passes through #LcAuditLog. Use this to forward
 * events to external systems, trigger alerts, or build custom dashboards
 * on top of the built-in audit trail.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_AUDIT_HOOK (lc_audit_hook_get_type())
G_DECLARE_INTERFACE(LcAuditHook, lc_audit_hook, LC, AUDIT_HOOK, GObject)

/**
 * LcAuditHookInterface:
 * @parent_iface: the parent interface
 * @on_audit_event: called for every audit event recorded by #LcAuditLog.
 *   The hook receives all event fields and may react however it likes —
 *   forward to external systems, send Matrix alerts, etc. This is a
 *   pure notification: the hook cannot modify or suppress the event.
 *   Always called before the event is persisted to the database.
 *
 * The virtual table for the #LcAuditHook interface. Plugins that
 * implement this interface receive a callback for every audit event
 * that passes through #LcAuditLog.
 *
 * Example use cases:
 * - Forward events to a SIEM or external logging service
 * - Send a Matrix DM when a specific action occurs
 * - Maintain an in-memory event buffer for real-time dashboards
 * - Alert on suspicious activity patterns
 */
struct _LcAuditHookInterface {
    GTypeInterface parent_iface;

    /**
     * LcAuditHookInterface::on_audit_event:
     * @self: the implementing object
     * @action: the action name (e.g. "message_received")
     * @channel: (nullable): the channel where the event occurred
     * @room: (nullable): the room where the event occurred
     * @sender: (nullable): the user who triggered the event
     * @session_key: (nullable): the session key involved
     * @detail: (nullable): optional detail string (may contain message body
     *   if audit.log_messages or audit.log_responses is enabled in config)
     *
     * Called for every audit event before it is persisted. The call is
     * synchronous and fire-and-forget — errors should be handled internally
     * by the implementation and must not propagate to the caller.
     */
    void (*on_audit_event) (LcAuditHook  *self,
                            const gchar  *action,
                            const gchar  *channel,
                            const gchar  *room,
                            const gchar  *sender,
                            const gchar  *session_key,
                            const gchar  *detail);

    /*< private >*/
    gpointer _reserved[8];
};

/**
 * lc_audit_hook_on_audit_event:
 * @self: an object implementing #LcAuditHook
 * @action: the action name (e.g. "message_received", "ai_response_sent")
 * @channel: (nullable): the channel where the event occurred
 * @room: (nullable): the room where the event occurred
 * @sender: (nullable): the user who triggered the event
 * @session_key: (nullable): the session key involved
 * @detail: (nullable): optional detail string
 *
 * Notifies the hook of an audit event. Called before the event is
 * persisted to the database. The hook should handle errors internally
 * and must not propagate them.
 */
void
lc_audit_hook_on_audit_event(
    LcAuditHook  *self,
    const gchar  *action,
    const gchar  *channel,
    const gchar  *room,
    const gchar  *sender,
    const gchar  *session_key,
    const gchar  *detail
);

G_END_DECLS
