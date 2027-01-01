/*
 * test-clawtilla-channel.c - The channel that joins a clawtilla fleet
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * The channel dials out to a unix socket and speaks bridge-protocol frames
 * one per line, so these tests stand up a socket, accept one connection and
 * check what actually crosses it.  Anything less would only be testing that
 * the object can be constructed.
 */

#include "libreclaw.h"
#include "channel/lc-clawtilla-channel-private.h"
#include "session/lc-session-manager-private.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <sqlite3.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct {
    GSocketService    *service;
    gchar             *socket_path;
    gchar             *dir;
    GSocketConnection *accepted;
    GDataInputStream  *input;
    GMainLoop         *loop;
} Fixture;

static gboolean
on_incoming(GSocketService    *service,
            GSocketConnection *connection,
            GObject           *source,
            gpointer           user_data)
{
    Fixture *fixture = user_data;

    (void)service;
    (void)source;

    fixture->accepted = g_object_ref(connection);
    fixture->input = g_data_input_stream_new(
        g_io_stream_get_input_stream(G_IO_STREAM(connection)));
    g_data_input_stream_set_newline_type(fixture->input,
                                         G_DATA_STREAM_NEWLINE_TYPE_LF);

    if (fixture->loop != NULL && g_main_loop_is_running(fixture->loop))
        g_main_loop_quit(fixture->loop);

    return TRUE;
}

static void
fixture_setup(Fixture *fixture)
{
    g_autoptr(GSocketAddress) address = NULL;
    g_autoptr(GError) error = NULL;

    fixture->dir = g_dir_make_tmp("lc-clawt-XXXXXX", NULL);
    fixture->socket_path = g_build_filename(fixture->dir, "agents.sock", NULL);

    fixture->service = g_socket_service_new();
    address = g_unix_socket_address_new(fixture->socket_path);

    g_socket_listener_add_address(G_SOCKET_LISTENER(fixture->service),
                                  address, G_SOCKET_TYPE_STREAM,
                                  G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL,
                                  &error);
    g_assert_no_error(error);

    g_signal_connect(fixture->service, "incoming",
                     G_CALLBACK(on_incoming), fixture);
    g_socket_service_start(fixture->service);
}

static void
fixture_teardown(Fixture *fixture)
{
    g_clear_object(&fixture->input);
    g_clear_object(&fixture->accepted);

    if (fixture->service != NULL) {
        g_socket_service_stop(fixture->service);
        g_clear_object(&fixture->service);
    }

    if (fixture->socket_path != NULL)
        g_unlink(fixture->socket_path);
    if (fixture->dir != NULL)
        g_rmdir(fixture->dir);

    g_clear_pointer(&fixture->socket_path, g_free);
    g_clear_pointer(&fixture->dir, g_free);
    g_clear_pointer(&fixture->loop, g_main_loop_unref);
}

/* Pumps the main loop until @predicate holds or the budget runs out, so a
 * broken channel fails as a test rather than hanging the suite. */
static gboolean
pump_until(gboolean (*predicate)(gpointer), gpointer data, guint max_ms)
{
    guint waited = 0;

    while (!predicate(data) && waited < max_ms) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
        waited++;
    }

    return predicate(data);
}

/*
 * The channel's connect is asynchronous (VENTURE #340), and the daemon's
 * accept and the channel's connect completion race on the one main loop.
 * The hello is the first thing the channel sends once it is up, so
 * "accepted, and something to read" is "the channel is up": a test may
 * then read the hello without blocking on a channel that has not sent it.
 */
static gboolean
have_connection(gpointer data)
{
    Fixture *fixture = data;

    return fixture->accepted != NULL &&
           g_socket_condition_check(
               g_socket_connection_get_socket(fixture->accepted),
               G_IO_IN) != 0;
}

static JsonObject *
read_frame(Fixture *fixture, gchar **out_kind)
{
    g_autofree gchar *line = NULL;
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(GError) error = NULL;
    JsonObject *envelope;
    gsize length = 0;

    line = g_data_input_stream_read_line(fixture->input, &length, NULL, &error);
    g_assert_no_error(error);
    g_assert_nonnull(line);

    parser = json_parser_new();
    g_assert_true(json_parser_load_from_data(parser, line, (gssize)length,
                                             &error));

    envelope = json_node_get_object(json_parser_get_root(parser));
    g_assert_nonnull(envelope);

    if (out_kind != NULL)
        *out_kind = g_strdup(json_object_get_string_member(envelope, "kind"));

    return json_object_ref(envelope);
}

static void
write_frame(Fixture *fixture, const gchar *json)
{
    GOutputStream *out =
        g_io_stream_get_output_stream(G_IO_STREAM(fixture->accepted));
    g_autoptr(GError) error = NULL;

    g_assert_true(g_output_stream_write_all(out, json, strlen(json), NULL,
                                            NULL, &error));
    g_assert_true(g_output_stream_write_all(out, "\n", 1, NULL, NULL, &error));
    g_assert_no_error(error);
}

/* The channel identifies itself as "clawtilla" so routing and per-channel
 * config find it under that name. */
static void
test_identity(void)
{
    g_autoptr(LcClawtillaChannel) channel =
        lc_clawtilla_channel_new("/tmp/nowhere.sock", "chief");

    g_assert_cmpstr(lc_channel_get_id(LC_CHANNEL(channel)), ==, "clawtilla");
    g_assert_cmpstr(lc_clawtilla_channel_get_agent_id(channel), ==, "chief");
    g_assert_false(lc_channel_is_connected(LC_CHANNEL(channel)));
    g_assert_true(LC_IS_CHANNEL(channel));
}

/* Connecting sends a hello naming the agent, so the daemon can bind the
 * connection to one before any chat flows. */
static void
test_hello_names_the_agent(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) envelope = NULL;
    g_autofree gchar *kind = NULL;
    JsonObject *payload;

    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_set_agent_name(channel, "Chief of Staff");
    lc_clawtilla_channel_set_token(channel, "s3cret");

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));

    envelope = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "control.hello");

    payload = json_object_get_object_member(envelope, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "agent_id"),
                    ==, "chief");
    g_assert_cmpstr(json_object_get_string_member(payload, "agent_name"),
                    ==, "Chief of Staff");
    g_assert_cmpstr(json_object_get_string_member(payload, "token"),
                    ==, "s3cret");
    g_assert_cmpint(json_object_get_int_member(payload, "protocol"),
                    ==, LC_BRIDGE_PROTOCOL_VERSION);

    /* It says it answers steer requests, so a daemon may send one. */
    {
        JsonArray *features = json_object_get_array_member(payload,
                                                           "features");

        g_assert_nonnull(features);
        g_assert_cmpuint(json_array_get_length(features), >=, 1);
        g_assert_cmpstr(json_array_get_string_element(features, 0), ==,
                        "steer");

        /*
         * And that it takes an explicit session_key and answers
         * chat.session_drop (Since 0.30.18): a daemon sends neither to an
         * agent that does not say so, since an older one would route the
         * message into its main session and never answer the drop.
         */
        {
            gboolean has_key = FALSE;
            gboolean has_drop = FALSE;
            gboolean has_fork = FALSE;
            guint i;

            for (i = 0; i < json_array_get_length(features); i++) {
                const gchar *f = json_array_get_string_element(features, i);

                has_key  = has_key  || g_strcmp0(f, "session_key") == 0;
                has_drop = has_drop || g_strcmp0(f, "session_drop") == 0;
                has_fork = has_fork || g_strcmp0(f, "session_fork") == 0;
            }
            g_assert_true(has_key);
            g_assert_true(has_drop);

            /*
             * And chat.session_fork (Since 0.31.0): without the feature a
             * daemon must replay the transcript instead, since an older
             * agent would never answer the request.
             */
            g_assert_true(has_fork);
        }

        /* And chat.reaction both ways (Since 0.32.0). */
        {
            gboolean has_reactions = FALSE;
            guint i;

            for (i = 0; i < json_array_get_length(features); i++)
                has_reactions = has_reactions ||
                    g_strcmp0(json_array_get_string_element(features, i),
                              "reactions") == 0;
            g_assert_true(has_reactions);
        }

        /* What a call needs (Since 0.49.0): each is only sent to an agent
         * that says it. */
        {
            const gchar * const wanted[] = {
                "reply_deltas", "turn_cancel", "effort", "images",
                "keep_process"
            };
            guint i;
            guint j;

            for (i = 0; i < G_N_ELEMENTS(wanted); i++) {
                gboolean found = FALSE;

                for (j = 0; j < json_array_get_length(features); j++)
                    found = found ||
                        g_strcmp0(json_array_get_string_element(features, j),
                                  wanted[i]) == 0;
                g_assert_true(found);
            }
        }

        {
            gboolean has_task_scope = FALSE;
            guint i;

            for (i = 0; i < json_array_get_length(features); i++)
                has_task_scope = has_task_scope ||
                    g_strcmp0(json_array_get_string_element(features, i),
                              "task_scope") == 0;
            g_assert_true(has_task_scope);
        }
    }

    fixture_teardown(&fixture);
}

typedef struct {
    Fixture           *fixture;
    LcInboundMessage  *received;
} InboundCapture;

static void
on_message_received(LcChannel *channel, LcInboundMessage *message,
                    gpointer user_data)
{
    InboundCapture *capture = user_data;

    (void)channel;
    capture->received = lc_inbound_message_copy(message);
}

static gboolean
have_message(gpointer data)
{
    return ((InboundCapture *)data)->received != NULL;
}

/*
 * A chat.message_in frame must surface as an ordinary inbound message.
 * That is the whole point of being a channel rather than a side door:
 * routing, sessions and hooks then treat it exactly as they treat Matrix.
 */
static void
test_inbound_chat_becomes_a_message(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    InboundCapture capture = { 0 };

    fixture_setup(&fixture);
    capture.fixture = &fixture;

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    g_signal_connect(channel, "message-received",
                     G_CALLBACK(on_message_received), &capture);

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"standup\",\"sender\":\"researcher\","
        "\"sender_name\":\"Researcher\",\"body\":\"the commits are summarised\""
        "}}");

    g_assert_true(pump_until(have_message, &capture, 2000));

    g_assert_cmpstr(lc_inbound_message_get_body(capture.received),
                    ==, "the commits are summarised");
    g_assert_cmpstr(lc_inbound_message_get_room_id(capture.received),
                    ==, "standup");
    g_assert_cmpstr(lc_inbound_message_get_sender_id(capture.received),
                    ==, "researcher");
    g_assert_cmpstr(lc_inbound_message_get_channel_id(capture.received),
                    ==, "clawtilla");

    lc_inbound_message_free(capture.received);
    fixture_teardown(&fixture);
}

/*
 * A frame naming the conversation carries it through to the message.
 *
 * The daemon stamps session_peer on system notices so the router keys
 * them into the conversation they are about rather than allocating a
 * fresh session per (room, system) pair.  The channel is the only
 * thing between the frame and the router, so a member it drops here is
 * a fix that tests green at both ends and reaches nobody.
 */
static void
test_inbound_session_peer_reaches_the_message(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    InboundCapture capture = { 0 };

    fixture_setup(&fixture);
    capture.fixture = &fixture;

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    g_signal_connect(channel, "message-received",
                     G_CALLBACK(on_message_received), &capture);

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"dm:chief:user\",\"sender\":\"clawtilla\","
        "\"session_peer\":\"user\","
        "\"body\":\"[clawtilla] Task task-1 is finished.\""
        "}}");

    g_assert_true(pump_until(have_message, &capture, 2000));

    g_assert_cmpstr(lc_inbound_message_get_sender_id(capture.received),
                    ==, "clawtilla");
    g_assert_cmpstr(lc_inbound_message_get_session_peer(capture.received),
                    ==, "user");

    lc_inbound_message_free(capture.received);
    fixture_teardown(&fixture);
}

/*
 * A frame for another channel's conversation is built as that channel's
 * message (Since 0.30.4).
 *
 * The daemon hands back the answer to something an agent asked while it
 * was answering on Matrix, and the turn has to run in that Matrix
 * session: the app runs a message on the channel it names, so the name
 * has to survive the link.  It carries the peer the session is keyed
 * on, never steers (another channel answers no steer request), and
 * never honours an override, since what it quotes is a peer's text.
 */
static void
test_inbound_for_another_channel(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    InboundCapture capture = { 0 };

    fixture_setup(&fixture);
    capture.fixture = &fixture;

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    g_signal_connect(channel, "message-received",
                     G_CALLBACK(on_message_received), &capture);

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"channel\":\"matrix\",\"room_id\":\"!ops:example.org\","
        "\"sender\":\"clawtilla\",\"session_peer\":\"@zach:example.org\","
        "\"message_id\":\"m-1\",\"steer\":true,"
        "\"body\":\"[clawtilla] 'worker' has answered.\""
        "}}");

    g_assert_true(pump_until(have_message, &capture, 2000));

    g_assert_cmpstr(lc_inbound_message_get_channel_id(capture.received),
                    ==, "matrix");
    g_assert_cmpstr(lc_inbound_message_get_room_id(capture.received),
                    ==, "!ops:example.org");
    g_assert_cmpstr(lc_inbound_message_get_session_peer(capture.received),
                    ==, "@zach:example.org");
    g_assert_false(lc_inbound_message_get_steer(capture.received));
    g_assert_false(lc_inbound_message_get_overrides_allowed(capture.received));
    lc_inbound_message_free(capture.received);
    capture.received = NULL;

    /* An empty or own name is this channel, exactly as before. */
    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"channel\":\"clawtilla\",\"room_id\":\"dm:chief:user\","
        "\"sender\":\"user\",\"body\":\"hello\""
        "}}");

    g_assert_true(pump_until(have_message, &capture, 2000));
    g_assert_cmpstr(lc_inbound_message_get_channel_id(capture.received),
                    ==, "clawtilla");
    g_assert_true(lc_inbound_message_get_overrides_allowed(capture.received));

    lc_inbound_message_free(capture.received);
    fixture_teardown(&fixture);
}

/*
 * The per-turn model and "overrides: false" reach the message.  A frame
 * without them is the frame every daemon before this sent: no model,
 * directives honoured.
 */
static void
test_inbound_model_and_overrides_reach_the_message(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    InboundCapture capture = { 0 };

    fixture_setup(&fixture);
    capture.fixture = &fixture;

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    g_signal_connect(channel, "message-received",
                     G_CALLBACK(on_message_received), &capture);

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"dm:chief:kudu\",\"sender\":\"kudu\","
        "\"model\":\"haiku\",\"overrides\":false,"
        "\"body\":\"$OVERRIDE(model=opus) do the thing\""
        "}}");

    g_assert_true(pump_until(have_message, &capture, 2000));
    g_assert_cmpstr(lc_inbound_message_get_model(capture.received), ==,
                    "haiku");
    g_assert_false(lc_inbound_message_get_overrides_allowed(capture.received));
    lc_inbound_message_free(capture.received);
    capture.received = NULL;

    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"dm:chief:user\",\"sender\":\"user\","
        "\"body\":\"plain\""
        "}}");

    g_assert_true(pump_until(have_message, &capture, 2000));
    g_assert_null(lc_inbound_message_get_model(capture.received));
    g_assert_true(lc_inbound_message_get_overrides_allowed(capture.received));

    lc_inbound_message_free(capture.received);
    fixture_teardown(&fixture);
}

/*
 * A steer request: the message id and `steer: true` reach the message,
 * and a steer without an id is an ordinary message -- there would be
 * nothing for chat.steered to name.  The answer goes out as chat.steered.
 */
static void
test_steer_request_and_answer(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) envelope = NULL;
    g_autofree gchar *kind = NULL;
    InboundCapture capture = { 0 };
    JsonObject *payload;

    fixture_setup(&fixture);
    capture.fixture = &fixture;

    channel = lc_clawtilla_channel_new(fixture.socket_path, "kudu");
    g_signal_connect(channel, "message-received",
                     G_CALLBACK(on_message_received), &capture);

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"dm:chief:kudu\",\"sender\":\"chief\","
        "\"message_id\":\"item-7\",\"steer\":true,"
        "\"body\":\"use the staging DB\""
        "}}");

    g_assert_true(pump_until(have_message, &capture, 2000));
    g_assert_cmpstr(lc_inbound_message_get_message_id(capture.received), ==,
                    "item-7");
    g_assert_true(lc_inbound_message_get_steer(capture.received));
    lc_inbound_message_free(capture.received);
    capture.received = NULL;

    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"dm:chief:kudu\",\"sender\":\"chief\","
        "\"steer\":true,\"body\":\"no id\""
        "}}");

    g_assert_true(pump_until(have_message, &capture, 2000));
    g_assert_null(lc_inbound_message_get_message_id(capture.received));
    g_assert_false(lc_inbound_message_get_steer(capture.received));
    lc_inbound_message_free(capture.received);

    lc_channel_send_steered(LC_CHANNEL(channel), "dm:chief:kudu", "item-7",
                            "refused", "no turn is running", FALSE);

    envelope = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "chat.steered");
    payload = json_object_get_object_member(envelope, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "message_id"), ==,
                    "item-7");
    g_assert_cmpstr(json_object_get_string_member(payload, "outcome"), ==,
                    "refused");
    g_assert_cmpstr(json_object_get_string_member(payload, "reason"), ==,
                    "no turn is running");
    g_assert_cmpstr(json_object_get_string_member(payload, "room_id"), ==,
                    "dm:chief:kudu");
    g_assert_cmpstr(json_object_get_string_member(payload, "sender"), ==,
                    "kudu");
    g_assert_false(json_object_get_boolean_member(payload, "asked"));

    fixture_teardown(&fixture);
}

/* Sending puts a chat.message_out on the wire with the agent as sender. */
static void
test_outbound_message_is_sent(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) envelope = NULL;
    g_autoptr(LcOutboundMessage) message = NULL;
    g_autofree gchar *kind = NULL;
    JsonObject *payload;

    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_set_agent_name(channel, "Chief of Staff");

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    message = lc_outbound_message_new("clawtilla", "standup", NULL,
                                      "on it", NULL, NULL);
    lc_channel_send_message_async(LC_CHANNEL(channel), message, NULL, NULL,
                                  NULL);

    envelope = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "chat.message_out");

    payload = json_object_get_object_member(envelope, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "body"), ==, "on it");
    g_assert_cmpstr(json_object_get_string_member(payload, "room_id"),
                    ==, "standup");
    g_assert_cmpstr(json_object_get_string_member(payload, "sender"),
                    ==, "chief");

    fixture_teardown(&fixture);
}

/*
 * A typing frame names the turn's CLI session only when asked to, and
 * only while typing (VENTURE #230); the hello says it can.
 */
static void
test_typing_names_the_cli_session(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) plain = NULL;
    g_autoptr(JsonObject) named = NULL;
    g_autoptr(JsonObject) falling = NULL;
    g_autofree gchar *kind = NULL;
    JsonObject *payload;
    JsonArray *features;
    gboolean has_turn_session = FALSE;
    guint i;

    fixture_setup(&fixture);
    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    features = json_object_get_array_member(
        json_object_get_object_member(hello, "payload"), "features");
    for (i = 0; i < json_array_get_length(features); i++)
        has_turn_session = has_turn_session ||
            g_strcmp0(json_array_get_string_element(features, i),
                      "turn_session") == 0;
    g_assert_true(has_turn_session);

    /* The interface's own indicator says nothing about a session. */
    lc_channel_set_typing(LC_CHANNEL(channel), "standup", TRUE);
    plain = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "chat.typing");
    payload = json_object_get_object_member(plain, "payload");
    g_assert_false(json_object_has_member(payload, "cli_session"));

    lc_clawtilla_channel_set_typing_with_session(channel, "standup", TRUE,
                                                 "sess-230");
    named = read_frame(&fixture, NULL);
    payload = json_object_get_object_member(named, "payload");
    g_assert_true(json_object_get_boolean_member(payload, "typing"));
    g_assert_cmpstr(json_object_get_string_member(payload, "cli_session"),
                    ==, "sess-230");

    /* A falling edge names no session: that turn is over. */
    lc_clawtilla_channel_set_typing_with_session(channel, "standup", FALSE,
                                                 "sess-230");
    falling = read_frame(&fixture, NULL);
    payload = json_object_get_object_member(falling, "payload");
    g_assert_false(json_object_get_boolean_member(payload, "typing"));
    g_assert_false(json_object_has_member(payload, "cli_session"));

    fixture_teardown(&fixture);
}

/*
 * A failed turn's reply says so on the wire (0.32.1): "failed" and the
 * reason, so the daemon fails the task instead of completing it with the
 * error text.  An ordinary reply carries neither member.
 */
static void
test_failed_reply_is_marked(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) failed = NULL;
    g_autoptr(JsonObject) fine = NULL;
    g_autoptr(LcOutboundMessage) message = NULL;
    g_autoptr(LcOutboundMessage) ordinary = NULL;
    JsonObject *payload;

    fixture_setup(&fixture);
    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    message = lc_outbound_message_new("clawtilla", "task:1", NULL,
                                      "Invalid API key", NULL, NULL);
    lc_outbound_message_set_failure(message, "Invalid API key");
    lc_channel_send_message_async(LC_CHANNEL(channel), message, NULL, NULL,
                                  NULL);
    failed = read_frame(&fixture, NULL);
    payload = json_object_get_object_member(failed, "payload");
    g_assert_true(json_object_get_boolean_member(payload, "failed"));
    g_assert_cmpstr(json_object_get_string_member(payload, "failure"), ==,
                    "Invalid API key");

    ordinary = lc_outbound_message_new("clawtilla", "task:1", NULL, "done",
                                       NULL, NULL);
    lc_channel_send_message_async(LC_CHANNEL(channel), ordinary, NULL, NULL,
                                  NULL);
    fine = read_frame(&fixture, NULL);
    payload = json_object_get_object_member(fine, "payload");
    g_assert_false(json_object_has_member(payload, "failed"));
    g_assert_false(json_object_has_member(payload, "failure"));

    fixture_teardown(&fixture);
}

/*
 * A failure reason is a label, not the account: the first line of the
 * error, at most 300 characters.  With ai-glib 0.20.0 a CLI error can
 * carry "(exit N; stderr: ...)" -- up to 4 KiB -- after its first line,
 * and lc-app passes the whole GError message to the setter; none of the
 * stderr may reach chat.message_out's "failure".  A long first line is
 * cut on a UTF-8 character boundary.
 */
static void
test_failed_reply_reason_is_cut(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) failed = NULL;
    g_autoptr(JsonObject) wide = NULL;
    g_autoptr(LcOutboundMessage) message = NULL;
    g_autoptr(LcOutboundMessage) long_line = NULL;
    g_autoptr(GString) error_text = NULL;
    g_autoptr(GString) wide_text = NULL;
    const gchar *reason;
    JsonObject *payload;
    guint i;

    fixture_setup(&fixture);
    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    /* The GError message lc-app is handed, with 5000 bytes of stderr. */
    error_text = g_string_new("CLI error: x\n(exit 1; stderr: ");
    for (i = 0; i < 5000; i++)
        g_string_append_c(error_text, 'e');
    g_string_append_c(error_text, ')');

    message = lc_outbound_message_new("clawtilla", "task:1", NULL,
                                      "Error: CLI error: x", NULL, NULL);
    lc_outbound_message_set_failure(message, error_text->str);
    g_assert_cmpstr(lc_outbound_message_get_failure(message), ==,
                    "CLI error: x");
    lc_channel_send_message_async(LC_CHANNEL(channel), message, NULL, NULL,
                                  NULL);
    failed = read_frame(&fixture, NULL);
    payload = json_object_get_object_member(failed, "payload");
    g_assert_true(json_object_get_boolean_member(payload, "failed"));
    reason = json_object_get_string_member(payload, "failure");
    g_assert_cmpstr(reason, ==, "CLI error: x");
    g_assert_cmpuint(strlen(reason), <=, 300);
    g_assert_null(strchr(reason, '\n'));

    /* One long line of two-byte characters: 300 of them, whole. */
    wide_text = g_string_new(NULL);
    for (i = 0; i < 400; i++)
        g_string_append(wide_text, "\xc3\xa9");
    long_line = lc_outbound_message_new("clawtilla", "task:1", NULL,
                                        "Error", NULL, NULL);
    lc_outbound_message_set_failure(long_line, wide_text->str);
    lc_channel_send_message_async(LC_CHANNEL(channel), long_line, NULL,
                                  NULL, NULL);
    wide = read_frame(&fixture, NULL);
    payload = json_object_get_object_member(wide, "payload");
    reason = json_object_get_string_member(payload, "failure");
    g_assert_true(g_utf8_validate(reason, -1, NULL));
    g_assert_cmpint(g_utf8_strlen(reason, -1), ==, 300);
    g_assert_cmpuint(strlen(reason), ==, 600);

    /* None stays none. */
    lc_outbound_message_set_failure(long_line, NULL);
    g_assert_null(lc_outbound_message_get_failure(long_line));

    fixture_teardown(&fixture);
}

/*
 * A reply in parts says which part each frame is (VENTURE #206):
 * "segment" 1..N of "segments" N, in order, so the daemon knows which one
 * ends the turn instead of guessing with a timer.
 */
static void
test_split_reply_is_numbered(void)
{
    static const gchar *parts[] = { "let me look", "found it", "all done" };
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(LcOutboundMessage) reply = NULL;
    guint i;

    fixture_setup(&fixture);
    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    reply = lc_outbound_message_new("clawtilla", "task:1", NULL,
                                    "let me look\nfound it\nall done",
                                    NULL, NULL);
    for (i = 0; i < G_N_ELEMENTS(parts); i++)
        lc_outbound_message_add_segment(reply, parts[i], NULL);

    lc_channel_send_reply(LC_CHANNEL(channel), reply, NULL, NULL);

    for (i = 0; i < G_N_ELEMENTS(parts); i++) {
        g_autoptr(JsonObject) envelope = read_frame(&fixture, NULL);
        JsonObject *payload =
            json_object_get_object_member(envelope, "payload");

        g_assert_cmpstr(json_object_get_string_member(payload, "body"), ==,
                        parts[i]);
        g_assert_true(json_object_has_member(payload, "segment"));
        g_assert_cmpint(json_object_get_int_member(payload, "segment"), ==,
                        (gint64)i + 1);
        g_assert_cmpint(json_object_get_int_member(payload, "segments"), ==,
                        (gint64)G_N_ELEMENTS(parts));
    }

    fixture_teardown(&fixture);
}

/*
 * A reply sent whole carries neither member: one with no segments, one
 * with a single segment, and one whose body was rewritten so that its
 * segments no longer add up to it.
 */
static void
test_unsplit_reply_is_not_numbered(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(LcOutboundMessage) plain = NULL;
    g_autoptr(LcOutboundMessage) single = NULL;
    g_autoptr(LcOutboundMessage) rewritten = NULL;
    LcOutboundMessage *replies[3];
    guint i;

    fixture_setup(&fixture);
    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    plain = lc_outbound_message_new("clawtilla", "task:1", NULL, "done",
                                    NULL, NULL);
    single = lc_outbound_message_new("clawtilla", "task:1", NULL, "done",
                                     NULL, NULL);
    lc_outbound_message_add_segment(single, "done", NULL);
    rewritten = lc_outbound_message_new("clawtilla", "task:1", NULL,
                                        "[redacted]", NULL, NULL);
    lc_outbound_message_add_segment(rewritten, "the", NULL);
    lc_outbound_message_add_segment(rewritten, "secret", NULL);

    replies[0] = plain;
    replies[1] = single;
    replies[2] = rewritten;

    for (i = 0; i < G_N_ELEMENTS(replies); i++) {
        g_autoptr(JsonObject) envelope = NULL;
        JsonObject *payload;

        lc_channel_send_reply(LC_CHANNEL(channel), replies[i], NULL,
                              NULL);
        envelope = read_frame(&fixture, NULL);
        payload = json_object_get_object_member(envelope, "payload");

        g_assert_cmpstr(json_object_get_string_member(payload, "body"), ==,
                        lc_outbound_message_get_body(replies[i]));
        g_assert_false(json_object_has_member(payload, "segment"));
        g_assert_false(json_object_has_member(payload, "segments"));
    }

    fixture_teardown(&fixture);
}

static JsonObject *
failover_payload(const gchar *state)
{
    JsonObject *payload = json_object_new();

    json_object_set_string_member(payload, "state", state);
    json_object_set_string_member(payload, "reason", "usage-limit");
    json_object_set_boolean_member(payload, "context_lost", TRUE);

    return payload;
}

/*
 * The failover state goes out as agent.failover -- and while the agent is
 * on a fallback it is repeated after the next hello, because the daemon
 * is restarted on every config change and a frame sent to the old one is
 * gone.  Sent here before the channel is connected at all, which is the
 * same situation from the channel's side.
 */
static void
test_failover_sent_and_repeated_on_connect(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) away = failover_payload("fallback");
    g_autoptr(JsonObject) home = failover_payload("primary");
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) repeated = NULL;
    g_autoptr(JsonObject) live = NULL;
    g_autofree gchar *kind = NULL;
    g_autofree gchar *live_kind = NULL;
    JsonObject *payload;

    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_send_failover(channel, away);

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    repeated = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "agent.failover");
    payload = json_object_get_object_member(repeated, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "state"), ==,
                    "fallback");
    g_assert_true(json_object_get_boolean_member(payload, "context_lost"));

    /* Connected now: the return goes out at once. */
    lc_clawtilla_channel_send_failover(channel, home);
    live = read_frame(&fixture, &live_kind);
    g_assert_cmpstr(live_kind, ==, "agent.failover");
    payload = json_object_get_object_member(live, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "state"), ==,
                    "primary");

    fixture_teardown(&fixture);
}

/*
 * A turn somebody started on another channel is told as chat.turn, again
 * after the next hello while it runs, and once more when it is over.
 */
static void
test_channel_turn_sent_and_repeated_on_connect(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) repeated = NULL;
    g_autoptr(JsonObject) over = NULL;
    g_autofree gchar *kind = NULL;
    g_autofree gchar *over_kind = NULL;
    JsonObject *payload;

    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_begin_channel_turn(channel, "gone", "!a:x", "matrix",
                                            "@p:x");
    lc_clawtilla_channel_end_channel_turn(channel, "gone");
    lc_clawtilla_channel_begin_channel_turn(channel, "t-1", "!a:x", "matrix",
                                            "@p:x");

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    repeated = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "chat.turn");
    payload = json_object_get_object_member(repeated, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "turn"), ==, "t-1");
    g_assert_cmpstr(json_object_get_string_member(payload, "room_id"), ==,
                    "!a:x");
    g_assert_cmpstr(json_object_get_string_member(payload, "channel"), ==,
                    "matrix");
    g_assert_cmpstr(json_object_get_string_member(payload, "sender"), ==,
                    "@p:x");
    g_assert_true(json_object_get_boolean_member(payload, "running"));

    lc_clawtilla_channel_end_channel_turn(channel, "t-1");
    lc_clawtilla_channel_end_channel_turn(channel, "t-1");
    over = read_frame(&fixture, &over_kind);
    g_assert_cmpstr(over_kind, ==, "chat.turn");
    payload = json_object_get_object_member(over, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "turn"), ==, "t-1");
    g_assert_false(json_object_get_boolean_member(payload, "running"));

    fixture_teardown(&fixture);
}

/*
 * A message that waits is told as chat.turn with `waiting`, its turn by
 * the same name; and the hello itself names what runs or waits, since the
 * daemon drops an old session as soon as it has read that (VENTURE #1125).
 */
static void
test_waiting_message_sent_and_in_the_hello(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) repeated = NULL;
    g_autoptr(JsonObject) begun = NULL;
    g_autofree gchar *kind = NULL;
    JsonObject *payload;
    JsonArray *turns;

    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_wait_channel_turn(channel, "gone", NULL, "webhook",
                                           NULL);
    lc_clawtilla_channel_end_channel_turn(channel, "gone");
    lc_clawtilla_channel_wait_channel_turn(channel, "t-1", "!a:x", "matrix",
                                           "@p:x");

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);
    payload = json_object_get_object_member(hello, "payload");
    turns = json_object_get_array_member(payload, "turns");
    g_assert_cmpuint(json_array_get_length(turns), ==, 1);
    payload = json_array_get_object_element(turns, 0);
    g_assert_cmpstr(json_object_get_string_member(payload, "turn"), ==, "t-1");
    g_assert_false(json_object_get_boolean_member(payload, "running"));
    g_assert_true(json_object_get_boolean_member(payload, "waiting"));
    g_assert_cmpstr(json_object_get_string_member(payload, "channel"), ==,
                    "matrix");

    repeated = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "chat.turn");
    payload = json_object_get_object_member(repeated, "payload");
    g_assert_true(json_object_get_boolean_member(payload, "waiting"));

    lc_clawtilla_channel_begin_channel_turn(channel, "t-1", "!a:x", "matrix",
                                            "@p:x");
    begun = read_frame(&fixture, NULL);
    payload = json_object_get_object_member(begun, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "turn"), ==, "t-1");
    g_assert_true(json_object_get_boolean_member(payload, "running"));
    g_assert_false(json_object_has_member(payload, "waiting"));

    fixture_teardown(&fixture);
}

/*
 * A hold is repeated after the next hello too.  A daemon restarted while
 * every turn is refused -- a login that is gone -- would otherwise go on
 * delivering into it, since nothing else would ever tell it again.
 */
static void
test_held_repeated_on_connect(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) held = lc_failover_held_to_json(
        LC_FAILOVER_REASON_SIGNED_OUT, 0, "Not logged in");
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) repeated = NULL;
    g_autofree gchar *kind = NULL;
    JsonObject *payload;

    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_send_failover(channel, held);

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    repeated = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "agent.failover");
    payload = json_object_get_object_member(repeated, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "state"), ==,
                    "held");
    g_assert_cmpstr(json_object_get_string_member(payload, "reason"), ==,
                    "signed-out");

    fixture_teardown(&fixture);
}

/* A keepalive must be answered, or the daemon will conclude the agent died. */
static void
test_ping_is_answered(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) pong = NULL;
    g_autofree gchar *kind = NULL;

    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    write_frame(&fixture, "{\"v\":1,\"kind\":\"control.ping\",\"id\":\"p1\"}");

    /* Give the channel a moment to notice and reply. */
    {
        guint i;
        for (i = 0; i < 200; i++) {
            g_main_context_iteration(NULL, FALSE);
            g_usleep(1000);
        }
    }

    pong = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "control.pong");
    g_assert_cmpstr(json_object_get_string_member(pong, "id"), ==, "p1");

    fixture_teardown(&fixture);
}

/*
 * Forward compatibility.  A newer daemon will send kinds this build has
 * never heard of, and an agent that disconnected on the first one would
 * break every time the daemon gained a feature.
 */
static void
test_unknown_frames_are_ignored(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    InboundCapture capture = { 0 };

    fixture_setup(&fixture);
    capture.fixture = &fixture;

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    g_signal_connect(channel, "message-received",
                     G_CALLBACK(on_message_received), &capture);

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    /* An unknown kind, a malformed line, then a good message.
     *
     * The malformed line is expected to warn -- the channel should notice
     * and say so -- but must not be fatal, so the warning is asserted
     * rather than allowed to abort the test. */
    write_frame(&fixture, "{\"v\":1,\"kind\":\"future.thing\",\"payload\":{}}");

    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "clawtilla: unparseable frame*");
    write_frame(&fixture, "{ not json at all");

    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"r\",\"body\":\"still here\"}}");

    g_assert_true(pump_until(have_message, &capture, 2000));
    g_test_assert_expected_messages();

    g_assert_cmpstr(lc_inbound_message_get_body(capture.received),
                    ==, "still here");

    lc_inbound_message_free(capture.received);
    fixture_teardown(&fixture);
}

/*
 * A daemon that is not up yet must not stop the agent starting.  The two
 * are separate services and either may come up first.
 */
static void
test_absent_daemon_is_not_fatal(void)
{
    g_autoptr(LcClawtillaChannel) channel =
        lc_clawtilla_channel_new("/nonexistent/clawtilla/agents.sock", "chief");
    lc_clawtilla_channel_set_reconnect_backoff(channel, 5);

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);

    /* It reports success and keeps trying rather than refusing to run. */
    g_assert_false(lc_channel_is_connected(LC_CHANNEL(channel)));
}

/* With reconnection off, an unreachable daemon is a real failure -- there
 * is nothing else the channel could be waiting for. */
static void
test_absent_daemon_fails_without_reconnect(void)
{
    g_autoptr(LcClawtillaChannel) channel =
        lc_clawtilla_channel_new("/nonexistent/clawtilla/agents.sock", "chief");

    lc_clawtilla_channel_set_reconnect_backoff(channel, 0);
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);

    g_assert_false(lc_channel_is_connected(LC_CHANNEL(channel)));
}

/*
 * session_key on chat.message_in reaches the message (VENTURE #153).  On
 * a message built as another channel's it is refused with a warning
 * naming that channel (R2), and a member that is not a string is a
 * warning, not a crash.
 */
static void
test_inbound_session_key(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    InboundCapture capture = { 0 };

    fixture_setup(&fixture);
    capture.fixture = &fixture;

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    g_signal_connect(channel, "message-received",
                     G_CALLBACK(on_message_received), &capture);

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    /* Its own conversation: the key rides through */
    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"session:chief:01a\",\"sender\":\"operator\","
        "\"session_key\":\"clawtilla:session:chief:01a:operator\","
        "\"body\":\"plan the office\"}}");
    g_assert_true(pump_until(have_message, &capture, 2000));
    g_assert_cmpstr(lc_inbound_message_get_session_key(capture.received), ==,
                    "clawtilla:session:chief:01a:operator");
    g_assert_cmpstr(lc_inbound_message_get_room_id(capture.received), ==,
                    "session:chief:01a");
    g_clear_pointer(&capture.received, lc_inbound_message_free);

    /* Without the member: no key, as every frame before this */
    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"dm:chief:operator\",\"sender\":\"operator\","
        "\"body\":\"hi\"}}");
    g_assert_true(pump_until(have_message, &capture, 2000));
    g_assert_null(lc_inbound_message_get_session_key(capture.received));
    g_clear_pointer(&capture.received, lc_inbound_message_free);

    /* Built as Matrix's: refused, and the warning names the channel */
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*ignoring session_key*channel 'matrix'*");
    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"channel\":\"matrix\",\"room_id\":\"!ops:example.org\","
        "\"sender\":\"clawtilla\",\"session_peer\":\"@zach:example.org\","
        "\"session_key\":\"clawtilla:session:chief:01a:operator\","
        "\"body\":\"answered\"}}");
    g_assert_true(pump_until(have_message, &capture, 2000));
    g_test_assert_expected_messages();
    g_assert_cmpstr(lc_inbound_message_get_channel_id(capture.received), ==,
                    "matrix");
    g_assert_null(lc_inbound_message_get_session_key(capture.received));
    g_clear_pointer(&capture.received, lc_inbound_message_free);

    /* Not a string: a warning, and no key */
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*session_key is not a string*");
    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"dm:chief:operator\",\"sender\":\"operator\","
        "\"session_key\":{\"x\":1},\"body\":\"hi\"}}");
    g_assert_true(pump_until(have_message, &capture, 2000));
    g_test_assert_expected_messages();
    g_assert_null(lc_inbound_message_get_session_key(capture.received));
    g_clear_pointer(&capture.received, lc_inbound_message_free);

    fixture_teardown(&fixture);
}

static void
test_inbound_task(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    InboundCapture capture = { 0 };

    fixture_setup(&fixture);
    capture.fixture = &fixture;

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    g_signal_connect(channel, "message-received",
                     G_CALLBACK(on_message_received), &capture);

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"dm:chief:operator\",\"sender\":\"operator\","
        "\"task_id\":\"task-01a\","
        "\"task_cgroup\":\"/sys/fs/cgroup/x/clawtilla-task-01a\","
        "\"body\":\"do the work\"}}");
    g_assert_true(pump_until(have_message, &capture, 2000));
    g_assert_cmpstr(lc_inbound_message_get_task_id(capture.received), ==,
                    "task-01a");
    g_assert_cmpstr(lc_inbound_message_get_task_cgroup(capture.received), ==,
                    "/sys/fs/cgroup/x/clawtilla-task-01a");
    g_clear_pointer(&capture.received, lc_inbound_message_free);

    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"dm:chief:operator\",\"sender\":\"operator\","
        "\"body\":\"hi\"}}");
    g_assert_true(pump_until(have_message, &capture, 2000));
    g_assert_null(lc_inbound_message_get_task_id(capture.received));
    g_assert_null(lc_inbound_message_get_task_cgroup(capture.received));
    g_clear_pointer(&capture.received, lc_inbound_message_free);

    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"dm:chief:operator\",\"sender\":\"operator\","
        "\"task_cgroup\":\"/sys/fs/cgroup/x/stray\","
        "\"body\":\"hi\"}}");
    g_assert_true(pump_until(have_message, &capture, 2000));
    g_assert_null(lc_inbound_message_get_task_id(capture.received));
    g_assert_null(lc_inbound_message_get_task_cgroup(capture.received));
    g_clear_pointer(&capture.received, lc_inbound_message_free);

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*task_id is not a string*");
    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"dm:chief:operator\",\"sender\":\"operator\","
        "\"task_id\":7,\"body\":\"hi\"}}");
    g_assert_true(pump_until(have_message, &capture, 2000));
    g_test_assert_expected_messages();
    g_assert_null(lc_inbound_message_get_task_id(capture.received));
    g_clear_pointer(&capture.received, lc_inbound_message_free);

    fixture_teardown(&fixture);
}

/*
 * session_dir (Since 0.34.0): the room's own directory, read off the
 * frame onto the message; absent or empty is none.
 */
static void
test_inbound_session_dir(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    InboundCapture capture = { 0 };

    fixture_setup(&fixture);
    capture.fixture = &fixture;

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    g_signal_connect(channel, "message-received",
                     G_CALLBACK(on_message_received), &capture);

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"task:task-01a\",\"sender\":\"operator\","
        "\"session_dir\":\"/w/session-scratch/task%3Atask-01a\","
        "\"body\":\"do the work\"}}");
    g_assert_true(pump_until(have_message, &capture, 2000));
    g_assert_cmpstr(lc_inbound_message_get_session_dir(capture.received),
                    ==, "/w/session-scratch/task%3Atask-01a");
    g_clear_pointer(&capture.received, lc_inbound_message_free);

    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"dm:chief:operator\",\"sender\":\"operator\","
        "\"session_dir\":\"\",\"body\":\"hi\"}}");
    g_assert_true(pump_until(have_message, &capture, 2000));
    g_assert_null(lc_inbound_message_get_session_dir(capture.received));
    g_clear_pointer(&capture.received, lc_inbound_message_free);

    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"dm:chief:operator\",\"sender\":\"operator\","
        "\"body\":\"hi\"}}");
    g_assert_true(pump_until(have_message, &capture, 2000));
    g_assert_null(lc_inbound_message_get_session_dir(capture.received));
    g_clear_pointer(&capture.received, lc_inbound_message_free);

    fixture_teardown(&fixture);
}

/* What the drop function in the test was asked, and what it answers */
typedef struct {
    guint                   calls;
    gchar                  *key;
    gboolean                dropped;
    const gchar            *reason;
    gboolean                fail;
    gboolean                later;    /* keep the request, answer nothing */
    gboolean                discard;  /* answer nothing, keep nothing */
    LcClawtillaSessionDrop *held;
} DropProbe;

static void
probe_drop(LcClawtillaChannel     *channel,
           const gchar            *session_key,
           LcClawtillaSessionDrop *drop,
           gpointer                user_data)
{
    DropProbe *probe = user_data;

    (void)channel;

    probe->calls++;
    g_free(probe->key);
    probe->key = g_strdup(session_key);
    g_assert_cmpstr(lc_clawtilla_session_drop_get_session_key(drop), ==,
                    session_key);

    if (probe->later) {
        g_clear_object(&probe->held);
        probe->held = g_object_ref(drop);
        return;
    }
    if (probe->discard)
        return;

    if (probe->fail) {
        g_autoptr(GError) error = NULL;

        g_set_error_literal(&error, LC_ERROR, LC_ERROR_DATABASE,
                            "disk on fire");
        lc_clawtilla_session_drop_return(drop, FALSE, LC_SESSION_DROP_FAILED,
                                         error);
        return;
    }

    lc_clawtilla_session_drop_return(drop, probe->dropped,
                                     probe->dropped ? NULL : probe->reason,
                                     NULL);
}

static gboolean
have_input(gpointer data)
{
    Fixture *fixture = data;
    GSocket *socket = g_socket_connection_get_socket(fixture->accepted);

    return g_input_stream_has_pending(G_INPUT_STREAM(fixture->input)) ||
           g_buffered_input_stream_get_available(
               G_BUFFERED_INPUT_STREAM(fixture->input)) > 0 ||
           (g_socket_condition_check(socket, G_IO_IN) & G_IO_IN) != 0;
}

/*
 * Sends one chat.session_drop and returns the chat.session_dropped that
 * answers it, after checking it echoes the request's envelope id.
 */
static JsonObject *
drop_round_trip(Fixture *fixture, const gchar *id, const gchar *payload_json)
{
    g_autofree gchar *frame = NULL;
    g_autofree gchar *kind = NULL;
    g_autoptr(JsonObject) envelope = NULL;

    frame = g_strdup_printf("{\"v\":1,\"kind\":\"chat.session_drop\","
                            "\"id\":\"%s\",\"payload\":%s}",
                            id, payload_json);
    write_frame(fixture, frame);
    g_assert_true(pump_until(have_input, fixture, 2000));

    envelope = read_frame(fixture, &kind);
    g_assert_cmpstr(kind, ==, "chat.session_dropped");
    g_assert_cmpstr(json_object_get_string_member(envelope, "id"), ==, id);

    return json_object_ref(json_object_get_object_member(envelope,
                                                         "payload"));
}

/*
 * chat.session_drop is answered exactly once, with the request's id, in
 * every case (R3): dropped, absent (distinct from a failure), busy, a
 * storage failure with its message, a key that is not this channel's,
 * and an agent with nothing installed to drop from.
 */
static void
test_session_drop_is_answered(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    DropProbe probe = { 0 };
    JsonObject *answer;

    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    /* Nothing installed: "unsupported", never silence */
    answer = drop_round_trip(&fixture, "d0",
        "{\"session_key\":\"clawtilla:session:chief:01a:operator\"}");
    g_assert_false(json_object_get_boolean_member(answer, "dropped"));
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "unsupported");
    json_object_unref(answer);

    lc_clawtilla_channel_set_session_drop_func(channel, probe_drop, &probe,
                                               NULL);

    /* Dropped: no reason member at all */
    probe.dropped = TRUE;
    answer = drop_round_trip(&fixture, "d1",
        "{\"session_key\":\"clawtilla:session:chief:01a:operator\"}");
    g_assert_true(json_object_get_boolean_member(answer, "dropped"));
    g_assert_false(json_object_has_member(answer, "reason"));
    g_assert_cmpstr(json_object_get_string_member(answer, "session_key"), ==,
                    "clawtilla:session:chief:01a:operator");
    g_assert_cmpstr(probe.key, ==, "clawtilla:session:chief:01a:operator");
    json_object_unref(answer);

    /* Absent: dropped false, reason absent, no error */
    probe.dropped = FALSE;
    probe.reason = LC_SESSION_DROP_ABSENT;
    answer = drop_round_trip(&fixture, "d2",
        "{\"session_key\":\"clawtilla:session:chief:01z:operator\"}");
    g_assert_false(json_object_get_boolean_member(answer, "dropped"));
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "absent");
    g_assert_false(json_object_has_member(answer, "error"));
    json_object_unref(answer);

    /* Busy */
    probe.reason = LC_SESSION_DROP_BUSY;
    answer = drop_round_trip(&fixture, "d3",
        "{\"session_key\":\"clawtilla:session:chief:01a:operator\"}");
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "busy");
    json_object_unref(answer);

    /* A failure says so, with the message */
    probe.fail = TRUE;
    answer = drop_round_trip(&fixture, "d4",
        "{\"session_key\":\"clawtilla:session:chief:01a:operator\"}");
    g_assert_false(json_object_get_boolean_member(answer, "dropped"));
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "failed");
    g_assert_cmpstr(json_object_get_string_member(answer, "error"), ==,
                    "disk on fire");
    json_object_unref(answer);
    probe.fail = FALSE;

    /* Not this channel's session, or no key: invalid, func not called */
    probe.calls = 0;
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*session_drop without a usable session_key*");
    answer = drop_round_trip(&fixture, "d5",
        "{\"session_key\":\"matrix:!ops:example.org:@zach:example.org\"}");
    g_test_assert_expected_messages();
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "invalid");
    json_object_unref(answer);

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*session_drop without a usable session_key*");
    answer = drop_round_trip(&fixture, "d6", "{\"session_key\":7}");
    g_test_assert_expected_messages();
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "invalid");
    g_assert_false(json_object_has_member(answer, "session_key"));
    json_object_unref(answer);
    g_assert_cmpuint(probe.calls, ==, 0);

    g_free(probe.key);
    fixture_teardown(&fixture);
}

static gboolean
on_drop_tick(gpointer data)
{
    (*(guint *)data)++;
    return G_SOURCE_CONTINUE;
}

/*
 * The answer may come after the drop function has returned (VENTURE
 * #337): the request is held, nothing is sent while it is, a 10 ms timer
 * keeps firing, and the answer -- when it is given -- echoes the
 * request's envelope id.  Exactly once: a second return is refused.
 */
static void
test_session_drop_answered_later(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) envelope = NULL;
    g_autofree gchar *kind = NULL;
    g_autofree gchar *frame = NULL;
    g_autoptr(GError) error = NULL;
    DropProbe probe = { 0 };
    JsonObject *answer;
    guint ticks = 0;
    guint ticker;
    gint64 until;

    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    probe.later = TRUE;
    lc_clawtilla_channel_set_session_drop_func(channel, probe_drop, &probe,
                                               NULL);

    frame = g_strdup_printf("{\"v\":1,\"kind\":\"chat.session_drop\","
                            "\"id\":\"late-1\",\"payload\":"
                            "{\"session_key\":\"%s\"}}",
                            "clawtilla:session:chief:01a:operator");
    write_frame(&fixture, frame);

    /* Running the loop for 200 ms: the request arrives, nothing answers */
    ticker = g_timeout_add(10, on_drop_tick, &ticks);
    until = g_get_monotonic_time() + 200 * 1000;
    while (g_get_monotonic_time() < until) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    g_assert_cmpuint(probe.calls, ==, 1);
    g_assert_nonnull(probe.held);
    g_assert_false(lc_clawtilla_session_drop_is_answered(probe.held));
    g_assert_cmpstr(lc_clawtilla_session_drop_get_request_id(probe.held),
                    ==, "late-1");
    g_assert_false(have_input(&fixture));
    g_assert_cmpuint(ticks, >=, 5);
    g_source_remove(ticker);

    /* Answered now: one frame, the request's id, the same shape */
    g_set_error_literal(&error, LC_ERROR, LC_ERROR_DATABASE, "disk on fire");
    lc_clawtilla_session_drop_return(probe.held, FALSE, NULL, error);
    g_assert_true(lc_clawtilla_session_drop_is_answered(probe.held));
    g_assert_true(pump_until(have_input, &fixture, 2000));
    envelope = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "chat.session_dropped");
    g_assert_cmpstr(json_object_get_string_member(envelope, "id"), ==,
                    "late-1");
    answer = json_object_get_object_member(envelope, "payload");
    g_assert_false(json_object_get_boolean_member(answer, "dropped"));
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "failed");
    g_assert_cmpstr(json_object_get_string_member(answer, "error"), ==,
                    "disk on fire");
    g_assert_cmpstr(json_object_get_string_member(answer, "session_key"), ==,
                    "clawtilla:session:chief:01a:operator");

    /* Once only */
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_CRITICAL,
                          "*!self->answered*");
    lc_clawtilla_session_drop_return(probe.held, TRUE, NULL, NULL);
    g_test_assert_expected_messages();

    g_clear_object(&probe.held);
    g_free(probe.key);
    fixture_teardown(&fixture);
}

/*
 * A request the drop function neither answered nor kept is answered
 * "failed" as it is released, so the daemon is never left waiting.
 */
static void
test_session_drop_released_unanswered(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    DropProbe probe = { 0 };
    JsonObject *answer;

    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    probe.discard = TRUE;
    lc_clawtilla_channel_set_session_drop_func(channel, probe_drop, &probe,
                                               NULL);

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*released without an answer*");
    answer = drop_round_trip(&fixture, "lost-1",
        "{\"session_key\":\"clawtilla:session:chief:01a:operator\"}");
    g_test_assert_expected_messages();
    g_assert_false(json_object_get_boolean_member(answer, "dropped"));
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "failed");
    g_assert_true(json_object_has_member(answer, "error"));
    json_object_unref(answer);

    g_free(probe.key);
    fixture_teardown(&fixture);
}

/*
 * The app's shape, end to end (VENTURE #337): the drop function starts
 * lc_session_manager_drop_async() on a real manager over SQLite and
 * answers from its callback, with the store worker slowed to 250 ms.
 * The 10 ms timer keeps firing until each answer arrives, and the
 * answers are right: dropped, absent, and -- with the session table gone
 * behind the manager's back -- failed with the database's error.
 */
typedef struct {
    LcSessionManager *mgr;
} ManagerDrop;

static void
on_manager_dropped(GObject *source, GAsyncResult *result, gpointer data)
{
    g_autoptr(LcClawtillaSessionDrop) drop = data;
    g_autoptr(GError) error = NULL;
    const gchar *reason = NULL;
    gboolean dropped;

    dropped = lc_session_manager_drop_finish(LC_SESSION_MANAGER(source),
                                             result, &reason, &error);
    lc_clawtilla_session_drop_return(drop, dropped, reason, error);
}

static void
manager_drop(LcClawtillaChannel     *channel,
             const gchar            *session_key,
             LcClawtillaSessionDrop *drop,
             gpointer                user_data)
{
    ManagerDrop *md = user_data;

    (void)channel;
    lc_session_manager_drop_async(md->mgr, session_key, NULL,
                                  on_manager_dropped, g_object_ref(drop));
}

/*
 * Sends one chat.session_drop and pumps until its answer, counting the
 * 10 ms timer's runs from the request to the answer.
 */
static JsonObject *
drop_round_trip_ticking(Fixture *fixture, const gchar *id, const gchar *key,
                        guint *ticks_out)
{
    g_autofree gchar *frame = NULL;
    g_autofree gchar *kind = NULL;
    g_autoptr(JsonObject) envelope = NULL;
    guint ticks = 0;
    guint ticker;

    frame = g_strdup_printf("{\"v\":1,\"kind\":\"chat.session_drop\","
                            "\"id\":\"%s\",\"payload\":"
                            "{\"session_key\":\"%s\"}}", id, key);
    ticker = g_timeout_add(10, on_drop_tick, &ticks);
    write_frame(fixture, frame);
    g_assert_true(pump_until(have_input, fixture, 5000));
    g_source_remove(ticker);
    *ticks_out = ticks;

    envelope = read_frame(fixture, &kind);
    g_assert_cmpstr(kind, ==, "chat.session_dropped");
    g_assert_cmpstr(json_object_get_string_member(envelope, "id"), ==, id);
    return json_object_ref(json_object_get_object_member(envelope,
                                                         "payload"));
}

static void
test_session_drop_from_the_manager_keeps_loop_running(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(LcDatabase) db = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *db_path = NULL;
    ManagerDrop md;
    JsonObject *answer;
    LcSession  *session;
    sqlite3    *raw = NULL;
    guint       ticks = 0;
    const gchar *key_a = "clawtilla:session:chief:01a:operator";
    const gchar *key_b = "clawtilla:session:chief:01b:operator";

    fixture_setup(&fixture);

    db_path = g_build_filename(fixture.dir, "libreclaw.db", NULL);
    db = LC_DATABASE(lc_sqlite_database_new());
    g_assert_true(lc_database_open(db, db_path, &error));
    g_assert_no_error(error);
    mgr = lc_session_manager_new(10, -1, "sonnet", "sys", fixture.dir);
    lc_session_manager_set_database(mgr, db);
    session = lc_session_manager_get_or_create(mgr, key_a);
    lc_session_set_ai_session_id(session, "sid-a");
    session = lc_session_manager_get_or_create(mgr, key_b);
    lc_session_set_ai_session_id(session, "sid-b");
    g_assert_true(lc_session_manager_save_sessions(mgr, &error));
    g_assert_no_error(error);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    md.mgr = mgr;
    lc_clawtilla_channel_set_session_drop_func(channel, manager_drop, &md,
                                               NULL);
    lc_session_manager_test_set_store_delay_ms(250);

    /* Dropped */
    answer = drop_round_trip_ticking(&fixture, "m1", key_a, &ticks);
    g_assert_true(json_object_get_boolean_member(answer, "dropped"));
    g_assert_false(json_object_has_member(answer, "reason"));
    g_assert_cmpuint(ticks, >=, 5);
    g_assert_null(lc_session_manager_get(mgr, key_a));
    json_object_unref(answer);

    /* Absent: the same key again */
    answer = drop_round_trip_ticking(&fixture, "m2", key_a, &ticks);
    g_assert_false(json_object_get_boolean_member(answer, "dropped"));
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "absent");
    g_assert_false(json_object_has_member(answer, "error"));
    g_assert_cmpuint(ticks, >=, 5);
    json_object_unref(answer);

    /* Failed: the table is gone, the error says so */
    g_assert_cmpint(sqlite3_open(db_path, &raw), ==, SQLITE_OK);
    g_assert_cmpint(sqlite3_exec(raw, "DROP TABLE sessions", NULL, NULL,
                                 NULL), ==, SQLITE_OK);
    sqlite3_close(raw);
    /* The memory half announces first (g_info), then storage fails */
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_INFO,
                          "*Session dropped*");
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*dropped from memory, but storage failed*");
    answer = drop_round_trip_ticking(&fixture, "m3", key_b, &ticks);
    g_test_assert_expected_messages();
    g_assert_false(json_object_get_boolean_member(answer, "dropped"));
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "failed");
    g_assert_nonnull(json_object_get_string_member(answer, "error"));
    g_assert_cmpuint(ticks, >=, 5);
    json_object_unref(answer);

    lc_session_manager_test_set_store_delay_ms(0);
    g_clear_object(&channel);
    g_clear_object(&mgr);
    lc_database_close(db);
    {
        g_autofree gchar *wal = g_strconcat(db_path, "-wal", NULL);
        g_autofree gchar *shm = g_strconcat(db_path, "-shm", NULL);
        g_autofree gchar *yaml = g_build_filename(fixture.dir,
                                                  "sessions.yaml", NULL);

        g_unlink(db_path);
        g_unlink(wal);
        g_unlink(shm);
        g_unlink(yaml);
    }
    fixture_teardown(&fixture);
}

/*
 * The channel is finalized while a drop is still running: the request
 * holds it only weakly, so answering afterwards touches nothing and
 * sends nothing.  The same for a connection that went away and came
 * back -- the answer is not put on a connection that never asked.
 */
static void
test_session_drop_channel_gone_mid_drop(void)
{
    Fixture fixture = { 0 };
    LcClawtillaChannel *channel;
    g_autoptr(JsonObject) hello = NULL;
    g_autofree gchar *frame = NULL;
    DropProbe probe = { 0 };

    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    probe.later = TRUE;
    lc_clawtilla_channel_set_session_drop_func(channel, probe_drop, &probe,
                                               NULL);

    frame = g_strdup_printf("{\"v\":1,\"kind\":\"chat.session_drop\","
                            "\"id\":\"gone-1\",\"payload\":"
                            "{\"session_key\":\"%s\"}}",
                            "clawtilla:session:chief:01a:operator");
    write_frame(&fixture, frame);
    while (probe.held == NULL) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }

    {
        LcClawtillaChannel *dup;

        dup = lc_clawtilla_session_drop_dup_channel(probe.held);
        g_assert_true(dup == channel);
        g_object_unref(dup);
    }

    /* The channel goes; the request does not keep it */
    g_object_add_weak_pointer(G_OBJECT(channel), (gpointer *)&channel);
    g_object_unref(channel);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_assert_null(channel);
    g_assert_null(lc_clawtilla_session_drop_dup_channel(probe.held));

    /* Answered into nothing: no crash, nothing sent, marked answered */
    lc_clawtilla_session_drop_return(probe.held, TRUE, NULL, NULL);
    g_assert_true(lc_clawtilla_session_drop_is_answered(probe.held));
    g_clear_object(&probe.held);

    g_free(probe.key);
    fixture_teardown(&fixture);
}

static void
test_capabilities(void)
{
    g_autoptr(LcClawtillaChannel) channel =
        lc_clawtilla_channel_new("/tmp/x.sock", "chief");
    LcChannelCapability caps = lc_channel_get_capabilities(LC_CHANNEL(channel));

    g_assert_true((caps & LC_CHANNEL_CAPABILITY_SEND_TEXT) != 0);
    g_assert_true((caps & LC_CHANNEL_CAPABILITY_TYPING) != 0);
    g_assert_true((caps & LC_CHANNEL_CAPABILITY_STEER) != 0);
    g_assert_true((caps & LC_CHANNEL_CAPABILITY_REACTIONS) != 0);
}

static void
on_reaction_captured(LcChannel *channel, LcInboundReaction *r, gpointer data)
{
    (void)channel;
    *(LcInboundReaction **)data = lc_inbound_reaction_copy(r);
}

static gboolean
have_reaction(gpointer data)
{
    return *(LcInboundReaction **)data != NULL;
}

/*
 * Reactions over the link (Since 0.32.0): `reactions: true` on a
 * chat.message_in marks the message (and only on this link's own
 * messages); a chat.reaction from the daemon is reported; the agent's
 * reaction goes out as a chat.reaction.
 */
static void
test_reactions_over_the_link(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) envelope = NULL;
    g_autofree gchar *kind = NULL;
    g_autoptr(LcInboundReaction) got = NULL;
    InboundCapture capture = { 0 };
    JsonObject *payload;

    fixture_setup(&fixture);
    capture.fixture = &fixture;

    channel = lc_clawtilla_channel_new(fixture.socket_path, "kudu");
    g_signal_connect(channel, "message-received",
                     G_CALLBACK(on_message_received), &capture);
    g_signal_connect(channel, "reaction-received",
                     G_CALLBACK(on_reaction_captured), &got);

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    /* Marked by the daemon. */
    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"dm:kudu:user\",\"sender\":\"user\","
        "\"message_id\":\"m-41\",\"reactions\":true,"
        "\"body\":\"deploy that\""
        "}}");
    g_assert_true(pump_until(have_message, &capture, 2000));
    g_assert_true(lc_inbound_message_get_reactions(capture.received));
    lc_inbound_message_free(capture.received);
    capture.received = NULL;

    /* Not marked: absent means no. */
    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"dm:chief:kudu\",\"sender\":\"chief\","
        "\"message_id\":\"m-42\",\"body\":\"status?\""
        "}}");
    g_assert_true(pump_until(have_message, &capture, 2000));
    g_assert_false(lc_inbound_message_get_reactions(capture.received));
    lc_inbound_message_free(capture.received);
    capture.received = NULL;

    /* Someone reacted. */
    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.reaction\",\"payload\":{"
        "\"room_id\":\"dm:kudu:user\",\"sender\":\"user\","
        "\"sender_name\":\"Zach\",\"message_id\":\"m-43\","
        "\"key\":\"\\ud83d\\udc4d\",\"added\":true,\"own\":true,"
        "\"excerpt\":\"Deployed.\""
        "}}");
    g_assert_true(pump_until(have_reaction, &got, 2000));
    g_assert_cmpstr(lc_inbound_reaction_get_channel_id(got), ==, "clawtilla");
    g_assert_cmpstr(lc_inbound_reaction_get_sender_id(got), ==, "user");
    g_assert_cmpstr(lc_inbound_reaction_get_sender_name(got), ==, "Zach");
    g_assert_cmpstr(lc_inbound_reaction_get_message_id(got), ==, "m-43");
    g_assert_cmpstr(lc_inbound_reaction_get_key(got), ==, "\360\237\221\215");
    g_assert_true(lc_inbound_reaction_get_added(got));
    g_assert_true(lc_inbound_reaction_get_target_is_own(got));
    g_assert_cmpstr(lc_inbound_reaction_get_target_excerpt(got), ==, "Deployed.");

    /* The agent reacts. */
    g_assert_true(lc_channel_react(LC_CHANNEL(channel), "dm:kudu:user", "m-41",
                                   "\360\237\221\215", TRUE));
    envelope = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "chat.reaction");
    payload = json_object_get_object_member(envelope, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "room_id"), ==,
                    "dm:kudu:user");
    g_assert_cmpstr(json_object_get_string_member(payload, "message_id"), ==,
                    "m-41");
    g_assert_cmpstr(json_object_get_string_member(payload, "key"), ==,
                    "\360\237\221\215");
    g_assert_cmpstr(json_object_get_string_member(payload, "sender"), ==, "kudu");
    g_assert_true(json_object_get_boolean_member(payload, "added"));

    fixture_teardown(&fixture);
}

/* ========================================================================= */
/* chat.session_fork (VENTURE #155)                                          */
/* ========================================================================= */

/* What the fork function in the test was asked, and what it answers */
typedef struct {
    guint        calls;
    gchar       *from_key;
    gchar       *at_message;
    gchar       *new_key;
    const gchar *reason;      /* NULL = forked */
    gboolean     fail;
} ForkProbe;

static gboolean
probe_fork(LcClawtillaChannel  *channel,
           const gchar         *from_key,
           const gchar         *at_message,
           const gchar         *new_key,
           const gchar        **reason,
           GError             **error,
           gpointer             user_data)
{
    ForkProbe *probe = user_data;

    (void)channel;

    probe->calls++;
    g_free(probe->from_key);
    probe->from_key = g_strdup(from_key);
    g_free(probe->at_message);
    probe->at_message = g_strdup(at_message);
    g_free(probe->new_key);
    probe->new_key = g_strdup(new_key);

    if (probe->fail) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_DATABASE,
                            "disk on fire");
        *reason = LC_SESSION_FORK_FAILED;
        return FALSE;
    }

    *reason = probe->reason;
    return probe->reason == NULL;
}

/* One chat.session_fork; returns the chat.session_forked answering it */
static JsonObject *
fork_round_trip(Fixture *fixture, const gchar *id, const gchar *payload_json)
{
    g_autofree gchar *frame = NULL;
    g_autofree gchar *kind = NULL;
    g_autoptr(JsonObject) envelope = NULL;

    frame = g_strdup_printf("{\"v\":1,\"kind\":\"chat.session_fork\","
                            "\"id\":\"%s\",\"payload\":%s}",
                            id, payload_json);
    write_frame(fixture, frame);
    g_assert_true(pump_until(have_input, fixture, 2000));

    envelope = read_frame(fixture, &kind);
    g_assert_cmpstr(kind, ==, "chat.session_forked");
    g_assert_cmpstr(json_object_get_string_member(envelope, "id"), ==, id);

    return json_object_ref(json_object_get_object_member(envelope,
                                                         "payload"));
}

#define FORK_REQUEST                                                          \
    "{\"from_key\":\"clawtilla:session:chief:01a:operator\","                 \
    "\"at_message\":\"m-7\","                                                 \
    "\"new_key\":\"clawtilla:session:chief:01b:operator\"}"

/* "unavailable" with exactly @reason */
static void
assert_unavailable(JsonObject *answer, const gchar *reason)
{
    g_assert_cmpstr(json_object_get_string_member(answer, "mode"), ==,
                    "unavailable");
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    reason);
}

/*
 * An agent with nothing installed to fork in still answers a
 * chat.session_fork -- "unsupported", never silence.  Uses nothing but
 * the frame, so it also says what an agent without the feature does: it
 * never answers, and this fails.
 */
static void
test_session_fork_unsupported(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    JsonObject *answer;

    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    answer = fork_round_trip(&fixture, "f0", FORK_REQUEST);
    assert_unavailable(answer, "unsupported");
    g_assert_cmpstr(json_object_get_string_member(answer, "new_key"), ==,
                    "clawtilla:session:chief:01b:operator");
    json_object_unref(answer);

    fixture_teardown(&fixture);
}

/*
 * chat.session_fork is answered exactly once, with the request's id, in
 * every case (R3 at the wire): native; each unavailable reason as its
 * own string; a storage failure with its message; keys that are not
 * this channel's or a missing message id ("invalid", with an error, the
 * function not called); and an existing new_key passed on as "invalid".
 */
static void
test_session_fork_is_answered(void)
{
    static const gchar * const reasons[] = {
        LC_SESSION_FORK_CLI_CANNOT_FORK, LC_SESSION_FORK_NO_RECORD,
        LC_SESSION_FORK_LOGIN_GONE, LC_SESSION_FORK_BUSY, NULL
    };
    static const gchar * const wire[] = {
        "cli_cannot_fork", "no_record", "login_gone", "busy", NULL
    };
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    ForkProbe probe = { 0 };
    JsonObject *answer;
    guint i;

    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    lc_clawtilla_channel_set_session_fork_func(channel, probe_fork, &probe,
                                               NULL);

    /* Native: no reason, the request echoed, the function told */
    answer = fork_round_trip(&fixture, "f1", FORK_REQUEST);
    g_assert_cmpstr(json_object_get_string_member(answer, "mode"), ==,
                    "native");
    g_assert_false(json_object_has_member(answer, "reason"));
    g_assert_cmpstr(json_object_get_string_member(answer, "from_key"), ==,
                    "clawtilla:session:chief:01a:operator");
    g_assert_cmpstr(json_object_get_string_member(answer, "at_message"), ==,
                    "m-7");
    g_assert_cmpstr(json_object_get_string_member(answer, "new_key"), ==,
                    "clawtilla:session:chief:01b:operator");
    g_assert_cmpstr(probe.from_key, ==,
                    "clawtilla:session:chief:01a:operator");
    g_assert_cmpstr(probe.at_message, ==, "m-7");
    g_assert_cmpstr(probe.new_key, ==,
                    "clawtilla:session:chief:01b:operator");
    json_object_unref(answer);

    /* Each reason arrives as its own string, without an error */
    for (i = 0; reasons[i] != NULL; i++) {
        g_autofree gchar *id = g_strdup_printf("f-r%u", i);

        probe.reason = reasons[i];
        answer = fork_round_trip(&fixture, id, FORK_REQUEST);
        assert_unavailable(answer, wire[i]);
        g_assert_false(json_object_has_member(answer, "error"));
        json_object_unref(answer);
    }

    /* A failure says so, with the message */
    probe.fail = TRUE;
    answer = fork_round_trip(&fixture, "f2", FORK_REQUEST);
    assert_unavailable(answer, "failed");
    g_assert_cmpstr(json_object_get_string_member(answer, "error"), ==,
                    "disk on fire");
    json_object_unref(answer);
    probe.fail = FALSE;

    /* Not this channel's keys, or no message: invalid, func not called */
    probe.calls = 0;
    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*session_fork refused*new_key*");
    answer = fork_round_trip(&fixture, "f3",
        "{\"from_key\":\"clawtilla:session:chief:01a:operator\","
        "\"at_message\":\"m-7\","
        "\"new_key\":\"matrix:!ops:example.org:@zach:example.org\"}");
    g_test_assert_expected_messages();
    assert_unavailable(answer, "invalid");
    g_assert_nonnull(strstr(json_object_get_string_member(answer, "error"),
                            "new_key"));
    json_object_unref(answer);

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*session_fork refused*from_key*");
    answer = fork_round_trip(&fixture, "f4",
        "{\"from_key\":7,\"at_message\":\"m-7\","
        "\"new_key\":\"clawtilla:session:chief:01b:operator\"}");
    g_test_assert_expected_messages();
    assert_unavailable(answer, "invalid");
    g_assert_false(json_object_has_member(answer, "from_key"));
    json_object_unref(answer);

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*session_fork refused*at_message*");
    answer = fork_round_trip(&fixture, "f5",
        "{\"from_key\":\"clawtilla:session:chief:01a:operator\","
        "\"new_key\":\"clawtilla:session:chief:01b:operator\"}");
    g_test_assert_expected_messages();
    assert_unavailable(answer, "invalid");
    json_object_unref(answer);
    g_assert_cmpuint(probe.calls, ==, 0);

    /* An existing new_key is the fork function's "invalid", passed on */
    probe.reason = LC_SESSION_FORK_INVALID;
    answer = fork_round_trip(&fixture, "f6", FORK_REQUEST);
    assert_unavailable(answer, "invalid");
    json_object_unref(answer);

    g_free(probe.from_key);
    g_free(probe.at_message);
    g_free(probe.new_key);
    fixture_teardown(&fixture);
}

/* ── The outbound queue (VENTURE #285) ───────────────────────────── */

/*
 * A daemon that stops reading must not stop libreclaw.  Every frame used
 * to be a blocking write on the main loop, so the first one that did not
 * fit in the socket's send buffer froze every channel, timer and turn.
 *
 * These run in a child (g_test_trap_subprocess) with a deadline: against
 * the blocking writer the child hangs inside a send, and the parent sees
 * a timeout instead of the suite hanging.
 */

#define QUEUE_FRAMES       80
#define QUEUE_BODY_BYTES   (16 * 1024)   /* 80 x 16 KiB: 1.25 MiB queued */
#define QUEUE_CHILD_USEC   (60 * G_USEC_PER_SEC)

/* What the send callbacks saw, in the order they fired. */
typedef struct {
    guint    fired;
    guint    order[QUEUE_FRAMES];
    guint    calls[QUEUE_FRAMES];
    gboolean ok[QUEUE_FRAMES];
    GError  *errors[QUEUE_FRAMES];
} SendLog;

static SendLog send_log;

static void
on_queued_send(GObject *source, GAsyncResult *result, gpointer user_data)
{
    guint index = GPOINTER_TO_UINT(user_data);
    GError *error = NULL;

    g_assert_cmpuint(index, <, QUEUE_FRAMES);

    send_log.ok[index] = lc_channel_send_message_finish(LC_CHANNEL(source),
                                                        result, &error);
    send_log.errors[index] = error;
    send_log.calls[index]++;
    send_log.order[send_log.fired++] = index;
}

static void
send_log_reset(void)
{
    guint i;

    for (i = 0; i < QUEUE_FRAMES; i++)
        g_clear_error(&send_log.errors[i]);
    memset(&send_log, 0, sizeof send_log);
}

/* Every callback fired exactly once, and in the order of the sends. */
static void
assert_fired_once_in_order(void)
{
    guint i;

    g_assert_cmpuint(send_log.fired, ==, QUEUE_FRAMES);
    for (i = 0; i < QUEUE_FRAMES; i++) {
        g_assert_cmpuint(send_log.calls[i], ==, 1);
        g_assert_cmpuint(send_log.order[i], ==, i);
    }
}

/* A timer on the main loop: how often it ran, and its longest silence. */
typedef struct {
    guint  ticks;
    gint64 last;
    gint64 max_gap;
} Ticker;

static gboolean
on_tick(gpointer user_data)
{
    Ticker *ticker = user_data;
    gint64 now = g_get_monotonic_time();

    if (ticker->last != 0)
        ticker->max_gap = MAX(ticker->max_gap, now - ticker->last);
    ticker->last = now;
    ticker->ticks++;

    return G_SOURCE_CONTINUE;
}

/* Runs the default main loop for @ms milliseconds. */
static void
run_for(guint ms)
{
    gint64 deadline = g_get_monotonic_time() + (gint64)ms * 1000;

    while (g_get_monotonic_time() < deadline) {
        if (!g_main_context_iteration(NULL, FALSE))
            g_usleep(500);
    }
}

static gboolean
all_sends_fired(gpointer data)
{
    (void)data;
    return send_log.fired == QUEUE_FRAMES;
}

/* Queues QUEUE_FRAMES messages; their bodies start "#<index>:". */
static void
queue_big_messages(LcClawtillaChannel *channel)
{
    g_autofree gchar *filler = g_strnfill(QUEUE_BODY_BYTES, 'x');
    guint i;

    for (i = 0; i < QUEUE_FRAMES; i++) {
        g_autofree gchar *body = g_strdup_printf("#%05u:%s", i, filler);
        g_autoptr(LcOutboundMessage) message =
            lc_outbound_message_new("clawtilla", "standup", NULL, body,
                                    NULL, NULL);

        lc_channel_send_message_async(LC_CHANNEL(channel), message, NULL,
                                      on_queued_send, GUINT_TO_POINTER(i));
    }
}

/* Connects @channel to @fixture's socket and takes the hello off it. */
static void
connect_and_take_hello(Fixture *fixture, LcClawtillaChannel *channel)
{
    g_autoptr(JsonObject) hello = NULL;
    g_autofree gchar *kind = NULL;

    lc_clawtilla_channel_set_reconnect_backoff(channel, 0);
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, fixture, 2000));

    hello = read_frame(fixture, &kind);
    g_assert_cmpstr(kind, ==, "control.hello");
}

/* The peer's side: every line it has read, collected off the main loop. */
typedef struct {
    GDataInputStream *input;
    GPtrArray        *lines;
    gboolean          ended;
} PeerReader;

static void peer_read_next(PeerReader *reader);

static void
on_peer_line(GObject *source, GAsyncResult *result, gpointer user_data)
{
    PeerReader *reader = user_data;
    g_autoptr(GError) error = NULL;
    gchar *line;

    line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(source),
                                                result, NULL, &error);
    if (line == NULL) {
        reader->ended = TRUE;
        return;
    }

    g_ptr_array_add(reader->lines, line);
    peer_read_next(reader);
}

static void
peer_read_next(PeerReader *reader)
{
    g_data_input_stream_read_line_async(reader->input, G_PRIORITY_DEFAULT,
                                        NULL, on_peer_line, reader);
}

static gboolean
peer_has_all(gpointer data)
{
    PeerReader *reader = data;

    return reader->lines->len >= QUEUE_FRAMES && send_log.fired == QUEUE_FRAMES;
}

static void
queue_unread_peer_child(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    PeerReader reader = { 0 };
    Ticker ticker = { 0 };
    guint tick_id;
    guint ticks_while_queued;
    guint i;

    send_log_reset();
    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    connect_and_take_hello(&fixture, channel);

    tick_id = g_timeout_add(10, on_tick, &ticker);

    /* The peer reads nothing: 1.25 MiB cannot all fit in the socket. */
    queue_big_messages(channel);

    /* Every send returned, and the loop keeps turning while they wait. */
    run_for(500);
    ticks_while_queued = ticker.ticks;
    g_assert_cmpuint(ticks_while_queued, >=, 10);
    g_assert_cmpint(ticker.max_gap, <, 250 * 1000);

    /* Some are still waiting -- the queue really did back up. */
    g_assert_cmpuint(send_log.fired, <, QUEUE_FRAMES);
    g_assert_true(lc_channel_is_connected(LC_CHANNEL(channel)));

    /* Now the peer reads: every frame arrives, whole and in order. */
    reader.input = fixture.input;
    reader.lines = g_ptr_array_new_with_free_func(g_free);
    peer_read_next(&reader);
    g_assert_true(pump_until(peer_has_all, &reader, 20000));

    g_assert_cmpuint(reader.lines->len, ==, QUEUE_FRAMES);
    for (i = 0; i < QUEUE_FRAMES; i++) {
        g_autoptr(JsonParser) parser = json_parser_new();
        g_autofree gchar *prefix = g_strdup_printf("#%05u:", i);
        const gchar *line = g_ptr_array_index(reader.lines, i);
        JsonObject *envelope;
        JsonObject *payload;
        const gchar *body;

        g_assert_true(json_parser_load_from_data(parser, line, -1, NULL));
        envelope = json_node_get_object(json_parser_get_root(parser));
        g_assert_cmpstr(json_object_get_string_member(envelope, "kind"), ==,
                        "chat.message_out");
        payload = json_object_get_object_member(envelope, "payload");
        body = json_object_get_string_member(payload, "body");
        g_assert_true(g_str_has_prefix(body, prefix));
        g_assert_cmpuint(strlen(body), ==, strlen(prefix) + QUEUE_BODY_BYTES);
    }

    /* Each callback once, in send order, and every one a success. */
    assert_fired_once_in_order();
    for (i = 0; i < QUEUE_FRAMES; i++) {
        g_assert_no_error(send_log.errors[i]);
        g_assert_true(send_log.ok[i]);
    }

    /* The timer never stopped. */
    g_assert_cmpuint(ticker.ticks, >, ticks_while_queued);
    g_assert_cmpint(ticker.max_gap, <, 250 * 1000);

    g_source_remove(tick_id);
    /* The reader's input is the fixture's; the teardown frees it. */
    g_ptr_array_unref(reader.lines);
    g_clear_object(&channel);
    fixture_teardown(&fixture);
    send_log_reset();
}

static void
test_queue_unread_peer(void)
{
    if (g_test_subprocess()) {
        queue_unread_peer_child();
        return;
    }

    g_test_trap_subprocess(NULL, QUEUE_CHILD_USEC, G_TEST_SUBPROCESS_DEFAULT);
    g_test_trap_assert_passed();
}

/* How often connection-changed said FALSE. */
static void
on_connection_changed(LcChannel *channel, gboolean connected,
                      gpointer user_data)
{
    guint *downs = user_data;

    (void)channel;
    if (!connected)
        (*downs)++;
}

/*
 * The peer goes away with frames queued.  The write fails, and with it
 * every frame behind it: each callback once, in order, with an error;
 * the channel is down, said once.
 */
static void
queue_write_error_child(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    GWeakRef weak;
    guint downs = 0;
    guint first_failed = G_MAXUINT;
    guint i;

    /* The write failure is a warning; here it is expected, not fatal. */
    g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);

    send_log_reset();
    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    g_signal_connect(channel, "connection-changed",
                     G_CALLBACK(on_connection_changed), &downs);
    connect_and_take_hello(&fixture, channel);

    queue_big_messages(channel);
    run_for(100);
    g_assert_cmpuint(send_log.fired, <, QUEUE_FRAMES);

    /* The daemon dies: its end of the socket closes unread. */
    g_io_stream_close(G_IO_STREAM(fixture.accepted), NULL, NULL);
    g_clear_object(&fixture.input);
    g_clear_object(&fixture.accepted);

    g_assert_true(pump_until(all_sends_fired, NULL, 10000));
    assert_fired_once_in_order();

    /* Some went out before the close; none after the first failure. */
    for (i = 0; i < QUEUE_FRAMES; i++) {
        if (!send_log.ok[i] && first_failed == G_MAXUINT)
            first_failed = i;
        if (first_failed != G_MAXUINT) {
            g_assert_false(send_log.ok[i]);
            g_assert_nonnull(send_log.errors[i]);
            g_assert_true(send_log.errors[i]->domain == G_IO_ERROR);
        }
    }
    g_assert_cmpuint(first_failed, <, QUEUE_FRAMES);

    g_assert_false(lc_channel_is_connected(LC_CHANNEL(channel)));
    run_for(50);
    g_assert_cmpuint(downs, ==, 1);

    /* Nothing holds the channel once its sends have all answered. */
    g_weak_ref_init(&weak, channel);
    g_clear_object(&channel);
    run_for(50);
    g_assert_null(g_weak_ref_get(&weak));
    g_weak_ref_clear(&weak);

    fixture_teardown(&fixture);
    send_log_reset();
}

static void
test_queue_write_error(void)
{
    if (g_test_subprocess()) {
        queue_write_error_child();
        return;
    }

    g_test_trap_subprocess(NULL, QUEUE_CHILD_USEC, G_TEST_SUBPROCESS_DEFAULT);
    g_test_trap_assert_passed();
    g_test_trap_assert_stderr("*clawtilla: write failed*");
}

/* Disposed with frames queued: every one fails cancelled, in order. */
static void
queue_dispose_child(void)
{
    Fixture fixture = { 0 };
    LcClawtillaChannel *channel;
    GWeakRef weak;
    guint i;

    send_log_reset();
    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    connect_and_take_hello(&fixture, channel);

    queue_big_messages(channel);
    run_for(100);
    g_assert_cmpuint(send_log.fired, <, QUEUE_FRAMES);

    /* What an owner tearing down a channel with sends in flight does. */
    g_weak_ref_init(&weak, channel);
    g_object_run_dispose(G_OBJECT(channel));
    g_object_unref(channel);

    g_assert_true(pump_until(all_sends_fired, NULL, 5000));
    assert_fired_once_in_order();

    for (i = 0; i < QUEUE_FRAMES; i++) {
        if (send_log.ok[i])
            continue;
        g_assert_error(send_log.errors[i], G_IO_ERROR, G_IO_ERROR_CANCELLED);
    }
    g_assert_false(send_log.ok[QUEUE_FRAMES - 1]);

    /* The last task let go of it: the channel is gone. */
    run_for(50);
    g_assert_null(g_weak_ref_get(&weak));
    g_weak_ref_clear(&weak);

    fixture_teardown(&fixture);
    send_log_reset();
}

static void
test_queue_dispose(void)
{
    if (g_test_subprocess()) {
        queue_dispose_child();
        return;
    }

    g_test_trap_subprocess(NULL, QUEUE_CHILD_USEC, G_TEST_SUBPROCESS_DEFAULT);
    g_test_trap_assert_passed();
}

static void
on_disconnected(GObject *source, GAsyncResult *result, gpointer user_data)
{
    gboolean *done = user_data;

    g_assert_true(lc_channel_disconnect_finish(LC_CHANNEL(source), result,
                                               NULL));
    *done = TRUE;
}

static gboolean
flag_is_set(gpointer data)
{
    return *(gboolean *)data;
}

/*
 * Disconnecting while the daemon is not reading: the bye cannot get out,
 * so the disconnect gives up after its flush deadline instead of hanging,
 * and every queued frame fails cancelled.
 */
static void
queue_disconnect_child(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    gboolean done = FALSE;
    gint64 started;
    guint i;

    send_log_reset();
    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    connect_and_take_hello(&fixture, channel);

    queue_big_messages(channel);
    run_for(100);
    g_assert_cmpuint(send_log.fired, <, QUEUE_FRAMES);

    started = g_get_monotonic_time();
    lc_channel_disconnect_async(LC_CHANNEL(channel), NULL, on_disconnected,
                                &done);
    g_assert_false(lc_channel_is_connected(LC_CHANNEL(channel)));

    g_assert_true(pump_until(flag_is_set, &done, 10000));
    g_assert_cmpint(g_get_monotonic_time() - started, <, 6 * G_USEC_PER_SEC);
    g_assert_true(pump_until(all_sends_fired, NULL, 5000));
    assert_fired_once_in_order();

    for (i = 0; i < QUEUE_FRAMES; i++) {
        if (!send_log.ok[i])
            g_assert_error(send_log.errors[i], G_IO_ERROR,
                           G_IO_ERROR_CANCELLED);
    }
    g_assert_false(send_log.ok[QUEUE_FRAMES - 1]);

    g_clear_object(&channel);
    fixture_teardown(&fixture);
    send_log_reset();
}

static void
test_queue_disconnect(void)
{
    if (g_test_subprocess()) {
        queue_disconnect_child();
        return;
    }

    g_test_trap_subprocess(NULL, QUEUE_CHILD_USEC, G_TEST_SUBPROCESS_DEFAULT);
    g_test_trap_assert_passed();
}

/*
 * With room in the socket the bye still goes out on a disconnect, after
 * everything sent before it.
 */
static void
test_disconnect_says_bye(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(LcOutboundMessage) message = NULL;
    g_autoptr(JsonObject) sent = NULL;
    g_autoptr(JsonObject) bye = NULL;
    g_autofree gchar *kind = NULL;
    g_autofree gchar *bye_kind = NULL;
    gboolean done = FALSE;

    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    connect_and_take_hello(&fixture, channel);

    message = lc_outbound_message_new("clawtilla", "standup", NULL,
                                      "last words", NULL, NULL);
    lc_channel_send_message_async(LC_CHANNEL(channel), message, NULL, NULL,
                                  NULL);
    lc_channel_disconnect_async(LC_CHANNEL(channel), NULL, on_disconnected,
                                &done);
    g_assert_true(pump_until(flag_is_set, &done, 2000));

    sent = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "chat.message_out");
    bye = read_frame(&fixture, &bye_kind);
    g_assert_cmpstr(bye_kind, ==, "control.bye");

    fixture_teardown(&fixture);
}

/* ── The asynchronous connect (VENTURE #340) ─────────────────────── */

/*
 * An address that answers after a delay, or never: what the connecting
 * side sees of a daemon that is slow to take a connection.  A unix
 * connect itself never waits (a full accept queue is refused at once
 * with EAGAIN), so the wait is put in the address lookup, which
 * GSocketClient runs before every connect -- synchronously for
 * g_socket_client_connect(), asynchronously for the async connect.
 */
#define SLOW_NEVER G_MAXUINT

#define SLOW_TYPE_CONNECTABLE (slow_connectable_get_type())
G_DECLARE_FINAL_TYPE(SlowConnectable, slow_connectable, SLOW, CONNECTABLE,
                     GObject)

struct _SlowConnectable {
    GObject         parent_instance;
    GSocketAddress *address;
    guint           delay_ms;      /* SLOW_NEVER: until cancelled */
    guint           enumerations;  /* connects that asked for it */
};

#define SLOW_TYPE_ENUMERATOR (slow_enumerator_get_type())
G_DECLARE_FINAL_TYPE(SlowEnumerator, slow_enumerator, SLOW, ENUMERATOR,
                     GSocketAddressEnumerator)

struct _SlowEnumerator {
    GSocketAddressEnumerator parent_instance;
    SlowConnectable         *owner;
    gboolean                 given;
};

G_DEFINE_FINAL_TYPE(SlowEnumerator, slow_enumerator,
                    G_TYPE_SOCKET_ADDRESS_ENUMERATOR)

/* One pending async lookup: answered by its timer or its cancellable. */
typedef struct {
    GTask   *task;
    GSource *timer;
    GSource *cancel;
} SlowPending;

static void
slow_pending_finish(SlowPending *pending, GSocketAddress *address,
                    GError *error)
{
    if (pending->timer != NULL) {
        g_source_destroy(pending->timer);
        g_clear_pointer(&pending->timer, g_source_unref);
    }
    if (pending->cancel != NULL) {
        g_source_destroy(pending->cancel);
        g_clear_pointer(&pending->cancel, g_source_unref);
    }

    if (error != NULL)
        g_task_return_error(pending->task, error);
    else
        g_task_return_pointer(pending->task, address, g_object_unref);

    g_object_unref(pending->task);
    g_free(pending);
}

static gboolean
on_slow_timer(gpointer data)
{
    SlowPending *pending = data;
    SlowEnumerator *self = g_task_get_source_object(pending->task);

    slow_pending_finish(pending, g_object_ref(self->owner->address), NULL);
    return G_SOURCE_REMOVE;
}

static gboolean
on_slow_cancelled(GCancellable *cancellable, gpointer data)
{
    (void)cancellable;

    slow_pending_finish(data, NULL,
                        g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                            "lookup cancelled"));
    return G_SOURCE_REMOVE;
}

/*
 * The synchronous lookup, which only the old blocking connect used: it
 * sleeps on the calling thread, as a slow peer held the blocking connect.
 * "Never" is five seconds here, so a fail-before run ends.
 */
static GSocketAddress *
slow_enumerator_next(GSocketAddressEnumerator *enumerator,
                     GCancellable             *cancellable,
                     GError                  **error)
{
    SlowEnumerator *self = SLOW_ENUMERATOR(enumerator);

    (void)cancellable;
    (void)error;

    if (self->given)
        return NULL;
    self->given = TRUE;

    g_usleep((gulong)MIN(self->owner->delay_ms, 5000) * 1000);
    return g_object_ref(self->owner->address);
}

static void
slow_enumerator_next_async(GSocketAddressEnumerator *enumerator,
                           GCancellable             *cancellable,
                           GAsyncReadyCallback       callback,
                           gpointer                  user_data)
{
    SlowEnumerator *self = SLOW_ENUMERATOR(enumerator);
    SlowPending *pending;

    pending = g_new0(SlowPending, 1);
    pending->task = g_task_new(self, cancellable, callback, user_data);

    /* One address, then the end of the list. */
    if (self->given) {
        slow_pending_finish(pending, NULL, NULL);
        return;
    }
    self->given = TRUE;

    if (self->owner->delay_ms != SLOW_NEVER) {
        pending->timer = g_timeout_source_new(self->owner->delay_ms);
        g_source_set_callback(pending->timer, on_slow_timer, pending, NULL);
        g_source_attach(pending->timer, g_main_context_get_thread_default());
    }

    if (cancellable != NULL) {
        pending->cancel = g_cancellable_source_new(cancellable);
        g_source_set_callback(pending->cancel,
                              G_SOURCE_FUNC(on_slow_cancelled), pending,
                              NULL);
        g_source_attach(pending->cancel, g_main_context_get_thread_default());
    }
}

static GSocketAddress *
slow_enumerator_next_finish(GSocketAddressEnumerator *enumerator,
                            GAsyncResult             *result,
                            GError                  **error)
{
    (void)enumerator;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
slow_enumerator_finalize(GObject *object)
{
    g_clear_object(&SLOW_ENUMERATOR(object)->owner);
    G_OBJECT_CLASS(slow_enumerator_parent_class)->finalize(object);
}

static void
slow_enumerator_class_init(SlowEnumeratorClass *klass)
{
    GSocketAddressEnumeratorClass *enum_class =
        G_SOCKET_ADDRESS_ENUMERATOR_CLASS(klass);

    G_OBJECT_CLASS(klass)->finalize = slow_enumerator_finalize;
    enum_class->next = slow_enumerator_next;
    enum_class->next_async = slow_enumerator_next_async;
    enum_class->next_finish = slow_enumerator_next_finish;
}

static void
slow_enumerator_init(SlowEnumerator *self)
{
    (void)self;
}

static GSocketAddressEnumerator *
slow_connectable_enumerate(GSocketConnectable *connectable)
{
    SlowConnectable *self = SLOW_CONNECTABLE(connectable);
    SlowEnumerator *enumerator;

    self->enumerations++;
    enumerator = g_object_new(SLOW_TYPE_ENUMERATOR, NULL);
    enumerator->owner = g_object_ref(self);

    return G_SOCKET_ADDRESS_ENUMERATOR(enumerator);
}

static void
slow_connectable_iface_init(GSocketConnectableIface *iface)
{
    iface->enumerate = slow_connectable_enumerate;
}

G_DEFINE_FINAL_TYPE_WITH_CODE(SlowConnectable, slow_connectable,
                              G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(G_TYPE_SOCKET_CONNECTABLE,
                                                    slow_connectable_iface_init))

static void
slow_connectable_finalize(GObject *object)
{
    g_clear_object(&SLOW_CONNECTABLE(object)->address);
    G_OBJECT_CLASS(slow_connectable_parent_class)->finalize(object);
}

static void
slow_connectable_class_init(SlowConnectableClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = slow_connectable_finalize;
}

static void
slow_connectable_init(SlowConnectable *self)
{
    (void)self;
}

static SlowConnectable *
slow_connectable_new(const gchar *socket_path, guint delay_ms)
{
    SlowConnectable *self = g_object_new(SLOW_TYPE_CONNECTABLE, NULL);

    self->address = g_unix_socket_address_new(socket_path);
    self->delay_ms = delay_ms;

    return self;
}

/* What a connect_async answered, and when. */
typedef struct {
    gboolean done;
    gboolean ok;
    GError  *error;
    gint64   at;
} ConnectOutcome;

static void
on_connect_outcome(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ConnectOutcome *outcome = user_data;

    g_assert_false(outcome->done);
    outcome->ok = lc_channel_connect_finish(LC_CHANNEL(source), result,
                                            &outcome->error);
    outcome->at = g_get_monotonic_time();
    outcome->done = TRUE;
}

static gboolean
outcome_done(gpointer data)
{
    return ((ConnectOutcome *)data)->done;
}

/*
 * A connect that takes a while: the main loop keeps turning all through
 * it, and the channel comes up when the connect lands.  The blocking
 * connect held the loop for the whole wait.
 */
static void
test_connect_slow_keeps_loop_running(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(SlowConnectable) slow = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autofree gchar *kind = NULL;
    ConnectOutcome outcome = { 0 };
    Ticker ticker = { 0 };
    gint64 started;
    guint tick_id;

    fixture_setup(&fixture);
    slow = slow_connectable_new(fixture.socket_path, 400);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_set_reconnect_backoff(channel, 0);
    lc_clawtilla_channel_test_set_connectable(channel,
                                              G_SOCKET_CONNECTABLE(slow));

    tick_id = g_timeout_add(10, on_tick, &ticker);
    run_for(30);

    started = g_get_monotonic_time();
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, on_connect_outcome,
                             &outcome);

    /* connect_async returned at once: the connect is still to come. */
    g_assert_cmpint(g_get_monotonic_time() - started, <, 100 * 1000);
    g_assert_false(outcome.done);
    g_assert_true(lc_clawtilla_channel_test_is_connecting(channel));

    g_assert_true(pump_until(outcome_done, &outcome, 5000));
    g_assert_no_error(outcome.error);
    g_assert_true(outcome.ok);
    g_assert_cmpint(outcome.at - started, >=, 350 * 1000);

    /* The timer kept firing through the wait. */
    g_assert_cmpuint(ticker.ticks, >=, 15);
    g_assert_cmpint(ticker.max_gap, <, 200 * 1000);

    /* And the channel is up, hello first. */
    g_assert_true(lc_channel_is_connected(LC_CHANNEL(channel)));
    g_assert_false(lc_clawtilla_channel_test_is_connecting(channel));
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "control.hello");
    g_assert_cmpuint(slow->enumerations, ==, 1);

    g_source_remove(tick_id);
    g_clear_object(&channel);
    fixture_teardown(&fixture);
}

/*
 * Writes @text into the FIFO at @path once something has it open for
 * reading.  A non-blocking open fails with ENXIO until then; retried
 * while the loop turns, for up to five seconds.
 */
static void
feed_fifo(const gchar *path, const gchar *text)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
    gint fd = -1;

    while (g_get_monotonic_time() < deadline) {
        fd = open(path, O_WRONLY | O_NONBLOCK);
        if (fd >= 0 || errno != ENXIO)
            break;
        run_for(5);
    }
    g_assert_cmpint(fd, >=, 0);
    if (text[0] != '\0')
        g_assert_cmpint(write(fd, text, strlen(text)), ==,
                        (gssize)strlen(text));
    close(fd);
}

/*
 * The token file is read on a worker, never on the caller's loop
 * (VENTURE #399).  Here it is a FIFO nobody writes to: opening it
 * blocks until a writer comes.  The loop keeps turning all through the
 * wait, nothing is dialled without the token, and once the FIFO is fed
 * the hello carries what was written, stripped.
 */
static void
test_token_file_fifo_keeps_loop_running(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autofree gchar *kind = NULL;
    g_autofree gchar *fifo = NULL;
    ConnectOutcome outcome = { 0 };
    Ticker ticker = { 0 };
    JsonObject *payload;
    gint64 started;
    guint tick_id;

    fixture_setup(&fixture);
    fifo = g_build_filename(fixture.dir, "token", NULL);
    g_assert_cmpint(mkfifo(fifo, 0600), ==, 0);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_set_reconnect_backoff(channel, 0);
    lc_clawtilla_channel_set_token_file(channel, fifo);

    tick_id = g_timeout_add(10, on_tick, &ticker);
    run_for(30);

    started = g_get_monotonic_time();
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, on_connect_outcome,
                             &outcome);
    g_assert_cmpint(g_get_monotonic_time() - started, <, 100 * 1000);

    /* 300 ms with the read stuck: the loop runs, nothing is dialled. */
    run_for(300);
    g_assert_false(outcome.done);
    g_assert_true(lc_clawtilla_channel_test_is_connecting(channel));
    g_assert_null(fixture.accepted);
    g_assert_cmpuint(ticker.ticks, >=, 15);
    g_assert_cmpint(ticker.max_gap, <, 200 * 1000);

    feed_fifo(fifo, "  fifo-token\n");

    g_assert_true(pump_until(outcome_done, &outcome, 5000));
    g_assert_no_error(outcome.error);
    g_assert_true(outcome.ok);
    g_assert_true(pump_until(have_connection, &fixture, 2000));

    hello = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "control.hello");
    payload = json_object_get_object_member(hello, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "token"),
                    ==, "fifo-token");

    g_source_remove(tick_id);
    g_clear_object(&channel);
    g_unlink(fifo);
    fixture_teardown(&fixture);
}

/*
 * A token file that never answers is bounded by the connect deadline:
 * the caller hears G_IO_ERROR_TIMED_OUT and nothing is left in flight.
 */
static void
test_token_file_stuck_read_times_out(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autofree gchar *fifo = NULL;
    ConnectOutcome outcome = { 0 };
    gint64 started;

    fixture_setup(&fixture);
    fifo = g_build_filename(fixture.dir, "token", NULL);
    g_assert_cmpint(mkfifo(fifo, 0600), ==, 0);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_set_reconnect_backoff(channel, 0);
    lc_clawtilla_channel_set_connect_timeout(channel, 300);
    lc_clawtilla_channel_set_token_file(channel, fifo);

    started = g_get_monotonic_time();
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, on_connect_outcome,
                             &outcome);

    g_assert_true(pump_until(outcome_done, &outcome, 5000));
    g_assert_false(outcome.ok);
    g_assert_error(outcome.error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
    g_assert_cmpint(outcome.at - started, >=, 250 * 1000);
    g_assert_false(lc_clawtilla_channel_test_is_connecting(channel));
    g_assert_null(fixture.accepted);

    /* Let the worker's open() return, so no thread stays parked in it. */
    feed_fifo(fifo, "");
    run_for(50);

    g_clear_error(&outcome.error);
    g_clear_object(&channel);
    g_unlink(fifo);
    fixture_teardown(&fixture);
}

/*
 * A token file that does not exist is a warning, as it always was, and
 * not a failed start: the connect goes ahead without a token.
 */
static void
test_token_file_missing_warns(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autofree gchar *kind = NULL;
    g_autofree gchar *missing = NULL;
    ConnectOutcome outcome = { 0 };
    JsonObject *payload;

    fixture_setup(&fixture);
    missing = g_build_filename(fixture.dir, "no-such-token", NULL);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_set_reconnect_backoff(channel, 0);
    lc_clawtilla_channel_set_token_file(channel, missing);

    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "Clawtilla token file *no-such-token*");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, on_connect_outcome,
                             &outcome);
    g_assert_true(pump_until(outcome_done, &outcome, 5000));
    g_test_assert_expected_messages();

    g_assert_no_error(outcome.error);
    g_assert_true(outcome.ok);
    g_assert_true(pump_until(have_connection, &fixture, 2000));

    hello = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "control.hello");
    payload = json_object_get_object_member(hello, "payload");
    g_assert_false(json_object_has_member(payload, "token"));

    g_clear_object(&channel);
    fixture_teardown(&fixture);
}

/*
 * A connect that never lands fails at its deadline, cleanly: the
 * caller hears G_IO_ERROR_TIMED_OUT (reconnection is off), the channel
 * is down and nothing is left in flight, and the loop never stalled.
 */
static void
test_connect_times_out(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(SlowConnectable) slow = NULL;
    ConnectOutcome outcome = { 0 };
    Ticker ticker = { 0 };
    gint64 started;
    guint tick_id;

    fixture_setup(&fixture);
    slow = slow_connectable_new(fixture.socket_path, SLOW_NEVER);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_set_reconnect_backoff(channel, 0);
    lc_clawtilla_channel_set_connect_timeout(channel, 300);
    lc_clawtilla_channel_test_set_connectable(channel,
                                              G_SOCKET_CONNECTABLE(slow));

    tick_id = g_timeout_add(10, on_tick, &ticker);
    run_for(30);

    started = g_get_monotonic_time();
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, on_connect_outcome,
                             &outcome);
    g_assert_cmpint(g_get_monotonic_time() - started, <, 100 * 1000);

    g_assert_true(pump_until(outcome_done, &outcome, 5000));
    g_assert_false(outcome.ok);
    g_assert_error(outcome.error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
    g_assert_cmpint(outcome.at - started, >=, 250 * 1000);
    g_assert_cmpint(outcome.at - started, <, 3 * G_USEC_PER_SEC);

    g_assert_cmpuint(ticker.ticks, >=, 10);
    g_assert_cmpint(ticker.max_gap, <, 200 * 1000);

    g_assert_false(lc_channel_is_connected(LC_CHANNEL(channel)));
    g_assert_false(lc_clawtilla_channel_test_is_connecting(channel));
    g_assert_null(fixture.accepted);

    g_source_remove(tick_id);
    g_clear_error(&outcome.error);
    g_clear_object(&channel);
    fixture_teardown(&fixture);
}

/*
 * A daemon whose accept queue is full (listen backlog 0, one connect
 * already waiting): the connect fails at once and cleanly, and the
 * loop keeps turning.  The kernel refuses a unix connect to a full
 * queue with EAGAIN rather than holding it, so this held even with the
 * blocking connect; it pins that the async one is no worse.
 */
static void
test_connect_backlog_full(void)
{
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;
    struct sockaddr_un sa;
    ConnectOutcome outcome = { 0 };
    Ticker ticker = { 0 };
    gint held[4];
    gint listener;
    gint64 started;
    guint tick_id;
    guint i;

    dir = g_dir_make_tmp("lc-clawt-XXXXXX", NULL);
    path = g_build_filename(dir, "agents.sock", NULL);
    g_assert_cmpuint(strlen(path), <, sizeof sa.sun_path);

    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path, path, strlen(path));

    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    g_assert_cmpint(listener, >=, 0);
    g_assert_cmpint(bind(listener, (struct sockaddr *)&sa, sizeof sa), ==, 0);
    g_assert_cmpint(listen(listener, 0), ==, 0);

    /* Fill the queue: never accepted. */
    for (i = 0; i < G_N_ELEMENTS(held); i++) {
        held[i] = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
        g_assert_cmpint(held[i], >=, 0);
        (void)connect(held[i], (struct sockaddr *)&sa, sizeof sa);
    }

    channel = lc_clawtilla_channel_new(path, "chief");
    lc_clawtilla_channel_set_reconnect_backoff(channel, 0);

    tick_id = g_timeout_add(10, on_tick, &ticker);
    run_for(30);

    started = g_get_monotonic_time();
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, on_connect_outcome,
                             &outcome);
    g_assert_cmpint(g_get_monotonic_time() - started, <, 100 * 1000);

    g_assert_true(pump_until(outcome_done, &outcome, 5000));
    g_assert_false(outcome.ok);
    g_assert_nonnull(outcome.error);
    g_assert_cmpint(outcome.at - started, <, 3 * G_USEC_PER_SEC);
    g_assert_false(lc_channel_is_connected(LC_CHANNEL(channel)));
    g_assert_false(lc_clawtilla_channel_test_is_connecting(channel));

    run_for(50);
    g_assert_cmpint(ticker.max_gap, <, 200 * 1000);

    g_source_remove(tick_id);
    g_clear_error(&outcome.error);
    g_clear_object(&channel);

    for (i = 0; i < G_N_ELEMENTS(held); i++)
        close(held[i]);
    close(listener);
    g_unlink(path);
    g_rmdir(dir);
}

/* The reconnect's lookup has started: a second connect is in flight. */
static gboolean
second_enumeration(gpointer data)
{
    return SLOW_CONNECTABLE(data)->enumerations >= 2;
}

static void
on_disconnect_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    gboolean *done = user_data;

    g_assert_true(lc_channel_disconnect_finish(LC_CHANNEL(source), result,
                                               NULL));
    *done = TRUE;
}

/*
 * A disconnect during a connect cancels the connect: its caller hears
 * G_IO_ERROR_CANCELLED, nothing stays in flight, and no reconnect
 * follows.  Then disposing the channel with a connect in flight does the
 * same, and the channel is freed.
 */
static void
test_connect_drop_cancels_pending(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(SlowConnectable) slow = NULL;
    ConnectOutcome outcome = { 0 };
    ConnectOutcome second = { 0 };
    gboolean disconnected = FALSE;
    GWeakRef weak;

    fixture_setup(&fixture);
    slow = slow_connectable_new(fixture.socket_path, SLOW_NEVER);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_set_reconnect_backoff(channel, 1);
    lc_clawtilla_channel_test_set_connectable(channel,
                                              G_SOCKET_CONNECTABLE(slow));

    /* The disconnect. */
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, on_connect_outcome,
                             &outcome);
    run_for(50);
    g_assert_true(lc_clawtilla_channel_test_is_connecting(channel));

    lc_channel_disconnect_async(LC_CHANNEL(channel), NULL, on_disconnect_done,
                                &disconnected);
    g_assert_false(lc_clawtilla_channel_test_is_connecting(channel));
    g_assert_true(pump_until(outcome_done, &outcome, 2000));
    g_assert_true(pump_until(flag_is_set, &disconnected, 2000));
    g_assert_error(outcome.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_assert_false(outcome.ok);

    /* No reconnect behind it: the backoff is 1 s, and its timer may be late. */
    run_for(2500);
    g_assert_cmpuint(slow->enumerations, ==, 1);
    g_assert_false(lc_clawtilla_channel_test_is_connecting(channel));

    /* The dispose. */
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, on_connect_outcome,
                             &second);
    run_for(50);
    g_assert_true(lc_clawtilla_channel_test_is_connecting(channel));
    g_assert_cmpuint(slow->enumerations, ==, 2);

    g_weak_ref_init(&weak, channel);
    g_object_run_dispose(G_OBJECT(channel));
    g_clear_object(&channel);

    g_assert_true(pump_until(outcome_done, &second, 2000));
    g_assert_error(second.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);

    /* The connect's task was the last reference: the channel is gone. */
    run_for(50);
    g_assert_null(g_weak_ref_get(&weak));
    g_weak_ref_clear(&weak);
    g_assert_null(fixture.accepted);

    g_clear_error(&outcome.error);
    g_clear_error(&second.error);
    fixture_teardown(&fixture);
}

/*
 * A reconnect in flight answers to nobody; dropping the last reference
 * to the channel then disposes it with the connect still running.  The
 * connect is cancelled, and its completion touches nothing of the freed
 * channel (ASan holds this to account).
 */
static void
test_connect_dispose_during_reconnect(void)
{
    Fixture fixture = { 0 };
    LcClawtillaChannel *channel;
    g_autoptr(SlowConnectable) slow = NULL;
    ConnectOutcome outcome = { 0 };
    GWeakRef weak;

    fixture_setup(&fixture);
    slow = slow_connectable_new(fixture.socket_path, SLOW_NEVER);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_set_reconnect_backoff(channel, 1);
    lc_clawtilla_channel_set_connect_timeout(channel, 200);
    lc_clawtilla_channel_test_set_connectable(channel,
                                              G_SOCKET_CONNECTABLE(slow));

    /* The first connect times out: success, "will keep trying". */
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, on_connect_outcome,
                             &outcome);
    g_assert_true(pump_until(outcome_done, &outcome, 3000));
    g_assert_no_error(outcome.error);
    g_assert_true(outcome.ok);

    /*
     * The reconnect, on a 1 s backoff (a seconds timer, which GLib may
     * run up to a second late), is in flight.
     */
    g_assert_true(pump_until(second_enumeration, slow, 4000));
    g_assert_cmpuint(slow->enumerations, ==, 2);
    g_assert_true(lc_clawtilla_channel_test_is_connecting(channel));

    g_weak_ref_init(&weak, channel);
    g_object_unref(channel);
    g_assert_null(g_weak_ref_get(&weak));
    g_weak_ref_clear(&weak);

    /* The cancelled connect completes against no channel. */
    run_for(100);
    g_assert_cmpuint(slow->enumerations, ==, 2);

    fixture_teardown(&fixture);
}

/*
 * Never a second connect beside one in flight: a second connect_async
 * is refused with G_IO_ERROR_PENDING while another caller waits on the
 * first, and takes over a reconnect's attempt (which answers to nobody)
 * instead of starting its own.
 */
static void
test_connect_never_doubled(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(SlowConnectable) slow = NULL;
    ConnectOutcome first = { 0 };
    ConnectOutcome second = { 0 };
    ConnectOutcome third = { 0 };
    gboolean disconnected = FALSE;

    fixture_setup(&fixture);
    slow = slow_connectable_new(fixture.socket_path, SLOW_NEVER);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_set_reconnect_backoff(channel, 1);
    lc_clawtilla_channel_set_connect_timeout(channel, 200);
    lc_clawtilla_channel_test_set_connectable(channel,
                                              G_SOCKET_CONNECTABLE(slow));

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, on_connect_outcome,
                             &first);
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, on_connect_outcome,
                             &second);

    g_assert_true(pump_until(outcome_done, &second, 2000));
    g_assert_error(second.error, G_IO_ERROR, G_IO_ERROR_PENDING);
    g_assert_cmpuint(slow->enumerations, ==, 1);

    /* The first times out and is answered "will keep trying". */
    g_assert_true(pump_until(outcome_done, &first, 3000));
    g_assert_true(first.ok);

    /* Its reconnect starts on the 1 s backoff; a connect_async joins it. */
    g_assert_true(pump_until(second_enumeration, slow, 4000));
    g_assert_cmpuint(slow->enumerations, ==, 2);
    g_assert_true(lc_clawtilla_channel_test_is_connecting(channel));

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, on_connect_outcome,
                             &third);
    run_for(20);
    g_assert_cmpuint(slow->enumerations, ==, 2);
    g_assert_false(third.done);

    lc_channel_disconnect_async(LC_CHANNEL(channel), NULL, on_disconnect_done,
                                &disconnected);
    g_assert_true(pump_until(outcome_done, &third, 2000));
    g_assert_error(third.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_assert_true(pump_until(flag_is_set, &disconnected, 2000));
    g_assert_cmpuint(slow->enumerations, ==, 2);

    g_clear_error(&first.error);
    g_clear_error(&second.error);
    g_clear_error(&third.error);
    g_clear_object(&channel);
    fixture_teardown(&fixture);
}

/* ── The queue's bound (VENTURE #341) ───────────────────────────── */

#define QUEUE_CAP_BYTES (256 * 1024)

/* Warnings a child saw: the overflow's, and any other clawtilla one. */
static guint overflow_warnings;
static guint other_warnings;

static void
count_warnings(const gchar    *domain,
               GLogLevelFlags  level,
               const gchar    *message,
               gpointer        user_data)
{
    if ((level & G_LOG_LEVEL_WARNING) != 0 && message != NULL) {
        if (strstr(message, "clawtilla: send queue full") != NULL)
            overflow_warnings++;
        else if (strstr(message, "clawtilla:") != NULL)
            other_warnings++;
    }

    g_log_default_handler(domain, level, message, user_data);
}

/*
 * A daemon that accepts and never reads, while far more than the bound
 * is sent: the queue never holds more than the bound once a send has
 * returned, and the send that takes it over breaks the connection once
 * -- one warning naming the size, connection-changed(FALSE) once -- and
 * every queued frame fails in send order with G_IO_ERROR_NO_SPACE.
 * Sends after the break fail at once as on any dead link.
 */
static void
queue_cap_child(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autofree gchar *filler = g_strnfill(QUEUE_BODY_BYTES, 'x');
    GWeakRef weak;
    gsize peak = 0;
    guint downs = 0;
    guint first_failed = G_MAXUINT;
    guint no_space = 0;
    guint i;

    /* The overflow is a warning; here it is expected, not fatal. */
    g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
    g_log_set_default_handler(count_warnings, NULL);

    send_log_reset();
    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    g_signal_connect(channel, "connection-changed",
                     G_CALLBACK(on_connection_changed), &downs);
    connect_and_take_hello(&fixture, channel);
    lc_clawtilla_channel_set_max_queued_bytes(channel, QUEUE_CAP_BYTES);

    /* 1.25 MiB against a 256 KiB bound; the peer reads nothing. */
    for (i = 0; i < QUEUE_FRAMES; i++) {
        g_autofree gchar *body = g_strdup_printf("#%05u:%s", i, filler);
        g_autoptr(LcOutboundMessage) message =
            lc_outbound_message_new("clawtilla", "standup", NULL, body,
                                    NULL, NULL);
        gsize queued;

        lc_channel_send_message_async(LC_CHANNEL(channel), message, NULL,
                                      on_queued_send, GUINT_TO_POINTER(i));

        /* Never over the bound once the send has returned. */
        queued = lc_clawtilla_channel_test_get_queued_bytes(channel);
        g_assert_cmpuint(queued, <=, QUEUE_CAP_BYTES);
        peak = MAX(peak, queued);
    }

    /* The queue really did back up before it broke. */
    g_assert_cmpuint(peak, >, QUEUE_CAP_BYTES / 2);

    /* Broken by a send, at once: down, said once, one warning. */
    g_assert_false(lc_channel_is_connected(LC_CHANNEL(channel)));
    g_assert_cmpuint(downs, ==, 1);
    g_assert_cmpuint(overflow_warnings, ==, 1);

    /* Each callback once, in send order. */
    g_assert_true(pump_until(all_sends_fired, NULL, 10000));
    assert_fired_once_in_order();

    /*
     * Some went out; from the first failure on, every one failed: the
     * queued ones with G_IO_ERROR_NO_SPACE, then those sent after the
     * break with the channel's "not connected".
     */
    for (i = 0; i < QUEUE_FRAMES; i++) {
        if (!send_log.ok[i] && first_failed == G_MAXUINT)
            first_failed = i;
        if (first_failed == G_MAXUINT) {
            g_assert_no_error(send_log.errors[i]);
            continue;
        }

        g_assert_false(send_log.ok[i]);
        g_assert_nonnull(send_log.errors[i]);
        if (g_error_matches(send_log.errors[i], G_IO_ERROR,
                            G_IO_ERROR_NO_SPACE)) {
            /* No queued frame fails after one refused outright. */
            g_assert_cmpuint(no_space, ==, i - first_failed);
            no_space++;
        } else {
            g_assert_error(send_log.errors[i], LC_ERROR,
                           LC_ERROR_CHANNEL_SEND);
        }
    }
    g_assert_cmpuint(first_failed, >, 0);
    g_assert_cmpuint(no_space, >, 1);
    g_assert_nonnull(strstr(send_log.errors[first_failed]->message,
                            "byte limit"));

    /* Nothing more: no second break, no per-frame warnings. */
    run_for(50);
    g_assert_cmpuint(downs, ==, 1);
    g_assert_cmpuint(overflow_warnings, ==, 1);
    g_assert_cmpuint(other_warnings, ==, 0);
    g_assert_cmpuint(lc_clawtilla_channel_test_get_queued_bytes(channel),
                     ==, 0);

    /* Nothing holds the channel once its sends have all answered. */
    g_weak_ref_init(&weak, channel);
    g_clear_object(&channel);
    run_for(50);
    g_assert_null(g_weak_ref_get(&weak));
    g_weak_ref_clear(&weak);

    fixture_teardown(&fixture);
    send_log_reset();
}

static void
test_queue_cap(void)
{
    if (g_test_subprocess()) {
        queue_cap_child();
        return;
    }

    g_test_trap_subprocess(NULL, QUEUE_CHILD_USEC, G_TEST_SUBPROCESS_DEFAULT);
    g_test_trap_assert_passed();
    g_test_trap_assert_stderr("*clawtilla: send queue full: * bytes queued "
                              "for the daemon, over the 262144 byte limit*");
}

/*
 * Under the bound nothing changes: a backed-up queue that stays below it
 * keeps every frame, and they all arrive once the peer reads.
 */
static void
queue_under_cap_child(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    PeerReader reader = { 0 };
    guint i;

    g_log_set_default_handler(count_warnings, NULL);

    send_log_reset();
    fixture_setup(&fixture);

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    connect_and_take_hello(&fixture, channel);

    /* 1.25 MiB queued against a 2 MiB bound. */
    lc_clawtilla_channel_set_max_queued_bytes(channel, 2 * 1024 * 1024);
    queue_big_messages(channel);
    run_for(100);
    g_assert_cmpuint(send_log.fired, <, QUEUE_FRAMES);
    g_assert_cmpuint(lc_clawtilla_channel_test_get_queued_bytes(channel),
                     >, 0);
    g_assert_true(lc_channel_is_connected(LC_CHANNEL(channel)));

    reader.input = fixture.input;
    reader.lines = g_ptr_array_new_with_free_func(g_free);
    peer_read_next(&reader);
    g_assert_true(pump_until(peer_has_all, &reader, 20000));

    assert_fired_once_in_order();
    for (i = 0; i < QUEUE_FRAMES; i++)
        g_assert_true(send_log.ok[i]);
    g_assert_cmpuint(overflow_warnings, ==, 0);
    g_assert_cmpuint(lc_clawtilla_channel_test_get_queued_bytes(channel),
                     ==, 0);

    g_ptr_array_unref(reader.lines);
    g_clear_object(&channel);
    fixture_teardown(&fixture);
    send_log_reset();
}

static void
test_queue_under_cap(void)
{
    if (g_test_subprocess()) {
        queue_under_cap_child();
        return;
    }

    g_test_trap_subprocess(NULL, QUEUE_CHILD_USEC, G_TEST_SUBPROCESS_DEFAULT);
    g_test_trap_assert_passed();
}

/*
 * The connect's deadline bounds the connect and nothing after it
 * (VENTURE #429).  g_socket_client_set_timeout() hands its value on to
 * the connected socket, so a link that sat idle for longer than the
 * connect timeout failed its pending read with "Socket I/O timed out",
 * was taken for a dead daemon and torn down -- and the daemon's next
 * frame went into the closed link.  A 500 ms deadline (a 1 s socket
 * timeout, rounded up) and a 2 s quiet spell: the link must still be up
 * and the frame sent after it must arrive.
 */
static void
test_connect_timeout_is_not_an_idle_timeout(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    InboundCapture capture = { 0 };
    GLogLevelFlags fatal;
    guint downs = 0;

    /*
     * The old read failure is a warning; let it through so the failure
     * is the assertion below, which says what went wrong.
     */
    fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);

    fixture_setup(&fixture);
    capture.fixture = &fixture;

    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_set_connect_timeout(channel, 500);
    g_signal_connect(channel, "message-received",
                     G_CALLBACK(on_message_received), &capture);
    g_signal_connect(channel, "connection-changed",
                     G_CALLBACK(on_connection_changed), &downs);
    connect_and_take_hello(&fixture, channel);

    /* Idle, with the loop running so a read failure would be seen. */
    run_for(2000);

    g_assert_cmpuint(downs, ==, 0);
    g_assert_true(lc_channel_is_connected(LC_CHANNEL(channel)));

    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"standup\",\"sender\":\"researcher\","
        "\"body\":\"after a quiet spell\""
        "}}");

    g_assert_true(pump_until(have_message, &capture, 2000));
    g_assert_cmpstr(lc_inbound_message_get_body(capture.received),
                    ==, "after a quiet spell");
    g_assert_cmpuint(downs, ==, 0);

    lc_inbound_message_free(capture.received);
    g_clear_object(&channel);
    fixture_teardown(&fixture);
    g_log_set_always_fatal(fatal);
}

static gboolean hello_has_feature(JsonObject *hello, const gchar *name);

/* ── matrix.tool / matrix.tool_result (Since 0.44.0, VENTURE #735) ── */

/*
 * A Matrix channel stand-in: `rooms` answers at once (and tries to set
 * `ok` and `reason` itself, which the link must not let it), `send`
 * fails as not joined, `history` is held until the test answers it.
 */
#define FAKE_TYPE_TOOLS (fake_tools_get_type())
G_DECLARE_FINAL_TYPE(FakeTools, fake_tools, FAKE, TOOLS, GObject)

struct _FakeTools {
    GObject parent_instance;
    guint   calls;
    GTask  *held;
};

static void fake_tools_iface_init(LcMatrixToolsInterface *iface);

G_DEFINE_TYPE_WITH_CODE(FakeTools, fake_tools, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(LC_TYPE_MATRIX_TOOLS,
                                              fake_tools_iface_init))

static void
fake_tools_dispose(GObject *object)
{
    g_clear_object(&FAKE_TOOLS(object)->held);
    G_OBJECT_CLASS(fake_tools_parent_class)->dispose(object);
}

static void
fake_tools_class_init(FakeToolsClass *klass)
{
    G_OBJECT_CLASS(klass)->dispose = fake_tools_dispose;
}

static void
fake_tools_init(FakeTools *self)
{
    (void)self;
}

static void
fake_tools_call_async(LcMatrixTools      *tools,
                      JsonObject         *request,
                      GCancellable       *cancellable,
                      GAsyncReadyCallback callback,
                      gpointer            user_data)
{
    FakeTools *self = FAKE_TOOLS(tools);
    g_autoptr(GTask) task = g_task_new(self, cancellable, callback,
                                       user_data);
    const gchar *action = json_object_get_string_member(request, "action");

    self->calls++;
    if (g_str_equal(action, "rooms")) {
        JsonObject *answer = json_object_new();

        json_object_set_array_member(answer, "rooms", json_array_new());
        json_object_set_boolean_member(answer, "ok", FALSE);
        json_object_set_string_member(answer, "reason", "spoofed");
        g_task_return_pointer(task, answer,
                              (GDestroyNotify)json_object_unref);
        return;
    }
    if (g_str_equal(action, "history")) {
        g_clear_object(&self->held);
        self->held = g_steal_pointer(&task);
        return;
    }
    g_task_return_new_error(task, LC_MATRIX_TOOLS_ERROR,
                            LC_MATRIX_TOOLS_ERROR_NOT_JOINED,
                            "this account has not joined !x:example.org");
}

static JsonObject *
fake_tools_call_finish(LcMatrixTools *tools,
                       GAsyncResult  *result,
                       GError       **error)
{
    (void)tools;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
fake_tools_iface_init(LcMatrixToolsInterface *iface)
{
    iface->call_async = fake_tools_call_async;
    iface->call_finish = fake_tools_call_finish;
}

/* Sends one matrix.tool; returns the payload of its answer. */
static JsonObject *
tool_round_trip(Fixture *fixture, const gchar *id, const gchar *payload_json)
{
    g_autofree gchar *frame = NULL;
    g_autofree gchar *kind = NULL;
    g_autoptr(JsonObject) envelope = NULL;

    frame = g_strdup_printf("{\"v\":1,\"kind\":\"matrix.tool\","
                            "\"id\":\"%s\",\"payload\":%s}", id,
                            payload_json);
    write_frame(fixture, frame);
    g_assert_true(pump_until(have_input, fixture, 2000));

    envelope = read_frame(fixture, &kind);
    g_assert_cmpstr(kind, ==, "matrix.tool_result");
    g_assert_cmpstr(json_object_get_string_member(envelope, "id"), ==, id);
    return json_object_ref(json_object_get_object_member(envelope,
                                                         "payload"));
}

/*
 * matrix.tool is answered once per request, echoing its id: without a
 * Matrix channel that can act "unsupported" (and the hello does not
 * offer the feature); an unknown action "invalid", the channel never
 * asked; an answer's members copied in, its own `ok` and `reason` not;
 * a refusal's reason and words; a held request answered when the
 * channel finishes it; a Matrix channel that went away "unsupported".
 */
static void
test_matrix_tool_is_answered(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) bare = NULL;
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    FakeTools *tools;
    JsonObject *answer;

    /* ---- No Matrix channel ---- */
    fixture_setup(&fixture);
    bare = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(bare), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);
    g_assert_false(hello_has_feature(hello, "matrix_tools"));
    answer = tool_round_trip(&fixture, "t0", "{\"action\":\"rooms\"}");
    g_assert_false(json_object_get_boolean_member(answer, "ok"));
    g_assert_cmpstr(json_object_get_string_member(answer, "action"), ==,
                    "rooms");
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "unsupported");
    json_object_unref(answer);
    g_clear_pointer(&hello, json_object_unref);
    fixture_teardown(&fixture);
    g_clear_object(&bare);

    /* ---- With one ---- */
    memset(&fixture, 0, sizeof(fixture));
    fixture_setup(&fixture);
    tools = g_object_new(FAKE_TYPE_TOOLS, NULL);
    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_set_matrix_tools(channel, LC_MATRIX_TOOLS(tools));
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);
    g_assert_true(hello_has_feature(hello, "matrix_tools"));

    answer = tool_round_trip(&fixture, "t1", "{\"action\":\"steal\"}");
    g_assert_false(json_object_get_boolean_member(answer, "ok"));
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "invalid");
    json_object_unref(answer);
    answer = tool_round_trip(&fixture, "t1b", "{\"room\":\"!x:example.org\"}");
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "invalid");
    json_object_unref(answer);
    g_assert_cmpuint(tools->calls, ==, 0);

    answer = tool_round_trip(&fixture, "t2", "{\"action\":\"rooms\"}");
    g_assert_true(json_object_get_boolean_member(answer, "ok"));
    g_assert_cmpstr(json_object_get_string_member(answer, "action"), ==,
                    "rooms");
    g_assert_true(json_object_has_member(answer, "rooms"));
    g_assert_false(json_object_has_member(answer, "reason"));
    json_object_unref(answer);

    answer = tool_round_trip(&fixture, "t3",
                             "{\"action\":\"send\",\"room\":\"!x:example.org\","
                             "\"body\":\"hi\"}");
    g_assert_false(json_object_get_boolean_member(answer, "ok"));
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "not_joined");
    g_assert_nonnull(strstr(json_object_get_string_member(answer, "error"),
                            "!x:example.org"));
    json_object_unref(answer);

    /* Held: nothing until the channel answers, then exactly that. */
    write_frame(&fixture, "{\"v\":1,\"kind\":\"matrix.tool\",\"id\":\"t4\","
                          "\"payload\":{\"action\":\"history\","
                          "\"room\":\"!x:example.org\"}}");
    g_assert_false(pump_until(have_input, &fixture, 300));
    g_assert_nonnull(tools->held);
    {
        JsonObject *result = json_object_new();
        g_autofree gchar *kind = NULL;
        g_autoptr(JsonObject) envelope = NULL;
        GTask *held = g_steal_pointer(&tools->held);
        JsonObject *payload;

        json_object_set_array_member(result, "messages", json_array_new());
        g_task_return_pointer(held, result,
                              (GDestroyNotify)json_object_unref);
        g_object_unref(held);
        g_assert_true(pump_until(have_input, &fixture, 2000));
        envelope = read_frame(&fixture, &kind);
        g_assert_cmpstr(kind, ==, "matrix.tool_result");
        g_assert_cmpstr(json_object_get_string_member(envelope, "id"), ==,
                        "t4");
        payload = json_object_get_object_member(envelope, "payload");
        g_assert_true(json_object_get_boolean_member(payload, "ok"));
        g_assert_cmpstr(json_object_get_string_member(payload, "action"), ==,
                        "history");
        g_assert_true(json_object_has_member(payload, "messages"));
    }

    /* The Matrix channel goes away: the link holds it weakly. */
    g_object_unref(tools);
    answer = tool_round_trip(&fixture, "t5", "{\"action\":\"rooms\"}");
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "unsupported");
    json_object_unref(answer);

    fixture_teardown(&fixture);
    g_clear_object(&channel);
}

/* ── matrix.verify / matrix.verification (Since 0.42.0, VENTURE #595) ── */

typedef struct {
    guint              calls;
    gchar             *action;
    gchar             *password;   /* what the request handed out */
    gboolean           password_in_payload;
    gboolean           reset;
    gchar             *id;
    gchar             *decision;
    LcClawtillaVerify *held;       /* answered later by the test */
    gboolean           discard;    /* answer nothing, keep nothing */
} VerifyProbe;

static void
probe_verify(LcClawtillaChannel *channel,
             LcClawtillaVerify  *verify,
             gpointer            user_data)
{
    VerifyProbe *probe = user_data;
    const gchar *action = lc_clawtilla_verify_get_action(verify);

    (void)channel;

    probe->calls++;
    g_free(probe->action);
    probe->action = g_strdup(action);
    g_free(probe->password);
    probe->password = g_strdup(lc_clawtilla_verify_get_password(verify));
    probe->password_in_payload =
        lc_clawtilla_verify_get_string(verify, "password") != NULL;
    probe->reset = lc_clawtilla_verify_get_boolean(verify, "reset");
    g_free(probe->id);
    probe->id = g_strdup(lc_clawtilla_verify_get_string(verify, "id"));
    g_free(probe->decision);
    probe->decision = g_strdup(lc_clawtilla_verify_get_string(verify,
                                                              "decision"));

    if (probe->discard)
        return;

    if (g_str_equal(action, "bootstrap")) {
        g_clear_object(&probe->held);
        probe->held = g_object_ref(verify);
        return;
    }
    if (g_str_equal(action, "decide")) {
        g_autoptr(GError) error = NULL;

        g_set_error_literal(&error, LC_VERIFICATION_ERROR,
                            LC_VERIFICATION_ERROR_WRONG_STATE,
                            "verification 'v1' is requested");
        lc_clawtilla_verify_return(verify, NULL, error);
        return;
    }
    {
        g_autoptr(JsonObject) result = json_object_new();

        json_object_set_array_member(result, "verifications",
                                     json_array_new());
        json_object_set_boolean_member(result, "cross_signing", FALSE);
        lc_clawtilla_verify_return(verify, result, NULL);
    }
}

static void
verify_probe_clear(VerifyProbe *probe)
{
    g_free(probe->action);
    g_free(probe->password);
    g_free(probe->id);
    g_free(probe->decision);
    g_clear_object(&probe->held);
}

/* Sends one matrix.verify; returns the payload of its answer. */
static JsonObject *
verify_round_trip(Fixture *fixture, const gchar *id, const gchar *payload_json)
{
    g_autofree gchar *frame = NULL;
    g_autofree gchar *kind = NULL;
    g_autoptr(JsonObject) envelope = NULL;

    frame = g_strdup_printf("{\"v\":1,\"kind\":\"matrix.verify\","
                            "\"id\":\"%s\",\"payload\":%s}", id,
                            payload_json);
    write_frame(fixture, frame);
    g_assert_true(pump_until(have_input, fixture, 2000));

    envelope = read_frame(fixture, &kind);
    g_assert_cmpstr(kind, ==, "matrix.verify_result");
    g_assert_cmpstr(json_object_get_string_member(envelope, "id"), ==, id);
    return json_object_ref(json_object_get_object_member(envelope,
                                                         "payload"));
}

/* Whether @hello's features list @name. */
static gboolean
hello_has_feature(JsonObject *hello, const gchar *name)
{
    JsonObject *payload = json_object_get_object_member(hello, "payload");
    JsonArray *features = json_object_get_array_member(payload, "features");
    guint i;

    for (i = 0; i < json_array_get_length(features); i++)
        if (g_strcmp0(json_array_get_string_element(features, i), name) == 0)
            return TRUE;
    return FALSE;
}

/*
 * matrix.verify is answered once per request, echoing its id: without a
 * function "unsupported" (and the hello does not offer the feature); an
 * unknown action "invalid"; a list at once; a decision's error with its
 * reason; a bootstrap later, its password handed to the function and
 * never left in the payload; a request released unanswered "failed".
 */
static void
test_matrix_verify_is_answered(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) bare = NULL;
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) result = NULL;
    VerifyProbe probe = { 0 };
    JsonObject *answer;

    /* ---- Nothing to verify ---- */
    fixture_setup(&fixture);
    bare = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(bare), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);
    g_assert_false(hello_has_feature(hello, "matrix_verify"));
    answer = verify_round_trip(&fixture, "m0", "{\"action\":\"list\"}");
    g_assert_false(json_object_get_boolean_member(answer, "ok"));
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "unsupported");
    json_object_unref(answer);
    g_clear_pointer(&hello, json_object_unref);
    fixture_teardown(&fixture);
    g_clear_object(&bare);

    /* ---- With a function ---- */
    memset(&fixture, 0, sizeof(fixture));
    fixture_setup(&fixture);
    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_set_verify_func(channel, probe_verify, &probe, NULL);
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);
    g_assert_true(hello_has_feature(hello, "matrix_verify"));

    /* An action nobody knows: refused here, the function not called. */
    answer = verify_round_trip(&fixture, "m1", "{\"action\":\"steal\"}");
    g_assert_false(json_object_get_boolean_member(answer, "ok"));
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "invalid");
    json_object_unref(answer);
    g_assert_cmpuint(probe.calls, ==, 0);

    /* A list, answered at once with the function's members. */
    answer = verify_round_trip(&fixture, "m2", "{\"action\":\"list\"}");
    g_assert_true(json_object_get_boolean_member(answer, "ok"));
    g_assert_cmpstr(json_object_get_string_member(answer, "action"), ==,
                    "list");
    g_assert_true(json_object_has_member(answer, "verifications"));
    g_assert_false(json_object_get_boolean_member(answer, "cross_signing"));
    json_object_unref(answer);

    /* A decision the verifier refuses: its reason, its words. */
    answer = verify_round_trip(&fixture, "m3",
        "{\"action\":\"decide\",\"id\":\"v1\",\"decision\":\"match\"}");
    g_assert_cmpstr(probe.id, ==, "v1");
    g_assert_cmpstr(probe.decision, ==, "match");
    g_assert_false(json_object_get_boolean_member(answer, "ok"));
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "wrong_state");
    g_assert_nonnull(strstr(json_object_get_string_member(answer, "error"),
                            "requested"));
    json_object_unref(answer);

    /* A bootstrap: the password reaches the function, not the payload;
     * the answer comes when the function gives it. */
    write_frame(&fixture, "{\"v\":1,\"kind\":\"matrix.verify\",\"id\":\"m4\","
                          "\"payload\":{\"action\":\"bootstrap\","
                          "\"password\":\"hunter2\",\"reset\":true}}");
    g_assert_true(pump_until(have_input, &fixture, 300) == FALSE);
    g_assert_cmpstr(probe.action, ==, "bootstrap");
    g_assert_cmpstr(probe.password, ==, "hunter2");
    g_assert_false(probe.password_in_payload);
    g_assert_true(probe.reset);
    g_assert_nonnull(probe.held);
    g_assert_false(lc_clawtilla_verify_is_answered(probe.held));

    result = json_object_new();
    json_object_set_string_member(result, "recovery_key", "EsT1 abcd");
    json_object_set_boolean_member(result, "ok", FALSE);  /* not ours to set */
    lc_clawtilla_verify_return(probe.held, result, NULL);
    g_assert_true(lc_clawtilla_verify_is_answered(probe.held));
    g_assert_null(lc_clawtilla_verify_get_password(probe.held));
    g_assert_true(pump_until(have_input, &fixture, 2000));
    {
        g_autofree gchar *kind = NULL;
        g_autoptr(JsonObject) envelope = read_frame(&fixture, &kind);
        JsonObject *payload;

        g_assert_cmpstr(kind, ==, "matrix.verify_result");
        g_assert_cmpstr(json_object_get_string_member(envelope, "id"), ==,
                        "m4");
        payload = json_object_get_object_member(envelope, "payload");
        g_assert_true(json_object_get_boolean_member(payload, "ok"));
        g_assert_cmpstr(json_object_get_string_member(payload,
                                                      "recovery_key"), ==,
                        "EsT1 abcd");
        g_assert_false(json_object_has_member(payload, "password"));
    }
    g_clear_object(&probe.held);

    /* Released unanswered: still one answer, "failed". */
    probe.discard = TRUE;
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*released without an answer*");
    answer = verify_round_trip(&fixture, "m5", "{\"action\":\"list\"}");
    g_test_assert_expected_messages();
    g_assert_false(json_object_get_boolean_member(answer, "ok"));
    g_assert_cmpstr(json_object_get_string_member(answer, "reason"), ==,
                    "failed");
    json_object_unref(answer);

    fixture_teardown(&fixture);
    g_clear_object(&channel);
    verify_probe_clear(&probe);
}

/*
 * matrix.verification: a flow's snapshot goes out as it moves -- with the
 * emoji, their names and the decimals once they exist, and nothing else
 * -- and an open flow is sent again after the next hello, so a restarted
 * daemon still shows it.  An ended flow is not.
 */
static void
test_matrix_verification_is_sent(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(LcVerification) open_flow = NULL;
    g_autoptr(LcVerification) ended = NULL;
    g_autoptr(LcVerification) sas = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) again = NULL;
    g_autoptr(JsonObject) live = NULL;
    g_autofree gchar *kind = NULL;
    g_autofree gchar *live_kind = NULL;
    static const gchar *const symbols[] = { "🐶", "🐱", "🦁", "🐎", "🦄",
                                            "🐷", "🐘", NULL };
    static const gchar *const names[] = { "Dog", "Cat", "Lion", "Horse",
                                          "Unicorn", "Pig", "Elephant",
                                          NULL };
    static const guint16 decimals[3] = { 1234, 5678, 9012 };
    JsonObject *payload;
    JsonArray *emoji;

    fixture_setup(&fixture);
    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");

    /* Before the connection: one open flow, one that already ended. */
    open_flow = lc_verification_new("v-open", "matrix",
                                    LC_VERIFICATION_STATE_REQUESTED,
                                    "@alice:example.org", "ALICEDEV", NULL,
                                    FALSE);
    lc_clawtilla_channel_send_verification(channel, open_flow);
    ended = lc_verification_new("v-ended", "matrix",
                                LC_VERIFICATION_STATE_REQUESTED,
                                "@bob:example.org", "BOBDEV", NULL, FALSE);
    lc_clawtilla_channel_send_verification(channel, ended);
    g_clear_object(&ended);
    ended = lc_verification_new("v-ended", "matrix",
                                LC_VERIFICATION_STATE_CANCELLED,
                                "@bob:example.org", "BOBDEV", NULL, FALSE);
    lc_verification_set_cancelled(ended, "m.user", "cancelled by the user");
    lc_clawtilla_channel_send_verification(channel, ended);

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);
    again = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "matrix.verification");
    payload = json_object_get_object_member(again, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "id"), ==,
                    "v-open");
    g_assert_cmpstr(json_object_get_string_member(payload, "state"), ==,
                    "requested");
    g_assert_cmpstr(json_object_get_string_member(payload, "other_device"),
                    ==, "ALICEDEV");
    g_assert_false(json_object_has_member(payload, "emoji"));
    g_assert_false(pump_until(have_input, &fixture, 200));

    /* Live: the emoji, named, and the decimals. */
    sas = lc_verification_new("v-open", "matrix", LC_VERIFICATION_STATE_SAS,
                              "@alice:example.org", "ALICEDEV", NULL, FALSE);
    lc_verification_set_sas(sas, symbols, names, decimals);
    lc_clawtilla_channel_send_verification(channel, sas);
    g_assert_true(pump_until(have_input, &fixture, 2000));
    live = read_frame(&fixture, &live_kind);
    g_assert_cmpstr(live_kind, ==, "matrix.verification");
    payload = json_object_get_object_member(live, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "state"), ==,
                    "sas");
    emoji = json_object_get_array_member(payload, "emoji");
    g_assert_cmpuint(json_array_get_length(emoji), ==, 7);
    g_assert_cmpstr(json_object_get_string_member(
                        json_array_get_object_element(emoji, 4), "name"),
                    ==, "Unicorn");
    g_assert_cmpint(json_array_get_int_element(
                        json_object_get_array_member(payload, "decimals"), 2),
                    ==, 9012);
    g_assert_cmpuint(json_object_get_size(payload), ==, 8);

    fixture_teardown(&fixture);
    g_clear_object(&channel);
}

/* ── Secrets wiped from the link's buffers (VENTURE #595 review) ── */

typedef struct {
    guint lines;          /* "line" buffers seen */
    guint dirty_lines;    /* ... of which not all zero */
    guint frames;         /* secret "frame" buffers seen */
    guint dirty_frames;
    guint answers;
    guint dirty_answers;
    guint passwords;      /* a parsed tree's "payload.password" (#605) */
    guint dirty_passwords;
} WipeLog;

static WipeLog wipe_log;

static gboolean
all_zero(gconstpointer data, gsize length)
{
    const guint8 *p = data;
    gsize i;

    for (i = 0; i < length; i++)
        if (p[i] != 0)
            return FALSE;
    return TRUE;
}

static void
record_wipe(const gchar *what, gconstpointer data, gsize length)
{
    gboolean zero = all_zero(data, length);

    if (g_str_equal(what, "line")) {
        wipe_log.lines++;
        wipe_log.dirty_lines += zero ? 0 : 1;
    } else if (g_str_equal(what, "frame")) {
        wipe_log.frames++;
        wipe_log.dirty_frames += zero ? 0 : 1;
    } else if (g_str_equal(what, "answer")) {
        wipe_log.answers++;
        wipe_log.dirty_answers += zero ? 0 : 1;
    } else if (g_str_equal(what, "password")) {
        wipe_log.passwords++;
        wipe_log.dirty_passwords += zero ? 0 : 1;
    }
}

/*
 * Every line read is wiped before it is freed, whatever became of it --
 * a malformed frame, one that does not decode, one over the size limit,
 * not only a matrix.verify that decoded: each of those may carry the
 * account's password.  And a matrix.verify_result carrying a recovery
 * key is a secret frame: its queued bytes, and the answer's own copy of
 * the key, are zero by the time they are freed.
 */
/* A frame written from another thread (see the size-limit case). */
static struct {
    Fixture     *fixture;
    const gchar *text;
} big_frame;

static gint big_frame_written;   /* atomic: the writer returned */

static gpointer
write_big_frame(gpointer data)
{
    (void)data;
    write_frame(big_frame.fixture, big_frame.text);
    g_atomic_int_set(&big_frame_written, 1);
    return NULL;
}

/* Runs the loop until @n lines have been wiped, or @max_ms passes. */
static gboolean
pump_until_lines(guint n, guint max_ms)
{
    guint waited = 0;

    while (wipe_log.lines < n && waited < max_ms) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
        waited++;
    }
    return wipe_log.lines >= n;
}

static void
test_matrix_verify_secrets_wiped(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) result = NULL;
    VerifyProbe probe = { 0 };
    guint before;

    memset(&wipe_log, 0, sizeof(wipe_log));
    lc_clawtilla_channel_test_set_wipe_hook(record_wipe);

    fixture_setup(&fixture);
    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_set_verify_func(channel, probe_verify, &probe, NULL);
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    /* The channel warns about the broken ones; those warnings are the
     * point here, not failures. */
    g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);

    /* Not JSON at all, with a password in it. */
    before = wipe_log.lines;
    write_frame(&fixture, "{\"v\":1,\"kind\":\"matrix.verify\",\"payload\":"
                          "{\"password\":\"hunter2\"");
    g_assert_true(pump_until_lines(before + 1, 2000));

    /* JSON, but not an envelope (no kind): the parsed tree's copy of
     * the password is wiped too, not only the line (#605). */
    before = wipe_log.lines;
    write_frame(&fixture, "{\"v\":1,\"payload\":{\"password\":\"hunter2\"}}");
    g_assert_true(pump_until_lines(before + 1, 2000));
    g_assert_cmpuint(wipe_log.passwords, ==, 1);
    g_assert_cmpuint(wipe_log.dirty_passwords, ==, 0);

    /* A well-formed envelope of another kind carrying one: the same. */
    before = wipe_log.lines;
    write_frame(&fixture, "{\"v\":1,\"kind\":\"no.such.kind\","
                          "\"payload\":{\"password\":\"hunter2\"}}");
    g_assert_true(pump_until_lines(before + 1, 2000));
    g_assert_cmpuint(wipe_log.passwords, ==, 2);
    g_assert_cmpuint(wipe_log.dirty_passwords, ==, 0);

    /* Over the size limit. */
    {
        gsize big = 8 * 1024 * 1024 + 64;
        g_autofree gchar *huge = g_malloc(big + 1);

        GThread *writer;

        memset(huge, 'p', big);
        huge[big] = '\0';
        before = wipe_log.lines;
        /* Bigger than the socket's buffer: written from a thread while
         * this one turns the loop the channel reads on. */
        big_frame.fixture = &fixture;
        big_frame.text = huge;
        writer = g_thread_new("big-frame", write_big_frame, NULL);
        g_assert_true(pump_until_lines(before + 1, 10000));
        g_thread_join(writer);
    }

    g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL |
                           G_LOG_LEVEL_WARNING);

    /* A bootstrap that decodes, answered with a recovery key. */
    before = wipe_log.lines;
    write_frame(&fixture, "{\"v\":1,\"kind\":\"matrix.verify\",\"id\":\"w1\","
                          "\"payload\":{\"action\":\"bootstrap\","
                          "\"password\":\"hunter2\"}}");
    g_assert_true(pump_until_lines(before + 1, 2000));
    g_assert_nonnull(probe.held);
    result = json_object_new();
    json_object_set_string_member(result, "recovery_key", "EsT1 secret key");
    lc_clawtilla_verify_return(probe.held, result, NULL);
    g_assert_true(pump_until(have_input, &fixture, 2000));
    {
        g_autofree gchar *kind = NULL;
        g_autoptr(JsonObject) envelope = read_frame(&fixture, &kind);

        g_assert_cmpstr(kind, ==, "matrix.verify_result");
        g_assert_cmpstr(json_object_get_string_member(
                            json_object_get_object_member(envelope,
                                                          "payload"),
                            "recovery_key"), ==, "EsT1 secret key");
    }
    /* The written frame is freed from the queue's done idle. */
    {
        guint waited = 0;

        while (wipe_log.frames == 0 && waited < 2000) {
            g_main_context_iteration(NULL, FALSE);
            g_usleep(1000);
            waited++;
        }
    }

    g_assert_cmpuint(wipe_log.lines, >=, 4);
    g_assert_cmpuint(wipe_log.dirty_lines, ==, 0);
    g_assert_cmpuint(wipe_log.frames, ==, 1);
    g_assert_cmpuint(wipe_log.dirty_frames, ==, 0);
    g_assert_cmpuint(wipe_log.answers, ==, 1);
    g_assert_cmpuint(wipe_log.dirty_answers, ==, 0);

    lc_clawtilla_channel_test_set_wipe_hook(NULL);
    g_clear_object(&probe.held);
    fixture_teardown(&fixture);
    g_clear_object(&channel);
    verify_probe_clear(&probe);
}

/*
 * The frame cap bounds what is held, not just what is handed on
 * (VENTURE #830).  A 24 MiB line, three times the limit: the channel
 * never holds more than the limit of it (the reader used to grow its
 * buffer to the whole line and only then compare the length), drops
 * it, and reads the next frame normally.
 */
static void
test_frame_cap_bounds_the_buffer(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    gsize big = 24 * 1024 * 1024;
    g_autofree gchar *huge = g_malloc(big + 1);
    GThread *writer;
    guint before;

    memset(&wipe_log, 0, sizeof(wipe_log));
    lc_clawtilla_channel_test_set_wipe_hook(record_wipe);
    fixture_setup(&fixture);
    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
    memset(huge, 'p', big);
    huge[big] = '\0';
    before = wipe_log.lines;
    big_frame.fixture = &fixture;
    big_frame.text = huge;
    g_atomic_int_set(&big_frame_written, 0);
    writer = g_thread_new("big-frame", write_big_frame, NULL);
    /* The oversized line is wiped once, when it passes the limit... */
    g_assert_true(pump_until_lines(before + 1, 20000));
    /* ...and the rest of it is read and dropped: keep the loop turning
     * until the writer is done, or it blocks on a full socket. */
    {
        guint waited = 0;

        while (!g_atomic_int_get(&big_frame_written) && waited < 20000) {
            g_main_context_iteration(NULL, FALSE);
            g_usleep(1000);
            waited++;
        }
        g_assert_true(g_atomic_int_get(&big_frame_written));
    }
    g_thread_join(writer);

    /* And the next frame is read as one. */
    before = wipe_log.lines;
    write_frame(&fixture, "{\"v\":1,\"kind\":\"no.such.kind\"}");
    g_assert_true(pump_until_lines(before + 1, 5000));
    g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL |
                           G_LOG_LEVEL_WARNING);

    g_assert_cmpuint(lc_clawtilla_channel_test_get_read_peak(), <=,
                     8 * 1024 * 1024);
    g_assert_cmpuint(wipe_log.dirty_lines, ==, 0);

    lc_clawtilla_channel_test_set_wipe_hook(NULL);
    fixture_teardown(&fixture);
    g_clear_object(&channel);
}

/* A daemon that closes each connection as soon as it is there. */
typedef struct
{
    gint     listener;
    guint    closed;
    gboolean write_failed;      /* the channel's hello met a closed socket */
    guint    ups;
} Slammer;

static void
on_slammer_log(
    const gchar    *domain,
    GLogLevelFlags  level,
    const gchar    *message,
    gpointer        user_data
){
    Slammer *slammer = user_data;

    (void)domain;
    (void)level;
    if (strstr(message, "write failed") != NULL)
        slammer->write_failed = TRUE;
}

static void
on_slammer_connection_changed(
    LcChannel *channel,
    gboolean   connected,
    gpointer   user_data
){
    Slammer *slammer = user_data;

    (void)channel;
    if (connected)
        slammer->ups++;
}

static gboolean
slam_and_check(gpointer data)
{
    Slammer *slammer = data;
    gint fd = accept(slammer->listener, NULL, NULL);

    if (fd >= 0) {
        close(fd);
        slammer->closed++;
    }

    return slammer->write_failed;
}

/*
 * A hello that could not be written leaves the channel down.  It was
 * marked connected after the failed write had already let the link go: up
 * for its owner, and unable to send (VENTURE #1002).
 */
static void
test_connect_closed_at_once(void)
{
    Slammer slammer = { 0 };
    g_autofree gchar *dir = g_dir_make_tmp("lc-clawt-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "agents.sock", NULL);
    g_autoptr(LcClawtillaChannel) channel = NULL;
    ConnectOutcome outcome = { 0 };
    struct sockaddr_un sa = { 0 };
    GLogLevelFlags fatal;
    guint handler;

    sa.sun_family = AF_UNIX;
    g_strlcpy(sa.sun_path, path, sizeof sa.sun_path);
    slammer.listener = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    g_assert_cmpint(slammer.listener, >=, 0);
    g_assert_cmpint(bind(slammer.listener, (struct sockaddr *)&sa, sizeof sa),
                    ==, 0);
    g_assert_cmpint(listen(slammer.listener, 4), ==, 0);

    fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    handler = g_log_set_handler("LibreClaw", G_LOG_LEVEL_WARNING,
                                on_slammer_log, &slammer);

    channel = lc_clawtilla_channel_new(path, "chief");
    lc_clawtilla_channel_set_reconnect_backoff(channel, 60);
    g_signal_connect(channel, "connection-changed",
                     G_CALLBACK(on_slammer_connection_changed), &slammer);
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, on_connect_outcome,
                             &outcome);

    g_assert_true(pump_until(slam_and_check, &slammer, 5000));
    g_assert_cmpuint(slammer.closed, ==, 1);
    g_assert_false(lc_channel_is_connected(LC_CHANNEL(channel)));
    g_assert_true(pump_until(outcome_done, &outcome, 2000));
    g_assert_true(outcome.ok);
    run_for(20);
    g_assert_false(lc_channel_is_connected(LC_CHANNEL(channel)));
    g_assert_cmpuint(slammer.ups, ==, 0);

    g_log_remove_handler("LibreClaw", handler);
    g_log_set_always_fatal(fatal);
    g_clear_error(&outcome.error);
    g_clear_object(&channel);
    close(slammer.listener);
    g_unlink(path);
    g_rmdir(dir);
}

/* ------------------------------------------------------------------------- */
/* What a voice call asks of the link (VENTURE #1047)                         */
/* ------------------------------------------------------------------------- */

/*
 * How the turn is to run reaches the message, by type: anything that is
 * not what it should be is as if it were not there.  A message for another
 * channel keeps its effort and its pictures; the pieces of its reply would
 * have nowhere to go.
 */
static void
test_inbound_call_members(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    InboundCapture capture = { 0 };
    GPtrArray *images;
    LcAttachment *image;

    fixture_setup(&fixture);
    capture.fixture = &fixture;
    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    g_signal_connect(channel, "message-received",
                     G_CALLBACK(on_message_received), &capture);
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING, "*image 2 has no*");
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING, "*image 3 has no*");
    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"call\",\"sender\":\"user\",\"body\":\"hi\","
        "\"message_id\":\"m-1\",\"deltas\":true,\"keep_process\":true,"
        "\"effort\":\"low\",\"images\":["
        "{\"path\":\"/tmp/a.jpg\",\"mime\":\"image/jpeg\",\"name\":\"a\"},"
        "{\"path\":\"b.jpg\"},\"c\"]}}");
    g_assert_true(pump_until(have_message, &capture, 2000));
    g_test_assert_expected_messages();
    g_assert_true(lc_inbound_message_get_deltas(capture.received));
    g_assert_true(lc_inbound_message_get_keep_process(capture.received));
    g_assert_cmpstr(lc_inbound_message_get_effort(capture.received), ==,
                    "low");
    images = lc_inbound_message_get_attachments(capture.received);
    g_assert_nonnull(images);
    g_assert_cmpuint(images->len, ==, 1);
    image = g_ptr_array_index(images, 0);
    g_assert_cmpint(lc_attachment_get_kind(image), ==,
                    LC_ATTACHMENT_KIND_IMAGE);
    g_assert_cmpstr(lc_attachment_get_file_path(image), ==, "/tmp/a.jpg");
    g_assert_cmpstr(lc_attachment_get_mime_type(image), ==, "image/jpeg");

    /* And a copy has them all. */
    {
        LcInboundMessage *copy = lc_inbound_message_copy(capture.received);

        g_assert_true(lc_inbound_message_get_deltas(copy));
        g_assert_true(lc_inbound_message_get_keep_process(copy));
        g_assert_cmpstr(lc_inbound_message_get_effort(copy), ==, "low");
        lc_inbound_message_free(copy);
    }
    g_clear_pointer(&capture.received, lc_inbound_message_free);

    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*effort is not a string*");
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING, "*images is not a list*");
    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"room_id\":\"call\",\"sender\":\"user\",\"body\":\"hi\","
        "\"effort\":3,\"images\":\"/tmp/a.jpg\"}}");
    g_assert_true(pump_until(have_message, &capture, 2000));
    g_test_assert_expected_messages();
    g_assert_false(lc_inbound_message_get_deltas(capture.received));
    g_assert_false(lc_inbound_message_get_keep_process(capture.received));
    g_assert_null(lc_inbound_message_get_effort(capture.received));
    images = lc_inbound_message_get_attachments(capture.received);
    g_assert_true(images == NULL || images->len == 0);
    g_clear_pointer(&capture.received, lc_inbound_message_free);

    write_frame(&fixture,
        "{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
        "\"channel\":\"matrix\",\"room_id\":\"!r:x\",\"sender\":\"user\","
        "\"body\":\"hi\",\"message_id\":\"m-2\",\"deltas\":true,"
        "\"keep_process\":true,\"effort\":\"low\"}}");
    g_assert_true(pump_until(have_message, &capture, 2000));
    g_assert_false(lc_inbound_message_get_deltas(capture.received));
    g_assert_false(lc_inbound_message_get_keep_process(capture.received));
    g_assert_cmpstr(lc_inbound_message_get_effort(capture.received), ==,
                    "low");
    lc_inbound_message_free(capture.received);
    fixture_teardown(&fixture);
}

/* A piece of a reply goes out as chat.delta, with every member. */
static void
test_reply_delta_is_sent(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) text = NULL;
    g_autoptr(JsonObject) tool = NULL;
    g_autoptr(LcReplyDelta) words =
        lc_reply_delta_new(LC_REPLY_DELTA_TEXT, 3, 2, "Hello");
    g_autoptr(LcReplyDelta) bash =
        lc_reply_delta_new(LC_REPLY_DELTA_TOOL_END, 4, 0, NULL);
    g_autofree gchar *kind = NULL;
    JsonObject *payload;

    fixture_setup(&fixture);
    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");

    /* Not connected: nothing to send it on, and nothing to say about it */
    lc_channel_send_reply_delta(LC_CHANNEL(channel), "call", "m-1", words);

    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    lc_channel_send_reply_delta(LC_CHANNEL(channel), "call", "m-1", words);
    lc_channel_send_reply_delta(LC_CHANNEL(channel), "call", "m-1", bash);
    text = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "chat.delta");
    payload = json_object_get_object_member(text, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "room_id"), ==,
                    "call");
    g_assert_cmpstr(json_object_get_string_member(payload, "message_id"), ==,
                    "m-1");
    g_assert_cmpstr(json_object_get_string_member(payload, "sender"), ==,
                    "chief");
    g_assert_cmpstr(json_object_get_string_member(payload, "kind"), ==,
                    "text");
    g_assert_cmpstr(json_object_get_string_member(payload, "text"), ==,
                    "Hello");
    g_assert_cmpint(json_object_get_int_member(payload, "seq"), ==, 3);
    g_assert_cmpint(json_object_get_int_member(payload, "block"), ==, 2);

    tool = read_frame(&fixture, NULL);
    payload = json_object_get_object_member(tool, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "kind"), ==,
                    "tool_end");
    g_assert_false(json_object_has_member(payload, "block"));
    g_assert_false(json_object_has_member(payload, "text"));

    fixture_teardown(&fixture);
}

typedef struct {
    guint  calls;
    gchar *room;
    gchar *message;
    guint  freed;
} CancelProbe;

static const gchar *
probe_cancel(LcClawtillaChannel *channel,
             const gchar        *room_id,
             const gchar        *message_id,
             gpointer            user_data)
{
    CancelProbe *probe = user_data;

    (void)channel;
    probe->calls++;
    g_free(probe->room);
    g_free(probe->message);
    probe->room    = g_strdup(room_id);
    probe->message = g_strdup(message_id);
    return LC_CLAWTILLA_CANCEL_DROPPED;
}

static void
probe_cancel_freed(gpointer data)
{
    ((CancelProbe *)data)->freed++;
}

static void
assert_cancel(Fixture *fixture, const gchar *payload_json,
              const gchar *outcome)
{
    g_autofree gchar *frame = g_strdup_printf(
        "{\"v\":1,\"kind\":\"chat.cancel\",\"id\":\"c-9\",\"payload\":%s}",
        payload_json);
    g_autofree gchar *kind = NULL;
    g_autoptr(JsonObject) envelope = NULL;

    write_frame(fixture, frame);
    g_assert_true(pump_until(have_input, fixture, 2000));
    envelope = read_frame(fixture, &kind);
    g_assert_cmpstr(kind, ==, "chat.cancelled");
    g_assert_cmpstr(json_object_get_string_member(envelope, "id"), ==, "c-9");
    g_assert_cmpstr(json_object_get_string_member(
                        json_object_get_object_member(envelope, "payload"),
                        "outcome"), ==, outcome);
}

/* Every chat.cancel has one answer, whoever is there to act on it. */
static void
test_cancel_is_answered(void)
{
    Fixture fixture = { 0 };
    LcClawtillaChannel *channel;
    g_autoptr(JsonObject) hello = NULL;
    CancelProbe probe = { 0 };

    fixture_setup(&fixture);
    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);

    assert_cancel(&fixture, "{\"room_id\":\"call\"}", "unsupported");

    lc_clawtilla_channel_set_turn_cancel_func(channel, probe_cancel, &probe,
                                              probe_cancel_freed);
    assert_cancel(&fixture, "{}", "invalid");
    assert_cancel(&fixture, "{\"room_id\":\"\"}", "invalid");
    g_assert_cmpuint(probe.calls, ==, 0);
    assert_cancel(&fixture, "{\"room_id\":\"call\",\"message_id\":\"m-1\"}",
                  LC_CLAWTILLA_CANCEL_DROPPED);
    g_assert_cmpuint(probe.calls, ==, 1);
    g_assert_cmpstr(probe.room, ==, "call");
    g_assert_cmpstr(probe.message, ==, "m-1");
    assert_cancel(&fixture, "{\"room_id\":\"call\"}",
                  LC_CLAWTILLA_CANCEL_DROPPED);
    g_assert_null(probe.message);

    g_assert_cmpuint(probe.freed, ==, 0);
    g_object_unref(channel);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    fixture_teardown(&fixture);
    g_assert_cmpuint(probe.freed, ==, 1);
    g_free(probe.room);
    g_free(probe.message);
}

/* ========================================================================= */
/* Calls (VENTURE #1050)                                                     */
/* ========================================================================= */

/* A channel that carries calls, as far as the link can tell. */
#define FAKE_TYPE_CARRIER (fake_carrier_get_type())
G_DECLARE_FINAL_TYPE(FakeCarrier, fake_carrier, FAKE, CARRIER, GObject)

struct _FakeCarrier {
    GObject  parent_instance;
    GString *asked;       /* one line each */
    gboolean refuses;
};

static gboolean
fake_carrier_join(LcCallCarrier *carrier, const gchar *call,
                  const gchar *ring, const gchar *socket_path,
                  const gchar *token, GError **error)
{
    FakeCarrier *self = FAKE_CARRIER(carrier);

    if (self->refuses) {
        g_set_error_literal(error, LC_CALL_CARRIER_ERROR,
                            LC_CALL_CARRIER_ERROR_NO_RING,
                            "it is not ringing any more");
        return FALSE;
    }
    g_string_append_printf(self->asked, "join %s %s %s %s\n", call,
                           ring != NULL ? ring : "-", token,
                           g_str_has_suffix(socket_path, "agents.sock")
                               ? "here" : "elsewhere");
    return TRUE;
}

static gboolean
fake_carrier_place(LcCallCarrier *carrier, const gchar *call,
                   const gchar *room, const gchar *user, gboolean video,
                   GError **error)
{
    (void)error;
    g_string_append_printf(FAKE_CARRIER(carrier)->asked,
                           "place %s %s %s %s\n", call,
                           room != NULL ? room : "-",
                           user != NULL ? user : "-",
                           video ? "video" : "voice");
    return TRUE;
}

static void
fake_carrier_refuse(LcCallCarrier *carrier, const gchar *ring,
                    const gchar *text)
{
    g_string_append_printf(FAKE_CARRIER(carrier)->asked, "refuse %s %s\n",
                           ring, text);
}

static void
fake_carrier_leave(LcCallCarrier *carrier, const gchar *call,
                   const gchar *reason)
{
    g_string_append_printf(FAKE_CARRIER(carrier)->asked, "leave %s %s\n",
                           call != NULL ? call : "all",
                           reason != NULL ? reason : "-");
}

static void
fake_carrier_iface_init(LcCallCarrierInterface *iface)
{
    iface->join = fake_carrier_join;
    iface->place = fake_carrier_place;
    iface->refuse = fake_carrier_refuse;
    iface->leave = fake_carrier_leave;
}

G_DEFINE_FINAL_TYPE_WITH_CODE(
    FakeCarrier, fake_carrier, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_CALL_CARRIER, fake_carrier_iface_init))

static void
fake_carrier_finalize(GObject *object)
{
    g_string_free(FAKE_CARRIER(object)->asked, TRUE);
    G_OBJECT_CLASS(fake_carrier_parent_class)->finalize(object);
}

static void
fake_carrier_class_init(FakeCarrierClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = fake_carrier_finalize;
}

static void
fake_carrier_init(FakeCarrier *self)
{
    self->asked = g_string_new(NULL);
}

static gboolean
carrier_left(gpointer data)
{
    return strstr(FAKE_CARRIER(data)->asked->str, "leave c2") != NULL;
}

static gboolean
something_to_read(gpointer data)
{
    return have_connection(data);
}

/* The daemon's requests reach the carrier as they were made, and what the
 * carrier says reaches the daemon. */
static void
test_calls_over_the_link(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(FakeCarrier) carrier = g_object_new(FAKE_TYPE_CARRIER, NULL);
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) ring = json_object_new();
    g_autoptr(JsonObject) told = NULL;
    g_autoptr(JsonObject) state = NULL;
    g_autoptr(JsonObject) failed = NULL;
    g_autofree gchar *kind = NULL;
    g_autofree gchar *state_kind = NULL;
    g_autofree gchar *failed_kind = NULL;
    JsonObject *payload;

    fixture_setup(&fixture);
    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_clawtilla_channel_set_call_carrier(channel, LC_CALL_CARRIER(carrier));
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);
    g_assert_true(hello_has_feature(hello, "calls"));
    /* The daemon that knew of any call is gone. */
    g_assert_cmpstr(carrier->asked->str, ==,
                    "leave all the connection to clawtilla was lost\n");
    g_string_truncate(carrier->asked, 0);

    write_frame(&fixture, "{\"v\":1,\"kind\":\"call.join\",\"payload\":"
                "{\"call\":\"c1\",\"ring\":\"$r\",\"token\":\"word\"}}");
    write_frame(&fixture, "{\"v\":1,\"kind\":\"call.place\",\"payload\":"
                "{\"call\":\"c2\",\"user\":\"@bob:x\",\"video\":true}}");
    write_frame(&fixture, "{\"v\":1,\"kind\":\"call.place\",\"payload\":"
                "{\"call\":\"c3\",\"room\":\"!r:x\"}}");
    write_frame(&fixture, "{\"v\":1,\"kind\":\"call.refuse\",\"payload\":"
                "{\"ring\":\"$q\",\"text\":\"busy\"}}");
    /* With no call named it would be all of them: nothing. */
    write_frame(&fixture, "{\"v\":1,\"kind\":\"call.leave\",\"payload\":"
                "{\"reason\":\"oops\"}}");
    write_frame(&fixture, "{\"v\":1,\"kind\":\"call.leave\",\"payload\":"
                "{\"call\":\"c2\",\"reason\":\"hung up\"}}");
    g_assert_true(pump_until(carrier_left, carrier, 2000));
    g_assert_cmpstr(carrier->asked->str, ==,
                    "join c1 $r word here\n"
                    "place c2 - @bob:x video\n"
                    "place c3 !r:x - voice\n"
                    "refuse $q busy\n"
                    "leave c2 hung up\n");

    json_object_set_string_member(ring, "ring", "$new");
    lc_call_carrier_emit_ring(LC_CALL_CARRIER(carrier), ring);
    g_assert_true(pump_until(something_to_read, &fixture, 2000));
    told = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "call.ring");
    g_assert_cmpstr(json_object_get_string_member(
        json_object_get_object_member(told, "payload"), "ring"), ==, "$new");

    lc_call_carrier_emit_state(LC_CALL_CARRIER(carrier), "c1", "joined", NULL);
    g_assert_true(pump_until(something_to_read, &fixture, 2000));
    state = read_frame(&fixture, &state_kind);
    g_assert_cmpstr(state_kind, ==, "call.state");
    payload = json_object_get_object_member(state, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "call"), ==, "c1");
    g_assert_cmpstr(json_object_get_string_member(payload, "state"), ==,
                    "joined");

    /* What cannot be done is a call that is over, with the reason. */
    carrier->refuses = TRUE;
    write_frame(&fixture, "{\"v\":1,\"kind\":\"call.join\",\"payload\":"
                "{\"call\":\"c9\",\"ring\":\"$old\",\"token\":\"word\"}}");
    g_assert_true(pump_until(something_to_read, &fixture, 2000));
    failed = read_frame(&fixture, &failed_kind);
    g_assert_cmpstr(failed_kind, ==, "call.state");
    payload = json_object_get_object_member(failed, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "call"), ==, "c9");
    g_assert_cmpstr(json_object_get_string_member(payload, "state"), ==,
                    "left");
    g_assert_cmpstr(json_object_get_string_member(payload, "reason"), ==,
                    "it is not ringing any more");
    fixture_teardown(&fixture);
}

/* An agent whose channels carry none does not say it does, and answers. */
static void
test_calls_without_a_carrier(void)
{
    Fixture fixture = { 0 };
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) hello = NULL;
    g_autoptr(JsonObject) answer = NULL;
    g_autofree gchar *kind = NULL;
    JsonObject *payload;

    fixture_setup(&fixture);
    channel = lc_clawtilla_channel_new(fixture.socket_path, "chief");
    lc_channel_connect_async(LC_CHANNEL(channel), NULL, NULL, NULL);
    g_assert_true(pump_until(have_connection, &fixture, 2000));
    hello = read_frame(&fixture, NULL);
    g_assert_false(hello_has_feature(hello, "calls"));
    write_frame(&fixture, "{\"v\":1,\"kind\":\"call.place\",\"payload\":"
                "{\"call\":\"c1\",\"user\":\"@bob:x\"}}");
    g_assert_true(pump_until(something_to_read, &fixture, 2000));
    answer = read_frame(&fixture, &kind);
    g_assert_cmpstr(kind, ==, "call.state");
    payload = json_object_get_object_member(answer, "payload");
    g_assert_cmpstr(json_object_get_string_member(payload, "state"), ==,
                    "left");
    g_assert_nonnull(strstr(json_object_get_string_member(payload, "reason"),
                            "no channel that carries calls"));
    fixture_teardown(&fixture);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/clawtilla-channel/identity", test_identity);
    g_test_add_func("/clawtilla-channel/hello", test_hello_names_the_agent);
    g_test_add_func("/clawtilla-channel/inbound-chat",
                    test_inbound_chat_becomes_a_message);
    g_test_add_func("/clawtilla-channel/inbound-session-peer",
                    test_inbound_session_peer_reaches_the_message);
    g_test_add_func("/clawtilla-channel/inbound-for-another-channel",
                    test_inbound_for_another_channel);
    g_test_add_func("/clawtilla-channel/inbound-model-and-overrides",
                    test_inbound_model_and_overrides_reach_the_message);
    g_test_add_func("/clawtilla-channel/steer", test_steer_request_and_answer);
    g_test_add_func("/clawtilla-channel/outbound", test_outbound_message_is_sent);
    g_test_add_func("/clawtilla-channel/channel-turn-repeated-on-connect",
                    test_channel_turn_sent_and_repeated_on_connect);
    g_test_add_func("/clawtilla-channel/channel-turn/waiting",
                    test_waiting_message_sent_and_in_the_hello);
    g_test_add_func("/clawtilla-channel/typing-names-the-cli-session",
                    test_typing_names_the_cli_session);
    g_test_add_func("/clawtilla-channel/failed-reply-is-marked",
                    test_failed_reply_is_marked);
    g_test_add_func("/clawtilla-channel/failure-reason-is-cut",
                    test_failed_reply_reason_is_cut);
    g_test_add_func("/clawtilla-channel/split-reply-is-numbered",
                    test_split_reply_is_numbered);
    g_test_add_func("/clawtilla-channel/unsplit-reply-is-not-numbered",
                    test_unsplit_reply_is_not_numbered);
    g_test_add_func("/clawtilla-channel/ping", test_ping_is_answered);
    g_test_add_func("/clawtilla-channel/failover",
                    test_failover_sent_and_repeated_on_connect);
    g_test_add_func("/clawtilla-channel/held-repeated-on-connect",
                    test_held_repeated_on_connect);
    g_test_add_func("/clawtilla-channel/unknown-frames",
                    test_unknown_frames_are_ignored);
    g_test_add_func("/clawtilla-channel/absent-daemon",
                    test_absent_daemon_is_not_fatal);
    g_test_add_func("/clawtilla-channel/absent-daemon-no-reconnect",
                    test_absent_daemon_fails_without_reconnect);
    g_test_add_func("/clawtilla-channel/capabilities", test_capabilities);
    g_test_add_func("/clawtilla-channel/reactions",
                    test_reactions_over_the_link);
    g_test_add_func("/clawtilla-channel/inbound-task", test_inbound_task);
    g_test_add_func("/clawtilla-channel/inbound-session-dir",
                    test_inbound_session_dir);
    g_test_add_func("/clawtilla-channel/inbound-session-key",
                    test_inbound_session_key);
    g_test_add_func("/clawtilla-channel/session-drop",
                    test_session_drop_is_answered);
    g_test_add_func("/clawtilla-channel/session-drop/answered-later",
                    test_session_drop_answered_later);
    g_test_add_func("/clawtilla-channel/session-drop/released-unanswered",
                    test_session_drop_released_unanswered);
    g_test_add_func("/clawtilla-channel/session-drop/channel-gone-mid-drop",
                    test_session_drop_channel_gone_mid_drop);
    g_test_add_func("/clawtilla-channel/session-drop/from-the-manager-keeps-loop-running",
                    test_session_drop_from_the_manager_keeps_loop_running);
    g_test_add_func("/clawtilla-channel/inbound-call-members",
                    test_inbound_call_members);
    g_test_add_func("/clawtilla-channel/reply-delta",
                    test_reply_delta_is_sent);
    g_test_add_func("/clawtilla-channel/cancel",
                    test_cancel_is_answered);
    g_test_add_func("/clawtilla-channel/session-fork-unsupported",
                    test_session_fork_unsupported);
    g_test_add_func("/clawtilla-channel/session-fork",
                    test_session_fork_is_answered);
    g_test_add_func("/clawtilla-channel/queue/unread-peer-keeps-loop-running",
                    test_queue_unread_peer);
    g_test_add_func("/clawtilla-channel/queue/write-error-fails-pending",
                    test_queue_write_error);
    g_test_add_func("/clawtilla-channel/queue/dispose-fails-pending",
                    test_queue_dispose);
    g_test_add_func("/clawtilla-channel/queue/disconnect-gives-up-on-a-stalled-daemon",
                    test_queue_disconnect);
    g_test_add_func("/clawtilla-channel/queue/disconnect-says-bye",
                    test_disconnect_says_bye);
    g_test_add_func("/clawtilla-channel/connect/slow-keeps-loop-running",
                    test_connect_slow_keeps_loop_running);
    g_test_add_func("/clawtilla-channel/token-file/fifo-keeps-loop-running",
                    test_token_file_fifo_keeps_loop_running);
    g_test_add_func("/clawtilla-channel/token-file/stuck-read-times-out",
                    test_token_file_stuck_read_times_out);
    g_test_add_func("/clawtilla-channel/token-file/missing-warns",
                    test_token_file_missing_warns);
    g_test_add_func("/clawtilla-channel/connect/times-out",
                    test_connect_times_out);
    g_test_add_func("/clawtilla-channel/connect/backlog-full-fails-cleanly",
                    test_connect_backlog_full);
    g_test_add_func("/clawtilla-channel/connect/drop-cancels-pending",
                    test_connect_drop_cancels_pending);
    g_test_add_func("/clawtilla-channel/connect/dispose-during-reconnect",
                    test_connect_dispose_during_reconnect);
    g_test_add_func("/clawtilla-channel/connect/never-doubled",
                    test_connect_never_doubled);
    g_test_add_func("/clawtilla-channel/queue/cap-breaks-the-connection",
                    test_queue_cap);
    g_test_add_func("/clawtilla-channel/queue/under-cap-unchanged",
                    test_queue_under_cap);
    g_test_add_func("/clawtilla-channel/matrix-verify/answered",
                    test_matrix_verify_is_answered);
    g_test_add_func("/clawtilla-channel/matrix-verification/sent",
                    test_matrix_verification_is_sent);
    g_test_add_func("/clawtilla-channel/matrix-verify/secrets-wiped",
                    test_matrix_verify_secrets_wiped);
    g_test_add_func("/clawtilla-channel/frame-cap-bounds-the-buffer",
                    test_frame_cap_bounds_the_buffer);
    g_test_add_func("/clawtilla-channel/calls/over-the-link",
                    test_calls_over_the_link);
    g_test_add_func("/clawtilla-channel/calls/without-a-carrier",
                    test_calls_without_a_carrier);
    g_test_add_func("/clawtilla-channel/matrix-tool/answered",
                    test_matrix_tool_is_answered);
    g_test_add_func("/clawtilla-channel/connect/timeout-is-not-an-idle-timeout",
                    test_connect_timeout_is_not_an_idle_timeout);

    g_test_add_func("/clawtilla-channel/connect/closed-at-once-is-not-up",
                    test_connect_closed_at_once);

    return g_test_run();
}
