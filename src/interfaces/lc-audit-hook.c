/*
 * lc-audit-hook.c - Interface for plugins to observe audit events
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

static void
lc_audit_hook_default_init(LcAuditHookInterface *iface)
{
    (void)iface;
}

G_DEFINE_INTERFACE(LcAuditHook, lc_audit_hook, G_TYPE_OBJECT)

/* ================================================================= */
/* Convenience wrappers                                               */
/* ================================================================= */

/**
 * lc_audit_hook_on_audit_event:
 * @self: an object implementing #LcAuditHook
 * @action: the action name
 * @channel: (nullable): the channel
 * @room: (nullable): the room
 * @sender: (nullable): the sender
 * @session_key: (nullable): the session key
 * @detail: (nullable): optional detail string
 *
 * Delegates to the interface vtable's on_audit_event vfunc. If the
 * implementing type does not provide on_audit_event, this is a no-op.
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
){
    LcAuditHookInterface *iface;

    g_return_if_fail(LC_IS_AUDIT_HOOK(self));
    g_return_if_fail(action != NULL);

    iface = LC_AUDIT_HOOK_GET_IFACE(self);

    if (iface->on_audit_event == NULL)
        return;

    iface->on_audit_event(self, action, channel, room,
                          sender, session_key, detail);
}
