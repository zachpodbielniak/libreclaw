/*
 * lc-router.c - Session key resolution from inbound messages
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/* ========================================================================= */
/* LcRouter                                                                  */
/* ========================================================================= */

struct _LcRouter
{
    GObject       parent_instance;
    LcRoutingMode mode;
};

G_DEFINE_FINAL_TYPE(LcRouter, lc_router, G_TYPE_OBJECT)

/* ========================================================================= */
/* Class / instance init                                                     */
/* ========================================================================= */

static void
lc_router_class_init(LcRouterClass *klass)
{
    /* No additional class setup needed */
    (void)klass;
}

static void
lc_router_init(LcRouter *self)
{
    self->mode = LC_ROUTING_MODE_SENDER_ROOM;
}

/* ========================================================================= */
/* Constructor                                                               */
/* ========================================================================= */

/**
 * lc_router_new:
 * @mode: the #LcRoutingMode that controls session key construction
 *
 * Creates a new message router with the given routing mode.
 *
 * Returns: (transfer full): a new #LcRouter
 */
LcRouter *
lc_router_new(LcRoutingMode mode)
{
    LcRouter *self;

    self = g_object_new(LC_TYPE_ROUTER, NULL);
    self->mode = mode;
    return self;
}

/* ========================================================================= */
/* Session key resolution                                                    */
/* ========================================================================= */

/**
 * lc_router_resolve_session_key:
 * @self: an #LcRouter
 * @msg: the inbound message to resolve
 *
 * Derives a session key string from @msg. The key format depends on
 * the routing mode set at construction time:
 *
 * LC_ROUTING_MODE_SENDER_ROOM (default):
 *   - With room:    "channel:room:sender"
 *   - Without room: "channel:dm:sender"
 *   - With thread:  append ":thread" to either of the above
 *
 * LC_ROUTING_MODE_ROOM:
 *   - With room:    "channel:room"
 *   - With thread:  "channel:room:thread"
 *   - Without room: falls back to "channel:dm:sender" (DMs are
 *     inherently per-sender)
 *
 * Returns: (transfer full): a newly allocated session key string;
 *   free with g_free()
 */
gchar *
lc_router_resolve_session_key(
    LcRouter              *self,
    const LcInboundMessage *msg
){
    const gchar *channel_id;
    const gchar *room_id;
    const gchar *sender_id;
    const gchar *thread_id;
    const gchar *room_part;

    g_return_val_if_fail(LC_IS_ROUTER(self), NULL);
    g_return_val_if_fail(msg != NULL, NULL);

    channel_id = lc_inbound_message_get_channel_id(msg);
    room_id    = lc_inbound_message_get_room_id(msg);
    sender_id  = lc_inbound_message_get_sender_id(msg);
    thread_id  = lc_inbound_message_get_thread_id(msg);

    /* DMs always fall back to per-sender regardless of mode */
    if (room_id == NULL) {
        g_autofree gchar *key = NULL;

        if (thread_id != NULL) {
            key = g_strdup_printf("%s:dm:%s:%s",
                                  channel_id, sender_id, thread_id);
        } else {
            key = g_strdup_printf("%s:dm:%s", channel_id, sender_id);
        }

        g_debug("Router: DM -> session key '%s'", key);
        return g_steal_pointer(&key);
    }

    room_part = room_id;

    /*
     * In room mode, the sender is omitted so all users in a room
     * share one AI session.
     */
    if (self->mode == LC_ROUTING_MODE_ROOM) {
        g_autofree gchar *key = NULL;

        if (thread_id != NULL) {
            key = g_strdup_printf("%s:%s:%s",
                                  channel_id, room_part, thread_id);
        } else {
            key = g_strdup_printf("%s:%s", channel_id, room_part);
        }

        g_debug("Router: room mode -> session key '%s'", key);
        return g_steal_pointer(&key);
    }

    /* sender_room mode (default): include sender in the key */
    {
        g_autofree gchar *key = NULL;

        if (thread_id != NULL) {
            key = g_strdup_printf("%s:%s:%s:%s",
                                  channel_id, room_part,
                                  sender_id, thread_id);
        } else {
            key = g_strdup_printf("%s:%s:%s",
                                  channel_id, room_part, sender_id);
        }

        g_debug("Router: sender_room mode -> session key '%s'", key);
        return g_steal_pointer(&key);
    }
}
