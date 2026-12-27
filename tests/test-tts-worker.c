/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-tts-worker.c - A reply's speech is made off the main loop
 *
 * The outbound TTS step (pre-TTS hooks, synthesis, the audio temp file,
 * post-TTS hooks) used to run inside the turn's completion callback, on
 * the main loop, so a synthesiser that took a few seconds froze every
 * channel and timer for those seconds (VENTURE #285).
 *
 * This runs a real embedded #LcApp with the clawtilla channel dialled
 * into a socket this test listens on and a stub grok CLI, as
 * test-reply-parts does, with a TTS provider of the test's own.  The
 * provider notes which thread asked it and takes most of a second to
 * answer; a timer on the main loop must keep firing meanwhile, and the
 * reply must still arrive afterwards, its audio written to a file.
 * A stub ffmpeg stands in for the Opus step at the end of synthesis.
 */

#include <libreclaw.h>
#include "core/lc-app-private.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <string.h>

/* One text delta and the end of the turn, as grok's stream says them. */
#define STUB_TEXT(t) \
	"{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\"," \
	"\"delta\":{\"type\":\"text_delta\",\"text\":\"" t "\"}}}\n"
#define STUB_RESULT \
	"{\"type\":\"result\",\"stop_reason\":\"end_turn\"}\n"

/* How long the probe synthesiser takes, and what it says. */
#define PROBE_DELAY_MS   800
#define PROBE_AUDIO      "PROBE-AUDIO-BYTES"

/* The longest the main loop may go without running the timer. */
#define MAX_TICK_GAP_MS  300

static gchar   *test_dir;
static GThread *main_thread;

/* ── The probe TTS provider ──────────────────────────────────────── */

/* What the provider saw.  Written on the synthesis thread. */
static GMutex   probe_lock;
static guint    probe_calls;
static gboolean probe_on_main_thread;
static gboolean probe_owned_default_context;

#define TEST_TYPE_PROBE_TTS (test_probe_tts_get_type())
G_DECLARE_FINAL_TYPE(TestProbeTts, test_probe_tts, TEST, PROBE_TTS, GObject)

struct _TestProbeTts {
	GObject parent_instance;
};

static void test_probe_tts_iface_init(LcTtsProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestProbeTts, test_probe_tts, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(LC_TYPE_TTS_PROVIDER, test_probe_tts_iface_init))

static void
test_probe_tts_class_init(TestProbeTtsClass *klass)
{
	(void)klass;
}

static void
test_probe_tts_init(TestProbeTts *self)
{
	(void)self;
}

static const gchar *
probe_get_name(LcTtsProvider *self)
{
	(void)self;
	return "probe";
}

static const gchar * const *
probe_get_voices(LcTtsProvider *self)
{
	(void)self;
	return NULL;
}

static const gchar *
probe_get_mime(LcTtsProvider *self)
{
	(void)self;
	return "audio/mpeg";
}

/* The slow part, on GIO's pool: a synthesiser that takes its time. */
static void
probe_synthesize_thread(GTask *task, gpointer source, gpointer data,
                        GCancellable *cancellable)
{
	(void)source;
	(void)data;
	(void)cancellable;

	g_usleep(PROBE_DELAY_MS * 1000);
	g_task_return_pointer(task,
		g_bytes_new_static(PROBE_AUDIO, strlen(PROBE_AUDIO)),
		(GDestroyNotify)g_bytes_unref);
}

static void
probe_synthesize_async(LcTtsProvider *self, const gchar *text,
                       const gchar *voice, GHashTable *options,
                       GCancellable *cancellable,
                       GAsyncReadyCallback callback, gpointer user_data)
{
	g_autoptr(GTask) task = NULL;

	(void)text;
	(void)voice;
	(void)options;

	/* Who asked: the point of the test. */
	g_mutex_lock(&probe_lock);
	probe_calls++;
	probe_on_main_thread = (g_thread_self() == main_thread);
	probe_owned_default_context =
		g_main_context_is_owner(g_main_context_default());
	g_mutex_unlock(&probe_lock);

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_run_in_thread(task, probe_synthesize_thread);
}

static GBytes *
probe_synthesize_finish(LcTtsProvider *self, GAsyncResult *result,
                        GError **error)
{
	(void)self;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
test_probe_tts_iface_init(LcTtsProviderInterface *iface)
{
	iface->get_name             = probe_get_name;
	iface->get_supported_voices = probe_get_voices;
	iface->get_output_mime_type = probe_get_mime;
	iface->synthesize_async     = probe_synthesize_async;
	iface->synthesize_finish    = probe_synthesize_finish;
}

/* ── The daemon's end of the socket ──────────────────────────────── */

typedef struct {
	GSocketService    *service;
	gchar             *socket_path;
	GSocketConnection *accepted;
	GDataInputStream  *input;
	GCancellable      *cancellable;
	GPtrArray         *bodies;   /* chat.message_out bodies, in order */
} Wire;

static void read_next_line(Wire *wire);

static void
on_line(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Wire *wire = (Wire *)user_data;
	g_autofree gchar *line = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonObject *envelope;

	line = g_data_input_stream_read_line_finish(
		G_DATA_INPUT_STREAM(source), result, NULL, NULL);

	/* Cancelled or closed: @wire may already be gone. */
	if (line == NULL)
		return;

	parser = json_parser_new();
	g_assert_true(json_parser_load_from_data(parser, line, -1, NULL));
	envelope = json_node_get_object(json_parser_get_root(parser));

	if (g_strcmp0(json_object_get_string_member(envelope, "kind"),
	              "chat.message_out") == 0)
	{
		JsonObject *payload =
			json_object_get_object_member(envelope, "payload");

		g_ptr_array_add(wire->bodies, g_strdup(
			json_object_get_string_member(payload, "body")));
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
on_incoming(GSocketService *service, GSocketConnection *connection,
            GObject *source, gpointer user_data)
{
	Wire *wire = (Wire *)user_data;

	(void)service;
	(void)source;

	wire->accepted = g_object_ref(connection);
	wire->input = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(connection)));
	read_next_line(wire);

	return TRUE;
}

/* ── The main loop's pulse ───────────────────────────────────────── */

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

/* Drive the loop until @done or fifteen seconds have passed. */
#define PUMP_UNTIL(done) \
	do { \
		gint64 deadline = g_get_monotonic_time() + 15 * G_USEC_PER_SEC; \
		while (!(done) && g_get_monotonic_time() < deadline) { \
			g_main_context_iteration(NULL, FALSE); \
			g_usleep(1000); \
		} \
		g_assert_true(done); \
	} while (0)

/* The temp file the reply's audio went to, found by its bytes. */
static gchar *
find_audio_file(void)
{
	g_autoptr(GDir) dir = g_dir_open(g_get_tmp_dir(), 0, NULL);
	const gchar *name;

	g_assert_nonnull(dir);
	while ((name = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *path = NULL;
		g_autofree gchar *contents = NULL;
		gsize length = 0;

		if (!g_str_has_prefix(name, "lc-tts-"))
			continue;

		path = g_build_filename(g_get_tmp_dir(), name, NULL);
		if (g_file_get_contents(path, &contents, &length, NULL) &&
		    length == strlen(PROBE_AUDIO) &&
		    memcmp(contents, PROBE_AUDIO, length) == 0)
			return g_steal_pointer(&path);
	}

	return NULL;
}

static gboolean
probe_was_called(void)
{
	gboolean called;

	g_mutex_lock(&probe_lock);
	called = probe_calls > 0;
	g_mutex_unlock(&probe_lock);
	return called;
}

/*
 * The reply's synthesis runs on a worker, the main loop keeps turning
 * while the synthesiser takes its time, and the reply goes out after,
 * with its audio in a file.
 */
static void
test_synthesis_is_off_the_main_loop(gconstpointer data)
{
	/* Stop the app while the synthesiser works: the text still goes out */
	gboolean stop_early = GPOINTER_TO_INT(data);
	Wire wire = { 0 };
	Ticker ticker = { 0 };
	g_autofree gchar *stream_path = NULL;
	g_autofree gchar *script_path = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *audio_path = NULL;
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(LcApp) app = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(TestProbeTts) probe = NULL;
	GOutputStream *out;
	guint tick_id;
	const gchar *inbound =
		"{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
		"\"room_id\":\"standup\",\"sender\":\"zach\",\"body\":\"go\"}}\n";

	stream_path = g_build_filename(test_dir, "stream.jsonl", NULL);
	script_path = g_build_filename(test_dir, "grok.sh", NULL);
	g_mutex_lock(&probe_lock);
	probe_calls = 0;
	g_mutex_unlock(&probe_lock);
	/*
	 * Take the whole prompt before answering.  A stub that answered
	 * and exited without reading stdin raced libreclaw's write of the
	 * prompt: under load the write lost, hit a closed pipe, and the
	 * turn failed with EPIPE as a fatal warning (VENTURE #398).  The
	 * session is not steerable, so stdin is closed after the prompt and
	 * reading it to EOF first cannot wait for ever.
	 */
	script = g_strdup_printf("#!/bin/sh\ncat >/dev/null\ncat '%s'\n",
		stream_path);
	g_assert_true(g_file_set_contents(stream_path,
		STUB_TEXT("all done") STUB_RESULT, -1, NULL));
	g_assert_true(g_file_set_contents(script_path, script, -1, NULL));
	g_assert_cmpint(g_chmod(script_path, 0700), ==, 0);
	g_setenv("GROK_PATH", script_path, TRUE);

	/*
	 * Synthesis ends by compressing to Opus with ffmpeg.  A stub that
	 * copies its input (argv 7) to its output (argv 12) keeps the test
	 * off the real codec while the spawn still happens where it would.
	 */
	{
		g_autofree gchar *ffmpeg = g_build_filename(test_dir, "ffmpeg",
		                                            NULL);
		g_autofree gchar *path = g_strdup_printf("%s:%s", test_dir,
			g_getenv("PATH") != NULL ? g_getenv("PATH") : "/usr/bin");

		g_assert_true(g_file_set_contents(ffmpeg,
			"#!/bin/sh\nexec cp \"$7\" \"${12}\"\n", -1, NULL));
		g_assert_cmpint(g_chmod(ffmpeg, 0700), ==, 0);
		g_setenv("PATH", path, TRUE);
	}

	wire.socket_path = g_build_filename(test_dir, "agents.sock", NULL);
	wire.bodies = g_ptr_array_new_with_free_func(g_free);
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

	config_path = g_build_filename(test_dir, "config.yaml", NULL);
	config = g_strdup_printf(
		"agent:\n"
		"  name: chief\n"
		"  workspace: %s\n"
		"ai:\n"
		"  provider: grok-build\n"
		"  model: grok-4.7\n"
		"audio:\n"
		"  tts:\n"
		"    enabled: true\n"
		"    provider: probe\n"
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

	/* The configured provider is the test's own. */
	probe = g_object_new(TEST_TYPE_PROBE_TTS, NULL);
	g_assert_nonnull(lc_app_peek_audio_manager(app));
	lc_audio_manager_register_tts(lc_app_peek_audio_manager(app),
	                              LC_TTS_PROVIDER(probe));

	PUMP_UNTIL(wire.accepted != NULL);

	tick_id = g_timeout_add(10, on_tick, &ticker);

	out = g_io_stream_get_output_stream(G_IO_STREAM(wire.accepted));
	g_assert_true(g_output_stream_write_all(out, inbound, strlen(inbound),
		NULL, NULL, &error));

	if (stop_early) {
		PUMP_UNTIL(probe_was_called());
		lc_app_stop_embedded(app);
	}

	/* The reply still goes out, after the synthesis. */
	PUMP_UNTIL(wire.bodies->len >= 1);
	g_source_remove(tick_id);

	g_assert_cmpstr(g_ptr_array_index(wire.bodies, 0), ==, "all done");
	if (stop_early) {
		gint64 until = g_get_monotonic_time() +
			3 * PROBE_DELAY_MS * G_TIME_SPAN_MILLISECOND;

		/* Once, and the late audio is left nowhere. */
		while (g_get_monotonic_time() < until)
			g_main_context_iteration(NULL, FALSE);
		g_assert_cmpuint(wire.bodies->len, ==, 1);
		g_assert_null(find_audio_file());
		goto out;
	}

	/* Synthesis was asked for once, and not on the main thread. */
	g_mutex_lock(&probe_lock);
	g_assert_cmpuint(probe_calls, ==, 1);
	g_assert_false(probe_on_main_thread);
	g_assert_false(probe_owned_default_context);
	g_mutex_unlock(&probe_lock);

	/* The main loop kept dispatching while the synthesiser worked. */
	g_assert_cmpuint(ticker.ticks, >=, PROBE_DELAY_MS / 10 / 4);
	g_assert_cmpint(ticker.max_gap, <, MAX_TICK_GAP_MS * 1000);

	/* And the audio was written, whole, before the reply was sent. */
	audio_path = find_audio_file();
	g_assert_nonnull(audio_path);
	g_assert_true(g_str_has_suffix(audio_path, ".ogg"));
	g_unlink(audio_path);

	lc_app_stop_embedded(app);
out:
	g_cancellable_cancel(wire.cancellable);
	g_socket_service_stop(wire.service);
	g_clear_object(&wire.service);
	g_clear_object(&wire.input);
	g_clear_object(&wire.accepted);
	g_clear_object(&wire.cancellable);
	g_clear_pointer(&wire.bodies, g_ptr_array_unref);
	g_unlink(wire.socket_path);
	g_free(wire.socket_path);
}

int
main(int argc, char *argv[])
{
	g_autofree gchar *dir = g_dir_make_tmp("lc-ttsw-XXXXXX", NULL);

	/* The app writes sessions and state; keep all of it out of $HOME.
	 * Before g_test_init(), since GLib caches these on first use.  The
	 * audio file goes to g_get_tmp_dir(), where the test looks for it. */
	g_setenv("HOME", dir, TRUE);
	g_setenv("XDG_CONFIG_HOME", dir, TRUE);
	g_setenv("XDG_DATA_HOME", dir, TRUE);
	g_setenv("XDG_STATE_HOME", dir, TRUE);
	g_setenv("XDG_CACHE_HOME", dir, TRUE);
	test_dir = dir;
	main_thread = g_thread_self();

	g_test_init(&argc, &argv, NULL);

	g_test_add_data_func("/tts-worker/synthesis-is-off-the-main-loop",
		GINT_TO_POINTER(FALSE), test_synthesis_is_off_the_main_loop);
	g_test_add_data_func("/tts-worker/a-stop-sends-the-text",
		GINT_TO_POINTER(TRUE), test_synthesis_is_off_the_main_loop);

	return g_test_run();
}
