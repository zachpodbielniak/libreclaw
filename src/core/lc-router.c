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
    GObject parent_instance;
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
    /* No instance state to initialise */
    (void)self;
}

/* ========================================================================= */
/* Constructor                                                               */
/* ========================================================================= */

/**
 * lc_router_new:
 *
 * Creates a new message router. The router is responsible for
 * determining which session should handle an inbound message by
 * computing a session key from the message's metadata.
 *
 * Returns: (transfer full): a new #LcRouter
 */
LcRouter *
lc_router_new(void)
{
    return g_object_new(LC_TYPE_ROUTER, NULL);
}

/* ========================================================================= */
/* Session key resolution                                                    */
/* ========================================================================= */

/**
 * lc_router_resolve_session_key:
 * @self: an #LcRouter
 * @msg: the inbound message to resolve
 *
 * Derives a session key string from @msg. The key is constructed
 * from the message's channel, sender, and room/thread identifiers
 * so that related messages map to the same session.
 *
 * Key format:
 *   - With room:    "channel:room:sender"
 *   - Without room: "channel:dm:sender"
 *   - With thread:  append ":thread" to either of the above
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

    /* Use "dm" as a placeholder when no room is present */
    room_part = (room_id != NULL) ? room_id : "dm";

    if (thread_id != NULL) {
        return g_strdup_printf("%s:%s:%s:%s",
                               channel_id,
                               room_part,
                               sender_id,
                               thread_id);
    }

    return g_strdup_printf("%s:%s:%s",
                           channel_id,
                           room_part,
                           sender_id);
}
