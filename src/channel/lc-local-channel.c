/*
 * lc-local-channel.c - Local stdin/stdout channel implementation
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>
#include <stdio.h>

/* ── Spinner ──────────────────────────────────────────────── */

typedef struct {
    gint      stop;   /* atomic flag: non-zero = stop */
    GThread  *thread;
} LocalSpinner;

static gpointer
spinner_thread_func(gpointer user_data)
{
    LocalSpinner      *sp     = (LocalSpinner *)user_data;
    static const char *frames[] = {
        "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"
    };
    int i = 0;

    while (!g_atomic_int_get(&sp->stop)) {
        fprintf(stderr, "\r\033[2m…\033[0m %s ",
                frames[i % G_N_ELEMENTS(frames)]);
        fflush(stderr);
        g_usleep(80000); /* 80 ms per frame */
        i++;
    }

    /* Erase the spinner line */
    fprintf(stderr, "\r\033[K");
    fflush(stderr);
    return NULL;
}

static LocalSpinner *
spinner_start(void)
{
    LocalSpinner *sp = g_new0(LocalSpinner, 1);
    g_atomic_int_set(&sp->stop, 0);
    sp->thread = g_thread_new("local-spinner", spinner_thread_func, sp);
    return sp;
}

static void
spinner_stop(LocalSpinner *sp)
{
    if (sp == NULL)
        return;
    g_atomic_int_set(&sp->stop, 1);
    g_thread_join(sp->thread); /* waits for thread to erase its line */
    g_free(sp);
}

static void lc_local_channel_iface_init(LcChannelInterface *iface);

struct _LcLocalChannel
{
    GObject            parent_instance;
    gchar             *prompt;
    GDataInputStream  *stdin_stream;
    GOutputStream     *stdout_stream;
    gboolean           connected;
    LocalSpinner      *spinner;     /* active spinner, if any */
};

G_DEFINE_FINAL_TYPE_WITH_CODE(
    LcLocalChannel, lc_local_channel, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, lc_local_channel_iface_init))

/* ========================================================================= */
/* Forward declarations                                                      */
/* ========================================================================= */

static void read_next_line(LcLocalChannel *self);

/* ========================================================================= */
/* LcChannel interface methods                                               */
/* ========================================================================= */

static const gchar *
lc_local_channel_get_id(LcChannel *channel)
{
    (void)channel;
    return "local";
}

static const gchar *
lc_local_channel_get_display_name(LcChannel *channel)
{
    (void)channel;
    return "Local CLI";
}

static gboolean
lc_local_channel_is_connected(LcChannel *channel)
{
    LcLocalChannel *self = LC_LOCAL_CHANNEL(channel);

    return self->connected;
}

/* ========================================================================= */
/* Readline loop                                                             */
/* ========================================================================= */

/**
 * on_prompt_written:
 *
 * Callback after the prompt string has been written to stdout.
 * We ignore errors here and proceed to read the next line regardless.
 */
static void
on_prompt_written(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    LcLocalChannel *self = LC_LOCAL_CHANNEL(user_data);
    GError *error = NULL;

    (void)g_output_stream_write_all_finish(G_OUTPUT_STREAM(source),
                                           res, NULL, &error);
    if (error != NULL) {
        g_warning("local-channel: failed to write prompt: %s", error->message);
        g_error_free(error);
    }

    /* Continue reading regardless of prompt write failure */
    read_next_line(self);
}

/**
 * on_line_read:
 *
 * Callback for g_data_input_stream_read_line_async(). Processes the
 * line, creates an #LcInboundMessage, emits the "message-received"
 * signal, then writes the prompt and chains back into the read loop.
 */
static void
on_line_read(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    LcLocalChannel *self = LC_LOCAL_CHANNEL(user_data);
    GError *error = NULL;
    gchar *line;
    gsize length;
    LcInboundMessage *msg;

    line = g_data_input_stream_read_line_finish(
        G_DATA_INPUT_STREAM(source), res, &length, &error);

    if (error != NULL) {
        g_warning("local-channel: read error: %s", error->message);
        g_signal_emit_by_name(LC_CHANNEL(self), "error", error);
        g_error_free(error);
        return;
    }

    /* NULL means EOF -- the input stream has been closed */
    if (line == NULL) {
        g_info("Local channel: EOF on stdin, disconnecting");
        self->connected = FALSE;
        g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", FALSE);
        return;
    }

    /* Skip empty lines */
    if (length == 0 || g_strcmp0(line, "") == 0) {
        g_free(line);

        /* Write prompt again and continue reading */
        if (self->prompt != NULL && self->stdout_stream != NULL) {
            g_output_stream_write_all_async(
                self->stdout_stream,
                self->prompt, strlen(self->prompt),
                G_PRIORITY_DEFAULT, NULL,
                on_prompt_written, self);
        } else {
            read_next_line(self);
        }
        return;
    }

    /* Build the inbound message */
    msg = lc_inbound_message_new(
        "local",        /* channel_id */
        "local-user",   /* sender_id */
        "Local User",   /* sender_name */
        "local",        /* room_id */
        NULL,           /* thread_id */
        line,           /* body */
        0               /* timestamp -- use current time */
    );

    g_signal_emit_by_name(LC_CHANNEL(self), "message-received", msg);

    lc_inbound_message_free(msg);
    g_free(line);

    /*
     * Security/correctness: start the spinner and return here.  The read
     * loop is intentionally NOT resumed at this point.  Resuming here
     * would allow a second user input to arrive while the AI is still
     * processing the first, interleaving messages and corrupting session
     * state.
     *
     * The read loop re-enters via on_message_written() once the AI
     * response has been written to stdout (see send_message_async below).
     * The dead code block that previously followed this return has been
     * removed to prevent future maintainers from accidentally un-deferring
     * the read loop and re-introducing the race condition.
     */
    self->spinner = spinner_start();
}

/**
 * read_next_line:
 * @self: the local channel
 *
 * Initiates an asynchronous readline from stdin. The callback
 * on_line_read() processes the result and chains back into this
 * function for continuous reading.
 */
static void
read_next_line(LcLocalChannel *self)
{
    if (!self->connected || self->stdin_stream == NULL)
        return;

    g_data_input_stream_read_line_async(
        self->stdin_stream,
        G_PRIORITY_DEFAULT,
        NULL,
        on_line_read,
        self);
}

/* ========================================================================= */
/* connect_async / connect_finish                                            */
/* ========================================================================= */

static void
lc_local_channel_connect_async(
    LcChannel          *channel,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    LcLocalChannel *self = LC_LOCAL_CHANNEL(channel);
    g_autoptr(GTask) task = NULL;
    GInputStream *raw_stdin;

    (void)cancellable;

    task = g_task_new(self, NULL, cb, data);
    g_task_set_source_tag(task, lc_local_channel_connect_async);

    /* Open stdin: fd 0, non-close-on-destroy */
    raw_stdin = g_unix_input_stream_new(0, FALSE);
    self->stdin_stream = g_data_input_stream_new(raw_stdin);
    g_object_unref(raw_stdin);

    /* Open stdout: fd 1, non-close-on-destroy */
    self->stdout_stream = (GOutputStream *)g_unix_output_stream_new(1, FALSE);

    self->connected = TRUE;
    g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", TRUE);

    g_info("Local channel connected (stdin/stdout)");

    g_task_return_boolean(task, TRUE);

    /* Write initial prompt, then start the read loop */
    if (self->prompt != NULL) {
        g_output_stream_write_all_async(
            self->stdout_stream,
            self->prompt, strlen(self->prompt),
            G_PRIORITY_DEFAULT, NULL,
            on_prompt_written, self);
    } else {
        read_next_line(self);
    }
}

static gboolean
lc_local_channel_connect_finish(
    LcChannel    *channel,
    GAsyncResult *res,
    GError      **err
){
    (void)channel;
    return g_task_propagate_boolean(G_TASK(res), err);
}

/* ========================================================================= */
/* disconnect_async / disconnect_finish                                      */
/* ========================================================================= */

static void
lc_local_channel_disconnect_async(
    LcChannel          *channel,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    LcLocalChannel *self = LC_LOCAL_CHANNEL(channel);
    g_autoptr(GTask) task = NULL;

    (void)cancellable;

    task = g_task_new(self, NULL, cb, data);
    g_task_set_source_tag(task, lc_local_channel_disconnect_async);

    /* Close streams */
    g_clear_object(&self->stdin_stream);
    g_clear_object(&self->stdout_stream);

    self->connected = FALSE;
    g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", FALSE);

    g_info("Local channel disconnected");

    g_task_return_boolean(task, TRUE);
}

static gboolean
lc_local_channel_disconnect_finish(
    LcChannel    *channel,
    GAsyncResult *res,
    GError      **err
){
    (void)channel;
    return g_task_propagate_boolean(G_TASK(res), err);
}

/* ========================================================================= */
/* send_message_async / send_message_finish                                  */
/* ========================================================================= */

static void
on_message_written(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    GTask          *task = G_TASK(user_data);
    LcLocalChannel *self = LC_LOCAL_CHANNEL(g_task_get_source_object(task));
    GError         *error = NULL;

    g_output_stream_write_all_finish(G_OUTPUT_STREAM(source),
                                     res, NULL, &error);
    if (error != NULL) {
        g_task_return_error(task, error);
    } else {
        g_task_return_boolean(task, TRUE);
    }

    g_object_unref(task);

    /* After sending the response, show prompt and read next input */
    if (self->prompt != NULL && self->stdout_stream != NULL) {
        g_output_stream_write_all_async(
            self->stdout_stream,
            self->prompt, strlen(self->prompt),
            G_PRIORITY_DEFAULT, NULL,
            on_prompt_written, self);
    } else {
        read_next_line(self);
    }
}

static void
lc_local_channel_send_message_async(
    LcChannel          *channel,
    LcOutboundMessage  *msg,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    LcLocalChannel *self = LC_LOCAL_CHANNEL(channel);
    GTask *task;
    const gchar *body;
    gchar *output;

    (void)cancellable;

    task = g_task_new(self, NULL, cb, data);
    g_task_set_source_tag(task, lc_local_channel_send_message_async);

    /* Stop spinner before writing the response */
    if (self->spinner != NULL) {
        spinner_stop(self->spinner);
        self->spinner = NULL;
    }

    if (self->stdout_stream == NULL || !self->connected) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                "Local channel is not connected");
        g_object_unref(task);
        return;
    }

    body = lc_outbound_message_get_body(msg);
    output = g_strdup_printf("%s\n", body);

    g_output_stream_write_all_async(
        self->stdout_stream,
        output, strlen(output),
        G_PRIORITY_DEFAULT, NULL,
        on_message_written, task);

    g_free(output);
}

static gboolean
lc_local_channel_send_message_finish(
    LcChannel    *channel,
    GAsyncResult *res,
    GError      **err
){
    (void)channel;
    return g_task_propagate_boolean(G_TASK(res), err);
}

/* ========================================================================= */
/* Interface init                                                            */
/* ========================================================================= */

static void
lc_local_channel_iface_init(LcChannelInterface *iface)
{
    iface->get_id              = lc_local_channel_get_id;
    iface->get_display_name    = lc_local_channel_get_display_name;
    iface->is_connected        = lc_local_channel_is_connected;
    iface->connect_async       = lc_local_channel_connect_async;
    iface->connect_finish      = lc_local_channel_connect_finish;
    iface->disconnect_async    = lc_local_channel_disconnect_async;
    iface->disconnect_finish   = lc_local_channel_disconnect_finish;
    iface->send_message_async  = lc_local_channel_send_message_async;
    iface->send_message_finish = lc_local_channel_send_message_finish;
}

/* ========================================================================= */
/* GObject lifecycle                                                         */
/* ========================================================================= */

static void
lc_local_channel_dispose(GObject *object)
{
    LcLocalChannel *self = LC_LOCAL_CHANNEL(object);

    g_clear_object(&self->stdin_stream);
    g_clear_object(&self->stdout_stream);

    G_OBJECT_CLASS(lc_local_channel_parent_class)->dispose(object);
}

static void
lc_local_channel_finalize(GObject *object)
{
    LcLocalChannel *self = LC_LOCAL_CHANNEL(object);

    g_free(self->prompt);

    G_OBJECT_CLASS(lc_local_channel_parent_class)->finalize(object);
}

static void
lc_local_channel_class_init(LcLocalChannelClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose  = lc_local_channel_dispose;
    object_class->finalize = lc_local_channel_finalize;
}

static void
lc_local_channel_init(LcLocalChannel *self)
{
    self->prompt       = g_strdup("> ");
    self->stdin_stream = NULL;
    self->stdout_stream = NULL;
    self->connected    = FALSE;
}

/* ========================================================================= */
/* Public API                                                                */
/* ========================================================================= */

/**
 * lc_local_channel_new:
 *
 * Creates a new local channel that reads from stdin and writes to stdout.
 *
 * Returns: (transfer full): a new #LcLocalChannel
 */
LcLocalChannel *
lc_local_channel_new(void)
{
    return (LcLocalChannel *)g_object_new(LC_TYPE_LOCAL_CHANNEL, NULL);
}

/**
 * lc_local_channel_set_prompt:
 * @self: an #LcLocalChannel
 * @prompt: (nullable): the prompt string to display before reading input
 *
 * Sets the prompt string displayed to the user before each input line.
 * If @prompt is %NULL, no prompt is displayed.
 */
void
lc_local_channel_set_prompt(
    LcLocalChannel *self,
    const gchar    *prompt
){
    g_return_if_fail(LC_IS_LOCAL_CHANNEL(self));

    g_free(self->prompt);
    self->prompt = g_strdup(prompt);
}

/**
 * lc_local_channel_get_prompt:
 * @self: an #LcLocalChannel
 *
 * Retrieves the current prompt string.
 *
 * Returns: (transfer none) (nullable): the current prompt string
 */
const gchar *
lc_local_channel_get_prompt(LcLocalChannel *self)
{
    g_return_val_if_fail(LC_IS_LOCAL_CHANNEL(self), NULL);

    return self->prompt;
}
