/*
 * lc-audio-manager.c - Audio pipeline manager for STT/TTS
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "core/lc-audio-manager-private.h"
#include "util/lc-text-transform.h"
#include "util/lc-audio-compress.h"

struct _LcAudioManager {
    GObject       parent_instance;
    LcAudioConfig *config;          /* owned */
    GHashTable    *stt_providers;   /* name(string) -> LcSttProvider */
    GHashTable    *tts_providers;   /* name(string) -> LcTtsProvider */
    GPtrArray     *audio_filters;   /* LcAudioFilter *, sorted by prio */

    /* Lazily-loaded pronunciation dictionary, sourced from
     * tts_options["pronunciation_file"]. NULL until first TTS call;
     * once loaded (or load attempted) `pron_load_attempted` is set so
     * we don't reattempt every synth on a broken path. */
    GHashTable    *pron_dict;
    gboolean       pron_load_attempted;
    GMutex         pron_lock;        /* guards the two above while loading */

    /* Deadline for the synchronous transcribe/synthesize calls.  Without
     * this, an unreachable provider hangs the response thread inside the
     * nested-mainloop iterate (see lc_audio_manager_synthesize_sync). */
    gint           sync_timeout_ms;
};

#define LC_AUDIO_MANAGER_DEFAULT_SYNC_TIMEOUT_MS  30000

G_DEFINE_FINAL_TYPE(LcAudioManager, lc_audio_manager, G_TYPE_OBJECT)

static void
lc_audio_manager_finalize(GObject *object)
{
    LcAudioManager *self = LC_AUDIO_MANAGER(object);

    lc_audio_config_free(self->config);
    g_hash_table_unref(self->stt_providers);
    g_hash_table_unref(self->tts_providers);
    g_ptr_array_unref(self->audio_filters);
    if (self->pron_dict != NULL)
        g_hash_table_unref(self->pron_dict);
    g_mutex_clear(&self->pron_lock);

    G_OBJECT_CLASS(lc_audio_manager_parent_class)->finalize(object);
}

static void
lc_audio_manager_class_init(LcAudioManagerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->finalize = lc_audio_manager_finalize;
}

static void
lc_audio_manager_init(LcAudioManager *self)
{
    self->stt_providers = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                 g_free, g_object_unref);
    self->tts_providers = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                 g_free, g_object_unref);
    self->audio_filters = g_ptr_array_new_with_free_func(g_object_unref);
    self->sync_timeout_ms = LC_AUDIO_MANAGER_DEFAULT_SYNC_TIMEOUT_MS;
    g_mutex_init(&self->pron_lock);
}

void
lc_audio_manager_set_sync_timeout_ms(LcAudioManager *self,
                                     gint            timeout_ms)
{
    g_return_if_fail(LC_IS_AUDIO_MANAGER(self));
    g_return_if_fail(timeout_ms > 0);
    self->sync_timeout_ms = timeout_ms;
}

gint
lc_audio_manager_get_sync_timeout_ms(LcAudioManager *self)
{
    g_return_val_if_fail(LC_IS_AUDIO_MANAGER(self),
                         LC_AUDIO_MANAGER_DEFAULT_SYNC_TIMEOUT_MS);
    return self->sync_timeout_ms;
}

static gboolean
cancel_on_sync_timeout(gpointer user_data)
{
    GCancellable *cancellable = user_data;
    g_cancellable_cancel(cancellable);
    return G_SOURCE_REMOVE;
}

LcAudioManager *
lc_audio_manager_new(const LcAudioConfig *config)
{
    LcAudioManager *self;

    self = g_object_new(LC_TYPE_AUDIO_MANAGER, NULL);
    self->config = lc_audio_config_copy(config);

    return self;
}

/* ---- Provider registration ---- */

void
lc_audio_manager_register_stt(LcAudioManager *self,
                               LcSttProvider  *provider)
{
    const gchar *name;

    g_return_if_fail(LC_IS_AUDIO_MANAGER(self));
    g_return_if_fail(LC_IS_STT_PROVIDER(provider));

    name = lc_stt_provider_get_name(provider);
    g_return_if_fail(name != NULL);

    g_info("Audio: registered STT provider '%s'", name);
    g_hash_table_insert(self->stt_providers,
                        g_strdup(name),
                        g_object_ref(provider));
}

void
lc_audio_manager_register_tts(LcAudioManager *self,
                               LcTtsProvider  *provider)
{
    const gchar *name;

    g_return_if_fail(LC_IS_AUDIO_MANAGER(self));
    g_return_if_fail(LC_IS_TTS_PROVIDER(provider));

    name = lc_tts_provider_get_name(provider);
    g_return_if_fail(name != NULL);

    g_info("Audio: registered TTS provider '%s'", name);
    g_hash_table_insert(self->tts_providers,
                        g_strdup(name),
                        g_object_ref(provider));
}

/* ---- Provider lookup ---- */

LcSttProvider *
lc_audio_manager_get_stt(LcAudioManager *self,
                          const gchar    *name)
{
    g_return_val_if_fail(LC_IS_AUDIO_MANAGER(self), NULL);
    g_return_val_if_fail(name != NULL, NULL);

    return g_hash_table_lookup(self->stt_providers, name);
}

LcTtsProvider *
lc_audio_manager_get_tts(LcAudioManager *self,
                          const gchar    *name)
{
    g_return_val_if_fail(LC_IS_AUDIO_MANAGER(self), NULL);
    g_return_val_if_fail(name != NULL, NULL);

    return g_hash_table_lookup(self->tts_providers, name);
}

LcSttProvider *
lc_audio_manager_get_default_stt(LcAudioManager *self)
{
    const gchar *name;

    g_return_val_if_fail(LC_IS_AUDIO_MANAGER(self), NULL);

    if (self->config == NULL)
        return NULL;

    name = lc_audio_config_get_stt_provider_name(self->config);
    if (name == NULL)
        return NULL;

    return lc_audio_manager_get_stt(self, name);
}

LcTtsProvider *
lc_audio_manager_get_default_tts(LcAudioManager *self)
{
    const gchar *name;

    g_return_val_if_fail(LC_IS_AUDIO_MANAGER(self), NULL);

    if (self->config == NULL)
        return NULL;

    name = lc_audio_config_get_tts_provider_name(self->config);
    if (name == NULL)
        return NULL;

    return lc_audio_manager_get_tts(self, name);
}

/* ---- Audio filter chain ---- */

static gint
filter_compare_priority(gconstpointer a, gconstpointer b)
{
    LcAudioFilter *fa = *(LcAudioFilter * const *)a;
    LcAudioFilter *fb = *(LcAudioFilter * const *)b;

    return lc_audio_filter_get_priority(fa)
         - lc_audio_filter_get_priority(fb);
}

void
lc_audio_manager_add_filter(LcAudioManager *self,
                             LcAudioFilter  *filter)
{
    g_return_if_fail(LC_IS_AUDIO_MANAGER(self));
    g_return_if_fail(LC_IS_AUDIO_FILTER(filter));

    g_ptr_array_add(self->audio_filters, g_object_ref(filter));
    g_ptr_array_sort(self->audio_filters, filter_compare_priority);
}

/* Lazily loads the pronunciation dictionary on first use. The path
 * lives in tts_options["pronunciation_file"] — leaving it unset means
 * no pronunciation overrides. Failures are logged once and not
 * retried so a broken path doesn't spam the log on every synth.
 *
 * Synthesis runs on worker threads (VENTURE #285), two at once when two
 * rooms are answered together, so the load happens under pron_lock.
 * The table is never changed once loaded, so reading it afterwards
 * needs no lock. */
static GHashTable *
audio_manager_get_pronunciation(LcAudioManager *self)
{
    GHashTable *opts;
    GHashTable *dict;
    const gchar *path;

    g_mutex_lock(&self->pron_lock);

    if (self->pron_dict != NULL || self->pron_load_attempted) {
        dict = self->pron_dict;
        g_mutex_unlock(&self->pron_lock);
        return dict;
    }

    self->pron_load_attempted = TRUE;

    opts = (self->config != NULL)
        ? lc_audio_config_get_tts_options(self->config)
        : NULL;
    path = (opts != NULL) ? g_hash_table_lookup(opts, "pronunciation_file")
                          : NULL;

    if (path != NULL && *path != '\0') {
        GError *err = NULL;
        self->pron_dict = lc_text_load_pronunciation_file(path, &err);
        if (self->pron_dict == NULL) {
            g_warning("Audio: failed to load pronunciation dict '%s': %s",
                      path, err ? err->message : "(unknown)");
            g_clear_error(&err);
        } else {
            g_info("Audio: loaded %u pronunciation entries from '%s'",
                   g_hash_table_size(self->pron_dict), path);
        }
    }

    dict = self->pron_dict;
    g_mutex_unlock(&self->pron_lock);
    return dict;
}

/* ---- Synchronous helpers using nested GMainContext ---- */

typedef struct {
    gchar  *text;
    GBytes *bytes;
    GError *error;
    gboolean done;
} SyncResult;

static void
transcribe_cb(GObject *source, GAsyncResult *result, gpointer user_data)
{
    SyncResult *sr = user_data;
    sr->text = lc_stt_provider_transcribe_finish(
        LC_STT_PROVIDER(source), result, &sr->error);
    sr->done = TRUE;
}

static void
synthesize_cb(GObject *source, GAsyncResult *result, gpointer user_data)
{
    SyncResult *sr = user_data;
    sr->bytes = lc_tts_provider_synthesize_finish(
        LC_TTS_PROVIDER(source), result, &sr->error);
    sr->done = TRUE;
}

/* ---- High-level operations ---- */

/* On the worker's own context: the provider hears of it where it was
 * started, as of the time limit. */
static gboolean
cancel_on_cancelled(
    GCancellable *cancellable,
    gpointer      user_data
){
    (void)cancellable;

    g_cancellable_cancel(G_CANCELLABLE(user_data));
    return G_SOURCE_REMOVE;
}

gchar *
lc_audio_manager_transcribe_sync(LcAudioManager  *self,
                                 GBytes          *audio_data,
                                 const gchar     *mime_type,
                                 const gchar     *channel_id,
                                 const gchar     *room_id,
                                 const gchar     *sender_id,
                                 const gchar     *stt_override,
                                 GError         **error)
{
    return lc_audio_manager_transcribe_cancellable(
        self, audio_data, mime_type, channel_id, room_id, sender_id,
        stt_override, NULL, error);
}

gchar *
lc_audio_manager_transcribe_cancellable(LcAudioManager  *self,
                                        GBytes          *audio_data,
                                        const gchar     *mime_type,
                                        const gchar     *channel_id,
                                        const gchar     *room_id,
                                        const gchar     *sender_id,
                                        const gchar     *stt_override,
                                        GCancellable    *stop,
                                        GError         **error)
{
    LcSttProvider *provider;
    GBytes        *filtered_audio;
    gchar         *text;
    gchar         *filtered_text;
    SyncResult     sr = { NULL, NULL, NULL, FALSE };
    guint          i;
    GMainContext  *ctx;

    g_return_val_if_fail(LC_IS_AUDIO_MANAGER(self), NULL);
    g_return_val_if_fail(audio_data != NULL, NULL);

    /* Resolve provider */
    if (stt_override != NULL)
        provider = lc_audio_manager_get_stt(self, stt_override);
    else
        provider = lc_audio_manager_get_default_stt(self);

    if (provider == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_STT_FAILED,
                    "No STT provider available (requested: %s)",
                    stt_override != NULL ? stt_override : "(default)");
        return NULL;
    }

    /* Run before_transcribe filter chain */
    filtered_audio = g_bytes_ref(audio_data);
    for (i = 0; i < self->audio_filters->len; i++) {
        LcAudioFilter *f = g_ptr_array_index(self->audio_filters, i);
        GBytes *next = lc_audio_filter_before_transcribe(
            f, filtered_audio, mime_type, channel_id, room_id, sender_id);
        g_bytes_unref(filtered_audio);
        if (next == NULL) {
            g_info("Audio: before_transcribe filter blocked STT");
            return NULL;
        }
        filtered_audio = next;
    }

    /* Transcribe using a nested GMainContext.  A deadline driven by a
     * GCancellable bounds the wait: when the timeout fires we cancel the
     * in-flight async, which causes the provider to invoke the callback
     * with G_IO_ERROR_CANCELLED.  Both lc-whisper-cpp and lc-whisper-cli
     * honor the cancellable via soup_session_send_async / g_subprocess. */
    {
        g_autoptr(GCancellable) cancellable = g_cancellable_new();
        GSource *timeout_src;
        GSource *stop_src = NULL;

        ctx = g_main_context_new();
        g_main_context_push_thread_default(ctx);

        timeout_src = g_timeout_source_new(self->sync_timeout_ms);
        g_source_set_callback(timeout_src,
                              cancel_on_sync_timeout,
                              cancellable, NULL);
        g_source_attach(timeout_src, ctx);

        if (stop != NULL) {
            stop_src = g_cancellable_source_new(stop);
            g_source_set_callback(stop_src,
                                  G_SOURCE_FUNC(cancel_on_cancelled),
                                  cancellable, NULL);
            g_source_attach(stop_src, ctx);
        }

        lc_stt_provider_transcribe_async(
            provider, filtered_audio, mime_type,
            lc_audio_config_get_stt_options(self->config),
            cancellable, transcribe_cb, &sr);

        while (!sr.done)
            g_main_context_iteration(ctx, TRUE);

        g_source_destroy(timeout_src);
        g_source_unref(timeout_src);
        if (stop_src != NULL) {
            g_source_destroy(stop_src);
            g_source_unref(stop_src);
        }

        g_main_context_pop_thread_default(ctx);
        g_main_context_unref(ctx);
    }
    g_bytes_unref(filtered_audio);

    if (sr.error != NULL) {
        if (g_error_matches(sr.error, G_IO_ERROR,
                            G_IO_ERROR_CANCELLED)) {
            g_clear_error(&sr.error);
            if (stop != NULL && g_cancellable_is_cancelled(stop))
                g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                    "the transcription was stopped");
            else
                g_set_error(error, LC_ERROR, LC_ERROR_STT_FAILED,
                            "STT transcription timed out after %d ms",
                            self->sync_timeout_ms);
        } else {
            g_propagate_error(error, sr.error);
        }
        return NULL;
    }

    text = sr.text;

    /* Run after_transcribe filter chain */
    for (i = 0; i < self->audio_filters->len; i++) {
        LcAudioFilter *f = g_ptr_array_index(self->audio_filters, i);
        filtered_text = lc_audio_filter_after_transcribe(
            f, text, channel_id, room_id, sender_id);
        g_free(text);
        if (filtered_text == NULL) {
            g_info("Audio: after_transcribe filter blocked text");
            return NULL;
        }
        text = filtered_text;
    }

    return text;
}

GBytes *
lc_audio_manager_synthesize_sync(LcAudioManager  *self,
                                 const gchar     *text,
                                 const gchar     *channel_id,
                                 const gchar     *room_id,
                                 const gchar     *tts_override,
                                 const gchar     *voice_override,
                                 gchar          **out_mime_type,
                                 GError         **error)
{
    LcTtsProvider *provider;
    const gchar   *voice;
    const gchar   *mime_type;
    gchar         *filtered_text;
    GBytes        *audio;
    GBytes        *filtered_audio;
    SyncResult     sr = { NULL, NULL, NULL, FALSE };
    guint          i;
    GMainContext  *ctx;

    g_return_val_if_fail(LC_IS_AUDIO_MANAGER(self), NULL);
    g_return_val_if_fail(text != NULL, NULL);

    /* Resolve provider */
    if (tts_override != NULL)
        provider = lc_audio_manager_get_tts(self, tts_override);
    else
        provider = lc_audio_manager_get_default_tts(self);

    if (provider == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_TTS_FAILED,
                    "No TTS provider available (requested: %s)",
                    tts_override != NULL ? tts_override : "(default)");
        return NULL;
    }

    /* Resolve voice */
    voice = voice_override;
    if (voice == NULL && self->config != NULL)
        voice = lc_audio_config_get_tts_voice(self->config);

    mime_type = lc_tts_provider_get_output_mime_type(provider);

    /* TTS-only text fork. Applied in order:
     *   1. Strip emojis — Chatterbox phonemizes them into garbage.
     *   2. Replace URLs with "link in message".
     *   3. Spell filesystem paths ("~/.foo/bar.txt" → "home slash dot
     *      foo slash bar dot txt") so they're read as words.
     *   4. Drop leading "@" on mentions so "@alice" speaks as "alice".
     *   5. Apply the operator's pronunciation dictionary.
     *   6. Rewrite HOHHHH-style hype howls. */
    {
        GHashTable       *pron     = audio_manager_get_pronunciation(self);
        g_autofree gchar *no_emoji = lc_text_strip_emojis(text);
        const gchar      *src1 = no_emoji != NULL ? no_emoji : text;
        g_autofree gchar *no_url   = lc_text_strip_urls(src1, NULL);
        const gchar      *src2 = no_url != NULL ? no_url : src1;
        g_autofree gchar *paths_said = lc_text_speak_paths(src2);
        const gchar      *src3 = paths_said != NULL ? paths_said : src2;
        g_autofree gchar *demented = lc_text_strip_mention_markers(src3);
        const gchar      *src4 = demented != NULL ? demented : src3;
        g_autofree gchar *pronounced =
            lc_text_apply_pronunciation(src4, pron);
        const gchar      *src5 = pronounced != NULL ? pronounced : src4;
        filtered_text = lc_text_rewrite_hype_howls(src5);
        if (filtered_text == NULL)
            filtered_text = g_strdup(src5);
    }

    /* Run before_synthesize filter chain */
    for (i = 0; i < self->audio_filters->len; i++) {
        LcAudioFilter *f = g_ptr_array_index(self->audio_filters, i);
        gchar *next = lc_audio_filter_before_synthesize(
            f, filtered_text, voice, channel_id, room_id);
        g_free(filtered_text);
        if (next == NULL) {
            g_info("Audio: before_synthesize filter blocked TTS");
            return NULL;
        }
        filtered_text = next;
    }

    /* Synthesize using a nested GMainContext.  A deadline driven by a
     * GCancellable bounds the wait: when the timeout fires we cancel the
     * in-flight async, which causes the provider to invoke the callback
     * with G_IO_ERROR_CANCELLED.  This is the load-bearing fix for the
     * silent-stall bug: before, an unreachable TTS server (e.g. server
     * power-cycle) hung the response thread forever inside
     * g_main_context_iteration. */
    {
        g_autoptr(GCancellable) cancellable = g_cancellable_new();
        GSource *timeout_src;

        ctx = g_main_context_new();
        g_main_context_push_thread_default(ctx);

        timeout_src = g_timeout_source_new(self->sync_timeout_ms);
        g_source_set_callback(timeout_src,
                              cancel_on_sync_timeout,
                              cancellable, NULL);
        g_source_attach(timeout_src, ctx);

        /* Per-call options: the configured provider options plus the room we
         * are speaking into.  The room is what lets a self-hosted synthesiser
         * choose a per-room voice; without it every room sounds identical no
         * matter how the server is configured.  A shallow copy is taken so the
         * config's own table is never mutated -- it is shared across calls and
         * outlives this one.
         *
         * The table must outlive the async call, so it is freed only after the
         * wait loop below, not at the end of a narrower scope. */
        {
            /* lc_audio_config_get_tts_options() is a g_return_val_if_fail()
             * on a NULL config, which GTest promotes to a fatal CRITICAL --
             * and a manager built with lc_audio_manager_new(NULL) is legal
             * and reachable.  Ask only when there is something to ask. */
            GHashTable *base = (self->config != NULL)
                ? lc_audio_config_get_tts_options(self->config)
                : NULL;
            GHashTable *call_options =
                g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

            if (base != NULL) {
                GHashTableIter iter;
                gpointer        k, v;

                g_hash_table_iter_init(&iter, base);
                while (g_hash_table_iter_next(&iter, &k, &v))
                    g_hash_table_insert(call_options,
                                        g_strdup((const gchar *)k),
                                        g_strdup((const gchar *)v));
            }

            if (room_id != NULL && room_id[0] != '\0')
                g_hash_table_insert(call_options,
                                    g_strdup("room_id"),
                                    g_strdup(room_id));

            lc_tts_provider_synthesize_async(
                provider, filtered_text, voice, call_options,
                cancellable, synthesize_cb, &sr);

            while (!sr.done)
                g_main_context_iteration(ctx, TRUE);

            g_hash_table_unref(call_options);
        }

        g_source_destroy(timeout_src);
        g_source_unref(timeout_src);

        g_main_context_pop_thread_default(ctx);
        g_main_context_unref(ctx);
    }
    g_free(filtered_text);

    if (sr.error != NULL) {
        if (g_error_matches(sr.error, G_IO_ERROR,
                            G_IO_ERROR_CANCELLED)) {
            g_clear_error(&sr.error);
            g_set_error(error, LC_ERROR, LC_ERROR_TTS_FAILED,
                        "TTS synthesis timed out after %d ms",
                        self->sync_timeout_ms);
        } else {
            g_propagate_error(error, sr.error);
        }
        return NULL;
    }

    audio = sr.bytes;

    /* Run after_synthesize filter chain */
    for (i = 0; i < self->audio_filters->len; i++) {
        LcAudioFilter *f = g_ptr_array_index(self->audio_filters, i);
        filtered_audio = lc_audio_filter_after_synthesize(
            f, audio, mime_type, channel_id, room_id);
        g_bytes_unref(audio);
        if (filtered_audio == NULL) {
            g_info("Audio: after_synthesize filter blocked audio");
            return NULL;
        }
        audio = filtered_audio;
    }

    /* Compress WAV output to Opus/OGG to keep disk usage sane.
     * Chatterbox emits ~2.5 MB WAV per response; Opus at 24 kbps
     * brings that down to a few KB. */
    {
        GBytes *compressed;
        GError *comp_err = NULL;

        compressed = lc_audio_compress_to_opus(audio, &comp_err);
        if (compressed != NULL) {
            g_bytes_unref(audio);
            audio    = compressed;
            mime_type = "audio/ogg";
        } else {
            g_warning("Audio: compression failed (%s), using raw WAV",
                      comp_err ? comp_err->message : "unknown");
            g_clear_error(&comp_err);
        }
    }

    if (out_mime_type != NULL)
        *out_mime_type = g_strdup(mime_type);

    return audio;
}

/* ---- Query state ---- */

gboolean
lc_audio_manager_is_stt_enabled(LcAudioManager *self)
{
    g_return_val_if_fail(LC_IS_AUDIO_MANAGER(self), FALSE);

    if (self->config == NULL)
        return FALSE;

    return lc_audio_config_get_stt_enabled(self->config) == 1;
}

gboolean
lc_audio_manager_is_tts_enabled(LcAudioManager *self)
{
    g_return_val_if_fail(LC_IS_AUDIO_MANAGER(self), FALSE);

    if (self->config == NULL)
        return FALSE;

    return lc_audio_config_get_tts_enabled(self->config) == 1;
}
