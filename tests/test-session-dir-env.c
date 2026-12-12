/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session-dir-env.c - A turn's CLI sees its room's own directory
 *
 * clawtilla's VENTURE #213: the daemon names a directory for each room on
 * the chat.message_in frame (`session_dir`), and the turn that message
 * starts runs its CLI with CLAWT_SESSION_DIR set to it.  End to end, from
 * the frame on the clawtilla link to the environment of the CLI the
 * session spawns:
 *
 *   - a frame carrying session_dir gives the CLI CLAWT_SESSION_DIR;
 *   - the next turn, from a frame without the member, does not inherit
 *     it -- nothing leaks between turns or rooms;
 *   - a frame without the member, as an older daemon sends, behaves as
 *     it always did;
 *   - a session_dir that is not an absolute single-line path is ignored,
 *     with one warning.
 *
 * Only API that existed before the feature is used, so the test builds
 * against a libreclaw without it -- and fails there.
 */

#include "libreclaw.h"

#include <ai-glib.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <string.h>

#define FAKE_CLAUDE                                                            \
    "#!/bin/sh\n"                                                              \
    "cat > /dev/null\n"                                                        \
    "said=\"dir=${CLAWT_SESSION_DIR-unset}\"\n"                                \
    "echo \"{\\\"type\\\":\\\"system\\\",\\\"subtype\\\":\\\"init\\\",\\\"session_id\\\":\\\"s-$$\\\"}\"\n" \
    "echo \"{\\\"type\\\":\\\"assistant\\\",\\\"message\\\":{\\\"content\\\":[{\\\"type\\\":\\\"text\\\",\\\"text\\\":\\\"$said\\\"}]}}\"\n" \
    "echo \"{\\\"type\\\":\\\"result\\\",\\\"subtype\\\":\\\"success\\\",\\\"result\\\":\\\"$said\\\",\\\"session_id\\\":\\\"s-$$\\\",\\\"usage\\\":{\\\"input_tokens\\\":1,\\\"output_tokens\\\":1}}\"\n"

typedef struct {
    gchar              *dir;
    gchar              *socket_path;
    gchar              *cli;
    gchar              *old_cli;
    GSocketService     *service;
    GSocketConnection  *accepted;
    LcClawtillaChannel *channel;
    LcSessionManager   *mgr;
    LcSession          *session;
    LcInboundMessage   *received;
} Fixture;

static gboolean
on_incoming(GSocketService    *service,
            GSocketConnection *connection,
            GObject           *source,
            gpointer           user_data)
{
    Fixture *fx = user_data;

    (void)service;
    (void)source;

    fx->accepted = g_object_ref(connection);
    return TRUE;
}

static void
on_message_received(LcChannel *channel, LcInboundMessage *message,
                    gpointer user_data)
{
    Fixture *fx = user_data;

    (void)channel;
    g_clear_pointer(&fx->received, lc_inbound_message_free);
    fx->received = lc_inbound_message_copy(message);
}

static gboolean
pump_until(gboolean (*predicate)(gpointer), gpointer data, gint64 within_us)
{
    gint64 until = g_get_monotonic_time() + within_us;

    while (!predicate(data) && g_get_monotonic_time() < until) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    return predicate(data);
}

/* Accepted, and the hello waiting: the channel's async connect is done. */
static gboolean
have_connection(gpointer data)
{
    Fixture *fx = data;

    return fx->accepted != NULL &&
           g_socket_condition_check(
               g_socket_connection_get_socket(fx->accepted), G_IO_IN) != 0;
}

static gboolean
have_message(gpointer data)
{
    return ((Fixture *)data)->received != NULL;
}

static void
fixture_setup(Fixture *fx, gconstpointer data)
{
    g_autoptr(GSocketAddress) address = NULL;
    g_autoptr(GError) error = NULL;

    (void)data;

    memset(fx, 0, sizeof(*fx));
    fx->dir = g_dir_make_tmp("lc-session-dir-XXXXXX", &error);
    g_assert_no_error(error);

    /* The daemon's end of the link. */
    fx->socket_path = g_build_filename(fx->dir, "agents.sock", NULL);
    fx->service = g_socket_service_new();
    address = g_unix_socket_address_new(fx->socket_path);
    g_socket_listener_add_address(G_SOCKET_LISTENER(fx->service), address,
                                  G_SOCKET_TYPE_STREAM,
                                  G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL,
                                  &error);
    g_assert_no_error(error);
    g_signal_connect(fx->service, "incoming", G_CALLBACK(on_incoming), fx);
    g_socket_service_start(fx->service);

    /* A CLI that says what CLAWT_SESSION_DIR it was started with. */
    fx->cli = g_build_filename(fx->dir, "claude", NULL);
    g_assert_true(g_file_set_contents(fx->cli, FAKE_CLAUDE, -1, NULL));
    g_assert_cmpint(g_chmod(fx->cli, 0700), ==, 0);
    fx->old_cli = g_strdup(g_getenv("CLAUDE_CODE_PATH"));
    g_setenv("CLAUDE_CODE_PATH", fx->cli, TRUE);

    /* The variable may only come from the frame, never this process. */
    g_unsetenv("CLAWT_SESSION_DIR");

    fx->channel = lc_clawtilla_channel_new(fx->socket_path, "chief");
    g_signal_connect(fx->channel, "message-received",
                     G_CALLBACK(on_message_received), fx);
    lc_channel_connect_async(LC_CHANNEL(fx->channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, fx, 2 * G_USEC_PER_SEC));

    fx->mgr = lc_session_manager_new(10, -1, "sonnet", "sys", fx->dir);
    fx->session = lc_session_manager_get_or_create(fx->mgr, "clawtilla:agent");
    g_assert_nonnull(fx->session);
}

static void
fixture_teardown(Fixture *fx, gconstpointer data)
{
    g_autoptr(GDir) handle = NULL;
    const gchar *name;

    (void)data;

    g_clear_pointer(&fx->received, lc_inbound_message_free);
    g_clear_object(&fx->mgr);
    g_clear_object(&fx->channel);
    g_clear_object(&fx->accepted);
    if (fx->service != NULL) {
        g_socket_service_stop(fx->service);
        g_clear_object(&fx->service);
    }

    handle = g_dir_open(fx->dir, 0, NULL);
    while (handle != NULL && (name = g_dir_read_name(handle)) != NULL) {
        g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);

        g_unlink(path);
    }
    g_rmdir(fx->dir);

    if (fx->old_cli != NULL)
        g_setenv("CLAUDE_CODE_PATH", fx->old_cli, TRUE);
    else
        g_unsetenv("CLAUDE_CODE_PATH");

    g_free(fx->old_cli);
    g_free(fx->cli);
    g_free(fx->socket_path);
    g_free(fx->dir);
}

/* Sends one chat.message_in; returns the message the channel made of it. */
static LcInboundMessage *
deliver(Fixture *fx, const gchar *room, const gchar *session_dir_json)
{
    GOutputStream *out = g_io_stream_get_output_stream(
        G_IO_STREAM(fx->accepted));
    g_autofree gchar *frame = NULL;
    g_autoptr(GError) error = NULL;

    frame = g_strdup_printf(
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"%s\",\"sender\":\"operator\",%s"
        "\"body\":\"go on\"}}\n",
        room, session_dir_json != NULL ? session_dir_json : "");

    g_clear_pointer(&fx->received, lc_inbound_message_free);
    g_assert_true(g_output_stream_write_all(out, frame, strlen(frame), NULL,
                                            NULL, &error));
    g_assert_no_error(error);
    g_assert_true(pump_until(have_message, fx, 2 * G_USEC_PER_SEC));

    return g_steal_pointer(&fx->received);
}

typedef struct {
    gboolean           done;
    LcOutboundMessage *out;
    GError            *error;
} Turn;

static void
on_turn_finish(GObject *source, GAsyncResult *result, gpointer data)
{
    Turn *turn = data;

    turn->out = lc_session_process_message_finish(LC_SESSION(source), result,
                                                  &turn->error);
    turn->done = TRUE;
}

static gboolean
turn_done(gpointer data)
{
    return ((Turn *)data)->done;
}

/* Runs @msg as a turn; returns what the CLI said. */
static gchar *
run_turn(Fixture *fx, LcInboundMessage *msg)
{
    Turn turn = { 0 };
    gchar *said;

    lc_session_process_message_async(fx->session, msg, NULL, on_turn_finish,
                                     &turn);
    g_assert_true(pump_until(turn_done, &turn, 15 * G_USEC_PER_SEC));
    g_assert_no_error(turn.error);

    said = g_strdup(lc_outbound_message_get_body(turn.out));
    lc_outbound_message_free(turn.out);

    return said;
}

static gchar *
frame_turn(Fixture *fx, const gchar *room, const gchar *session_dir_json)
{
    LcInboundMessage *msg = deliver(fx, room, session_dir_json);
    gchar *said = run_turn(fx, msg);

    lc_inbound_message_free(msg);
    return said;
}

static void
test_frame_sets_and_clears(Fixture *fx, gconstpointer data)
{
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    g_autofree gchar *third = NULL;
    g_autofree gchar *fourth = NULL;

    (void)data;

    /* Named on the frame: the CLI has it. */
    first = frame_turn(fx, "task:task-01a",
        "\"session_dir\":\"/w/session-scratch/task%3Atask-01a\",");
    g_assert_cmpstr(first, ==, "dir=/w/session-scratch/task%3Atask-01a");

    /* The next turn, from an older daemon's frame: not inherited. */
    second = frame_turn(fx, "dm:chief:operator", NULL);
    g_assert_cmpstr(second, ==, "dir=unset");

    /* Another room in the same session: its own, never the first's. */
    third = frame_turn(fx, "trigger:forge",
        "\"session_dir\":\"/w/session-scratch/trigger%3Aforge\",");
    g_assert_cmpstr(third, ==, "dir=/w/session-scratch/trigger%3Aforge");

    /* Empty is none. */
    fourth = frame_turn(fx, "dm:chief:operator", "\"session_dir\":\"\",");
    g_assert_cmpstr(fourth, ==, "dir=unset");
}

static void
test_bad_path_is_ignored(Fixture *fx, gconstpointer data)
{
    g_autofree gchar *relative = NULL;
    g_autofree gchar *two_lines = NULL;
    LcInboundMessage *msg;

    (void)data;

    /* Relative: not a path the daemon makes.  Ignored, said once. */
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*session_dir*not an absolute*");
    msg = deliver(fx, "task:task-01b",
                  "\"session_dir\":\"session-scratch/task%3Ab\",");
    g_test_assert_expected_messages();
    relative = run_turn(fx, msg);
    lc_inbound_message_free(msg);
    g_assert_cmpstr(relative, ==, "dir=unset");

    /* Two lines: would forge a second variable in a shell's eyes. */
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*session_dir*not an absolute*");
    msg = deliver(fx, "task:task-01c",
                  "\"session_dir\":\"/w/a\\nX=1\",");
    g_test_assert_expected_messages();
    two_lines = run_turn(fx, msg);
    lc_inbound_message_free(msg);
    g_assert_cmpstr(two_lines, ==, "dir=unset");
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    g_test_add("/session-dir-env/frame-sets-and-clears", Fixture, NULL,
               fixture_setup, test_frame_sets_and_clears, fixture_teardown);
    g_test_add("/session-dir-env/bad-path-is-ignored", Fixture, NULL,
               fixture_setup, test_bad_path_is_ignored, fixture_teardown);

    return g_test_run();
}
