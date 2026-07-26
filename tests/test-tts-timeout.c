/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-tts-timeout.c - Regression test for the TTS silent-stall bug.
 *
 * Before the fix, lc_audio_manager_synthesize_sync() blocked forever
 * when the TTS server was unreachable: the nested-mainloop iterated
 * indefinitely waiting on a callback the provider would never invoke.
 *
 * The fix wires a GCancellable timeout into the sync wait.  These
 * tests register a stub TTS provider whose synthesize_async() never
 * completes on its own — only via cancellation — and assert that
 * synthesize_sync() bails out within the deadline.
 */

#include "libreclaw.h"
#include <string.h>

/* ========================================================================= *
 * Stub TTS provider that never completes unless cancelled.                  *
 * ========================================================================= */

#define TEST_TYPE_HUNG_TTS (test_hung_tts_get_type())
G_DECLARE_FINAL_TYPE(TestHungTts, test_hung_tts, TEST, HUNG_TTS, GObject)

struct _TestHungTts {
    GObject parent_instance;
};

static void test_hung_tts_tts_iface_init(LcTtsProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestHungTts, test_hung_tts, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_TTS_PROVIDER,
                          test_hung_tts_tts_iface_init))

static void test_hung_tts_class_init(TestHungTtsClass *k) { (void)k; }
static void test_hung_tts_init(TestHungTts *s)            { (void)s; }

static const gchar *
hung_get_name(LcTtsProvider *self)
{
    (void)self;
    return "test-hung";
}

static const gchar * const *
hung_get_voices(LcTtsProvider *self)
{
    (void)self;
    return NULL;
}

static const gchar *
hung_get_mime(LcTtsProvider *self)
{
    (void)self;
    return "audio/wav";
}

/* Cancellation handler: completes the in-flight task with an error
 * once the LcAudioManager-side deadline cancels the cancellable.    */
static void
on_hung_cancelled(GCancellable *c, gpointer user_data)
{
    GTask *task = user_data;
    (void)c;
    if (!g_task_get_completed(task)) {
        g_task_return_new_error(task,
                                G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                "stub TTS cancelled");
    }
}

static void
hung_synthesize_async(LcTtsProvider       *self,
                      const gchar         *text,
                      const gchar         *voice,
                      GHashTable          *options,
                      GCancellable        *cancellable,
                      GAsyncReadyCallback  callback,
                      gpointer             user_data)
{
    GTask *task;
    (void)text; (void)voice; (void)options;

    task = g_task_new(self, cancellable, callback, user_data);

    /* Don't schedule any completion timer.  The only way this task
     * finishes is via the cancellable firing, which is exactly the
     * condition we want to exercise. */
    if (cancellable != NULL) {
        g_cancellable_connect(cancellable,
                              G_CALLBACK(on_hung_cancelled),
                              g_object_ref(task), g_object_unref);
    }
    /* If cancellable is NULL the task will leak — the test always
     * passes one, and the production code always passes one too. */

    g_object_unref(task);
}

static GBytes *
hung_synthesize_finish(LcTtsProvider  *self,
                       GAsyncResult   *result,
                       GError        **error)
{
    (void)self;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
test_hung_tts_tts_iface_init(LcTtsProviderInterface *iface)
{
    iface->get_name              = hung_get_name;
    iface->get_supported_voices  = hung_get_voices;
    iface->get_output_mime_type  = hung_get_mime;
    iface->synthesize_async      = hung_synthesize_async;
    iface->synthesize_finish     = hung_synthesize_finish;
}

/* ========================================================================= *
 * Stub TTS provider that completes IMMEDIATELY (fast happy path / error).   *
 *                                                                           *
 * Behaviour is selected by an "fail" flag set via g_object_set_data on the *
 * instance before the synth call:                                          *
 *   - unset/FALSE -> returns a valid 20 ms silent WAV (see below)           *
 *   - TRUE        -> returns a NON-cancellation LC_ERROR_TTS_FAILED error   *
 * Either way it never waits, so the deadline never fires — proving the     *
 * timeout machinery does not interfere with a provider that answers.        *
 * ========================================================================= */

#define TEST_TYPE_FAST_TTS (test_fast_tts_get_type())
G_DECLARE_FINAL_TYPE(TestFastTts, test_fast_tts, TEST, FAST_TTS, GObject)

struct _TestFastTts {
    GObject  parent_instance;
    gboolean fail;
};

static void test_fast_tts_tts_iface_init(LcTtsProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestFastTts, test_fast_tts, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_TTS_PROVIDER,
                          test_fast_tts_tts_iface_init))

static void test_fast_tts_class_init(TestFastTtsClass *k) { (void)k; }
static void test_fast_tts_init(TestFastTts *s)            { s->fail = FALSE; }

/*
 * Sample geometry for the stub's synthesised audio: 20 ms of silence,
 * 8 kHz, mono, 16-bit PCM.  20 ms is exactly one Opus frame, so ffmpeg
 * can encode it without having to pad a partial frame.
 */
#define WAV_SAMPLE_RATE 8000
#define WAV_NUM_SAMPLES 160                     /* 20 ms @ 8 kHz */
#define WAV_DATA_BYTES  (WAV_NUM_SAMPLES * 2)   /* 16-bit mono   */

/*
 * Build a minimal but *valid* PCM WAV.
 *
 * This has to be a real WAV rather than a bare "RIFF" prefix: on the
 * happy path lc_audio_manager_synthesize_sync() pipes the synthesised
 * audio through lc_audio_compress_to_opus(), which shells out to
 *   ffmpeg -f wav -i <in> -c:a libopus ...
 * A malformed header makes ffmpeg fail with "invalid format in RIFF
 * header"; the manager then logs a g_warning and falls back to raw
 * WAV, and that warning is fatal under GTest.  With a stub payload the
 * happy-path test therefore only passed on hosts with no ffmpeg at
 * all, and aborted wherever ffmpeg was actually installed.
 */
static GBytes *
make_silent_wav(void)
{
    static const guint8 silence[WAV_DATA_BYTES];  /* zero-initialised */
    GByteArray *a;
    guint32     u32;
    guint16     u16;

    a = g_byte_array_new();

    g_byte_array_append(a, (const guint8 *)"RIFF", 4);
    u32 = GUINT32_TO_LE(36 + WAV_DATA_BYTES);   /* RIFF chunk size  */
    g_byte_array_append(a, (const guint8 *)&u32, 4);
    g_byte_array_append(a, (const guint8 *)"WAVEfmt ", 8);
    u32 = GUINT32_TO_LE(16);                    /* fmt chunk size   */
    g_byte_array_append(a, (const guint8 *)&u32, 4);
    u16 = GUINT16_TO_LE(1);                     /* PCM              */
    g_byte_array_append(a, (const guint8 *)&u16, 2);
    u16 = GUINT16_TO_LE(1);                     /* channels         */
    g_byte_array_append(a, (const guint8 *)&u16, 2);
    u32 = GUINT32_TO_LE(WAV_SAMPLE_RATE);       /* sample rate      */
    g_byte_array_append(a, (const guint8 *)&u32, 4);
    u32 = GUINT32_TO_LE(WAV_SAMPLE_RATE * 2);   /* byte rate        */
    g_byte_array_append(a, (const guint8 *)&u32, 4);
    u16 = GUINT16_TO_LE(2);                     /* block align      */
    g_byte_array_append(a, (const guint8 *)&u16, 2);
    u16 = GUINT16_TO_LE(16);                    /* bits per sample  */
    g_byte_array_append(a, (const guint8 *)&u16, 2);
    g_byte_array_append(a, (const guint8 *)"data", 4);
    u32 = GUINT32_TO_LE(WAV_DATA_BYTES);        /* data chunk size  */
    g_byte_array_append(a, (const guint8 *)&u32, 4);
    g_byte_array_append(a, silence, sizeof silence);

    return g_byte_array_free_to_bytes(a);
}

static const gchar *fast_get_name(LcTtsProvider *self) { (void)self; return "test-fast"; }
static const gchar * const *fast_get_voices(LcTtsProvider *self) { (void)self; return NULL; }
static const gchar *fast_get_mime(LcTtsProvider *self) { (void)self; return "audio/wav"; }

static void
fast_synthesize_async(LcTtsProvider       *self,
                      const gchar         *text,
                      const gchar         *voice,
                      GHashTable          *options,
                      GCancellable        *cancellable,
                      GAsyncReadyCallback  callback,
                      gpointer             user_data)
{
    GTask *task;
    (void)text; (void)voice; (void)options;

    task = g_task_new(self, cancellable, callback, user_data);

    if (TEST_FAST_TTS(self)->fail) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_TTS_FAILED,
                                "provider boom (not a timeout)");
    } else {
        g_task_return_pointer(task, make_silent_wav(),
                              (GDestroyNotify)g_bytes_unref);
    }
    g_object_unref(task);
}

static GBytes *
fast_synthesize_finish(LcTtsProvider  *self,
                       GAsyncResult   *result,
                       GError        **error)
{
    (void)self;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
test_fast_tts_tts_iface_init(LcTtsProviderInterface *iface)
{
    iface->get_name              = fast_get_name;
    iface->get_supported_voices  = fast_get_voices;
    iface->get_output_mime_type  = fast_get_mime;
    iface->synthesize_async      = fast_synthesize_async;
    iface->synthesize_finish     = fast_synthesize_finish;
}

/* ========================================================================= *
 * Stub STT provider that never completes unless cancelled.                  *
 * Mirrors TestHungTts on the transcription path, which shares the exact     *
 * same deadline machinery in lc_audio_manager_transcribe_sync.              *
 * ========================================================================= */

#define TEST_TYPE_HUNG_STT (test_hung_stt_get_type())
G_DECLARE_FINAL_TYPE(TestHungStt, test_hung_stt, TEST, HUNG_STT, GObject)

struct _TestHungStt { GObject parent_instance; };

static void test_hung_stt_stt_iface_init(LcSttProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestHungStt, test_hung_stt, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_STT_PROVIDER,
                          test_hung_stt_stt_iface_init))

static void test_hung_stt_class_init(TestHungSttClass *k) { (void)k; }
static void test_hung_stt_init(TestHungStt *s)            { (void)s; }

static const gchar *hung_stt_get_name(LcSttProvider *self) { (void)self; return "test-hung-stt"; }
static const gchar * const *hung_stt_get_formats(LcSttProvider *self) { (void)self; return NULL; }

static void
hung_stt_transcribe_async(LcSttProvider       *self,
                          GBytes              *audio_data,
                          const gchar         *mime_type,
                          GHashTable          *options,
                          GCancellable        *cancellable,
                          GAsyncReadyCallback  callback,
                          gpointer             user_data)
{
    GTask *task;
    (void)audio_data; (void)mime_type; (void)options;

    task = g_task_new(self, cancellable, callback, user_data);
    if (cancellable != NULL) {
        g_cancellable_connect(cancellable,
                              G_CALLBACK(on_hung_cancelled),
                              g_object_ref(task), g_object_unref);
    }
    g_object_unref(task);
}

static gchar *
hung_stt_transcribe_finish(LcSttProvider  *self,
                           GAsyncResult   *result,
                           GError        **error)
{
    (void)self;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
test_hung_stt_stt_iface_init(LcSttProviderInterface *iface)
{
    iface->get_name               = hung_stt_get_name;
    iface->get_supported_formats  = hung_stt_get_formats;
    iface->transcribe_async       = hung_stt_transcribe_async;
    iface->transcribe_finish      = hung_stt_transcribe_finish;
}

/* ========================================================================= *
 * Tests                                                                      *
 * ========================================================================= */

/**
 * test_synthesize_sync_returns_within_deadline:
 *
 * Verifies that synthesize_sync() does not block forever when the
 * provider never invokes its callback on its own.  Sets a 200 ms
 * deadline and asserts the call returns NULL with LC_ERROR_TTS_FAILED
 * within ~500 ms wall clock.
 */
static void
test_synthesize_sync_returns_within_deadline(void)
{
    LcAudioManager *mgr;
    LcAudioConfig  *cfg;
    LcTtsProvider  *stub;
    GBytes         *audio;
    GError         *error = NULL;
    gchar          *mime = NULL;
    gint64          t_start;
    gint64          elapsed_ms;

    cfg = lc_audio_config_new(0, NULL, 1, "test-hung",
                              NULL, NULL, NULL);
    mgr = lc_audio_manager_new(cfg);
    lc_audio_config_free(cfg);

    /* 200 ms deadline keeps the test snappy. */
    lc_audio_manager_set_sync_timeout_ms(mgr, 200);
    g_assert_cmpint(lc_audio_manager_get_sync_timeout_ms(mgr), ==, 200);

    stub = LC_TTS_PROVIDER(g_object_new(TEST_TYPE_HUNG_TTS, NULL));
    lc_audio_manager_register_tts(mgr, stub);
    g_object_unref(stub);

    t_start = g_get_monotonic_time();

    audio = lc_audio_manager_synthesize_sync(mgr,
                                              "test text",
                                              NULL, NULL,
                                              NULL, NULL,
                                              &mime,
                                              &error);

    elapsed_ms = (g_get_monotonic_time() - t_start) / 1000;

    g_assert_null(audio);
    g_assert_nonnull(error);
    g_assert_true(g_error_matches(error, LC_ERROR, LC_ERROR_TTS_FAILED));
    g_assert_nonnull(strstr(error->message, "timed out"));

    /* Should have returned in roughly the deadline; allow generous
     * scheduling slop for slow CI. */
    g_assert_cmpint(elapsed_ms, <, 1500);
    g_assert_cmpint(elapsed_ms, >=, 150);

    g_clear_error(&error);
    g_free(mime);
    g_object_unref(mgr);
}

/**
 * test_set_sync_timeout_default:
 *
 * Verifies the default sync timeout is 30 seconds.  The default has
 * to stay generous enough not to false-positive on a busy real TTS
 * server, but bounded enough to unblock the bot.
 */
static void
test_set_sync_timeout_default(void)
{
    LcAudioManager *mgr = lc_audio_manager_new(NULL);

    g_assert_cmpint(lc_audio_manager_get_sync_timeout_ms(mgr), ==, 30000);

    g_object_unref(mgr);
}

/**
 * test_set_sync_timeout_rejects_nonpositive:
 *
 * The setter guards against timeout_ms <= 0 (which would make the
 * deadline fire immediately or never).  An invalid value must leave
 * the previous value intact.
 */
static void
test_set_sync_timeout_rejects_nonpositive(void)
{
    LcAudioManager *mgr = lc_audio_manager_new(NULL);

    lc_audio_manager_set_sync_timeout_ms(mgr, 5000);
    g_assert_cmpint(lc_audio_manager_get_sync_timeout_ms(mgr), ==, 5000);

    /* Both rejected by g_return_if_fail; each emits one CRITICAL. */
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_CRITICAL, "*timeout_ms > 0*");
    lc_audio_manager_set_sync_timeout_ms(mgr, 0);
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_CRITICAL, "*timeout_ms > 0*");
    lc_audio_manager_set_sync_timeout_ms(mgr, -100);
    g_test_assert_expected_messages();

    /* Value unchanged after the rejected sets. */
    g_assert_cmpint(lc_audio_manager_get_sync_timeout_ms(mgr), ==, 5000);

    g_object_unref(mgr);
}

/**
 * test_synthesize_sync_fast_provider_succeeds:
 *
 * A provider that answers immediately must return its audio and must
 * NOT be tripped by the deadline machinery — proving the timeout path
 * is inert on the happy path.  Uses a tiny deadline (50 ms) to make
 * the point: the provider still wins the race because it completes
 * synchronously.
 */
static void
test_synthesize_sync_fast_provider_succeeds(void)
{
    LcAudioManager *mgr;
    LcAudioConfig  *cfg;
    LcTtsProvider  *stub;
    GBytes         *audio;
    GError         *error = NULL;
    gchar          *mime = NULL;

    cfg = lc_audio_config_new(0, NULL, 1, "test-fast", NULL, NULL, NULL);
    mgr = lc_audio_manager_new(cfg);
    lc_audio_config_free(cfg);

    lc_audio_manager_set_sync_timeout_ms(mgr, 50);

    stub = LC_TTS_PROVIDER(g_object_new(TEST_TYPE_FAST_TTS, NULL));
    lc_audio_manager_register_tts(mgr, stub);
    g_object_unref(stub);

    /* A successful synth runs the synthesised WAV through the Opus
     * compressor.  The stub emits a real WAV (see make_silent_wav), so
     * where ffmpeg exists the compression genuinely succeeds and no
     * warning is logged.  When ffmpeg is absent the manager logs a
     * warning and falls back to raw WAV — assert that fallback
     * explicitly so this test passes either way. */
    {
        gchar *ff = g_find_program_in_path("ffmpeg");
        gboolean have_ffmpeg = (ff != NULL);
        g_free(ff);

        if (!have_ffmpeg)
            g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                                  "*compression failed*");

        audio = lc_audio_manager_synthesize_sync(mgr, "hello",
                                                 NULL, NULL, NULL, NULL,
                                                 &mime, &error);

        if (!have_ffmpeg)
            g_test_assert_expected_messages();
    }

    g_assert_no_error(error);
    g_assert_nonnull(audio);
    g_assert_cmpuint(g_bytes_get_size(audio), >, 0);

    g_bytes_unref(audio);
    g_free(mime);
    g_object_unref(mgr);
}

/**
 * test_synthesize_sync_provider_error_passthrough:
 *
 * A NON-cancellation provider error must propagate verbatim and must
 * NOT be relabelled as "timed out" — only an actual deadline-driven
 * G_IO_ERROR_CANCELLED becomes the timeout message.  This guards the
 * error-mapping branch in synthesize_sync.
 */
static void
test_synthesize_sync_provider_error_passthrough(void)
{
    LcAudioManager *mgr;
    LcAudioConfig  *cfg;
    TestFastTts    *fast;
    LcTtsProvider  *stub;
    GBytes         *audio;
    GError         *error = NULL;
    gchar          *mime = NULL;

    cfg = lc_audio_config_new(0, NULL, 1, "test-fast", NULL, NULL, NULL);
    mgr = lc_audio_manager_new(cfg);
    lc_audio_config_free(cfg);

    lc_audio_manager_set_sync_timeout_ms(mgr, 5000);

    fast = TEST_FAST_TTS(g_object_new(TEST_TYPE_FAST_TTS, NULL));
    fast->fail = TRUE;
    stub = LC_TTS_PROVIDER(fast);
    lc_audio_manager_register_tts(mgr, stub);
    g_object_unref(stub);

    audio = lc_audio_manager_synthesize_sync(mgr, "hello",
                                             NULL, NULL, NULL, NULL,
                                             &mime, &error);

    g_assert_null(audio);
    g_assert_nonnull(error);
    g_assert_true(g_error_matches(error, LC_ERROR, LC_ERROR_TTS_FAILED));
    /* The provider's own message, NOT the timeout message. */
    g_assert_nonnull(strstr(error->message, "boom"));
    g_assert_null(strstr(error->message, "timed out"));

    g_clear_error(&error);
    g_free(mime);
    g_object_unref(mgr);
}

/**
 * test_transcribe_sync_returns_within_deadline:
 *
 * The STT path shares the same deadline machinery.  A hung STT
 * provider must cause transcribe_sync to bail out within the deadline
 * with LC_ERROR_STT_FAILED "timed out", not hang forever.
 */
static void
test_transcribe_sync_returns_within_deadline(void)
{
    LcAudioManager *mgr;
    LcAudioConfig  *cfg;
    LcSttProvider  *stub;
    GBytes         *audio_in;
    gchar          *text;
    GError         *error = NULL;
    gint64          t_start;
    gint64          elapsed_ms;
    const guint8    pcm[] = { 0, 0, 0, 0 };

    cfg = lc_audio_config_new(1, "test-hung-stt", 0, NULL, NULL, NULL, NULL);
    mgr = lc_audio_manager_new(cfg);
    lc_audio_config_free(cfg);

    lc_audio_manager_set_sync_timeout_ms(mgr, 200);

    stub = LC_STT_PROVIDER(g_object_new(TEST_TYPE_HUNG_STT, NULL));
    lc_audio_manager_register_stt(mgr, stub);
    g_object_unref(stub);

    audio_in = g_bytes_new(pcm, sizeof pcm);
    t_start = g_get_monotonic_time();

    text = lc_audio_manager_transcribe_sync(mgr, audio_in, "audio/wav",
                                            NULL, NULL, NULL, NULL,
                                            &error);

    elapsed_ms = (g_get_monotonic_time() - t_start) / 1000;

    g_assert_null(text);
    g_assert_nonnull(error);
    g_assert_true(g_error_matches(error, LC_ERROR, LC_ERROR_STT_FAILED));
    g_assert_nonnull(strstr(error->message, "timed out"));
    g_assert_cmpint(elapsed_ms, <, 1500);
    g_assert_cmpint(elapsed_ms, >=, 150);

    g_clear_error(&error);
    g_bytes_unref(audio_in);
    g_object_unref(mgr);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/tts-timeout/default",
                    test_set_sync_timeout_default);
    g_test_add_func("/tts-timeout/rejects-nonpositive",
                    test_set_sync_timeout_rejects_nonpositive);
    g_test_add_func("/tts-timeout/sync-returns-within-deadline",
                    test_synthesize_sync_returns_within_deadline);
    g_test_add_func("/tts-timeout/fast-provider-succeeds",
                    test_synthesize_sync_fast_provider_succeeds);
    g_test_add_func("/tts-timeout/provider-error-passthrough",
                    test_synthesize_sync_provider_error_passthrough);
    g_test_add_func("/tts-timeout/transcribe-returns-within-deadline",
                    test_transcribe_sync_returns_within_deadline);

    return g_test_run();
}
