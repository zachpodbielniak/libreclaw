/*
 * command-gate.h - A real LcApp to hand a channel's message to, and see
 *                  which command it runs (VENTURE #707)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Included (not compiled on its own: the name does not match test-*.c)
 * by the channel tests that must assert at the command level, not just
 * on a channel flag: tests/test-matrix-channel.c (libsoup) and
 * tests/matrix/test-matrix-glib-channel.c.  A channel test produces an
 * LcInboundMessage from a real channel and hands it to gate_deliver(),
 * which emits it from a fake "matrix" channel registered in an embedded
 * LcApp.  The app's config has one shell command, "!mark", which leaves
 * a marker file; gate_marked() says whether it ran.  Every reply the
 * app sends is recorded.
 *
 * Static functions only; the includer provides <libreclaw.h> first.
 */

#ifndef LC_TEST_COMMAND_GATE_H
#define LC_TEST_COMMAND_GATE_H

#include <glib/gstdio.h>
#include <string.h>

/* ── A fake "matrix" channel that records what the app sends ──────── */

#define GATE_TYPE_CHANNEL (gate_channel_get_type())
G_DECLARE_FINAL_TYPE(GateChannel, gate_channel, GATE, CHANNEL, GObject)

struct _GateChannel
{
    GObject    parent_instance;
    GPtrArray *sent;    /* bodies the app sent, in order */
};

static void gate_channel_iface_init(LcChannelInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(GateChannel, gate_channel, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, gate_channel_iface_init))

static const gchar *
gate_get_id(LcChannel *channel)
{
    (void)channel;
    return "matrix";
}

static const gchar *
gate_get_display_name(LcChannel *channel)
{
    (void)channel;
    return "Command gate";
}

static gboolean
gate_is_connected(LcChannel *channel)
{
    (void)channel;
    return TRUE;
}

/* Connected from the start: connecting and disconnecting succeed. */
static void
gate_connect_async(
    LcChannel          *channel,
    GCancellable       *cancellable,
    GAsyncReadyCallback callback,
    gpointer            user_data
){
    GTask *task = g_task_new(channel, cancellable, callback, user_data);

    g_task_return_boolean(task, TRUE);
    g_object_unref(task);
}

static gboolean
gate_connect_finish(
    LcChannel    *channel,
    GAsyncResult *result,
    GError      **error
){
    (void)channel;
    return g_task_propagate_boolean(G_TASK(result), error);
}

static void
gate_send_message_async(
    LcChannel          *channel,
    LcOutboundMessage  *msg,
    GCancellable       *cancellable,
    GAsyncReadyCallback callback,
    gpointer            user_data
){
    GateChannel *self = GATE_CHANNEL(channel);
    GTask *task;

    g_ptr_array_add(self->sent,
                    g_strdup(lc_outbound_message_get_body(msg)));
    task = g_task_new(channel, cancellable, callback, user_data);
    g_task_return_boolean(task, TRUE);
    g_object_unref(task);
}

static gboolean
gate_send_message_finish(
    LcChannel    *channel,
    GAsyncResult *result,
    GError      **error
){
    (void)channel;
    return g_task_propagate_boolean(G_TASK(result), error);
}

static void
gate_channel_iface_init(LcChannelInterface *iface)
{
    iface->get_id              = gate_get_id;
    iface->get_display_name    = gate_get_display_name;
    iface->is_connected        = gate_is_connected;
    iface->connect_async       = gate_connect_async;
    iface->connect_finish      = gate_connect_finish;
    iface->disconnect_async    = gate_connect_async;
    iface->disconnect_finish   = gate_connect_finish;
    iface->send_message_async  = gate_send_message_async;
    iface->send_message_finish = gate_send_message_finish;
}

static void
gate_channel_finalize(GObject *object)
{
    g_ptr_array_unref(GATE_CHANNEL(object)->sent);
    G_OBJECT_CLASS(gate_channel_parent_class)->finalize(object);
}

static void
gate_channel_class_init(GateChannelClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = gate_channel_finalize;
}

static void
gate_channel_init(GateChannel *self)
{
    self->sent = g_ptr_array_new_with_free_func(g_free);
}

/* ── The app ─────────────────────────────────────────────────────── */

typedef struct {
    LcApp       *app;
    GateChannel *channel;
    gchar       *dir;      /* workspace and marker directory */
} GateFx;

/* Runs the default context for @ms. */
static void
gate_pump_for(guint ms)
{
    gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;

    while (g_get_monotonic_time() < until) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
}

static GateFx *
gate_new(void)
{
    GateFx *fx = g_new0(GateFx, 1);
    g_autofree gchar *config_path = NULL;
    g_autofree gchar *config = NULL;
    g_autoptr(GError) error = NULL;

    fx->dir = g_dir_make_tmp("lc-gate-XXXXXX", NULL);
    config_path = g_build_filename(fx->dir, "config.yaml", NULL);
    config = g_strdup_printf(
        "agent:\n"
        "  name: gate\n"
        "  workspace: %s\n"
        "ai:\n"
        "  provider: grok-build\n"
        "  model: grok-4.7\n"
        "commands:\n"
        "  - name: \"mark\"\n"
        "    description: \"Leave a mark\"\n"
        "    payload_kind: \"shell_command\"\n"
        "    command: \"touch %s/mark-$$\"\n",
        fx->dir, fx->dir);
    g_assert_true(g_file_set_contents(config_path, config, -1, NULL));

    fx->app = lc_app_new_embedded(config_path, NULL, NULL);
    g_assert_true(lc_app_start_embedded(fx->app, &error));
    g_assert_no_error(error);

    fx->channel = g_object_new(GATE_TYPE_CHANNEL, NULL);
    g_assert_true(lc_channel_manager_register(
        lc_app_get_channel_manager(fx->app), LC_CHANNEL(fx->channel)));
    return fx;
}

/* Whether "!mark" ran: a marker file in the directory. */
static gboolean
gate_marked(GateFx *fx)
{
    g_autoptr(GDir) dir = g_dir_open(fx->dir, 0, NULL);
    const gchar *name;

    g_assert_nonnull(dir);
    while ((name = g_dir_read_name(dir)) != NULL) {
        if (g_str_has_prefix(name, "mark-"))
            return TRUE;
    }
    return FALSE;
}

/*
 * Hands @msg to the app as the "matrix" channel's, waits until it has
 * replied (or 10 s), then a moment more for a shell command to land.
 * Returns how many replies it sent.
 */
static guint
gate_deliver(
    GateFx                 *fx,
    const LcInboundMessage *msg
){
    guint before = fx->channel->sent->len;
    gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

    g_signal_emit_by_name(fx->channel, "message-received", msg);
    while (fx->channel->sent->len == before &&
           g_get_monotonic_time() < deadline)
    {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    gate_pump_for(500);
    return fx->channel->sent->len - before;
}

/* The last reply the app sent, or "". */
static const gchar *
gate_last_reply(GateFx *fx)
{
    if (fx->channel->sent->len == 0)
        return "";
    return g_ptr_array_index(fx->channel->sent, fx->channel->sent->len - 1);
}

static void
gate_free(GateFx *fx)
{
    g_autoptr(GDir) dir = NULL;
    const gchar *name;

    lc_channel_manager_unregister(lc_app_get_channel_manager(fx->app),
                                  "matrix");
    lc_app_stop_embedded(fx->app);
    g_clear_object(&fx->app);
    g_clear_object(&fx->channel);

    dir = g_dir_open(fx->dir, 0, NULL);
    while (dir != NULL && (name = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);

        if (!g_file_test(path, G_FILE_TEST_IS_DIR))
            g_unlink(path);
    }
    g_free(fx->dir);
    g_free(fx);
}

#endif /* LC_TEST_COMMAND_GATE_H */
