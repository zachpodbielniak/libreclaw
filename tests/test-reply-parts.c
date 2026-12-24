/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-reply-parts.c - Typing lasts until the last part of a reply
 *
 * A turn that wrote several things is sent as one message per part.  The
 * typing indicator used to stop before the first of them, so a host saw
 * typing=false and settled on the preamble as the whole answer.
 *
 * This runs a real embedded #LcApp with the clawtilla channel dialled
 * into a socket this test listens on, and a stub CLI, and reads the
 * order of the chat.typing and chat.message_out frames off the wire.
 */

#include <libreclaw.h>

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <string.h>

/* One text delta, and one tool call, as grok's stream says them. */
#define STUB_TEXT(t) \
	"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\"," \
	"\"delta\":{\"type\":\"text_delta\",\"text\":\"" t "\"}}}\n"
#define STUB_TOOL \
	"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_start\"," \
	"\"content_block\":{\"type\":\"tool_use\",\"id\":\"t\",\"name\":\"Bash\"," \
	"\"input\":{}}}}\n"
#define STUB_RESULT \
	"{\"type\":\"result\",\"stop_reason\":\"end_turn\"}\n"

static gchar *test_dir;

typedef struct {
	const gchar *ai;
	const gchar *path_env;
	const gchar *read_prompt;
} Backend;

/*
 * Read the prompt to EOF before answering: a stub that exits first races
 * the prompt write into EPIPE (VENTURE #398).
 */
static const Backend grok = {
	"  provider: grok-build\n"
	"  model: grok-4.7\n",
	"GROK_PATH",
	"cat >/dev/null"
};

static const Backend claude_keep = {
	"  provider: claude-code\n"
	"  model: opus\n"
	"  steer: false\n",
	"CLAUDE_CODE_PATH",
	"cat >/dev/null"
};

static const Backend claude_drop = {
	"  provider: claude-code\n"
	"  model: opus\n"
	"  steer: false\n"
	"  claude:\n"
	"    refused_drafts: drop\n",
	"CLAUDE_CODE_PATH",
	"cat >/dev/null"
};

/* Steerable: stdin stays open, so read only the prompt line. */
static const Backend claude_drop_streamed = {
	"  provider: claude-code\n"
	"  model: opus\n"
	"  claude:\n"
	"    refused_drafts: drop\n",
	"CLAUDE_CODE_PATH",
	"head -n 1 >/dev/null"
};

typedef struct {
	GSocketService    *service;
	gchar             *socket_path;
	GSocketConnection *accepted;
	GDataInputStream  *input;
	GCancellable      *cancellable;
	/*
	 * "typing:true", "typing:false" and "message:<body>", in order; a
	 * typing frame that says how the turn ended has " ended:<how>" too.
	 */
	GPtrArray         *frames;
	guint              messages;
} Wire;

static void read_next_line(Wire *wire);

static void
on_line(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Wire *wire = (Wire *)user_data;
	g_autofree gchar *line = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonObject *envelope;
	JsonObject *payload;
	const gchar *kind;

	line = g_data_input_stream_read_line_finish(
		G_DATA_INPUT_STREAM(source), result, NULL, NULL);

	/* Cancelled or closed: @wire may already be gone. */
	if (line == NULL)
		return;

	parser = json_parser_new();
	g_assert_true(json_parser_load_from_data(parser, line, -1, NULL));
	envelope = json_node_get_object(json_parser_get_root(parser));
	kind = json_object_get_string_member(envelope, "kind");

	if (g_strcmp0(kind, "chat.typing") == 0) {
		payload = json_object_get_object_member(envelope, "payload");
		g_ptr_array_add(wire->frames, g_strdup_printf("typing:%s%s%s",
			json_object_get_boolean_member(payload, "typing")
				? "true" : "false",
			json_object_has_member(payload, "ended")
				? " ended:" : "",
			json_object_get_string_member_with_default(payload,
				"ended", "")));
	} else if (g_strcmp0(kind, "chat.message_out") == 0) {
		payload = json_object_get_object_member(envelope, "payload");
		g_ptr_array_add(wire->frames, g_strdup_printf("message:%s",
			json_object_get_string_member(payload, "body")));
		wire->messages++;
	}

	read_next_line(wire);
}

static void
read_next_line(Wire *wire)
{
	g_data_input_stream_read_line_async(wire->input, G_PRIORITY_DEFAULT,
		wire->cancellable, on_line, wire);
}

static gboolean
on_incoming(
	GSocketService    *service,
	GSocketConnection *connection,
	GObject           *source,
	gpointer           user_data
){
	Wire *wire = (Wire *)user_data;

	(void)service;
	(void)source;

	wire->accepted = g_object_ref(connection);
	wire->input = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(connection)));
	read_next_line(wire);

	return TRUE;
}

/* Drive the loop until @done or ten seconds have passed. */
#define PUMP_UNTIL(done) \
	do { \
		gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC; \
		while (!(done) && g_get_monotonic_time() < deadline) { \
			g_main_context_iteration(NULL, FALSE); \
			g_usleep(1000); \
		} \
		g_assert_true(done); \
	} while (0)

/*
 * Run one turn on @backend whose stub CLI prints @stream, and compare the
 * typing and message frames it produced against @expected.
 */
static void
run_turn(
	const gchar        *name,
	const Backend      *backend,
	const gchar        *stream,
	const gchar *const *expected
){
	Wire wire = { 0 };
	g_autofree gchar *stream_path = NULL;
	g_autofree gchar *script_path = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *config = NULL;
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(LcApp) app = NULL;
	g_autoptr(GError) error = NULL;
	GOutputStream *out;
	g_autofree gchar *inbound = NULL;
	guint expected_messages = 0;
	guint i;

	for (i = 0; expected[i] != NULL; i++) {
		if (g_str_has_prefix(expected[i], "message:"))
			expected_messages++;
	}

	inbound = g_strdup_printf(
		"{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
		"\"room_id\":\"%s\",\"sender\":\"zach\",\"body\":\"go\"}}\n",
		name);
	stream_path = g_strdup_printf("%s/%s.jsonl", test_dir, name);
	script_path = g_strdup_printf("%s/%s.sh", test_dir, name);
	script = g_strdup_printf("#!/bin/sh\n%s\ncat '%s'\n",
		backend->read_prompt, stream_path);
	g_assert_true(g_file_set_contents(stream_path, stream, -1, NULL));
	g_assert_true(g_file_set_contents(script_path, script, -1, NULL));
	g_assert_cmpint(g_chmod(script_path, 0700), ==, 0);
	g_setenv(backend->path_env, script_path, TRUE);

	wire.socket_path = g_strdup_printf("%s/%s.sock", test_dir, name);
	wire.frames = g_ptr_array_new_with_free_func(g_free);
	wire.cancellable = g_cancellable_new();
	wire.service = g_socket_service_new();
	address = g_unix_socket_address_new(wire.socket_path);
	g_socket_listener_add_address(G_SOCKET_LISTENER(wire.service), address,
		G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL,
		&error);
	g_assert_no_error(error);
	g_signal_connect(wire.service, "incoming", G_CALLBACK(on_incoming),
		&wire);
	g_socket_service_start(wire.service);

	config_path = g_strdup_printf("%s/%s.yaml", test_dir, name);
	config = g_strdup_printf(
		"agent:\n"
		"  name: chief\n"
		"  workspace: %s\n"
		"ai:\n"
		"%s"
		"channels:\n"
		"  clawtilla:\n"
		"    enabled: true\n"
		"    socket: %s\n"
		"    agent_id: chief\n",
		test_dir, backend->ai, wire.socket_path);
	g_assert_true(g_file_set_contents(config_path, config, -1, NULL));

	app = lc_app_new_embedded(config_path, NULL, NULL);
	g_assert_true(lc_app_start_embedded(app, &error));
	g_assert_no_error(error);

	PUMP_UNTIL(wire.accepted != NULL);

	out = g_io_stream_get_output_stream(G_IO_STREAM(wire.accepted));
	g_assert_true(g_output_stream_write_all(out, inbound, strlen(inbound),
		NULL, NULL, &error));

	PUMP_UNTIL(wire.messages >= expected_messages &&
	           wire.frames->len >= g_strv_length((gchar **)expected));

	for (i = 0; expected[i] != NULL; i++) {
		g_assert_cmpuint(i, <, wire.frames->len);
		g_assert_cmpstr(g_ptr_array_index(wire.frames, i), ==, expected[i]);
	}
	g_assert_cmpuint(wire.frames->len, ==, i);

	lc_app_stop_embedded(app);
	g_cancellable_cancel(wire.cancellable);
	g_socket_service_stop(wire.service);
	g_clear_object(&wire.service);
	g_clear_object(&wire.input);
	g_clear_object(&wire.accepted);
	g_clear_object(&wire.cancellable);
	g_clear_pointer(&wire.frames, g_ptr_array_unref);
	g_free(wire.socket_path);
}

/* typing=false comes after part N-1 and before part N. */
static void
test_typing_stops_before_the_last_part(void)
{
	static const gchar *const expected[] = {
		"typing:true",
		"message:let me look",
		"message:found it",
		"typing:false",
		"message:all done",
		NULL
	};

	run_turn("split", &grok,
		STUB_TEXT("let me look") STUB_TOOL
		STUB_TEXT("found it") STUB_TOOL
		STUB_TEXT("all done") STUB_RESULT,
		expected);
}

/* A reply sent whole: typing=false, then the message. */
static void
test_typing_stops_before_a_whole_reply(void)
{
	static const gchar *const expected[] = {
		"typing:true",
		"typing:false",
		"message:all done",
		NULL
	};

	run_turn("whole", &grok, STUB_TEXT("all done") STUB_RESULT, expected);
}

static void
run_refused_drafts(const gchar *name, const Backend *backend)
{
	static const gchar *const expected[] = {
		"typing:true",
		"typing:false",
		"message:Warm wishes to you today.",
		NULL
	};
	g_autofree gchar *recording = NULL;

	g_assert_true(g_file_get_contents(
		"deps/ai-glib/tests/fixtures/claude-code-stop-hook-twice.jsonl",
		&recording, NULL, NULL));
	run_turn(name, backend, recording, expected);
}

static void
test_refused_drafts_dropped(void)
{
	run_refused_drafts("drop", &claude_drop);
}

static void
test_refused_drafts_dropped_streamed(void)
{
	run_refused_drafts("drop-streamed", &claude_drop_streamed);
}

/*
 * A hook that refuses every draft (VENTURE #975): nothing is sent, and
 * the frame that ends the turn says why, on both transports.
 */
static void
test_capped_turn_says_why(gconstpointer data)
{
	static const gchar *const expected[] = {
		"typing:true",
		"typing:false ended:stop_hook_capped",
		NULL
	};
	gboolean streamed = GPOINTER_TO_INT(data);
	g_autofree gchar *recording = NULL;

	g_assert_true(g_file_get_contents(
		"deps/ai-glib/tests/fixtures/claude-code-stop-hook-block-cap.jsonl",
		&recording, NULL, NULL));
	run_turn(streamed ? "capped-streamed" : "capped",
		streamed ? &claude_drop_streamed : &claude_drop,
		recording, expected);
}

#define CLAUDE_SAY(t) \
	"{\"type\":\"assistant\",\"message\":{\"content\":" \
	"[{\"type\":\"text\",\"text\":\"" t "\"}]}}\n"
#define CLAUDE_REFUSE \
	"{\"type\":\"user\",\"message\":{\"content\":" \
	"[{\"type\":\"text\",\"text\":\"Stop hook feedback:\\nno\"}]}}\n"
#define CLAUDE_CAP \
	"{\"type\":\"system\",\"subtype\":\"notification\"," \
	"\"key\":\"stop-hook-block-cap\",\"text\":\"cap\"," \
	"\"session_id\":\"s\"}\n"
#define CLAUDE_RESULT(t) \
	"{\"type\":\"result\",\"subtype\":\"success\",\"result\":\"" t "\"," \
	"\"session_id\":\"s\"}\n"

/* Drafts that are kept are the reply, cap or no cap: nothing to explain. */
static void
test_capped_turn_that_keeps_drafts(void)
{
	static const gchar *const expected[] = {
		"typing:true",
		"typing:false",
		"message:Draft one.",
		NULL
	};

	run_turn("capped-keep", &claude_keep,
		CLAUDE_SAY("Draft one.") CLAUDE_REFUSE CLAUDE_CAP
		CLAUDE_RESULT(""),
		expected);
}

/* The run's first turn was answered: that is the reply. */
static void
test_capped_turn_after_an_answer(void)
{
	static const gchar *const expected[] = {
		"typing:true",
		"typing:false",
		"message:Started.",
		NULL
	};

	run_turn("capped-later", &claude_drop,
		CLAUDE_SAY("Started.") CLAUDE_RESULT("Started.")
		CLAUDE_SAY("Draft.") CLAUDE_REFUSE CLAUDE_CAP CLAUDE_RESULT(""),
		expected);
}

/* A turn that wrote nothing at all is not a refused one. */
static void
test_silent_turn_says_nothing(void)
{
	static const gchar *const expected[] = {
		"typing:true",
		"typing:false",
		NULL
	};

	run_turn("silent", &claude_drop, CLAUDE_RESULT(""), expected);
}

/*
 * A message turned away by a full queue never became a turn, and the
 * typing indicator it found armed belongs to the turn that is running:
 * the rejection sent typing=false mid-turn, which clawtilla reads as
 * that turn ending (VENTURE #888).  The stub's first turn holds until
 * the test releases it; with max_queue_depth 1 the second message
 * queues and the third is rejected.  Nothing may say typing=false
 * before the running turn answers.
 */
static void
test_rejection_keeps_the_running_turns_typing(void)
{
	Wire wire = { 0 };
	g_autofree gchar *stream_path = NULL;
	g_autofree gchar *script_path = NULL;
	g_autofree gchar *release_path = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *config = NULL;
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(LcApp) app = NULL;
	g_autoptr(GError) error = NULL;
	GOutputStream *out;
	GLogLevelFlags old_fatal;
	guint i;
	const gchar *inbound =
		"{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
		"\"room_id\":\"standup\",\"sender\":\"zach\",\"body\":\"go\"}}\n";

	/* the queue's and the pipeline's warnings about the rejection */
	old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK |
	                                   G_LOG_LEVEL_CRITICAL);

	stream_path = g_strdup_printf("%s/held.jsonl", test_dir);
	script_path = g_strdup_printf("%s/held.sh", test_dir);
	release_path = g_strdup_printf("%s/held.release", test_dir);
	/* answers once released, or after twenty seconds regardless */
	script = g_strdup_printf("#!/bin/sh\ncat >/dev/null\ni=0\n"
		"while [ ! -e '%s' ] && [ $i -lt 400 ]; do "
		"sleep 0.05; i=$((i+1)); done\ncat '%s'\n",
		release_path, stream_path);
	g_assert_true(g_file_set_contents(stream_path,
		STUB_TEXT("all done") STUB_RESULT, -1, NULL));
	g_assert_true(g_file_set_contents(script_path, script, -1, NULL));
	g_assert_cmpint(g_chmod(script_path, 0700), ==, 0);
	g_setenv("GROK_PATH", script_path, TRUE);

	wire.socket_path = g_strdup_printf("%s/held.sock", test_dir);
	wire.frames = g_ptr_array_new_with_free_func(g_free);
	wire.cancellable = g_cancellable_new();
	wire.service = g_socket_service_new();
	address = g_unix_socket_address_new(wire.socket_path);
	g_socket_listener_add_address(G_SOCKET_LISTENER(wire.service), address,
		G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL,
		&error);
	g_assert_no_error(error);
	g_signal_connect(wire.service, "incoming", G_CALLBACK(on_incoming),
		&wire);
	g_socket_service_start(wire.service);

	config_path = g_strdup_printf("%s/held.yaml", test_dir);
	config = g_strdup_printf(
		"agent:\n"
		"  name: chief\n"
		"  workspace: %s\n"
		"ai:\n"
		"  provider: grok-build\n"
		"  model: grok-4.7\n"
		"session:\n"
		"  max_queue_depth: 1\n"
		"  queue_overflow: reject\n"
		"channels:\n"
		"  clawtilla:\n"
		"    enabled: true\n"
		"    socket: %s\n"
		"    agent_id: chief\n",
		test_dir, wire.socket_path);
	g_assert_true(g_file_set_contents(config_path, config, -1, NULL));

	app = lc_app_new_embedded(config_path, NULL, NULL);
	g_assert_true(lc_app_start_embedded(app, &error));
	g_assert_no_error(error);

	PUMP_UNTIL(wire.accepted != NULL);
	out = g_io_stream_get_output_stream(G_IO_STREAM(wire.accepted));

	/* the first message's turn starts and holds */
	g_assert_true(g_output_stream_write_all(out, inbound, strlen(inbound),
		NULL, NULL, &error));
	PUMP_UNTIL(wire.frames->len >= 1);
	g_assert_cmpstr(g_ptr_array_index(wire.frames, 0), ==, "typing:true");

	/* the second queues, the third is rejected with a notice */
	for (i = 0; i < 2; i++)
		g_assert_true(g_output_stream_write_all(out, inbound,
			strlen(inbound), NULL, NULL, &error));
	PUMP_UNTIL(wire.messages >= 1);
	g_assert_true(g_str_has_prefix(g_ptr_array_index(wire.frames,
		wire.frames->len - 1), "message:Error:"));

	/* still typing: nothing said the running turn ended */
	for (i = 0; i < wire.frames->len; i++)
		g_assert_cmpstr(g_ptr_array_index(wire.frames, i), !=,
		                "typing:false");

	/* released: the running turn answers, then the queued one */
	g_assert_true(g_file_set_contents(release_path, "", -1, NULL));
	PUMP_UNTIL(wire.messages >= 3);

	lc_app_stop_embedded(app);
	g_cancellable_cancel(wire.cancellable);
	g_socket_service_stop(wire.service);
	g_clear_object(&wire.service);
	g_clear_object(&wire.input);
	g_clear_object(&wire.accepted);
	g_clear_object(&wire.cancellable);
	g_clear_pointer(&wire.frames, g_ptr_array_unref);
	g_free(wire.socket_path);
	g_log_set_always_fatal(old_fatal);
}

/*
 * !stop cancels the turn that is running.  The app kept one cancellable
 * per session and every message replaced it, so with a second message
 * queued behind a running turn !stop cancelled the queued message and
 * the turn ran on (VENTURE #888).
 */
static guint
count_frames(Wire *wire, const gchar *frame)
{
	guint i, n = 0;

	for (i = 0; i < wire->frames->len; i++)
		if (g_strcmp0(g_ptr_array_index(wire->frames, i), frame) == 0)
			n++;
	return n;
}

static void
pump_ms(guint ms)
{
	gint64 end = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < end) {
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
}

static void
test_stop_reaches_the_running_turn(void)
{
	Wire wire = { 0 };
	g_autofree gchar *stream_path = NULL;
	g_autofree gchar *script_path = NULL;
	g_autofree gchar *release_path = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *config = NULL;
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(LcApp) app = NULL;
	g_autoptr(GError) error = NULL;
	GOutputStream *out;
	GLogLevelFlags old_fatal;
	const gchar *stop =
		"{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
		"\"room_id\":\"standup\",\"sender\":\"zach\",\"body\":\"!stop\"}}\n";
	const gchar *inbound =
		"{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
		"\"room_id\":\"standup\",\"sender\":\"zach\",\"body\":\"go\"}}\n";

	/* the cancelled turn's warnings */
	old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK |
	                                   G_LOG_LEVEL_CRITICAL);

	stream_path = g_strdup_printf("%s/stop.jsonl", test_dir);
	script_path = g_strdup_printf("%s/stop.sh", test_dir);
	release_path = g_strdup_printf("%s/stop.release", test_dir);
	/* answers once released, or after twenty seconds regardless */
	script = g_strdup_printf("#!/bin/sh\ncat >/dev/null\ni=0\n"
		"while [ ! -e '%s' ] && [ $i -lt 400 ]; do "
		"sleep 0.05; i=$((i+1)); done\ncat '%s'\n",
		release_path, stream_path);
	g_assert_true(g_file_set_contents(stream_path,
		STUB_TEXT("all done") STUB_RESULT, -1, NULL));
	g_assert_true(g_file_set_contents(script_path, script, -1, NULL));
	g_assert_cmpint(g_chmod(script_path, 0700), ==, 0);
	g_setenv("GROK_PATH", script_path, TRUE);

	wire.socket_path = g_strdup_printf("%s/stop.sock", test_dir);
	wire.frames = g_ptr_array_new_with_free_func(g_free);
	wire.cancellable = g_cancellable_new();
	wire.service = g_socket_service_new();
	address = g_unix_socket_address_new(wire.socket_path);
	g_socket_listener_add_address(G_SOCKET_LISTENER(wire.service), address,
		G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL,
		&error);
	g_assert_no_error(error);
	g_signal_connect(wire.service, "incoming", G_CALLBACK(on_incoming),
		&wire);
	g_socket_service_start(wire.service);

	config_path = g_strdup_printf("%s/stop.yaml", test_dir);
	config = g_strdup_printf(
		"agent:\n"
		"  name: chief\n"
		"  workspace: %s\n"
		"ai:\n"
		"  provider: grok-build\n"
		"  model: grok-4.7\n"
		"session:\n"
		"  command_allowed_users: [zach]\n"
		"channels:\n"
		"  clawtilla:\n"
		"    enabled: true\n"
		"    socket: %s\n"
		"    agent_id: chief\n",
		test_dir, wire.socket_path);
	g_assert_true(g_file_set_contents(config_path, config, -1, NULL));

	app = lc_app_new_embedded(config_path, NULL, NULL);
	g_assert_true(lc_app_start_embedded(app, &error));
	g_assert_no_error(error);

	PUMP_UNTIL(wire.accepted != NULL);
	out = g_io_stream_get_output_stream(G_IO_STREAM(wire.accepted));

	/* the first message's turn starts and holds */
	g_assert_true(g_output_stream_write_all(out, inbound, strlen(inbound),
		NULL, NULL, &error));
	PUMP_UNTIL(wire.frames->len >= 1);
	g_assert_cmpstr(g_ptr_array_index(wire.frames, 0), ==, "typing:true");

	/* a second message queues behind it, then the operator stops */
	g_assert_true(g_output_stream_write_all(out, inbound, strlen(inbound),
		NULL, NULL, &error));
	pump_ms(300);
	g_assert_true(g_output_stream_write_all(out, stop, strlen(stop),
		NULL, NULL, &error));
	PUMP_UNTIL(wire.messages >= 1);
	g_assert_cmpstr(g_ptr_array_index(wire.frames,
		wire.frames->len - 1), ==, "message:Stopped.");

	/*
	 * The held turn is the one stopped, so the queued message's turn
	 * starts now -- long before the stub would let the first go.
	 */
	PUMP_UNTIL(count_frames(&wire, "typing:true") >= 2);

	g_assert_true(g_file_set_contents(release_path, "", -1, NULL));
	PUMP_UNTIL(wire.messages >= 2);
	g_assert_cmpstr(g_ptr_array_index(wire.frames,
		wire.frames->len - 1), ==, "message:all done");

	lc_app_stop_embedded(app);
	g_cancellable_cancel(wire.cancellable);
	g_socket_service_stop(wire.service);
	g_clear_object(&wire.service);
	g_clear_object(&wire.input);
	g_clear_object(&wire.accepted);
	g_clear_object(&wire.cancellable);
	g_clear_pointer(&wire.frames, g_ptr_array_unref);
	g_free(wire.socket_path);
	g_log_set_always_fatal(old_fatal);
}

/*
 * A stopped app's channels are disconnected (VENTURE #1002): they used to
 * go on receiving until the host let go of the app.
 */
static void
test_stop_disconnects_the_channels(void)
{
	Wire wire = { 0 };
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *config = NULL;
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(LcApp) app = NULL;
	g_autoptr(LcChannel) link = NULL;
	g_autoptr(GError) error = NULL;

	wire.socket_path = g_strdup_printf("%s/bye.sock", test_dir);
	wire.frames = g_ptr_array_new_with_free_func(g_free);
	wire.cancellable = g_cancellable_new();
	wire.service = g_socket_service_new();
	address = g_unix_socket_address_new(wire.socket_path);
	g_socket_listener_add_address(G_SOCKET_LISTENER(wire.service), address,
		G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL,
		&error);
	g_assert_no_error(error);
	g_signal_connect(wire.service, "incoming", G_CALLBACK(on_incoming),
		&wire);
	g_socket_service_start(wire.service);

	config_path = g_strdup_printf("%s/bye.yaml", test_dir);
	config = g_strdup_printf(
		"agent:\n"
		"  name: chief\n"
		"  workspace: %s\n"
		"ai:\n"
		"  model: stand-in\n"
		"channels:\n"
		"  clawtilla:\n"
		"    enabled: true\n"
		"    socket: %s\n"
		"    agent_id: chief\n",
		test_dir, wire.socket_path);
	g_assert_true(g_file_set_contents(config_path, config, -1, NULL));

	app = lc_app_new_embedded(config_path, NULL, NULL);
	g_assert_true(lc_app_start_embedded(app, &error));
	g_assert_no_error(error);
	link = g_object_ref(lc_channel_manager_get_channel(
		lc_app_get_channel_manager(app), "clawtilla"));
	PUMP_UNTIL(wire.accepted != NULL && lc_channel_is_connected(link));

	lc_app_stop_embedded(app);
	PUMP_UNTIL(!lc_channel_is_connected(link));

	g_cancellable_cancel(wire.cancellable);
	g_socket_service_stop(wire.service);
	pump_ms(50);
	g_clear_object(&wire.service);
	g_clear_object(&wire.input);
	g_clear_object(&wire.accepted);
	g_clear_object(&wire.cancellable);
	g_clear_pointer(&wire.frames, g_ptr_array_unref);
	g_free(wire.socket_path);
}

/* An app whose mail server accepts and never says a word. */
static LcApp *
app_still_connecting(GSocketListener *listener)
{
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *login = NULL;
	g_autofree gchar *config = NULL;
	g_autoptr(GError) error = NULL;
	LcApp *app;
	guint16 port;

	port = g_socket_listener_add_any_inet_port(listener, NULL, &error);
	g_assert_no_error(error);
	login = g_strdup_printf("%s/login.json", test_dir);
	g_assert_true(g_file_set_contents(login,
		"{\"username\":\"bob\",\"password\":\"made-up\"}", -1, NULL));
	config_path = g_strdup_printf("%s/slow-mail.yaml", test_dir);
	config = g_strdup_printf(
		"agent:\n"
		"  name: chief\n"
		"  workspace: %s\n"
		"ai:\n"
		"  model: stand-in\n"
		"channels:\n"
		"  email:\n"
		"    enabled: true\n"
		"    imap_host: 127.0.0.1\n"
		"    imap_port: %u\n"
		"    imap_credentials_file: %s\n"
		"    from_address: bot@example.com\n"
		"    allowed_senders: [\"@example.com\"]\n",
		test_dir, port, login);
	g_assert_true(g_file_set_contents(config_path, config, -1, NULL));

	app = lc_app_new_embedded(config_path, NULL, NULL);
	g_assert_true(lc_app_start_embedded(app, &error));
	g_assert_no_error(error);
	g_assert_nonnull(lc_channel_manager_get_channel(
		lc_app_get_channel_manager(app), "email"));
	pump_ms(100);
	return app;
}

/*
 * A connect that is waiting for its server does not keep the app: one its
 * owner let go of lived on, database open, until the server's timeout.
 */
static void
test_a_pending_connect_does_not_keep_the_app(void)
{
	g_autoptr(GSocketListener) listener = g_socket_listener_new();
	LcApp *app = app_still_connecting(listener);
	gpointer alive = app;

	g_object_add_weak_pointer(G_OBJECT(app), &alive);
	lc_app_stop_embedded(app);
	g_object_unref(app);
	g_assert_null(alive);

	g_socket_listener_close(listener);
	pump_ms(200);
}

/*
 * The disconnect at a quit ends a connect that was waiting.  That was
 * taken for the channels being up: it warned (fatal here), and the turns
 * the last run left were started again by an app on its way out.
 */
static void
test_a_quit_resumes_nothing(void)
{
	g_autoptr(GSocketListener) listener = g_socket_listener_new();
	g_autoptr(LcApp) app = app_still_connecting(listener);

	lc_app_quit(app);
	lc_channel_manager_disconnect_all_async(lc_app_get_channel_manager(app),
		NULL, NULL, NULL);
	pump_ms(100);

	g_socket_listener_close(listener);
	pump_ms(200);
}

static void
on_model_critical(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        user_data
){
	(void)domain;
	(void)level;
	if (strstr(message, "required ai.model") != NULL)
		*(gboolean *)user_data = TRUE;
}

/*
 * A provider without a model is refused, and named (VENTURE #1002): the
 * app came up without a session manager and could answer nobody.
 */
static void
test_no_model_is_refused(void)
{
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *config = NULL;
	g_autoptr(LcApp) app = NULL;
	g_autoptr(GError) error = NULL;
	GLogLevelFlags old_fatal;
	gboolean named = FALSE;
	guint handler;

	config_path = g_strdup_printf("%s/no-model.yaml", test_dir);
	config = g_strdup_printf(
		"agent:\n"
		"  name: chief\n"
		"  workspace: %s\n"
		"ai:\n"
		"  provider: claude-code\n",
		test_dir);
	g_assert_true(g_file_set_contents(config_path, config, -1, NULL));

	app = lc_app_new_embedded(config_path, NULL, NULL);
	old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	handler = g_log_set_handler("LibreClaw", G_LOG_LEVEL_CRITICAL,
		on_model_critical, &named);
	g_assert_false(lc_app_start_embedded(app, &error));
	g_log_remove_handler("LibreClaw", handler);
	g_log_set_always_fatal(old_fatal);
	g_assert_true(named);
	g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_IO);
}

int
main(int argc, char *argv[])
{
	g_autofree gchar *dir = g_dir_make_tmp("lc-parts-XXXXXX", NULL);

	/* The app writes sessions and state; keep all of it out of $HOME.
	 * Before g_test_init(), since GLib caches these on first use. */
	g_setenv("HOME", dir, TRUE);
	g_setenv("XDG_CONFIG_HOME", dir, TRUE);
	g_setenv("XDG_DATA_HOME", dir, TRUE);
	g_setenv("XDG_STATE_HOME", dir, TRUE);
	g_setenv("XDG_CACHE_HOME", dir, TRUE);
	test_dir = dir;

	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/reply-parts/typing-stops-before-the-last-part",
		test_typing_stops_before_the_last_part);
	g_test_add_func("/reply-parts/typing-stops-before-a-whole-reply",
		test_typing_stops_before_a_whole_reply);
	g_test_add_data_func("/reply-parts/capped-turn-says-why",
		GINT_TO_POINTER(FALSE), test_capped_turn_says_why);
	g_test_add_data_func("/reply-parts/capped-turn-says-why-streamed",
		GINT_TO_POINTER(TRUE), test_capped_turn_says_why);
	g_test_add_func("/reply-parts/capped-turn-that-keeps-drafts",
		test_capped_turn_that_keeps_drafts);
	g_test_add_func("/reply-parts/capped-turn-after-an-answer",
		test_capped_turn_after_an_answer);
	g_test_add_func("/reply-parts/silent-turn-says-nothing",
		test_silent_turn_says_nothing);
	g_test_add_func("/reply-parts/rejection-keeps-the-running-turns-typing",
		test_rejection_keeps_the_running_turns_typing);
	g_test_add_func("/reply-parts/stop-reaches-the-running-turn",
		test_stop_reaches_the_running_turn);
	g_test_add_func("/reply-parts/refused-drafts-dropped",
		test_refused_drafts_dropped);
	g_test_add_func("/reply-parts/refused-drafts-dropped-streamed",
		test_refused_drafts_dropped_streamed);

	g_test_add_func("/reply-parts/stop-disconnects-the-channels",
		test_stop_disconnects_the_channels);
	g_test_add_func("/reply-parts/pending-connect-does-not-keep-the-app",
		test_a_pending_connect_does_not_keep_the_app);
	g_test_add_func("/reply-parts/quit-resumes-nothing",
		test_a_quit_resumes_nothing);
	g_test_add_func("/reply-parts/no-model-is-refused",
		test_no_model_is_refused);

	return g_test_run();
}
