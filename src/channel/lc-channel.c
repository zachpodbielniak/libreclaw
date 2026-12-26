/*
 * lc-channel.c - Interface for messaging channels
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "channel/lc-channel-private.h"

/* Signal identifiers for the LcChannel interface */
enum {
    SIGNAL_MESSAGE_RECEIVED,
    SIGNAL_CONNECTION_CHANGED,
    SIGNAL_ERROR,
    SIGNAL_REACTION_RECEIVED,
    SIGNAL_MESSAGE_SENT,
    SIGNAL_MESSAGE_FAILED,
    N_SIGNALS
};

static guint channel_signals[N_SIGNALS] = { 0 };

/**
 * lc_channel_default_init:
 * @iface: the #LcChannelInterface being initialized
 *
 * Default initialization for the #LcChannel interface. Installs the
 * "message-received", "connection-changed", and "error" signals on
 * the interface type.
 */
static void
lc_channel_default_init(LcChannelInterface *iface)
{
    /**
     * LcChannel::message-received:
     * @self: the channel that received the message
     * @msg: (type LcInboundMessage): the inbound message
     *
     * Emitted when a new message arrives on this channel.
     */
    channel_signals[SIGNAL_MESSAGE_RECEIVED] =
        g_signal_new("message-received",
                      G_TYPE_FROM_INTERFACE(iface),
                      G_SIGNAL_RUN_LAST,
                      0,    /* class_offset */
                      NULL, /* accumulator */
                      NULL, /* accumulator data */
                      NULL, /* C marshaller (use generic) */
                      G_TYPE_NONE,
                      1,
                      LC_TYPE_INBOUND_MESSAGE);

    /**
     * LcChannel::connection-changed:
     * @self: the channel whose connection state changed
     * @connected: %TRUE if the channel is now connected
     *
     * Emitted when the channel's connection state changes.
     */
    channel_signals[SIGNAL_CONNECTION_CHANGED] =
        g_signal_new("connection-changed",
                      G_TYPE_FROM_INTERFACE(iface),
                      G_SIGNAL_RUN_LAST,
                      0,
                      NULL,
                      NULL,
                      NULL,
                      G_TYPE_NONE,
                      1,
                      G_TYPE_BOOLEAN);

    /**
     * LcChannel::error:
     * @self: the channel that encountered an error
     * @error: (type GError*): the error that occurred
     *
     * Emitted when the channel encounters an error during operation.
     */
    channel_signals[SIGNAL_ERROR] =
        g_signal_new("error",
                      G_TYPE_FROM_INTERFACE(iface),
                      G_SIGNAL_RUN_LAST,
                      0,
                      NULL,
                      NULL,
                      NULL,
                      G_TYPE_NONE,
                      1,
                      G_TYPE_POINTER);

    /**
     * LcChannel::reaction-received:
     * @self: the channel the reaction arrived on
     * @reaction: (type LcInboundReaction): the reaction
     *
     * Emitted when someone reacts to a message, or takes a reaction
     * back (lc_inbound_reaction_get_added() is then %FALSE).
     *
     * Since: 0.32.0
     */
    channel_signals[SIGNAL_REACTION_RECEIVED] =
        g_signal_new("reaction-received",
                      G_TYPE_FROM_INTERFACE(iface),
                      G_SIGNAL_RUN_LAST,
                      0,
                      NULL,
                      NULL,
                      NULL,
                      G_TYPE_NONE,
                      1,
                      LC_TYPE_INBOUND_REACTION);

    /**
     * LcChannel::message-sent:
     * @self: the channel the message went out on
     * @msg: (type LcOutboundMessage): the message, as it was handed to
     *   lc_channel_send_message_async()
     *
     * Emitted when a send started with lc_channel_send_message_async()
     * completes and the channel reports success -- every send, whether
     * or not its caller passed a callback.  Podomation turns it into
     * `on_message_delivered`.
     *
     * Since: 0.45.0
     */
    channel_signals[SIGNAL_MESSAGE_SENT] =
        g_signal_new("message-sent",
                      G_TYPE_FROM_INTERFACE(iface),
                      G_SIGNAL_RUN_LAST,
                      0,
                      NULL,
                      NULL,
                      NULL,
                      G_TYPE_NONE,
                      1,
                      LC_TYPE_OUTBOUND_MESSAGE);

    /**
     * LcChannel::message-failed:
     * @self: the channel the message was for
     * @msg: (type LcOutboundMessage): the message, as it was handed to
     *   lc_channel_send_message_async()
     * @error: (type GError): the channel's own error, unchanged
     *
     * Emitted when a send started with lc_channel_send_message_async()
     * completes with an error -- every send, whether or not its caller
     * passed a callback.  Podomation turns it into `on_message_failed`.
     *
     * Since: 0.45.0
     */
    channel_signals[SIGNAL_MESSAGE_FAILED] =
        g_signal_new("message-failed",
                      G_TYPE_FROM_INTERFACE(iface),
                      G_SIGNAL_RUN_LAST,
                      0,
                      NULL,
                      NULL,
                      NULL,
                      G_TYPE_NONE,
                      2,
                      LC_TYPE_OUTBOUND_MESSAGE,
                      G_TYPE_ERROR);
}

G_DEFINE_INTERFACE(LcChannel, lc_channel, G_TYPE_OBJECT)

/* ========================================================================= */
/* Convenience wrappers that delegate to the interface vtable                 */
/* ========================================================================= */

/*
 * lc_channel_get_id:
 * @self: an object implementing #LcChannel
 *
 * Returns the unique identifier for this channel.
 *
 * Returns: (transfer none): the channel identifier
 */
const gchar *
lc_channel_get_id(LcChannel *self)
{
    LcChannelInterface *iface;

    g_return_val_if_fail(LC_IS_CHANNEL(self), NULL);

    iface = LC_CHANNEL_GET_IFACE(self);
    g_return_val_if_fail(iface->get_id != NULL, NULL);

    return iface->get_id(self);
}

/*
 * lc_channel_get_display_name:
 * @self: an object implementing #LcChannel
 *
 * Returns a human-readable display name for this channel.
 *
 * Returns: (transfer none): the display name
 */
const gchar *
lc_channel_get_display_name(LcChannel *self)
{
    LcChannelInterface *iface;

    g_return_val_if_fail(LC_IS_CHANNEL(self), NULL);

    iface = LC_CHANNEL_GET_IFACE(self);
    g_return_val_if_fail(iface->get_display_name != NULL, NULL);

    return iface->get_display_name(self);
}

/*
 * lc_channel_is_connected:
 * @self: an object implementing #LcChannel
 *
 * Checks whether the channel is currently connected and ready
 * to send and receive messages.
 *
 * Returns: %TRUE if the channel is connected
 */
gboolean
lc_channel_is_connected(LcChannel *self)
{
    LcChannelInterface *iface;

    g_return_val_if_fail(LC_IS_CHANNEL(self), FALSE);

    iface = LC_CHANNEL_GET_IFACE(self);
    g_return_val_if_fail(iface->is_connected != NULL, FALSE);

    return iface->is_connected(self);
}

/*
 * lc_channel_connect_async:
 * @self: an object implementing #LcChannel
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @cb: (scope async): the callback to invoke on completion
 * @data: (closure): user data for @cb
 *
 * Asynchronously connects the channel to its backing service.
 */
void
lc_channel_connect_async(
    LcChannel          *self,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    LcChannelInterface *iface;

    g_return_if_fail(LC_IS_CHANNEL(self));

    iface = LC_CHANNEL_GET_IFACE(self);
    g_return_if_fail(iface->connect_async != NULL);

    iface->connect_async(self, cancellable, cb, data);
}

/*
 * lc_channel_connect_finish:
 * @self: an object implementing #LcChannel
 * @res: the #GAsyncResult from the callback
 * @err: (nullable): return location for a #GError, or %NULL
 *
 * Completes an asynchronous connect operation.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean
lc_channel_connect_finish(
    LcChannel    *self,
    GAsyncResult *res,
    GError      **err
){
    LcChannelInterface *iface;

    g_return_val_if_fail(LC_IS_CHANNEL(self), FALSE);

    iface = LC_CHANNEL_GET_IFACE(self);
    g_return_val_if_fail(iface->connect_finish != NULL, FALSE);

    return iface->connect_finish(self, res, err);
}

/*
 * lc_channel_disconnect_async:
 * @self: an object implementing #LcChannel
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @cb: (scope async): the callback to invoke on completion
 * @data: (closure): user data for @cb
 *
 * Asynchronously disconnects the channel from its backing service.
 */
void
lc_channel_disconnect_async(
    LcChannel          *self,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    LcChannelInterface *iface;

    g_return_if_fail(LC_IS_CHANNEL(self));

    iface = LC_CHANNEL_GET_IFACE(self);
    g_return_if_fail(iface->disconnect_async != NULL);

    iface->disconnect_async(self, cancellable, cb, data);
}

/*
 * lc_channel_disconnect_finish:
 * @self: an object implementing #LcChannel
 * @res: the #GAsyncResult from the callback
 * @err: (nullable): return location for a #GError, or %NULL
 *
 * Completes an asynchronous disconnect operation.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean
lc_channel_disconnect_finish(
    LcChannel    *self,
    GAsyncResult *res,
    GError      **err
){
    LcChannelInterface *iface;

    g_return_val_if_fail(LC_IS_CHANNEL(self), FALSE);

    iface = LC_CHANNEL_GET_IFACE(self);
    g_return_val_if_fail(iface->disconnect_finish != NULL, FALSE);

    return iface->disconnect_finish(self, res, err);
}

/*
 * What a send's completion needs: the message to report (a copy, since
 * callers free theirs as soon as the call returns) and, when the caller
 * passed a callback, the task its answer goes back through.
 */
typedef struct {
    LcChannel         *channel;  /* owned */
    LcOutboundMessage *msg;
    GTask             *caller;   /* nullable: fire and forget */
} SendReport;

static void
send_report_free(SendReport *report)
{
    g_object_unref(report->channel);
    lc_outbound_message_free(report->msg);
    g_clear_object(&report->caller);
    g_free(report);
}

/* Kept on the object: an interface has no instance data of its own.
 * Locked, since a send may be asked for on any thread. */
G_LOCK_DEFINE_STATIC(channel_sends);

static GQuark
channel_sends_quark(void)
{
    return g_quark_from_static_string("lc-channel-sends-in-flight");
}

guint
lc_channel_get_sends_in_flight(LcChannel *self)
{
    g_return_val_if_fail(LC_IS_CHANNEL(self), 0);

    return GPOINTER_TO_UINT(g_object_get_qdata(G_OBJECT(self),
                                               channel_sends_quark()));
}

static void
channel_count_send(LcChannel *self, gint by)
{
    guint now;

    G_LOCK(channel_sends);
    now = lc_channel_get_sends_in_flight(self) + (guint)by;
    g_object_set_qdata(G_OBJECT(self), channel_sends_quark(),
                       GUINT_TO_POINTER(now));
    G_UNLOCK(channel_sends);
}

/*
 * A send's outcome, for every send (VENTURE #840).  The channel's own
 * result is finished here, exactly once, because a GTask can be
 * propagated only once: the caller is then answered through a task of
 * ours that carries the same boolean or the same error, and
 * lc_channel_send_message_finish() recognises it by its source tag.
 * Most sends pass no callback at all, and on_message_failed was
 * documented for years while every failure went unreported.
 */
static void
on_send_reported(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    SendReport         *report = user_data;
    LcChannel          *self = report->channel;
    LcChannelInterface *iface;
    g_autoptr(GError)   error = NULL;
    gboolean            ok;

    (void)source;  /* the channel, unless it named none: report has it */
    channel_count_send(self, -1);
    iface = LC_CHANNEL_GET_IFACE(self);
    ok = iface->send_message_finish(self, res, &error);

    if (ok) {
        g_signal_emit(self, channel_signals[SIGNAL_MESSAGE_SENT], 0,
                      report->msg);
    } else {
        /* A channel that fails without saying why still failed. */
        if (error == NULL)
            error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED,
                                        "send failed");
        g_signal_emit(self, channel_signals[SIGNAL_MESSAGE_FAILED], 0,
                      report->msg, error);
    }

    if (report->caller != NULL) {
        if (ok)
            g_task_return_boolean(report->caller, TRUE);
        else
            g_task_return_error(report->caller, g_steal_pointer(&error));
    }

    send_report_free(report);
}

static void
channel_send(
    LcChannel          *self,
    LcOutboundMessage  *msg,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data,
    gboolean            reported
){
    LcChannelInterface *iface;
    SendReport         *report;

    g_return_if_fail(LC_IS_CHANNEL(self));
    g_return_if_fail(msg != NULL);

    iface = LC_CHANNEL_GET_IFACE(self);
    g_return_if_fail(iface->send_message_async != NULL);

    if (!reported) {
        iface->send_message_async(self, msg, cancellable, cb, data);
        return;
    }

    report = g_new0(SendReport, 1);
    report->channel = g_object_ref(self);
    report->msg = lc_outbound_message_copy(msg);
    if (cb != NULL) {
        /* Made here, so the caller is answered on the context it called
         * from, as it would have been by the channel's own task. */
        report->caller = g_task_new(self, cancellable, cb, data);
        g_task_set_source_tag(report->caller, lc_channel_send_message_async);
        /* The channel already answered the cancellable its own way
         * (the Matrix channel says LC_ERROR_CHANNEL_SEND); GTask's
         * default would replace that with G_IO_ERROR_CANCELLED. */
        g_task_set_check_cancellable(report->caller, FALSE);
    }

    channel_count_send(self, 1);
    iface->send_message_async(self, msg, cancellable, on_send_reported,
                              report);
}

/*
 * lc_channel_send_message_async:
 * @self: an object implementing #LcChannel
 * @msg: the outbound message to send
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @cb: (scope async): the callback to invoke on completion
 * @data: (closure): user data for @cb
 *
 * Asynchronously sends a message through the channel, and reports the
 * outcome as #LcChannel::message-sent or #LcChannel::message-failed.
 */
void
lc_channel_send_message_async(
    LcChannel          *self,
    LcOutboundMessage  *msg,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    channel_send(self, msg, cancellable, cb, data, TRUE);
}

/*
 * lc_channel_send_message_unreported:
 *
 * Sends without #LcChannel::message-sent or ::message-failed, for a
 * podomation rule's own sends: a rule that reports failures to a room
 * that is down would otherwise fail, report, and fail again for ever.
 * Fire and forget.
 */
void
lc_channel_send_message_unreported(
    LcChannel         *self,
    LcOutboundMessage *msg
){
    channel_send(self, msg, NULL, NULL, NULL, FALSE);
}

/*
 * lc_channel_send_message_finish:
 * @self: an object implementing #LcChannel
 * @res: the #GAsyncResult from the callback
 * @err: (nullable): return location for a #GError, or %NULL
 *
 * Completes an asynchronous send operation.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean
lc_channel_send_message_finish(
    LcChannel    *self,
    GAsyncResult *res,
    GError      **err
){
    LcChannelInterface *iface;

    g_return_val_if_fail(LC_IS_CHANNEL(self), FALSE);

    /* Our own answer to a reported send (on_send_reported()). */
    if (g_task_is_valid(res, self) &&
        g_task_get_source_tag(G_TASK(res)) == lc_channel_send_message_async)
        return g_task_propagate_boolean(G_TASK(res), err);

    iface = LC_CHANNEL_GET_IFACE(self);
    g_return_val_if_fail(iface->send_message_finish != NULL, FALSE);

    return iface->send_message_finish(self, res, err);
}

/*
 * Whether a message's segments still describe its body.
 *
 * Anything between where they were built and where they are sent may
 * rewrite the body -- a filter plugin, podomation, a TTS failure notice
 * -- and the segments would then be the text as it was *before* that.
 * Sending them would be a way round a redaction filter, so they are
 * spent only while they still add up to what is being sent.
 *
 * Joined with "\n", which is what ai_response_get_text() puts between
 * content blocks and therefore what the body was built from.
 */
static gboolean
channel_segments_match_body(LcOutboundMessage *msg)
{
    GPtrArray *segments = lc_outbound_message_get_segments(msg);
    g_autoptr(GString) joined = NULL;
    guint i;

    if (segments == NULL || segments->len == 0)
        return FALSE;

    joined = g_string_new(NULL);

    for (i = 0; i < segments->len; i++) {
        if (i > 0)
            g_string_append_c(joined, '\n');

        g_string_append(joined, g_ptr_array_index(segments, i));
    }

    return g_strcmp0(joined->str,
                     lc_outbound_message_get_body(msg)) == 0;
}

/*
 * One message per segment, when the reply is made of more than one thing
 * the model wrote.
 *
 * An AI CLI executes tools inside its own subprocess, so a turn that
 * wrote a preamble, called tools and then wrote the answer arrives as one
 * result -- and those are two replies, not one paragraph.  They used to
 * be concatenated with nothing between them.
 *
 * Guarded by comparing the segments back against the body, rather than by
 * trusting them.  Everything between where they were built and here may
 * rewrite the body: a filter plugin, podomation, a TTS failure notice.
 * If any of them did, the segments are the *unfiltered* text, and sending
 * them would be a way round a redaction filter.  So they are used only
 * while they still add up to what is actually being sent, and one message
 * is the fallback -- which is exactly the behaviour every turn had before.
 */
void
lc_channel_send_reply(
    LcChannel            *self,
    LcOutboundMessage    *reply,
    LcChannelLastPartFunc before_last,
    gpointer              user_data
){
    GPtrArray *segments;
    guint si;

    g_return_if_fail(LC_IS_CHANNEL(self));
    g_return_if_fail(reply != NULL);

    segments = lc_outbound_message_get_segments(reply);

    if (segments == NULL || segments->len < 2 ||
        !channel_segments_match_body(reply))
    {
        if (before_last != NULL)
            before_last(user_data);

        lc_channel_send_message_async(self, reply, NULL, NULL, NULL);
        return;
    }

    for (si = 0; si < segments->len; si++) {
        LcOutboundMessage *part;

        part = lc_outbound_message_new(
            lc_outbound_message_get_channel_id(reply),
            lc_outbound_message_get_target_room(reply),
            lc_outbound_message_get_target_user(reply),
            g_ptr_array_index(segments, si),
            lc_outbound_message_get_segment_html(reply, si),
            lc_outbound_message_get_thread_id(reply));

        lc_outbound_message_set_segment_position(part, si + 1,
                                                 segments->len);

        /*
         * Attachments and mentions ride with the last part.  They belong
         * to the reply rather than to any one thing the model said, and
         * repeating them would send the same file once per segment.
         */
        if (si + 1 == segments->len) {
            GPtrArray *mentions = lc_outbound_message_get_mentions(reply);
            GPtrArray *files = lc_outbound_message_get_attachments(reply);
            guint k;

            for (k = 0; mentions != NULL && k < mentions->len; k++)
                lc_outbound_message_add_mention(
                    part, g_ptr_array_index(mentions, k));

            for (k = 0; files != NULL && k < files->len; k++)
                lc_outbound_message_add_attachment(
                    part, g_ptr_array_index(files, k));

            /* ...and so does a failed turn's mark. */
            lc_outbound_message_set_failure(part,
                lc_outbound_message_get_failure(reply));

            if (before_last != NULL)
                before_last(user_data);
        }

        lc_channel_send_message_async(self, part, NULL, NULL, NULL);
        lc_outbound_message_free(part);
    }
}

/*
 * lc_channel_set_typing:
 * @self: an object implementing #LcChannel
 * @room_id: (nullable): the room identifier to set typing state in
 * @typing: %TRUE to indicate the bot is typing, %FALSE to stop
 *
 * Sends a typing indicator to the channel. This is best-effort and
 * fire-and-forget. Implementations that do not support typing
 * indicators leave the vfunc %NULL, and this function becomes a no-op.
 */
void
lc_channel_set_typing(
    LcChannel   *self,
    const gchar *room_id,
    gboolean     typing
){
    LcChannelInterface *iface;

    g_return_if_fail(LC_IS_CHANNEL(self));

    iface = LC_CHANNEL_GET_IFACE(self);

    /* No-op if the implementation does not provide set_typing */
    if (iface->set_typing == NULL)
        return;

    iface->set_typing(self, room_id, typing);
}

/*
 * lc_channel_send_step:
 * @self: an object implementing #LcChannel
 * @room_id: (nullable): the room the running turn belongs to
 * @step: the step
 *
 * Reports one step of a turn that is still running.
 *
 * Best-effort and fire-and-forget, like lc_channel_set_typing(), and a
 * no-op on any channel that leaves the vfunc %NULL.  That default is
 * the right one rather than a gap: on a channel whose far end can only
 * render a step as a post -- Matrix, email -- reporting steps would
 * reproduce the "Still working..." notes that were removed for filling
 * a person's conversation with things that are not answers.  A channel
 * opts in by implementing the vfunc and declaring
 * %LC_CHANNEL_CAPABILITY_STEPS.
 */
void
lc_channel_send_step(
    LcChannel        *self,
    const gchar      *room_id,
    const LcTurnStep *step
){
    LcChannelInterface *iface;

    g_return_if_fail(LC_IS_CHANNEL(self));
    g_return_if_fail(step != NULL);

    iface = LC_CHANNEL_GET_IFACE(self);

    if (iface->send_step == NULL)
        return;

    iface->send_step(self, room_id, step);
}

/*
 * lc_channel_send_reply_delta:
 *
 * Fire-and-forget like lc_channel_send_step(): the reply follows whole.
 */
void
lc_channel_send_reply_delta(
    LcChannel          *self,
    const gchar        *room_id,
    const gchar        *message_id,
    const LcReplyDelta *delta
){
    LcChannelInterface *iface;

    g_return_if_fail(LC_IS_CHANNEL(self));
    g_return_if_fail(delta != NULL);

    iface = LC_CHANNEL_GET_IFACE(self);

    if (iface->send_reply_delta != NULL)
        iface->send_reply_delta(self, room_id, message_id, delta);
}

/*
 * lc_channel_send_steered:
 *
 * Fire-and-forget like lc_channel_send_step(): the answer to a steer
 * is telemetry about a message already handled, and a channel whose far
 * end never asks to steer leaves the vfunc %NULL.
 */
void
lc_channel_send_steered(
    LcChannel   *self,
    const gchar *room_id,
    const gchar *message_id,
    const gchar *outcome,
    const gchar *reason,
    gboolean     asked
){
    LcChannelInterface *iface;

    g_return_if_fail(LC_IS_CHANNEL(self));
    g_return_if_fail(message_id != NULL);
    g_return_if_fail(outcome != NULL);

    iface = LC_CHANNEL_GET_IFACE(self);

    if (iface->send_steered == NULL)
        return;

    iface->send_steered(self, room_id, message_id, outcome, reason, asked);
}

/*
 * lc_channel_get_capabilities:
 * @self: an object implementing #LcChannel
 *
 * Delegates to the interface vtable's get_capabilities vfunc.
 * Returns %LC_CHANNEL_CAPABILITY_NONE if the implementation does
 * not override this vfunc.
 *
 * Returns: a bitmask of #LcChannelCapability flags
 */
LcChannelCapability
lc_channel_get_capabilities(LcChannel *self)
{
    LcChannelInterface *iface;

    g_return_val_if_fail(LC_IS_CHANNEL(self), LC_CHANNEL_CAPABILITY_NONE);

    iface = LC_CHANNEL_GET_IFACE(self);

    if (iface->get_capabilities == NULL)
        return LC_CHANNEL_CAPABILITY_NONE;

    return iface->get_capabilities(self);
}

/*
 * lc_channel_react:
 *
 * Native when the channel can, text otherwise (see the header).  The
 * fallback goes through send_message like any reply, to the room the
 * message is in, so the person still sees the agent's answer.
 */
gboolean
lc_channel_react(
    LcChannel   *self,
    const gchar *room_id,
    const gchar *message_id,
    const gchar *key,
    gboolean     add
){
    LcChannelInterface *iface;
    LcOutboundMessage  *text;

    g_return_val_if_fail(LC_IS_CHANNEL(self), FALSE);
    g_return_val_if_fail(key != NULL && *key != '\0', FALSE);

    iface = LC_CHANNEL_GET_IFACE(self);

    /* Native: the channel has reactions and knows how to send one. */
    if (iface->send_reaction != NULL && message_id != NULL &&
        (lc_channel_get_capabilities(self) & LC_CHANNEL_CAPABILITY_REACTIONS))
    {
        iface->send_reaction(self, room_id, message_id, key, add);
        return TRUE;
    }

    /* No reactions here.  Taking one back has nothing to undo. */
    if (!add)
    {
        g_debug("lc_channel_react: %s has no reactions; removal of %s ignored",
                lc_channel_get_id(self), key);
        return FALSE;
    }

    /* The emoji as a message, never dropped. */
    text = lc_outbound_message_new(lc_channel_get_id(self), room_id, NULL,
                                   key, NULL, NULL);
    lc_channel_send_message_async(self, text, NULL, NULL, NULL);
    lc_outbound_message_free(text);
    return FALSE;
}

/*
 * lc_channel_emit_reaction:
 *
 * One place that names the signal, so a channel cannot misspell it.
 */
void
lc_channel_emit_reaction(
    LcChannel               *self,
    const LcInboundReaction *reaction
){
    g_return_if_fail(LC_IS_CHANNEL(self));
    g_return_if_fail(reaction != NULL);

    g_signal_emit(self, channel_signals[SIGNAL_REACTION_RECEIVED], 0,
                  reaction);
}
