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

/*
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

/*
 * The one channel whose messages may name their own session.  It is the
 * daemon's link: what arrives on it was put there by clawtilla, not
 * typed by whoever is on the far side of a chat network.
 */
#define ROUTER_EXPLICIT_KEY_CHANNEL "clawtilla"

/*
 * The explicit key @msg carries, if it may use one (Since 0.30.18).
 *
 * %NULL when it has none, and %NULL -- with a warning -- when it has one
 * it may not use: a message from any other channel, a key that does not
 * parse as channel:room:sender, or a key naming another channel's
 * session.  Never silently: a key the daemon set and the router dropped
 * would put a conversation in the agent's main session with nothing to
 * say why.  The message then routes exactly as it would without one.
 */
static gchar *
router_explicit_key(const LcInboundMessage *msg)
{
    const gchar *wanted;
    const gchar *channel_id;
    g_autoptr(LcSessionKey) parsed = NULL;
    g_autoptr(GError) error = NULL;

    wanted = lc_inbound_message_get_session_key(msg);
    if (wanted == NULL)
        return NULL;

    channel_id = lc_inbound_message_get_channel_id(msg);
    if (g_strcmp0(channel_id, ROUTER_EXPLICIT_KEY_CHANNEL) != 0) {
        g_warning("Router: ignoring session_key '%s' on a message from "
                  "channel '%s': only the " ROUTER_EXPLICIT_KEY_CHANNEL
                  " channel may name a session",
                  wanted, channel_id);
        return NULL;
    }

    parsed = lc_session_key_parse(wanted, &error);
    if (parsed == NULL) {
        g_warning("Router: ignoring session_key from channel '%s': %s; "
                  "routing the message as if it had none",
                  channel_id, error->message);
        return NULL;
    }

    /*
     * The key's own channel too.  The daemon may name any of its own
     * sessions, never a Matrix one: reaching another channel's
     * conversation is chat.message_in's `channel` member, which has a
     * gate of its own (channels.clawtilla.inject_channels).
     */
    if (g_strcmp0(lc_session_key_get_channel(parsed), channel_id) != 0) {
        g_warning("Router: ignoring session_key '%s' from channel '%s': "
                  "it names a session on channel '%s'",
                  wanted, channel_id, lc_session_key_get_channel(parsed));
        return NULL;
    }

    return lc_session_key_to_string(parsed);
}

/*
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
 *
 * LC_ROUTING_MODE_ROOM:
 *   - With room:    "channel:room"
 *   - Without room: falls back to "channel:dm:sender" (DMs are
 *     inherently per-sender)
 *
 * LC_ROUTING_MODE_AGENT:
 *   - Always:       "channel:agent" -- every room and every sender on
 *     a channel shares one session, so the agent is a single
 *     conversation.  There is no DM fallback: collapsing the DMs too
 *     is the point of the mode.
 *
 * A message may carry a session_room (Since 0.43.0), which substitutes
 * for the room id in the room-keyed modes: the room an upgraded Matrix
 * room replaced, so the conversation keeps its session.
 *
 * A message may carry a session_peer, which substitutes for the sender
 * wherever the sender would appear in the key.  It exists for system
 * notices: a task-settle notice is *from* the system but *about* a
 * conversation, and keying it on its literal sender allocated a fresh
 * session per (room, system) pair -- a context holding nothing but the
 * notice, which then acted on it with none of the conversation behind
 * it.  The sender field is untouched; guards and transcripts still see
 * who wrote it.
 *
 * The thread never appears, in any mode. This block used to say it
 * was appended, directly above the NOTE below saying it is excluded on
 * purpose -- so the two halves of one comment disagreed, and the half
 * that reads like a specification is the one people believed. It cost a
 * downstream project a documented feature: clawtilla told its users a
 * scheduled routine ran in a session of its own, because a thread id
 * was the only thing distinguishing it, and every run had in fact been
 * sharing one session with whoever was talking to that agent.
 *
 * An explicit key wins over every mode (Since 0.30.18).  A message the
 * clawtilla channel delivered with a session_key
 * (lc_inbound_message_set_session_key()) is routed to that key verbatim,
 * before the mode is consulted -- so agent mode, which would otherwise
 * collapse it into `channel:agent`, leaves it alone.  It must parse as
 * `channel:room:sender` with the clawtilla channel's own name first; a
 * key that does not, or one on another channel's message, is ignored
 * with a warning and the message routes as if it had none.  Without
 * one, nothing below changes.
 *
 * Anything else wanting a session to itself has to differ in the
 * channel, the room or the sender. /router/resolve-with-thread and
 * /router/room-mode-with-thread pin that, and were
 * asserting the truth throughout -- a doc can contradict a passing test
 * indefinitely, because nothing compares them.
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
    const gchar *room_part;

    g_return_val_if_fail(LC_IS_ROUTER(self), NULL);
    g_return_val_if_fail(msg != NULL, NULL);

    /*
     * An explicit key first, in every mode.  See the function comment.
     */
    {
        gchar *explicit_key = router_explicit_key(msg);

        if (explicit_key != NULL) {
            g_debug("Router: explicit session key '%s'", explicit_key);
            return explicit_key;
        }
    }

    channel_id = lc_inbound_message_get_channel_id(msg);
    room_id    = lc_inbound_message_get_room_id(msg);
    sender_id  = lc_inbound_message_get_sender_id(msg);

    /*
     * A session_peer stands in for the sender in the key -- and only
     * in the key.  See the function comment for why.
     */
    if (lc_inbound_message_get_session_peer(msg) != NULL)
        sender_id = lc_inbound_message_get_session_peer(msg);

    /*
     * NOTE: thread_id is intentionally NOT used in session keys.
     * It exists solely to anchor Matrix replies (m.in_reply_to) back
     * to the triggering event.  Routing is always per-sender-per-room
     * (or per-room) so that all messages from a user in a room share
     * one AI session regardless of which event triggered them.
     */

    /*
     * Agent mode collapses everything, DMs included, before the DM
     * fallback below can split them back out per sender.
     */
    if (self->mode == LC_ROUTING_MODE_AGENT) {
        g_autofree gchar *key = NULL;

        key = g_strdup_printf("%s:agent", channel_id);

        g_debug("Router: agent mode -> session key '%s'", key);
        return g_steal_pointer(&key);
    }

    /* DMs always fall back to per-sender regardless of mode */
    if (room_id == NULL) {
        g_autofree gchar *key = NULL;

        key = g_strdup_printf("%s:dm:%s", channel_id, sender_id);

        g_debug("Router: DM -> session key '%s'", key);
        return g_steal_pointer(&key);
    }

    /*
     * A replaced room (a Matrix room upgrade) keys on the room the
     * conversation started in, so the session carries on there.  The
     * reply still goes to the message's own room.
     */
    room_part = lc_inbound_message_get_session_room(msg) != NULL
        ? lc_inbound_message_get_session_room(msg) : room_id;

    /*
     * In room mode, the sender is omitted so all users in a room
     * share one AI session.
     */
    if (self->mode == LC_ROUTING_MODE_ROOM) {
        g_autofree gchar *key = NULL;

        key = g_strdup_printf("%s:%s", channel_id, room_part);

        g_debug("Router: room mode -> session key '%s'", key);
        return g_steal_pointer(&key);
    }

    /* sender_room mode (default): include sender in the key */
    {
        g_autofree gchar *key = NULL;

        key = g_strdup_printf("%s:%s:%s",
                              channel_id, room_part, sender_id);

        g_debug("Router: sender_room mode -> session key '%s'", key);
        return g_steal_pointer(&key);
    }
}
