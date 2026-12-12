/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-stt-dispose.c - Disposing the app mid-transcription is safe
 *
 * An inbound audio attachment is transcribed on a worker thread.  The
 * worker's data used to borrow the app's #LcAudioManager, which the app
 * drops in dispose, and the completion callback read the app through a
 * borrowed pointer too -- so disposing the app (a shutdown, or a reload
 * that rebuilds it) while a transcription ran was a use-after-free on
 * the worker and again back on the main loop (VENTURE #342).
 *
 * This runs a real embedded #LcApp, as test-tts-worker does, with an
 * STT provider of the test's own that takes most of a second.  A voice
 * message is delivered through the clawtilla channel's message-received
 * signal; once the provider has been asked, the app is stopped and its
 * last reference dropped.  The provider then answers, the worker
 * returns, and the transcript must be dropped without touching the
 * dead app.  Under ASan (make ASAN=1) the old code reports a
 * heap-use-after-free here; without a sanitizer it may or may not
 * crash, so the build that proves the fix is the ASan one.
 */

#include <libreclaw.h>
#include "core/lc-app-private.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>

/* How long the probe transcriber takes, and what it hears. */
#define PROBE_DELAY_MS   800
#define PROBE_TEXT       "probe transcript"

static gchar *test_dir;

/* ── The probe STT provider ──────────────────────────────────────── */

/* What the provider saw.  Written on the provider's thread. */
static GMutex   probe_lock;
static guint    probe_calls;
static gboolean probe_answered;

#define TEST_TYPE_PROBE_STT (test_probe_stt_get_type())
G_DECLARE_FINAL_TYPE(TestProbeStt, test_probe_stt, TEST, PROBE_STT, GObject)

struct _TestProbeStt {
	GObject parent_instance;
};

static void test_probe_stt_iface_init(LcSttProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestProbeStt, test_probe_stt, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(LC_TYPE_STT_PROVIDER, test_probe_stt_iface_init))

static void
test_probe_stt_class_init(TestProbeSttClass *klass)
{
	(void)klass;
}

static void
test_probe_stt_init(TestProbeStt *self)
{
	(void)self;
}

static const gchar *
probe_get_name(LcSttProvider *self)
{
	(void)self;
	return "probe";
}

static const gchar * const *
probe_get_formats(LcSttProvider *self)
{
	static const gchar * const formats[] = { "audio/ogg", NULL };

	(void)self;
	return formats;
}

/* The slow part, on GIO's pool: a transcriber that takes its time. */
static void
probe_transcribe_thread(GTask *task, gpointer source, gpointer data,
                        GCancellable *cancellable)
{
	(void)source;
	(void)data;
	(void)cancellable;

	g_usleep(PROBE_DELAY_MS * 1000);
	g_task_return_pointer(task, g_strdup(PROBE_TEXT), g_free);
}

/* Back on the transcribing worker's nested context: note the answer. */
static void
probe_transcribe_async(LcSttProvider *self, GBytes *audio_data,
                       const gchar *mime_type, GHashTable *options,
                       GCancellable *cancellable,
                       GAsyncReadyCallback callback, gpointer user_data)
{
	g_autoptr(GTask) task = NULL;

	(void)audio_data;
	(void)mime_type;
	(void)options;

	g_mutex_lock(&probe_lock);
	probe_calls++;
	g_mutex_unlock(&probe_lock);

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_run_in_thread(task, probe_transcribe_thread);
}

static gchar *
probe_transcribe_finish(LcSttProvider *self, GAsyncResult *result,
                        GError **error)
{
	(void)self;

	g_mutex_lock(&probe_lock);
	probe_answered = TRUE;
	g_mutex_unlock(&probe_lock);

	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
test_probe_stt_iface_init(LcSttProviderInterface *iface)
{
	iface->get_name              = probe_get_name;
	iface->get_supported_formats = probe_get_formats;
	iface->transcribe_async      = probe_transcribe_async;
	iface->transcribe_finish     = probe_transcribe_finish;
}

static guint
probe_get_calls(void)
{
	guint calls;

	g_mutex_lock(&probe_lock);
	calls = probe_calls;
	g_mutex_unlock(&probe_lock);
	return calls;
}

static gboolean
probe_get_answered(void)
{
	gboolean answered;

	g_mutex_lock(&probe_lock);
	answered = probe_answered;
	g_mutex_unlock(&probe_lock);
	return answered;
}

/* ── The daemon's end of the socket ──────────────────────────────── */

/* Only accepted, so the clawtilla channel connects; nothing is read. */
static gboolean
on_incoming(GSocketService *service, GSocketConnection *connection,
            GObject *source, gpointer user_data)
{
	GSocketConnection **accepted = (GSocketConnection **)user_data;

	(void)service;
	(void)source;

	if (*accepted == NULL)
		*accepted = g_object_ref(connection);
	return TRUE;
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

/* Drive the loop for @ms milliseconds, whatever happens. */
static void
pump_for(guint ms)
{
	gint64 deadline = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < deadline) {
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
}

/*
 * A voice message is being transcribed when the app is disposed: the
 * worker finishes on its own references, and the transcript is dropped
 * on the main loop without reaching into the dead app.
 */
static void
test_dispose_mid_transcription(void)
{
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *socket_path = NULL;
	g_autofree gchar *audio_path = NULL;
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GSocketService) service = NULL;
	g_autoptr(GSocketConnection) accepted = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(TestProbeStt) probe = NULL;
	g_autoptr(LcAttachment) attachment = NULL;
	LcApp *app;
	LcChannel *channel;
	LcInboundMessage *msg;
	gpointer app_alive;

	/* The daemon end the clawtilla channel dials. */
	socket_path = g_build_filename(test_dir, "agents.sock", NULL);
	service = g_socket_service_new();
	address = g_unix_socket_address_new(socket_path);
	g_socket_listener_add_address(G_SOCKET_LISTENER(service), address,
		G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL,
		&error);
	g_assert_no_error(error);
	g_signal_connect(service, "incoming", G_CALLBACK(on_incoming),
		&accepted);
	g_socket_service_start(service);

	/* The voice message the worker reads from disk. */
	audio_path = g_build_filename(test_dir, "voice.ogg", NULL);
	g_assert_true(g_file_set_contents(audio_path, "OggS-not-really", -1,
		NULL));

	config_path = g_build_filename(test_dir, "config.yaml", NULL);
	config = g_strdup_printf(
		"agent:\n"
		"  name: chief\n"
		"  workspace: %s\n"
		"ai:\n"
		"  provider: grok-build\n"
		"  model: grok-4.7\n"
		"audio:\n"
		"  stt:\n"
		"    enabled: true\n"
		"    provider: probe\n"
		"channels:\n"
		"  clawtilla:\n"
		"    enabled: true\n"
		"    socket: %s\n"
		"    agent_id: chief\n",
		test_dir, socket_path);
	g_assert_true(g_file_set_contents(config_path, config, -1, NULL));

	app = lc_app_new_embedded(config_path, NULL, NULL);
	g_assert_true(lc_app_start_embedded(app, &error));
	g_assert_no_error(error);

	/* The configured provider is the test's own. */
	probe = g_object_new(TEST_TYPE_PROBE_STT, NULL);
	g_assert_nonnull(lc_app_peek_audio_manager(app));
	lc_audio_manager_register_stt(lc_app_peek_audio_manager(app),
	                              LC_STT_PROVIDER(probe));

	PUMP_UNTIL(accepted != NULL);

	/* A voice message arrives on the clawtilla channel. */
	channel = lc_channel_manager_get_channel(
		lc_app_get_channel_manager(app), "clawtilla");
	g_assert_nonnull(channel);

	msg = lc_inbound_message_new("clawtilla", "zach", "Zach", "standup",
		NULL, "", 0);
	attachment = lc_attachment_new(LC_ATTACHMENT_KIND_AUDIO, "voice.ogg",
		"audio/ogg", NULL, audio_path, 15);
	lc_inbound_message_add_attachment(msg, attachment);
	g_signal_emit_by_name(channel, "message-received", msg);
	lc_inbound_message_free(msg);

	/* The worker has the audio, and the provider is working on it. */
	PUMP_UNTIL(probe_get_calls() == 1);
	g_assert_false(probe_get_answered());

	/* Dispose the app while it transcribes: really gone, not parked. */
	app_alive = app;
	g_object_add_weak_pointer(G_OBJECT(app), &app_alive);
	lc_app_stop_embedded(app);
	g_object_unref(app);
	g_assert_null(app_alive);

	/*
	 * The provider answers, the worker returns, and the result comes
	 * back to the main loop -- to be dropped.  Pump well past that.
	 */
	PUMP_UNTIL(probe_get_answered());
	pump_for(PROBE_DELAY_MS);

	g_assert_cmpuint(probe_get_calls(), ==, 1);

	g_socket_service_stop(service);
}

int
main(int argc, char *argv[])
{
	g_autofree gchar *dir = g_dir_make_tmp("lc-sttd-XXXXXX", NULL);

	/* The app writes sessions and state; keep all of it out of $HOME.
	 * Before g_test_init(), since GLib caches these on first use. */
	g_setenv("HOME", dir, TRUE);
	g_setenv("XDG_CONFIG_HOME", dir, TRUE);
	g_setenv("XDG_DATA_HOME", dir, TRUE);
	g_setenv("XDG_STATE_HOME", dir, TRUE);
	g_setenv("XDG_CACHE_HOME", dir, TRUE);
	test_dir = dir;

	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/stt-dispose/dispose-mid-transcription",
		test_dispose_mid_transcription);

	return g_test_run();
}
