/*
 * lc-channel-manager.c - Channel registry and message router
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "channel/lc-channel-private.h"
#include "util/lc-source.h"

/* How often a channel that is to close is asked whether it has sent
 * everything. */
#define CLOSE_POLL_MS (20)

/* Signal identifiers */
enum {
    SIGNAL_MESSAGE_RECEIVED,
    SIGNAL_REACTION_RECEIVED,
    SIGNAL_CHANNEL_REGISTERED,
    N_SIGNALS
};

static guint signals[N_SIGNALS] = { 0 };

/**
 * _LcChannelManager:
 *
 * The channel manager maintains a registry of #LcChannel implementations
 * keyed by their unique identifier. It connects to each channel's
 * "message-received" signal and re-emits it on itself, providing a
 * single aggregation point for all inbound messages.
 */
typedef struct _CloseOp CloseOp;

struct _LcChannelManager
{
    GObject      parent_instance;
    GHashTable  *channels;       /* gchar* (owned) -> LcChannel* (owned ref) */
    GHashTable  *handler_ids;    /* gchar* (owned) -> GUINT_TO_POINTER(handler_id) */
    CloseOp     *closing;        /* close_all_async(), which holds us */
};

G_DEFINE_FINAL_TYPE(LcChannelManager, lc_channel_manager, G_TYPE_OBJECT)

/* ========================================================================= */
/* Internal helpers                                                          */
/* ========================================================================= */

/**
 * ConnectAllData:
 *
 * Tracks completion state for lc_channel_manager_connect_all_async()
 * and lc_channel_manager_disconnect_all_async(). Each channel's async
 * callback decrements @remaining; when it reaches zero the outer GTask
 * is completed.
 */
typedef struct
{
    GTask   *task;
    guint    remaining;
    GError  *first_error;
} BulkOpData;

static BulkOpData *
bulk_op_data_new(GTask *task, guint count)
{
    BulkOpData *data;

    data = g_new0(BulkOpData, 1);
    data->task        = g_object_ref(task);
    data->remaining   = count;
    data->first_error = NULL;

    return data;
}

static void
bulk_op_data_free(BulkOpData *data)
{
    if (data == NULL)
        return;

    g_clear_error(&data->first_error);
    g_object_unref(data->task);
    g_free(data);
}

/**
 * on_channel_message_received:
 * @channel: the channel that received the message
 * @msg: the inbound message
 * @user_data: the #LcChannelManager that owns the channel
 *
 * Callback connected to each registered channel's "message-received"
 * signal. Re-emits the message on the manager so consumers only need
 * a single signal connection.
 */
static void
on_channel_message_received(
    LcChannel        *channel,
    LcInboundMessage *msg,
    gpointer          user_data
){
    LcChannelManager *self = LC_CHANNEL_MANAGER(user_data);

    g_signal_emit(self, signals[SIGNAL_MESSAGE_RECEIVED], 0, channel, msg);
}

/*
 * on_channel_reaction_received:
 *
 * The reaction twin of on_channel_message_received(): re-emits a
 * channel's reaction on the manager (Since 0.32.0).
 */
static void
on_channel_reaction_received(
    LcChannel         *channel,
    LcInboundReaction *reaction,
    gpointer           user_data
){
    LcChannelManager *self = LC_CHANNEL_MANAGER(user_data);

    g_signal_emit(self, signals[SIGNAL_REACTION_RECEIVED], 0, channel,
                  reaction);
}

/* ========================================================================= */
/* connect_all / disconnect_all callbacks                                    */
/* ========================================================================= */

static void
on_channel_connect_complete(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    BulkOpData *data = (BulkOpData *)user_data;
    GError *error = NULL;

    /* Try to finish the individual channel connect */
    if (!lc_channel_connect_finish(LC_CHANNEL(source), res, &error)) {
        /* Store the first error encountered */
        if (data->first_error == NULL) {
            data->first_error = error;
        } else {
            g_error_free(error);
        }
    }

    data->remaining--;

    if (data->remaining == 0) {
        /* All channels have attempted to connect */
        if (data->first_error != NULL) {
            g_task_return_error(data->task, g_error_copy(data->first_error));
        } else {
            g_task_return_boolean(data->task, TRUE);
        }
        bulk_op_data_free(data);
    }
}

static void
on_channel_disconnect_complete(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    BulkOpData *data = (BulkOpData *)user_data;
    GError *error = NULL;

    if (!lc_channel_disconnect_finish(LC_CHANNEL(source), res, &error)) {
        if (data->first_error == NULL) {
            data->first_error = error;
        } else {
            g_error_free(error);
        }
    }

    data->remaining--;

    if (data->remaining == 0) {
        if (data->first_error != NULL) {
            g_task_return_error(data->task, g_error_copy(data->first_error));
        } else {
            g_task_return_boolean(data->task, TRUE);
        }
        bulk_op_data_free(data);
    }
}

/* ========================================================================= */
/* GObject lifecycle                                                         */
/* ========================================================================= */

static void
lc_channel_manager_dispose(GObject *object)
{
    LcChannelManager *self = LC_CHANNEL_MANAGER(object);
    GHashTableIter iter;
    gpointer key;
    gpointer value;

    /* Disconnect all signal handlers before dropping channel refs */
    if (self->handler_ids != NULL && self->channels != NULL) {
        g_hash_table_iter_init(&iter, self->handler_ids);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            gulong handler_id = (gulong)GPOINTER_TO_SIZE(value);
            LcChannel *channel = (LcChannel *)g_hash_table_lookup(
                self->channels, key);
            if (channel != NULL && handler_id != 0) {
                g_signal_handler_disconnect(channel, handler_id);
            }
            if (channel != NULL)
                g_signal_handlers_disconnect_by_func(
                    channel, on_channel_reaction_received, self);
        }
    }

    g_clear_pointer(&self->handler_ids, g_hash_table_destroy);
    g_clear_pointer(&self->channels, g_hash_table_destroy);

    G_OBJECT_CLASS(lc_channel_manager_parent_class)->dispose(object);
}

static void
lc_channel_manager_class_init(LcChannelManagerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = lc_channel_manager_dispose;

    /**
     * LcChannelManager::message-received:
     * @self: the channel manager
     * @channel: (type LcChannel): the channel that received the message
     * @msg: (type LcInboundMessage): the inbound message
     *
     * Re-emitted when any registered channel receives a message.
     */
    signals[SIGNAL_MESSAGE_RECEIVED] =
        g_signal_new("message-received",
                      G_TYPE_FROM_CLASS(klass),
                      G_SIGNAL_RUN_LAST,
                      0,
                      NULL,
                      NULL,
                      NULL,
                      G_TYPE_NONE,
                      2,
                      G_TYPE_OBJECT,
                      LC_TYPE_INBOUND_MESSAGE);

    /**
     * LcChannelManager::reaction-received:
     * @self: the channel manager
     * @channel: (type LcChannel): the channel the reaction arrived on
     * @reaction: (type LcInboundReaction): the reaction
     *
     * Re-emitted when any registered channel reports a reaction.
     *
     * Since: 0.32.0
     */
    signals[SIGNAL_REACTION_RECEIVED] =
        g_signal_new("reaction-received",
                      G_TYPE_FROM_CLASS(klass),
                      G_SIGNAL_RUN_LAST,
                      0,
                      NULL,
                      NULL,
                      NULL,
                      G_TYPE_NONE,
                      2,
                      G_TYPE_OBJECT,
                      LC_TYPE_INBOUND_REACTION);

    /**
     * LcChannelManager::channel-registered:
     * @self: the channel manager
     * @channel: (type LcChannel): the newly registered channel
     *
     * Emitted when a channel is successfully registered with the manager.
     */
    signals[SIGNAL_CHANNEL_REGISTERED] =
        g_signal_new("channel-registered",
                      G_TYPE_FROM_CLASS(klass),
                      G_SIGNAL_RUN_LAST,
                      0,
                      NULL,
                      NULL,
                      NULL,
                      G_TYPE_NONE,
                      1,
                      G_TYPE_OBJECT);
}

static void
lc_channel_manager_init(LcChannelManager *self)
{
    self->channels = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, g_object_unref);
    self->handler_ids = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, NULL);
}

/* ========================================================================= */
/* Public API                                                                */
/* ========================================================================= */

/*
 * lc_channel_manager_new:
 *
 * Creates a new #LcChannelManager.
 *
 * Returns: (transfer full): a new #LcChannelManager
 */
LcChannelManager *
lc_channel_manager_new(void)
{
    return (LcChannelManager *)g_object_new(LC_TYPE_CHANNEL_MANAGER, NULL);
}

/*
 * lc_channel_manager_register:
 * @self: an #LcChannelManager
 * @channel: the #LcChannel implementation to register
 *
 * Registers a channel with the manager. The manager connects to the
 * channel's "message-received" signal and re-emits it. Each channel
 * identifier must be unique; registering a duplicate returns %FALSE.
 *
 * Returns: %TRUE if the channel was registered, %FALSE if a channel
 *   with the same identifier is already registered
 */
gboolean
lc_channel_manager_register(
    LcChannelManager *self,
    LcChannel        *channel
){
    const gchar *id;
    gulong handler_id;

    g_return_val_if_fail(LC_IS_CHANNEL_MANAGER(self), FALSE);
    g_return_val_if_fail(LC_IS_CHANNEL(channel), FALSE);

    id = lc_channel_get_id(channel);
    g_return_val_if_fail(id != NULL, FALSE);

    /* Reject duplicates */
    if (g_hash_table_contains(self->channels, id)) {
        g_warning("Channel '%s' already registered, rejecting duplicate", id);
        return FALSE;
    }

    /* Insert channel into the registry (takes ownership of ref) */
    g_hash_table_insert(self->channels,
                        g_strdup(id),
                        g_object_ref(channel));

    /* Connect to "message-received" and track the handler ID */
    handler_id = g_signal_connect(channel,
                                  "message-received",
                                  G_CALLBACK(on_channel_message_received),
                                  self);
    g_hash_table_insert(self->handler_ids,
                        g_strdup(id),
                        GSIZE_TO_POINTER((gsize)handler_id));
    g_signal_connect(channel, "reaction-received",
                     G_CALLBACK(on_channel_reaction_received), self);

    g_info("Channel registered: '%s' (%s)",
           id, lc_channel_get_display_name(channel));

    g_signal_emit(self, signals[SIGNAL_CHANNEL_REGISTERED], 0, channel);

    return TRUE;
}

/*
 * lc_channel_manager_unregister:
 * @self: an #LcChannelManager
 * @id: the identifier of the channel to remove
 *
 * Removes a previously registered channel. The manager disconnects
 * its signal handlers from the channel before removing it.
 *
 * Returns: %TRUE if the channel was found and removed
 */
gboolean
lc_channel_manager_unregister(
    LcChannelManager *self,
    const gchar      *id
){
    LcChannel *channel;
    gpointer handler_ptr;

    g_return_val_if_fail(LC_IS_CHANNEL_MANAGER(self), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);

    channel = (LcChannel *)g_hash_table_lookup(self->channels, id);
    if (channel == NULL)
        return FALSE;

    /* Disconnect the signal handler */
    if (g_hash_table_lookup_extended(self->handler_ids, id, NULL, &handler_ptr)) {
        gulong handler_id = (gulong)GPOINTER_TO_SIZE(handler_ptr);
        if (handler_id != 0)
            g_signal_handler_disconnect(channel, handler_id);
        g_hash_table_remove(self->handler_ids, id);
    }
    g_signal_handlers_disconnect_by_func(channel,
                                         on_channel_reaction_received, self);

    g_info("Channel unregistered: '%s'", id);
    g_hash_table_remove(self->channels, id);

    return TRUE;
}

/*
 * lc_channel_manager_get_channel:
 * @self: an #LcChannelManager
 * @id: the identifier of the channel to retrieve
 *
 * Looks up a registered channel by its identifier.
 *
 * Returns: (transfer none) (nullable): the channel, or %NULL if not found
 */
LcChannel *
lc_channel_manager_get_channel(
    LcChannelManager *self,
    const gchar      *id
){
    g_return_val_if_fail(LC_IS_CHANNEL_MANAGER(self), NULL);
    g_return_val_if_fail(id != NULL, NULL);

    return (LcChannel *)g_hash_table_lookup(self->channels, id);
}

/*
 * lc_channel_manager_list_channels:
 * @self: an #LcChannelManager
 *
 * Returns a list of all registered channels.
 *
 * Returns: (transfer container) (element-type LcChannel): a #GList of
 *   channels. Free the list with g_list_free() when done.
 */
GList *
lc_channel_manager_list_channels(LcChannelManager *self)
{
    g_return_val_if_fail(LC_IS_CHANNEL_MANAGER(self), NULL);

    return g_hash_table_get_values(self->channels);
}

/*
 * lc_channel_manager_connect_all_async:
 * @self: an #LcChannelManager
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @cb: (scope async): the callback to invoke when all channels have
 *   attempted to connect
 * @data: (closure): user data for @cb
 *
 * Asynchronously connects all registered channels. Each channel's
 * connect operation runs concurrently. The task completes when all
 * channels have finished connecting (or failing).
 */
void
lc_channel_manager_connect_all_async(
    LcChannelManager   *self,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    g_autoptr(GTask) task = NULL;
    BulkOpData *bulk_data;
    GHashTableIter iter;
    gpointer value;
    guint count;

    g_return_if_fail(LC_IS_CHANNEL_MANAGER(self));

    task = g_task_new(self, cancellable, cb, data);
    g_task_set_source_tag(task, lc_channel_manager_connect_all_async);

    count = g_hash_table_size(self->channels);

    /* No channels registered: complete immediately */
    if (count == 0) {
        g_task_return_boolean(task, TRUE);
        return;
    }

    g_info("Connecting %u channel(s)...", count);

    bulk_data = bulk_op_data_new(task, count);

    /* Kick off connect on every channel concurrently */
    g_hash_table_iter_init(&iter, self->channels);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        LcChannel *channel = LC_CHANNEL(value);
        lc_channel_connect_async(channel, cancellable,
                                 on_channel_connect_complete, bulk_data);
    }
}

/*
 * lc_channel_manager_connect_all_finish:
 * @self: an #LcChannelManager
 * @res: the #GAsyncResult from the callback
 * @err: (nullable): return location for a #GError, or %NULL
 *
 * Completes the asynchronous connect-all operation.
 *
 * Returns: %TRUE if all channels connected successfully
 */
gboolean
lc_channel_manager_connect_all_finish(
    LcChannelManager *self,
    GAsyncResult     *res,
    GError          **err
){
    g_return_val_if_fail(LC_IS_CHANNEL_MANAGER(self), FALSE);
    g_return_val_if_fail(g_task_is_valid(res, self), FALSE);

    return g_task_propagate_boolean(G_TASK(res), err);
}

/*
 * lc_channel_manager_disconnect_all_async:
 * @self: an #LcChannelManager
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @cb: (scope async): the callback to invoke when all channels have
 *   attempted to disconnect
 * @data: (closure): user data for @cb
 *
 * Asynchronously disconnects all registered channels. Each channel's
 * disconnect operation runs concurrently.
 */
void
lc_channel_manager_disconnect_all_async(
    LcChannelManager   *self,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    g_autoptr(GTask) task = NULL;
    BulkOpData *bulk_data;
    GHashTableIter iter;
    gpointer value;
    guint count;

    g_return_if_fail(LC_IS_CHANNEL_MANAGER(self));

    task = g_task_new(self, cancellable, cb, data);
    g_task_set_source_tag(task, lc_channel_manager_disconnect_all_async);

    count = g_hash_table_size(self->channels);

    if (count == 0) {
        g_task_return_boolean(task, TRUE);
        return;
    }

    bulk_data = bulk_op_data_new(task, count);

    g_hash_table_iter_init(&iter, self->channels);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        LcChannel *channel = LC_CHANNEL(value);
        lc_channel_disconnect_async(channel, cancellable,
                                    on_channel_disconnect_complete, bulk_data);
    }
}

/* lc_channel_manager_close_all_async() under way; ends with its task. */
struct _CloseOp
{
    GTask     *task;
    GPtrArray *open;        /* LcChannel, not told to disconnect yet */
    GPtrArray *told;        /* LcChannel, told */
    guint      remaining;   /* of those, how many have not answered */
    gint64     latest;
    gint64     end;
    guint      timer;
    gboolean   stepping;    /* close_op_step() is at it */
    GError    *first_error;
};

static void close_op_step(CloseOp *op);

static void
on_channel_closed(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    CloseOp *op = user_data;
    g_autoptr(GError) error = NULL;

    if (!lc_channel_disconnect_finish(LC_CHANNEL(source), res, &error) &&
        op->first_error == NULL)
        op->first_error = g_steal_pointer(&error);
    op->remaining--;
    close_op_step(op);
}

static guint
count_sends(GPtrArray *channels)
{
    guint sends = 0;
    guint i;

    for (i = 0; i < channels->len; i++)
        sends += lc_channel_get_sends_in_flight(g_ptr_array_index(channels, i));
    return sends;
}

/* Tells the channels that are done sending, and ends the operation when
 * nothing is left of it. */
static void
close_op_step(CloseOp *op)
{
    g_autoptr(GTask) task = NULL;
    LcChannelManager *self = g_task_get_source_object(op->task);
    gint64 now = g_get_monotonic_time();
    guint i = 0;

    /* A channel that answers, or emits, from within its disconnect. */
    if (op->stepping)
        return;
    op->stepping = TRUE;

    while (i < op->open->len) {
        LcChannel *channel = g_ptr_array_index(op->open, i);
        guint sends = lc_channel_get_sends_in_flight(channel);

        if (sends > 0 && now < op->latest) {
            i++;
            continue;
        }
        if (sends > 0)
            g_message("Shutdown: channel '%s' was still sending %u message(s)",
                      lc_channel_get_id(channel), sends);
        g_ptr_array_add(op->told, g_object_ref(channel));
        g_ptr_array_remove_index(op->open, i);
        op->remaining++;
        lc_channel_disconnect_async(channel, NULL, on_channel_closed, op);
    }
    op->stepping = FALSE;

    if (op->open->len > 0 || op->remaining > 0 ||
        (count_sends(op->told) > 0 && now < op->end))
        return;

    task = g_steal_pointer(&op->task);
    self->closing = NULL;
    lc_source_remove(op->timer);
    if (op->first_error != NULL)
        g_task_return_error(task, g_steal_pointer(&op->first_error));
    else
        g_task_return_boolean(task, TRUE);
    g_ptr_array_unref(op->open);
    g_ptr_array_unref(op->told);
    g_free(op);
}

static gboolean
on_close_poll(gpointer user_data)
{
    CloseOp *op = user_data;

    /* Nothing left to look at: on_channel_closed() ends it. */
    if (op->open->len == 0 && op->remaining > 0 &&
        g_get_monotonic_time() >= op->end) {
        op->timer = 0;
        return G_SOURCE_REMOVE;
    }
    close_op_step(op);
    return G_SOURCE_CONTINUE;
}

void
lc_channel_manager_close_all_async(
    LcChannelManager    *self,
    gint64               latest,
    gint64               end,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    CloseOp *op;
    GHashTableIter iter;
    gpointer value;

    g_return_if_fail(LC_IS_CHANNEL_MANAGER(self));
    g_return_if_fail(self->closing == NULL);

    op = g_new0(CloseOp, 1);
    op->task = g_task_new(self, NULL, callback, user_data);
    g_task_set_source_tag(op->task, lc_channel_manager_close_all_async);
    op->open = g_ptr_array_new_with_free_func(g_object_unref);
    op->told = g_ptr_array_new_with_free_func(g_object_unref);
    op->latest = latest;
    op->end = end;
    g_hash_table_iter_init(&iter, self->channels);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        g_ptr_array_add(op->open, g_object_ref(value));

    self->closing = op;
    op->timer = lc_timeout_add(CLOSE_POLL_MS, on_close_poll, op);
    close_op_step(op);
}

void
lc_channel_manager_close_now(LcChannelManager *self)
{
    g_return_if_fail(LC_IS_CHANNEL_MANAGER(self));

    if (self->closing == NULL)
        return;
    self->closing->latest = 0;
    self->closing->end = 0;
    close_op_step(self->closing);
}

/*
 * lc_channel_manager_disconnect_all_finish:
 * @self: an #LcChannelManager
 * @res: the #GAsyncResult from the callback
 * @err: (nullable): return location for a #GError, or %NULL
 *
 * Completes the asynchronous disconnect-all operation.
 *
 * Returns: %TRUE if all channels disconnected successfully
 */
gboolean
lc_channel_manager_disconnect_all_finish(
    LcChannelManager *self,
    GAsyncResult     *res,
    GError          **err
){
    g_return_val_if_fail(LC_IS_CHANNEL_MANAGER(self), FALSE);
    g_return_val_if_fail(g_task_is_valid(res, self), FALSE);

    return g_task_propagate_boolean(G_TASK(res), err);
}
