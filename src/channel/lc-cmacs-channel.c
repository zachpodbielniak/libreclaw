/*
 * lc-cmacs-channel.c - Emacs-native channel implementation
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.  See lc-cmacs-channel.h for the
 * contract.
 *
 * Implementation notes
 * --------------------
 *
 * The channel is entirely in-process.  There is no socket, no file
 * descriptor, no external service — it is a thin adapter that lets
 * the Emacs host push messages into libreclaw's message pipeline
 * and receive the AI responses back via a callback.
 *
 * Flow for an inbound message:
 *
 *     cmacs DEFUN
 *       -> lc_cmacs_channel_inject_message()
 *           -> builds LcInboundMessage
 *           -> registers the room if new
 *           -> g_signal_emit_by_name(self, "message-received", msg)
 *               -> LcChannelManager forwards to LcApp
 *                   -> LcRouter picks/creates session
 *                       -> LcSessionManager dispatches to AI provider
 *                           -> response comes back asynchronously
 *                               -> LcApp calls send_message_async
 *                                   -> our send_message_async vfunc
 *                                       -> invokes the response callback
 *                                           -> cmacs dispatches Lisp
 *                                               -> Elisp inserts heading
 *
 * The async send path pretends to finish synchronously via a
 * pre-completed GTask — libreclaw's send pipeline expects an async
 * flow, but we have nothing to wait for.  This is identical to how
 * LcLocalChannel's send path would behave if we never actually
 * touched stdout.
 */

#include "libreclaw.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* Type declaration                                                    */
/* ------------------------------------------------------------------ */

struct _LcCmacsChannel {
    GObject    parent_instance;

    gboolean   connected;

    /* Rooms seen so far.  Value is always GUINT_TO_POINTER(1) — we
     * only care about key set membership. */
    GHashTable *rooms;

    /* Outbound callback state.  All three fields must be updated
     * atomically via lc_cmacs_channel_set_response_callback(). */
    LcCmacsChannelResponseFunc  response_cb;
    gpointer                    response_cb_data;
    GDestroyNotify              response_cb_destroy;

    /* Reaction callback state (Since 0.32.0), set together. */
    LcCmacsChannelReactionFunc  reaction_cb;
    gpointer                    reaction_cb_data;
    GDestroyNotify              reaction_cb_destroy;
};

static void lc_cmacs_channel_iface_init(LcChannelInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(
    LcCmacsChannel, lc_cmacs_channel, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, lc_cmacs_channel_iface_init))

/* ------------------------------------------------------------------ */
/* LcChannel interface methods                                         */
/* ------------------------------------------------------------------ */

static const gchar *
cmacs_channel_get_id(LcChannel *channel)
{
    (void)channel;
    return "cmacs";
}

static const gchar *
cmacs_channel_get_display_name(LcChannel *channel)
{
    (void)channel;
    return "Emacs (cmacs)";
}

static gboolean
cmacs_channel_is_connected(LcChannel *channel)
{
    return LC_CMACS_CHANNEL(channel)->connected;
}

/* Synchronous connect: flip the flag, emit connection-changed,
 * immediately succeed.  Wraps the completion in a GTask so the
 * LcChannel async contract is honoured.  No real I/O happens —
 * everything is in-process. */
static void
cmacs_channel_connect_async(
    LcChannel          *channel,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    LcCmacsChannel *self = LC_CMACS_CHANNEL(channel);
    GTask          *task;

    (void)cancellable;

    task = g_task_new(self, NULL, cb, data);
    g_task_set_source_tag(task, cmacs_channel_connect_async);

    if (!self->connected) {
        self->connected = TRUE;
        g_signal_emit_by_name(LC_CHANNEL(self),
                              "connection-changed", TRUE);
        g_info("Cmacs channel connected (in-process)");
    }

    g_task_return_boolean(task, TRUE);
    g_object_unref(task);
}

static gboolean
cmacs_channel_connect_finish(
    LcChannel    *channel,
    GAsyncResult *res,
    GError      **err
){
    (void)channel;
    return g_task_propagate_boolean(G_TASK(res), err);
}

static void
cmacs_channel_disconnect_async(
    LcChannel          *channel,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    LcCmacsChannel *self = LC_CMACS_CHANNEL(channel);
    GTask          *task;

    (void)cancellable;

    task = g_task_new(self, NULL, cb, data);
    g_task_set_source_tag(task, cmacs_channel_disconnect_async);

    if (self->connected) {
        self->connected = FALSE;
        g_signal_emit_by_name(LC_CHANNEL(self),
                              "connection-changed", FALSE);
        g_info("Cmacs channel disconnected");
    }

    g_task_return_boolean(task, TRUE);
    g_object_unref(task);
}

static gboolean
cmacs_channel_disconnect_finish(
    LcChannel    *channel,
    GAsyncResult *res,
    GError      **err
){
    (void)channel;
    return g_task_propagate_boolean(G_TASK(res), err);
}

/* Outbound send: hand the message to the registered response
 * callback, then complete the task immediately.  If no callback
 * is registered the message is silently dropped — the log warning
 * surfaces the misconfiguration to operators without blowing up
 * the message pipeline. */
static void
cmacs_channel_send_message_async(
    LcChannel          *channel,
    LcOutboundMessage  *msg,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    LcCmacsChannel *self = LC_CMACS_CHANNEL(channel);
    GTask          *task;

    (void)cancellable;

    task = g_task_new(self, NULL, cb, data);
    g_task_set_source_tag(task, cmacs_channel_send_message_async);

    if (!self->connected) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                "Cmacs channel is not connected");
        g_object_unref(task);
        return;
    }

    if (self->response_cb != NULL) {
        self->response_cb(self, msg, self->response_cb_data);
    } else {
        g_warning("Cmacs channel: outbound message dropped — "
                  "no response callback registered (room=%s body=%.40s)",
                  lc_outbound_message_get_target_room(msg)
                      ? lc_outbound_message_get_target_room(msg) : "(null)",
                  lc_outbound_message_get_body(msg)
                      ? lc_outbound_message_get_body(msg) : "(null)");
    }

    g_task_return_boolean(task, TRUE);
    g_object_unref(task);
}

static gboolean
cmacs_channel_send_message_finish(
    LcChannel    *channel,
    GAsyncResult *res,
    GError      **err
){
    (void)channel;
    return g_task_propagate_boolean(G_TASK(res), err);
}

static LcChannelCapability
cmacs_channel_get_capabilities(LcChannel *channel)
{
    LcCmacsChannel *self = LC_CMACS_CHANNEL(channel);

    /* Reactions only while the host has said how to show one; without
     * that, lc_channel_react() falls back to a text message. */
    return self->reaction_cb != NULL ? LC_CHANNEL_CAPABILITY_REACTIONS
                                     : LC_CHANNEL_CAPABILITY_NONE;
}

/* Hands a reaction to the host's callback (Since 0.32.0). */
static void
cmacs_channel_send_reaction(
    LcChannel   *channel,
    const gchar *room_id,
    const gchar *message_id,
    const gchar *key,
    gboolean     add
){
    LcCmacsChannel *self = LC_CMACS_CHANNEL(channel);

    if (self->reaction_cb != NULL)
        self->reaction_cb(self, room_id, message_id, key, add,
                          self->reaction_cb_data);
}

static void
lc_cmacs_channel_iface_init(LcChannelInterface *iface)
{
    iface->send_reaction       = cmacs_channel_send_reaction;
    iface->get_id              = cmacs_channel_get_id;
    iface->get_display_name    = cmacs_channel_get_display_name;
    iface->is_connected        = cmacs_channel_is_connected;
    iface->connect_async       = cmacs_channel_connect_async;
    iface->connect_finish      = cmacs_channel_connect_finish;
    iface->disconnect_async    = cmacs_channel_disconnect_async;
    iface->disconnect_finish   = cmacs_channel_disconnect_finish;
    iface->send_message_async  = cmacs_channel_send_message_async;
    iface->send_message_finish = cmacs_channel_send_message_finish;
    iface->get_capabilities    = cmacs_channel_get_capabilities;
}

/* ------------------------------------------------------------------ */
/* GObject lifecycle                                                   */
/* ------------------------------------------------------------------ */

static void
lc_cmacs_channel_dispose(GObject *object)
{
    LcCmacsChannel *self = LC_CMACS_CHANNEL(object);

    /* Drop the response callback so a pending outbound dispatch
     * cannot reach freed host state. */
    if (self->response_cb_destroy != NULL && self->response_cb_data != NULL) {
        self->response_cb_destroy(self->response_cb_data);
    }
    self->response_cb         = NULL;
    self->response_cb_data    = NULL;
    self->response_cb_destroy = NULL;
    if (self->reaction_cb_destroy != NULL && self->reaction_cb_data != NULL)
        self->reaction_cb_destroy(self->reaction_cb_data);
    self->reaction_cb         = NULL;
    self->reaction_cb_data    = NULL;
    self->reaction_cb_destroy = NULL;

    g_clear_pointer(&self->rooms, g_hash_table_unref);

    G_OBJECT_CLASS(lc_cmacs_channel_parent_class)->dispose(object);
}

static void
lc_cmacs_channel_class_init(LcCmacsChannelClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = lc_cmacs_channel_dispose;
}

static void
lc_cmacs_channel_init(LcCmacsChannel *self)
{
    self->connected           = FALSE;
    self->rooms               = g_hash_table_new_full(
                                    g_str_hash, g_str_equal,
                                    g_free, NULL);
    self->response_cb         = NULL;
    self->response_cb_data    = NULL;
    self->response_cb_destroy = NULL;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

LcCmacsChannel *
lc_cmacs_channel_new(void)
{
    return g_object_new(LC_TYPE_CMACS_CHANNEL, NULL);
}

void
lc_cmacs_channel_set_response_callback(
    LcCmacsChannel             *self,
    LcCmacsChannelResponseFunc  cb,
    gpointer                    user_data,
    GDestroyNotify              destroy
){
    g_return_if_fail(LC_IS_CMACS_CHANNEL(self));

    /* Release any previously registered user data before we
     * overwrite the slot. */
    if (self->response_cb_destroy != NULL && self->response_cb_data != NULL) {
        self->response_cb_destroy(self->response_cb_data);
    }

    self->response_cb         = cb;
    self->response_cb_data    = user_data;
    self->response_cb_destroy = destroy;
}

/* Guarantee room_id is in the known-rooms set without leaking
 * duplicates.  Returns TRUE if this was a newly-added room. */
static gboolean
cmacs_channel_touch_room(LcCmacsChannel *self, const gchar *room_id)
{
    if (g_hash_table_contains(self->rooms, room_id))
        return FALSE;
    g_hash_table_insert(self->rooms, g_strdup(room_id),
                        GUINT_TO_POINTER(1));
    return TRUE;
}

void
lc_cmacs_channel_inject_message(
    LcCmacsChannel *self,
    const gchar    *room_id,
    const gchar    *sender_id,
    const gchar    *sender_name,
    const gchar    *body,
    const gchar    *thread_id
){
    LcInboundMessage *msg;

    g_return_if_fail(LC_IS_CMACS_CHANNEL(self));
    g_return_if_fail(room_id != NULL);
    g_return_if_fail(sender_id != NULL);
    g_return_if_fail(body != NULL);

    if (!self->connected) {
        g_warning("Cmacs channel: inject rejected — channel not connected "
                  "(room=%s)", room_id);
        return;
    }

    cmacs_channel_touch_room(self, room_id);

    msg = lc_inbound_message_new(
        "cmacs",                                    /* channel_id */
        sender_id,
        sender_name != NULL ? sender_name : sender_id,
        room_id,
        thread_id,
        body,
        (gint64) g_get_real_time() / G_USEC_PER_SEC);

    g_signal_emit_by_name(LC_CHANNEL(self), "message-received", msg);

    lc_inbound_message_free(msg);
}

void
lc_cmacs_channel_register_room(LcCmacsChannel *self, const gchar *room_id)
{
    g_return_if_fail(LC_IS_CMACS_CHANNEL(self));
    g_return_if_fail(room_id != NULL);

    cmacs_channel_touch_room(self, room_id);
}

void
lc_cmacs_channel_unregister_room(LcCmacsChannel *self, const gchar *room_id)
{
    g_return_if_fail(LC_IS_CMACS_CHANNEL(self));
    g_return_if_fail(room_id != NULL);

    g_hash_table_remove(self->rooms, room_id);
}

GList *
lc_cmacs_channel_list_rooms(LcCmacsChannel *self)
{
    GList         *result = NULL;
    GHashTableIter it;
    gpointer       key, value;

    g_return_val_if_fail(LC_IS_CMACS_CHANNEL(self), NULL);

    g_hash_table_iter_init(&it, self->rooms);
    while (g_hash_table_iter_next(&it, &key, &value)) {
        result = g_list_prepend(result, g_strdup((const gchar *)key));
    }
    return g_list_reverse(result);
}

gboolean
lc_cmacs_channel_has_room(LcCmacsChannel *self, const gchar *room_id)
{
    g_return_val_if_fail(LC_IS_CMACS_CHANNEL(self), FALSE);
    g_return_val_if_fail(room_id != NULL, FALSE);

    return g_hash_table_contains(self->rooms, room_id);
}

void
lc_cmacs_channel_set_reaction_callback(
    LcCmacsChannel             *self,
    LcCmacsChannelReactionFunc  cb,
    gpointer                    user_data,
    GDestroyNotify              destroy
){
    g_return_if_fail(LC_IS_CMACS_CHANNEL(self));

    if (self->reaction_cb_destroy != NULL && self->reaction_cb_data != NULL)
        self->reaction_cb_destroy(self->reaction_cb_data);

    self->reaction_cb         = cb;
    self->reaction_cb_data    = user_data;
    self->reaction_cb_destroy = destroy;
}

void
lc_cmacs_channel_inject_message_with_id(
    LcCmacsChannel *self,
    const gchar    *room_id,
    const gchar    *sender_id,
    const gchar    *sender_name,
    const gchar    *body,
    const gchar    *thread_id,
    const gchar    *message_id
){
    LcInboundMessage *msg;

    g_return_if_fail(LC_IS_CMACS_CHANNEL(self));
    g_return_if_fail(room_id != NULL);
    g_return_if_fail(sender_id != NULL);
    g_return_if_fail(body != NULL);

    if (!self->connected) {
        g_warning("Cmacs channel: inject rejected — channel not connected "
                  "(room=%s)", room_id);
        return;
    }

    cmacs_channel_touch_room(self, room_id);

    msg = lc_inbound_message_new(
        "cmacs", sender_id,
        sender_name != NULL ? sender_name : sender_id,
        room_id, thread_id, body,
        (gint64) g_get_real_time() / G_USEC_PER_SEC);
    lc_inbound_message_set_message_id(msg, message_id);

    g_signal_emit_by_name(LC_CHANNEL(self), "message-received", msg);

    lc_inbound_message_free(msg);
}

void
lc_cmacs_channel_inject_reaction(
    LcCmacsChannel *self,
    const gchar    *room_id,
    const gchar    *sender_id,
    const gchar    *sender_name,
    const gchar    *message_id,
    const gchar    *key,
    gboolean        added
){
    g_autoptr(LcInboundReaction) reaction = NULL;

    g_return_if_fail(LC_IS_CMACS_CHANNEL(self));
    g_return_if_fail(room_id != NULL);
    g_return_if_fail(sender_id != NULL);
    g_return_if_fail(message_id != NULL);
    g_return_if_fail(key != NULL);

    cmacs_channel_touch_room(self, room_id);

    reaction = lc_inbound_reaction_new("cmacs", sender_id, room_id,
                                       message_id, key, added);
    lc_inbound_reaction_set_sender_name(reaction, sender_name);
    lc_channel_emit_reaction(LC_CHANNEL(self), reaction);
}
