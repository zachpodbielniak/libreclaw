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

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/tts-timeout/default",
                    test_set_sync_timeout_default);
    g_test_add_func("/tts-timeout/sync-returns-within-deadline",
                    test_synthesize_sync_returns_within_deadline);

    return g_test_run();
}
