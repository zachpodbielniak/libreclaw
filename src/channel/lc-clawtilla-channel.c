/*
 * lc-clawtilla-channel.c - Channel that dials out to a clawtilla daemon
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "util/lc-source.h"
#include "channel/lc-clawtilla-channel.h"
#include "bridge/lc-bridge-proto.h"

#include <gio/gunixsocketaddress.h>
#include <json-glib/json-glib.h>
#include <string.h>

/*
 * Framing is one JSON object per line.
 *
 * The bridge's own transport is a WebSocket, which brings its own framing.
 * Over a unix socket there is nothing to bring it, and NDJSON is the same
 * thing every other tool on this socket already speaks -- gowl's MCP
 * endpoint included.  A length prefix would be marginally cheaper and would
 * make the stream unreadable with `cat`, which is a bad trade for a socket
 * people debug by hand.
 */
#define MAX_FRAME_BYTES (8 * 1024 * 1024)
#define RECONNECT_BACKOFF_CAP_SECONDS 300

struct _LcClawtillaChannel {
    GObject parent_instance;

    gchar *socket_path;
    gchar *agent_id;
    gchar *agent_name;
    gchar *token;

    GSocketConnection *connection;
    GDataInputStream  *input;
    GOutputStream     *output;
    GCancellable      *cancellable;

    gboolean connected;
    gboolean shutting_down;

    JsonObject *failover;      /* last agent.failover payload, for reconnects */

    guint reconnect_backoff;   /* base, seconds; 0 disables reconnection */
    guint reconnect_attempts;
    guint reconnect_source_id;

    /* What answers chat.session_drop (Since 0.30.18) */
    LcClawtillaSessionDropFunc session_drop_func;
    gpointer                   session_drop_data;
    GDestroyNotify             session_drop_notify;

    /* What answers chat.session_fork (Since 0.31.0) */
    LcClawtillaSessionForkFunc session_fork_func;
    gpointer                   session_fork_data;
    GDestroyNotify             session_fork_notify;
};

static void lc_clawtilla_channel_iface_init(LcChannelInterface *iface);
static void start_read(LcClawtillaChannel *self);
static void schedule_reconnect(LcClawtillaChannel *self);

G_DEFINE_FINAL_TYPE_WITH_CODE(
    LcClawtillaChannel, lc_clawtilla_channel, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, lc_clawtilla_channel_iface_init))

/* ── Sending ─────────────────────────────────────────────────────── */

static gboolean
send_frame(LcClawtillaChannel *self,
           LcBridgeFrameKind   kind,
           const gchar        *id,
           JsonObject         *payload,
           GError            **error)
{
    g_autoptr(JsonNode) envelope = NULL;
    g_autoptr(JsonGenerator) generator = NULL;
    g_autofree gchar *line = NULL;
    gsize length;

    if (self->output == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                            "clawtilla channel is not connected");
        return FALSE;
    }

    envelope = lc_bridge_proto_encode(kind, id, payload);
    generator = json_generator_new();
    json_generator_set_root(generator, envelope);

    line = json_generator_to_data(generator, &length);
    if (line == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                            "could not serialise a clawtilla frame");
        return FALSE;
    }

    if (!g_output_stream_write_all(self->output, line, length, NULL,
                                   self->cancellable, error))
        return FALSE;

    return g_output_stream_write_all(self->output, "\n", 1, NULL,
                                     self->cancellable, error);
}

/*
 * The handshake.  Says who we are and what protocol version we speak, so
 * the daemon can bind the connection to an agent before any chat flows.
 */
static gboolean
send_hello(LcClawtillaChannel *self, GError **error)
{
    g_autoptr(JsonObject) payload = json_object_new();

    json_object_set_string_member(payload, "agent_id", self->agent_id);
    json_object_set_string_member(payload, "client", "libreclaw");
    json_object_set_int_member(payload, "protocol",
                               LC_BRIDGE_PROTOCOL_VERSION);

    if (self->agent_name != NULL)
        json_object_set_string_member(payload, "agent_name", self->agent_name);

    if (self->token != NULL)
        json_object_set_string_member(payload, "token", self->token);

    /*
     * What this build can do beyond the protocol version, by name, so a
     * daemon asks for it only of an agent that will answer.  "steer":
     * a chat.message_in may carry `steer: true`, and every one that does
     * is answered with one chat.steered (Since 0.30.0).  A daemon that
     * sent `steer` to an older agent would wait for an answer that never
     * comes, and the message would run as an ordinary turn under a
     * description the daemon had set aside for a steer.
     */
    {
        JsonArray *features = json_array_new();

        json_array_add_string_element(features, "steer");

        /*
         * "inject": a chat.message_in may name another `channel`, and
         * the turn it starts runs in that channel's session and answers
         * there (Since 0.30.4).  Sent to an older agent the field would
         * be ignored and the message would run -- and be answered -- on
         * this link, in a session holding nothing of the conversation
         * it was meant for.
         */
        json_array_add_string_element(features, "inject");

        /*
         * "session_key": a chat.message_in may carry `session_key`, and
         * the turn runs in exactly that session whatever the routing
         * mode (Since 0.30.18).  An older agent would ignore the member
         * and run the message in its main session -- in agent mode, with
         * every other conversation it has.  "session_drop": it answers
         * chat.session_drop with chat.session_dropped; an older one
         * would never answer.
         */
        json_array_add_string_element(features, "session_key");
        json_array_add_string_element(features, "session_drop");

        /*
         * "session_fork": it answers chat.session_fork with
         * chat.session_forked (Since 0.31.0).  Without it a daemon has
         * only transcript replay to start a conversation from another.
         */
        json_array_add_string_element(features, "session_fork");

        /*
         * "reactions": it sends and takes chat.reaction frames, and
         * reads `reactions` on a chat.message_in (Since 0.32.0).  The
         * daemon decides whether a conversation is with a person; it
         * sets `reactions: true` on such a turn, and this agent then
         * tells the model that an emoji-only reply is a reaction.
         */
        json_array_add_string_element(features, "reactions");
        json_array_add_string_element(features, "task_scope");
        json_object_set_array_member(payload, "features", features);
    }

    return send_frame(self, LC_BRIDGE_FRAME_CONTROL_HELLO, NULL, payload,
                      error);
}

/* ── Receiving ───────────────────────────────────────────────────── */

/*
 * json_object_get_string_member() is a critical on anything but a
 * value, so a malformed member is a warning here.
 */
static const gchar *
frame_string_member(JsonObject *payload, const gchar *name)
{
    JsonNode *node;

    if (!json_object_has_member(payload, name))
        return NULL;

    node = json_object_get_member(payload, name);
    if (JSON_NODE_HOLDS_VALUE(node) &&
        json_node_get_value_type(node) == G_TYPE_STRING)
        return json_node_get_string(node);
    if (!JSON_NODE_HOLDS_NULL(node))
        g_warning("clawtilla: chat.message_in %s is not a string; ignored",
                  name);
    return NULL;
}

/*
 * Turns a chat.message_in frame into an inbound message and emits it.
 *
 * Everything downstream -- routing, sessions, hooks -- then treats it as it
 * would a message from Matrix, which is the point of being a channel rather
 * than a side door.
 */
static void
handle_chat_message(LcClawtillaChannel *self, JsonObject *payload)
{
    g_autoptr(LcInboundMessage) message = NULL;
    const gchar *room_id = NULL;
    const gchar *sender_id = NULL;
    const gchar *sender_name = NULL;
    const gchar *body = NULL;
    const gchar *thread_id = NULL;
    const gchar *session_peer = NULL;
    const gchar *session_key = NULL;
    const gchar *model = NULL;
    const gchar *message_id = NULL;
    const gchar *channel = NULL;

    if (payload == NULL)
        return;

    /*
     * Another channel's conversation (Since 0.30.4).  The daemon hands
     * an agent the answer to something it asked a teammate, and the
     * agent asked while answering somebody on Matrix: the turn that
     * answer starts belongs in that Matrix session, with the
     * conversation behind it, and its reply belongs in that room.  The
     * message is built *as* that channel's, and the app runs it there
     * if `channels.clawtilla.inject_channels` allows the channel -- see
     * on_message_received().  An empty name is this channel, as before.
     */
    if (json_object_has_member(payload, "channel"))
        channel = json_object_get_string_member(payload, "channel");
    if (channel != NULL && (*channel == '\0' ||
                            g_strcmp0(channel, "clawtilla") == 0))
        channel = NULL;

    if (json_object_has_member(payload, "room_id"))
        room_id = json_object_get_string_member(payload, "room_id");
    if (json_object_has_member(payload, "sender"))
        sender_id = json_object_get_string_member(payload, "sender");
    if (json_object_has_member(payload, "sender_name"))
        sender_name = json_object_get_string_member(payload, "sender_name");
    if (json_object_has_member(payload, "body"))
        body = json_object_get_string_member(payload, "body");
    if (json_object_has_member(payload, "thread_id"))
        thread_id = json_object_get_string_member(payload, "thread_id");
    if (json_object_has_member(payload, "session_peer"))
        session_peer = json_object_get_string_member(payload, "session_peer");
    if (json_object_has_member(payload, "model"))
        model = json_object_get_string_member(payload, "model");

    /*
     * The session the message belongs to, named outright (Since 0.30.18).
     * Read by type rather than with get_string_member(), which is a
     * critical on anything but a value: a malformed member is a warning
     * here, not a crash in a test harness.
     */
    if (json_object_has_member(payload, "session_key")) {
        JsonNode *node = json_object_get_member(payload, "session_key");

        if (node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
            json_node_get_value_type(node) == G_TYPE_STRING)
            session_key = json_node_get_string(node);
        else if (node != NULL && !JSON_NODE_HOLDS_NULL(node))
            g_warning("clawtilla: chat.message_in session_key is not a "
                      "string; ignored");
    }
    if (json_object_has_member(payload, "message_id"))
        message_id = json_object_get_string_member(payload, "message_id");

    /* A frame with no body has nothing for the agent to act on. */
    if (body == NULL)
        return;

    message = lc_inbound_message_new(channel != NULL ? channel : "clawtilla",
                                     sender_id != NULL ? sender_id : "clawtilla",
                                     sender_name,
                                     room_id,
                                     thread_id,
                                     body,
                                     g_get_real_time() / G_USEC_PER_SEC);

    /*
     * Which conversation the message belongs to, when that is not the
     * conversation with its sender.  The daemon stamps this on system
     * notices so the router resumes the session the notice is about --
     * without it a task-settle notice, sent as "clawtilla", allocated a
     * brand-new session per room and then acted from a context holding
     * nothing but itself.
     */
    if (session_peer != NULL)
        lc_inbound_message_set_session_peer(message, session_peer);

    /*
     * An explicit session, which the router uses verbatim in every
     * routing mode -- clawtilla's session rooms, each its own
     * conversation with one agent.  Only for this channel's own
     * conversations: a message built as another channel's (`channel`
     * above) keeps that channel's routing, because a key naming a
     * session there is exactly what no other channel may do.  The
     * router would refuse it too; refusing here says where it came from.
     */
    if (session_key != NULL) {
        if (channel != NULL)
            g_warning("clawtilla: ignoring session_key '%s' on a message "
                      "for channel '%s': only the clawtilla channel's own "
                      "conversations may name a session",
                      session_key, channel);
        else
            lc_inbound_message_set_session_key(message, session_key);
    }

    /*
     * The model the daemon chose for this one turn -- a routine's or a
     * delegated task's -- applied by the session when the turn starts.
     */
    lc_inbound_message_set_model(message, model);

    /*
     * Whether a `$OVERRIDE(...)` in the body is the daemon's word or
     * somebody's text.  The daemon sends `overrides: false` on a message
     * one agent wrote to another: without it, a peer's sentence could
     * pick the recipient's model.  Absent means allowed, as before.
     */
    if (json_object_has_member(payload, "overrides") &&
        !json_object_get_boolean_member_with_default(payload, "overrides",
                                                     TRUE))
        lc_inbound_message_set_overrides_allowed(message, FALSE);

    /* Never in another channel's conversation: it quotes a peer. */
    if (channel != NULL)
        lc_inbound_message_set_overrides_allowed(message, FALSE);

    /*
     * The daemon's id for the message, and whether it asked for the
     * message to steer the turn already running in its session.  The
     * id is what chat.steered names when the answer comes back, so a
     * steer without one is taken as an ordinary message: there would
     * be no way to say what became of it.
     */
    lc_inbound_message_set_message_id(message, message_id);
    /* Only on this link: another channel answers no steer request. */
    if (message_id != NULL && channel == NULL &&
        json_object_get_boolean_member_with_default(payload, "steer", FALSE))
        lc_inbound_message_set_steer(message, TRUE);

    /*
     * Whether the daemon lets this turn's reply be a reaction: it sets
     * `reactions: true` only for a person's message in a conversation
     * whose clients show reactions.  Only on this link -- a message
     * injected into another channel is that channel's to judge.
     */
    if (channel == NULL &&
        json_object_get_boolean_member_with_default(payload, "reactions",
                                                    FALSE))
        lc_inbound_message_set_reactions(message, TRUE);

    lc_inbound_message_set_task(message,
        frame_string_member(payload, "task_id"),
        frame_string_member(payload, "task_cgroup"));

    g_signal_emit_by_name(LC_CHANNEL(self), "message-received", message);
}

/*
 * Turns a chat.reaction frame from the daemon into "reaction-received"
 * (Since 0.32.0): someone reacted to a message in one of this agent's
 * rooms, or took a reaction back.  A frame without a message id or a key
 * says nothing and is dropped.
 */
static void
handle_chat_reaction(LcClawtillaChannel *self, JsonObject *payload)
{
    const gchar *room_id;
    const gchar *message_id;
    const gchar *key;
    const gchar *sender;
    g_autoptr(LcInboundReaction) reaction = NULL;

    if (payload == NULL)
        return;

    room_id    = json_object_get_string_member_with_default(payload, "room_id", NULL);
    message_id = json_object_get_string_member_with_default(payload, "message_id", NULL);
    key        = json_object_get_string_member_with_default(payload, "key", NULL);
    sender     = json_object_get_string_member_with_default(payload, "sender", "clawtilla");
    if (message_id == NULL || key == NULL || *key == '\0')
        return;

    reaction = lc_inbound_reaction_new(
        "clawtilla", sender, room_id, message_id, key,
        json_object_get_boolean_member_with_default(payload, "added", TRUE));
    lc_inbound_reaction_set_sender_name(reaction,
        json_object_get_string_member_with_default(payload, "sender_name", NULL));
    lc_inbound_reaction_set_target(reaction,
        json_object_get_boolean_member_with_default(payload, "own", FALSE),
        json_object_get_string_member_with_default(payload, "excerpt", NULL));

    lc_channel_emit_reaction(LC_CHANNEL(self), reaction);
}

/*
 * Answers one chat.session_drop with one chat.session_dropped (Since
 * 0.30.18).  Always exactly one answer, whatever happens, echoing the
 * request's envelope id: a daemon that hears nothing cannot tell "it
 * said no" from "it never said", which is the distinction the answer
 * exists to make.
 *
 * The key must be one of this channel's own sessions -- `clawtilla:`
 * followed by something.  The daemon may forget its own conversations,
 * including the agent-mode main one (`clawtilla:agent`), never a Matrix
 * room's.
 */
static void
handle_session_drop(LcClawtillaChannel  *self,
                    const LcBridgeFrame *frame)
{
    g_autoptr(JsonObject) answer = json_object_new();
    g_autoptr(GError) error = NULL;
    g_autoptr(GError) send_error = NULL;
    const gchar *session_key = NULL;
    const gchar *reason = NULL;
    gboolean     dropped = FALSE;

    /* ---- The key: a string, and one of this channel's sessions ---- */
    if (frame->payload != NULL &&
        json_object_has_member(frame->payload, "session_key"))
    {
        JsonNode *node = json_object_get_member(frame->payload,
                                                "session_key");

        if (node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
            json_node_get_value_type(node) == G_TYPE_STRING)
            session_key = json_node_get_string(node);
    }

    if (session_key == NULL ||
        !g_str_has_prefix(session_key, "clawtilla:") ||
        session_key[strlen("clawtilla:")] == '\0' ||
        strlen(session_key) > LC_SESSION_KEY_MAX_LENGTH ||
        !g_utf8_validate(session_key, -1, NULL))
    {
        g_warning("clawtilla: chat.session_drop without a usable "
                  "session_key ('%s'); refused",
                  session_key != NULL ? session_key : "(none)");
        reason = "invalid";
    } else if (self->session_drop_func == NULL) {
        reason = "unsupported";
    } else {
        dropped = self->session_drop_func(self, session_key, &reason,
                                          &error,
                                          self->session_drop_data);
        if (!dropped && reason == NULL)
            reason = (error != NULL) ? LC_SESSION_DROP_FAILED
                                     : LC_SESSION_DROP_ABSENT;
    }

    /* ---- The answer ---- */
    if (session_key != NULL)
        json_object_set_string_member(answer, "session_key", session_key);
    json_object_set_boolean_member(answer, "dropped", dropped);
    if (!dropped && reason != NULL)
        json_object_set_string_member(answer, "reason", reason);
    if (!dropped && error != NULL)
        json_object_set_string_member(answer, "error", error->message);

    if (!send_frame(self, LC_BRIDGE_FRAME_CHAT_SESSION_DROPPED, frame->id,
                    answer, &send_error))
        g_warning("clawtilla: chat.session_dropped for %s not sent: %s",
                  session_key != NULL ? session_key : "(none)",
                  send_error->message);
}

/*
 * A usable session key of this channel's: `clawtilla:` and something,
 * valid UTF-8, within the length a key may have.  The same rule
 * chat.session_drop applies.
 */
static gboolean
session_key_usable(const gchar *key)
{
    return key != NULL &&
           g_str_has_prefix(key, "clawtilla:") &&
           key[strlen("clawtilla:")] != '\0' &&
           strlen(key) <= LC_SESSION_KEY_MAX_LENGTH &&
           g_utf8_validate(key, -1, NULL);
}

/* A string member of @payload, or NULL for anything else. */
static const gchar *
payload_string(JsonObject *payload, const gchar *name)
{
    JsonNode *node;

    if (payload == NULL || !json_object_has_member(payload, name))
        return NULL;

    node = json_object_get_member(payload, name);
    if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_STRING)
        return NULL;

    return json_node_get_string(node);
}

/*
 * Answers one chat.session_fork with one chat.session_forked (Since
 * 0.31.0), echoing the request's envelope id -- always exactly one
 * answer, as chat.session_drop does, for the same reason.
 *
 * The keys must both be this channel's own sessions, and at_message a
 * non-empty string.  Anything else is "invalid" with an `error` saying
 * which, and the fork function is not called.
 */
static void
handle_session_fork(LcClawtillaChannel  *self,
                    const LcBridgeFrame *frame)
{
    g_autoptr(JsonObject) answer = json_object_new();
    g_autoptr(GError) error = NULL;
    g_autoptr(GError) send_error = NULL;
    g_autofree gchar *invalid = NULL;
    const gchar *from_key;
    const gchar *at_message;
    const gchar *new_key;
    const gchar *reason = NULL;
    gboolean     forked = FALSE;

    from_key   = payload_string(frame->payload, "from_key");
    at_message = payload_string(frame->payload, "at_message");
    new_key    = payload_string(frame->payload, "new_key");

    /* ---- The request: two keys of this channel's and a message id ---- */
    if (!session_key_usable(from_key))
        invalid = g_strdup_printf("from_key '%s' is not a session key of "
                                  "this channel",
                                  from_key != NULL ? from_key : "(none)");
    else if (!session_key_usable(new_key))
        invalid = g_strdup_printf("new_key '%s' is not a session key of "
                                  "this channel",
                                  new_key != NULL ? new_key : "(none)");
    else if (at_message == NULL || at_message[0] == '\0' ||
             !g_utf8_validate(at_message, -1, NULL))
        invalid = g_strdup("at_message is missing or not a message id");

    if (invalid != NULL) {
        g_warning("clawtilla: chat.session_fork refused: %s", invalid);
        reason = LC_SESSION_FORK_INVALID;
    } else if (self->session_fork_func == NULL) {
        reason = "unsupported";
    } else {
        forked = self->session_fork_func(self, from_key, at_message,
                                         new_key, &reason, &error,
                                         self->session_fork_data);
        if (!forked && reason == NULL)
            reason = (error != NULL) ? LC_SESSION_FORK_FAILED
                                     : LC_SESSION_FORK_NO_RECORD;
    }

    /* ---- The answer ---- */
    if (from_key != NULL)
        json_object_set_string_member(answer, "from_key", from_key);
    if (at_message != NULL)
        json_object_set_string_member(answer, "at_message", at_message);
    if (new_key != NULL)
        json_object_set_string_member(answer, "new_key", new_key);
    json_object_set_string_member(answer, "mode",
                                  forked ? "native" : "unavailable");
    if (!forked) {
        json_object_set_string_member(answer, "reason", reason);
        if (invalid != NULL)
            json_object_set_string_member(answer, "error", invalid);
        else if (error != NULL)
            json_object_set_string_member(answer, "error", error->message);
    }

    if (!send_frame(self, LC_BRIDGE_FRAME_CHAT_SESSION_FORKED, frame->id,
                    answer, &send_error))
        g_warning("clawtilla: chat.session_forked for %s not sent: %s",
                  new_key != NULL ? new_key : "(none)",
                  send_error->message);
}

static void
handle_frame(LcClawtillaChannel *self, const LcBridgeFrame *frame)
{
    switch (frame->kind) {
    case LC_BRIDGE_FRAME_CONTROL_WELCOME:
        g_info("clawtilla: daemon accepted agent '%s'", self->agent_id);
        self->reconnect_attempts = 0;
        break;

    case LC_BRIDGE_FRAME_CONTROL_PING: {
        g_autoptr(GError) error = NULL;

        if (!send_frame(self, LC_BRIDGE_FRAME_CONTROL_PONG, frame->id, NULL,
                        &error))
            g_warning("clawtilla: could not answer a keepalive: %s",
                      error->message);
        break;
    }

    case LC_BRIDGE_FRAME_CHAT_MESSAGE_IN:
        handle_chat_message(self, frame->payload);
        break;

    case LC_BRIDGE_FRAME_CHAT_REACTION:
        handle_chat_reaction(self, frame->payload);
        break;

    case LC_BRIDGE_FRAME_CHAT_SESSION_DROP:
        handle_session_drop(self, frame);
        break;

    case LC_BRIDGE_FRAME_CHAT_SESSION_FORK:
        handle_session_fork(self, frame);
        break;

    case LC_BRIDGE_FRAME_CONTROL_ERROR: {
        const gchar *message = "unspecified";

        if (frame->payload != NULL &&
            json_object_has_member(frame->payload, "message"))
            message = json_object_get_string_member(frame->payload, "message");

        g_warning("clawtilla: daemon reported an error: %s", message);
        break;
    }

    case LC_BRIDGE_FRAME_CONTROL_BYE:
        g_info("clawtilla: daemon closed the connection");
        self->connected = FALSE;
        break;

    case LC_BRIDGE_FRAME_UNKNOWN:
    default:
        /*
         * Forward compatibility: a newer daemon may send kinds this build
         * has never heard of.  Ignoring them keeps an old agent working
         * against a new daemon, which is the whole reason the codec reports
         * unknown kinds instead of failing.
         */
        break;
    }
}

static void
on_line_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
    LcClawtillaChannel *self = user_data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *line = NULL;
    gsize length = 0;

    line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(source),
                                                result, &length, &error);

    if (error != NULL) {
        if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            g_warning("clawtilla: read failed: %s", error->message);
            self->connected = FALSE;
            g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed",
                                  FALSE);
            schedule_reconnect(self);
        }
        return;
    }

    if (line == NULL) {
        /* Clean end of stream: the daemon went away. */
        if (!self->shutting_down) {
            g_info("clawtilla: daemon disconnected");
            self->connected = FALSE;
            g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed",
                                  FALSE);
            schedule_reconnect(self);
        }
        return;
    }

    if (length > MAX_FRAME_BYTES) {
        g_warning("clawtilla: ignoring a %" G_GSIZE_FORMAT " byte frame; "
                  "the limit is %d", length, MAX_FRAME_BYTES);
        start_read(self);
        return;
    }

    if (length > 0) {
        g_autoptr(JsonParser) parser = json_parser_new();
        g_autoptr(GError) parse_error = NULL;

        if (json_parser_load_from_data(parser, line, (gssize)length,
                                       &parse_error)) {
            LcBridgeFrame frame;

            if (lc_bridge_proto_decode(json_parser_get_root(parser), &frame,
                                       &parse_error))
                handle_frame(self, &frame);
            else
                g_warning("clawtilla: undecodable frame: %s",
                          parse_error->message);
        } else {
            /*
             * A malformed line is skipped rather than fatal.  One corrupt
             * frame should not take down an agent that is otherwise fine,
             * and the next line is very likely well-formed.
             */
            g_warning("clawtilla: unparseable frame: %s",
                      parse_error->message);
        }
    }

    start_read(self);
}

static void
start_read(LcClawtillaChannel *self)
{
    if (self->input == NULL || self->shutting_down)
        return;

    g_data_input_stream_read_line_async(self->input, G_PRIORITY_DEFAULT,
                                        self->cancellable, on_line_read, self);
}

/* ── Connecting ──────────────────────────────────────────────────── */

static void
drop_connection(LcClawtillaChannel *self)
{
    g_clear_object(&self->input);
    self->output = NULL;

    if (self->connection != NULL) {
        g_io_stream_close(G_IO_STREAM(self->connection), NULL, NULL);
        g_clear_object(&self->connection);
    }

    self->connected = FALSE;
}

static gboolean
connect_now(LcClawtillaChannel *self, GError **error)
{
    g_autoptr(GSocketClient) client = NULL;
    g_autoptr(GSocketAddress) address = NULL;

    drop_connection(self);

    address = g_unix_socket_address_new(self->socket_path);
    client = g_socket_client_new();

    self->connection = g_socket_client_connect(client,
                                               G_SOCKET_CONNECTABLE(address),
                                               self->cancellable, error);
    if (self->connection == NULL) {
        g_prefix_error(error, "clawtilla socket %s: ", self->socket_path);
        return FALSE;
    }

    self->input = g_data_input_stream_new(
        g_io_stream_get_input_stream(G_IO_STREAM(self->connection)));
    g_data_input_stream_set_newline_type(self->input,
                                         G_DATA_STREAM_NEWLINE_TYPE_LF);

    self->output = g_io_stream_get_output_stream(G_IO_STREAM(self->connection));

    if (!send_hello(self, error)) {
        drop_connection(self);
        return FALSE;
    }

    self->connected = TRUE;
    start_read(self);

    /*
     * The daemon is restarted whenever its config changes, and a frame
     * sent while it was away is gone -- so an agent still running on a
     * fallback says so again on every new connection.  The state is a
     * level, not an edge: the daemon learning it late is fine, never
     * learning it is the bug.
     */
    if (self->failover != NULL) {
        g_autoptr(GError) failover_error = NULL;

        send_frame(self, LC_BRIDGE_FRAME_AGENT_FAILOVER, NULL,
                   self->failover, &failover_error);
    }

    g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", TRUE);

    return TRUE;
}

static gboolean
on_reconnect_timeout(gpointer user_data)
{
    LcClawtillaChannel *self = user_data;
    g_autoptr(GError) error = NULL;

    self->reconnect_source_id = 0;

    if (self->shutting_down)
        return G_SOURCE_REMOVE;

    if (connect_now(self, &error)) {
        g_info("clawtilla: reconnected as '%s'", self->agent_id);
        return G_SOURCE_REMOVE;
    }

    g_debug("clawtilla: reconnect attempt %u failed: %s",
            self->reconnect_attempts, error->message);
    schedule_reconnect(self);

    return G_SOURCE_REMOVE;
}

/*
 * Reconnection matters more here than for most channels: the daemon is
 * restarted whenever its configuration changes, and an agent that gave up
 * after the first drop would sit idle until somebody noticed.
 *
 * The delay doubles and is capped, so a daemon that is down for an hour
 * does not mean an hour of connection attempts every few seconds.
 */
static void
schedule_reconnect(LcClawtillaChannel *self)
{
    guint delay;

    if (self->shutting_down || self->reconnect_backoff == 0)
        return;

    if (self->reconnect_source_id != 0)
        return;

    delay = self->reconnect_backoff << MIN(self->reconnect_attempts, 6);
    delay = MIN(delay, RECONNECT_BACKOFF_CAP_SECONDS);

    self->reconnect_attempts++;
    self->reconnect_source_id =
        lc_timeout_add_seconds(delay, on_reconnect_timeout, self);
}

/* ── LcChannel implementation ────────────────────────────────────── */

static const gchar *
clawtilla_channel_get_id(LcChannel *channel)
{
    (void)channel;
    return "clawtilla";
}

static const gchar *
clawtilla_channel_get_display_name(LcChannel *channel)
{
    (void)channel;
    return "clawtilla";
}

static gboolean
clawtilla_channel_is_connected(LcChannel *channel)
{
    return LC_CLAWTILLA_CHANNEL(channel)->connected;
}

static void
clawtilla_channel_connect_async(LcChannel          *channel,
                                GCancellable       *cancellable,
                                GAsyncReadyCallback callback,
                                gpointer            user_data)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(channel);
    g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
    g_autoptr(GError) error = NULL;

    self->shutting_down = FALSE;

    if (connect_now(self, &error)) {
        g_task_return_boolean(task, TRUE);
        return;
    }

    /*
     * A daemon that is not up yet is not a startup failure.  The agent and
     * the daemon are separate services and either may start first, so the
     * channel schedules a retry and reports success -- the alternative is an
     * agent that refuses to run because its orchestrator is a second behind.
     */
    if (self->reconnect_backoff > 0) {
        g_info("clawtilla: daemon not reachable yet (%s); will keep trying",
               error->message);
        schedule_reconnect(self);
        g_task_return_boolean(task, TRUE);
        return;
    }

    g_task_return_error(task, g_steal_pointer(&error));
}

static gboolean
clawtilla_channel_connect_finish(LcChannel     *channel,
                                 GAsyncResult  *result,
                                 GError       **error)
{
    (void)channel;
    return g_task_propagate_boolean(G_TASK(result), error);
}

static void
clawtilla_channel_disconnect_async(LcChannel          *channel,
                                   GCancellable       *cancellable,
                                   GAsyncReadyCallback callback,
                                   gpointer            user_data)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(channel);
    g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
    g_autoptr(GError) error = NULL;

    self->shutting_down = TRUE;

    if (self->reconnect_source_id != 0) {
        lc_source_remove(self->reconnect_source_id);
        self->reconnect_source_id = 0;
    }

    /*
     * Say goodbye before closing, so the daemon can mark the agent stopped
     * rather than waiting for a keepalive to time out and reporting it as a
     * crash.  A failure here is not worth surfacing: we are closing anyway.
     */
    if (self->connected)
        send_frame(self, LC_BRIDGE_FRAME_CONTROL_BYE, NULL, NULL, &error);

    g_cancellable_cancel(self->cancellable);
    drop_connection(self);

    g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", FALSE);
    g_task_return_boolean(task, TRUE);
}

static gboolean
clawtilla_channel_disconnect_finish(LcChannel     *channel,
                                    GAsyncResult  *result,
                                    GError       **error)
{
    (void)channel;
    return g_task_propagate_boolean(G_TASK(result), error);
}

static void
clawtilla_channel_send_message_async(LcChannel          *channel,
                                     LcOutboundMessage  *message,
                                     GCancellable       *cancellable,
                                     GAsyncReadyCallback callback,
                                     gpointer            user_data)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(channel);
    g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
    g_autoptr(JsonObject) payload = json_object_new();
    g_autoptr(GError) error = NULL;
    const gchar *body;
    const gchar *room;
    const gchar *thread;
    const gchar *html;

    body   = lc_outbound_message_get_body(message);
    room   = lc_outbound_message_get_target_room(message);
    thread = lc_outbound_message_get_thread_id(message);
    html   = lc_outbound_message_get_html_body(message);

    if (body != NULL)
        json_object_set_string_member(payload, "body", body);
    if (room != NULL)
        json_object_set_string_member(payload, "room_id", room);
    if (thread != NULL)
        json_object_set_string_member(payload, "thread_id", thread);
    if (html != NULL)
        json_object_set_string_member(payload, "html_body", html);

    json_object_set_string_member(payload, "sender", self->agent_id);

    if (self->agent_name != NULL)
        json_object_set_string_member(payload, "sender_name", self->agent_name);

    /*
     * A failed turn says so (0.32.1): the daemon settles a task on the
     * last reply of a turn, and without this an expired login's error
     * text was settled as the task's completed result.
     */
    if (lc_outbound_message_get_failure(message) != NULL) {
        json_object_set_boolean_member(payload, "failed", TRUE);
        json_object_set_string_member(payload, "failure",
                                      lc_outbound_message_get_failure(message));
    }

    /*
     * One part of a reply in parts says which one it is, so the daemon
     * knows which frame ends the turn.  A whole reply carries neither.
     */
    if (lc_outbound_message_get_segment_count(message) > 0) {
        json_object_set_int_member(payload, "segment",
            (gint64)lc_outbound_message_get_segment_index(message));
        json_object_set_int_member(payload, "segments",
            (gint64)lc_outbound_message_get_segment_count(message));
    }

    if (!send_frame(self, LC_BRIDGE_FRAME_CHAT_MESSAGE_OUT, NULL, payload,
                    &error)) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }

    g_task_return_boolean(task, TRUE);
}

static gboolean
clawtilla_channel_send_message_finish(LcChannel     *channel,
                                      GAsyncResult  *result,
                                      GError       **error)
{
    (void)channel;
    return g_task_propagate_boolean(G_TASK(result), error);
}

static void
clawtilla_channel_set_typing(LcChannel   *channel,
                             const gchar *room_id,
                             gboolean     typing)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(channel);
    g_autoptr(JsonObject) payload = json_object_new();
    g_autoptr(GError) error = NULL;

    if (!self->connected)
        return;

    if (room_id != NULL)
        json_object_set_string_member(payload, "room_id", room_id);

    json_object_set_string_member(payload, "sender", self->agent_id);
    json_object_set_boolean_member(payload, "typing", typing);

    /*
     * Best effort.  A typing indicator that failed to send is not worth
     * telling anybody about, and definitely not worth failing a turn over.
     */
    send_frame(self, LC_BRIDGE_FRAME_CHAT_TYPING, NULL, payload, &error);
}

/*
 * One step of the turn that is running, out to clawtilla.
 *
 * The room matters more here than anywhere else on this channel.  An
 * agent runs a turn per room and can be mid-turn in three at once, so a
 * step with no room is a step clawtilla has to guess a home for -- and
 * the wrong guess puts one conversation's tool calls in another's
 * transcript, where they read as the agent having done something it was
 * never asked to do.  The room round-trips the same way the typing
 * frame's does.
 */
static void
clawtilla_channel_send_step(LcChannel        *channel,
                            const gchar      *room_id,
                            const LcTurnStep *step)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(channel);
    g_autoptr(JsonObject) payload = json_object_new();
    g_autoptr(GError) error = NULL;
    LcTurnStep *mutable_step = (LcTurnStep *)step;
    const gchar *text;
    const gchar *tool;
    const gchar *detail;

    if (!self->connected)
        return;

    if (room_id != NULL)
        json_object_set_string_member(payload, "room_id", room_id);

    json_object_set_string_member(payload, "sender", self->agent_id);
    json_object_set_string_member(
        payload, "kind",
        lc_turn_step_kind_to_string(lc_turn_step_get_kind(mutable_step)));

    text   = lc_turn_step_get_text(mutable_step);
    tool   = lc_turn_step_get_tool_name(mutable_step);
    detail = lc_turn_step_get_detail(mutable_step);

    if (text != NULL)
        json_object_set_string_member(payload, "text", text);
    if (tool != NULL)
        json_object_set_string_member(payload, "tool", tool);
    if (detail != NULL)
        json_object_set_string_member(payload, "detail", detail);

    if (lc_turn_step_get_kind(mutable_step) == LC_TURN_STEP_TOOL)
        json_object_set_boolean_member(payload, "failed",
                                       lc_turn_step_get_failed(mutable_step));

    /*
     * Best effort, for the same reason as the typing indicator: a step
     * that failed to send is not worth failing a turn over, and the
     * answer still arrives by the path that has always carried it.
     */
    send_frame(self, LC_BRIDGE_FRAME_CHAT_STEP, NULL, payload, &error);
}

/*
 * What became of a message that asked to steer, back to clawtilla.
 *
 * The daemon parked the message's turn description when it asked; this
 * is what tells it whether to fold that description into the running
 * turn (delivered, indeterminate) or let the message's own turn take it
 * (refused).  Best effort like a step, but sent before the refused
 * message can start a turn -- the session reports before it queues --
 * so on one ordered socket the answer always arrives first.
 */
static void
clawtilla_channel_send_steered(LcChannel   *channel,
                               const gchar *room_id,
                               const gchar *message_id,
                               const gchar *outcome,
                               const gchar *reason,
                               gboolean     asked)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(channel);
    g_autoptr(JsonObject) payload = json_object_new();
    g_autoptr(GError) error = NULL;

    if (!self->connected)
        return;

    if (room_id != NULL)
        json_object_set_string_member(payload, "room_id", room_id);

    json_object_set_string_member(payload, "sender", self->agent_id);
    json_object_set_string_member(payload, "message_id", message_id);
    json_object_set_string_member(payload, "outcome", outcome);

    if (reason != NULL)
        json_object_set_string_member(payload, "reason", reason);

    /*
     * Whether the engine was asked.  A refusal decided before asking was
     * queued the moment the message arrived, in arrival order; one the
     * engine gave joins the queue's tail after it.  The daemon keeps its
     * own list of turn descriptions in libreclaw's queue order, and this
     * is what tells it where the refused message now stands.
     */
    json_object_set_boolean_member(payload, "asked", asked);

    if (!send_frame(self, LC_BRIDGE_FRAME_CHAT_STEERED, NULL, payload,
                    &error))
        g_warning("clawtilla: chat.steered for %s not sent: %s",
                  message_id, error->message);
}

/*
 * Sends one chat.reaction (Since 0.32.0): this agent puts a reaction on
 * a message in a clawtilla room, or takes one back.  The daemon applies
 * it as the agent's, by the message's daemon id.
 */
static void
clawtilla_channel_send_reaction(
    LcChannel   *channel,
    const gchar *room_id,
    const gchar *message_id,
    const gchar *key,
    gboolean     add
){
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(channel);
    g_autoptr(JsonObject) payload = json_object_new();
    g_autoptr(GError) error = NULL;

    if (!self->connected)
        return;

    if (room_id != NULL)
        json_object_set_string_member(payload, "room_id", room_id);
    json_object_set_string_member(payload, "sender", self->agent_id);
    json_object_set_string_member(payload, "message_id", message_id);
    json_object_set_string_member(payload, "key", key);
    json_object_set_boolean_member(payload, "added", add);

    if (!send_frame(self, LC_BRIDGE_FRAME_CHAT_REACTION, NULL, payload,
                    &error))
        g_warning("clawtilla: chat.reaction on %s not sent: %s",
                  message_id, error->message);
}

static LcChannelCapability
clawtilla_channel_get_capabilities(LcChannel *channel)
{
    (void)channel;

    return LC_CHANNEL_CAPABILITY_REACTIONS |
           LC_CHANNEL_CAPABILITY_SEND_TEXT |
           LC_CHANNEL_CAPABILITY_SEND_HTML |
           LC_CHANNEL_CAPABILITY_TYPING |
           LC_CHANNEL_CAPABILITY_STEPS |
           LC_CHANNEL_CAPABILITY_STEER |
           LC_CHANNEL_CAPABILITY_THREADING;
}

static void
lc_clawtilla_channel_iface_init(LcChannelInterface *iface)
{
    iface->get_id              = clawtilla_channel_get_id;
    iface->get_display_name    = clawtilla_channel_get_display_name;
    iface->is_connected        = clawtilla_channel_is_connected;
    iface->connect_async       = clawtilla_channel_connect_async;
    iface->connect_finish      = clawtilla_channel_connect_finish;
    iface->disconnect_async    = clawtilla_channel_disconnect_async;
    iface->disconnect_finish   = clawtilla_channel_disconnect_finish;
    iface->send_message_async  = clawtilla_channel_send_message_async;
    iface->send_message_finish = clawtilla_channel_send_message_finish;
    iface->set_typing          = clawtilla_channel_set_typing;
    iface->send_step           = clawtilla_channel_send_step;
    iface->send_steered        = clawtilla_channel_send_steered;
    iface->send_reaction       = clawtilla_channel_send_reaction;
    iface->get_capabilities    = clawtilla_channel_get_capabilities;
}

/* ── Object lifecycle ────────────────────────────────────────────── */

static void
lc_clawtilla_channel_dispose(GObject *object)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(object);

    self->shutting_down = TRUE;

    if (self->reconnect_source_id != 0) {
        lc_source_remove(self->reconnect_source_id);
        self->reconnect_source_id = 0;
    }

    if (self->cancellable != NULL)
        g_cancellable_cancel(self->cancellable);

    drop_connection(self);
    g_clear_object(&self->cancellable);

    G_OBJECT_CLASS(lc_clawtilla_channel_parent_class)->dispose(object);
}

static void
lc_clawtilla_channel_finalize(GObject *object)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(object);

    g_clear_pointer(&self->socket_path, g_free);
    g_clear_pointer(&self->agent_id, g_free);
    g_clear_pointer(&self->agent_name, g_free);
    g_clear_pointer(&self->failover, json_object_unref);

    if (self->session_drop_notify != NULL)
        self->session_drop_notify(self->session_drop_data);
    self->session_drop_func = NULL;
    self->session_drop_data = NULL;
    self->session_drop_notify = NULL;

    if (self->session_fork_notify != NULL)
        self->session_fork_notify(self->session_fork_data);
    self->session_fork_func = NULL;
    self->session_fork_data = NULL;
    self->session_fork_notify = NULL;

    /*
     * The token is a shared secret, so it is wiped rather than merely
     * freed: a core dump taken after shutdown should not still hold it.
     */
    if (self->token != NULL) {
        memset(self->token, 0, strlen(self->token));
        g_clear_pointer(&self->token, g_free);
    }

    G_OBJECT_CLASS(lc_clawtilla_channel_parent_class)->finalize(object);
}

static void
lc_clawtilla_channel_class_init(LcClawtillaChannelClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = lc_clawtilla_channel_dispose;
    object_class->finalize = lc_clawtilla_channel_finalize;
}

static void
lc_clawtilla_channel_init(LcClawtillaChannel *self)
{
    self->cancellable = g_cancellable_new();
    self->reconnect_backoff = 5;
    self->connected = FALSE;
}

LcClawtillaChannel *
lc_clawtilla_channel_new(const gchar *socket_path, const gchar *agent_id)
{
    LcClawtillaChannel *self;

    g_return_val_if_fail(socket_path != NULL, NULL);
    g_return_val_if_fail(agent_id != NULL, NULL);

    self = g_object_new(LC_TYPE_CLAWTILLA_CHANNEL, NULL);
    self->socket_path = g_strdup(socket_path);
    self->agent_id = g_strdup(agent_id);

    return self;
}

void
lc_clawtilla_channel_set_token(LcClawtillaChannel *self, const gchar *token)
{
    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    if (self->token != NULL) {
        memset(self->token, 0, strlen(self->token));
        g_clear_pointer(&self->token, g_free);
    }

    self->token = g_strdup(token);
}

void
lc_clawtilla_channel_set_agent_name(LcClawtillaChannel *self,
                                    const gchar        *agent_name)
{
    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    g_free(self->agent_name);
    self->agent_name = g_strdup(agent_name);
}

void
lc_clawtilla_channel_set_reconnect_backoff(LcClawtillaChannel *self,
                                           guint               seconds)
{
    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    self->reconnect_backoff = seconds;
}

const gchar *
lc_clawtilla_channel_get_agent_id(LcClawtillaChannel *self)
{
    g_return_val_if_fail(LC_IS_CLAWTILLA_CHANNEL(self), NULL);

    return self->agent_id;
}

void
lc_clawtilla_channel_send_failover(LcClawtillaChannel *self,
                                   JsonObject         *payload)
{
    g_autoptr(GError) error = NULL;

    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));
    g_return_if_fail(payload != NULL);

    g_clear_pointer(&self->failover, json_object_unref);

    /*
     * Back on the primary is remembered as nothing: there is no state
     * left to repeat on a reconnect, and a daemon that never heard the
     * agent had left needs no news that it is back.  A fallback is
     * remembered, and so is a hold: a daemon that restarts while every
     * turn is refused must hear it again, or it delivers into a login
     * that is gone.
     */
    {
        const gchar *state = json_object_get_string_member_with_default(
            payload, "state", "");

        if (g_strcmp0(state, "fallback") == 0 ||
            g_strcmp0(state, "held") == 0)
            self->failover = json_object_ref(payload);
    }

    if (!self->connected)
        return;

    /* Best effort, like a step: the reconnect resend is the backstop. */
    if (!send_frame(self, LC_BRIDGE_FRAME_AGENT_FAILOVER, NULL, payload,
                    &error))
        g_debug("clawtilla channel: agent.failover not sent: %s",
                error->message);
}

void
lc_clawtilla_channel_set_session_drop_func(LcClawtillaChannel         *self,
                                           LcClawtillaSessionDropFunc  func,
                                           gpointer                    user_data,
                                           GDestroyNotify              notify)
{
    GDestroyNotify old_notify;
    gpointer       old_data;

    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    /* Swap first, free after: the notify may not see a half-set channel */
    old_notify = self->session_drop_notify;
    old_data   = self->session_drop_data;

    self->session_drop_func   = func;
    self->session_drop_data   = user_data;
    self->session_drop_notify = notify;

    if (old_notify != NULL)
        old_notify(old_data);
}

void
lc_clawtilla_channel_set_session_fork_func(LcClawtillaChannel         *self,
                                           LcClawtillaSessionForkFunc  func,
                                           gpointer                    user_data,
                                           GDestroyNotify              notify)
{
    GDestroyNotify old_notify;
    gpointer       old_data;

    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    /* Swap first, free after: the notify may not see a half-set channel */
    old_notify = self->session_fork_notify;
    old_data   = self->session_fork_data;

    self->session_fork_func   = func;
    self->session_fork_data   = user_data;
    self->session_fork_notify = notify;

    if (old_notify != NULL)
        old_notify(old_data);
}
