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
#include "session/lc-session-manager-private.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <sqlite3.h>
#include <string.h>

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

static gboolean
have_connection(gpointer data)
{
    return ((Fixture *)data)->accepted != NULL;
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

    return g_test_run();
}
