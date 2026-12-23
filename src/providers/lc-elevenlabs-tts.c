/*
 * lc-elevenlabs-tts.c - ElevenLabs TTS provider
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "util/lc-http.h"
#include <libsoup/soup.h>
#include <json-glib/json-glib.h>

static void lc_elevenlabs_tts_tts_iface_init(LcTtsProviderInterface *iface);

struct _LcElevenlabsTts {
    GObject  parent_instance;
    gchar   *api_key_env;       /* default "ELEVENLABS_API_KEY" */
    gchar   *default_voice_id;  /* default voice ID */
    gchar   *model_id;          /* default "eleven_monolingual_v1" */
};

G_DEFINE_FINAL_TYPE_WITH_CODE(LcElevenlabsTts, lc_elevenlabs_tts,
    G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_TTS_PROVIDER,
                          lc_elevenlabs_tts_tts_iface_init))

static void
lc_elevenlabs_tts_finalize(GObject *object)
{
    LcElevenlabsTts *self = LC_ELEVENLABS_TTS(object);

    g_free(self->api_key_env);
    g_free(self->default_voice_id);
    g_free(self->model_id);

    G_OBJECT_CLASS(lc_elevenlabs_tts_parent_class)->finalize(object);
}

static void
lc_elevenlabs_tts_class_init(LcElevenlabsTtsClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->finalize = lc_elevenlabs_tts_finalize;
}

static void
lc_elevenlabs_tts_init(LcElevenlabsTts *self)
{
    self->api_key_env = g_strdup("ELEVENLABS_API_KEY");
    self->default_voice_id = g_strdup("21m00Tcm4TlvDq8ikWAM"); /* Rachel */
    self->model_id = g_strdup("eleven_monolingual_v1");
}

LcElevenlabsTts *
lc_elevenlabs_tts_new(const gchar *api_key_env,
                      const gchar *default_voice_id,
                      const gchar *model_id)
{
    LcElevenlabsTts *self;

    self = g_object_new(LC_TYPE_ELEVENLABS_TTS, NULL);

    if (api_key_env != NULL) {
        g_free(self->api_key_env);
        self->api_key_env = g_strdup(api_key_env);
    }
    if (default_voice_id != NULL) {
        g_free(self->default_voice_id);
        self->default_voice_id = g_strdup(default_voice_id);
    }
    if (model_id != NULL) {
        g_free(self->model_id);
        self->model_id = g_strdup(model_id);
    }

    return self;
}

/* ================================================================= */
/* LcTtsProvider interface                                            */
/* ================================================================= */

static const gchar *
elevenlabs_get_name(LcTtsProvider *self)
{
    (void)self;
    return "elevenlabs";
}

static const gchar * const *
elevenlabs_get_supported_voices(LcTtsProvider *self)
{
    (void)self;
    return NULL; /* voice list is dynamic via API */
}

static const gchar *
elevenlabs_get_output_mime_type(LcTtsProvider *self)
{
    (void)self;
    return "audio/mpeg";
}

static void
on_tts_send_complete(GObject *source, GAsyncResult *result, gpointer user_data)
{
    GTask         *task = G_TASK(user_data);
    SoupSession   *session = SOUP_SESSION(source);
    GInputStream  *stream;
    GError        *error = NULL;
    GOutputStream *mem;
    gssize         written;
    gpointer       data;
    gsize           len;
    GBytes        *audio;

    stream = lc_http_send_ok_finish(session, result, &error);
    if (stream == NULL) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_TTS_FAILED,
                                "ElevenLabs HTTP request failed: %s",
                                error->message);
        g_error_free(error);
        g_object_unref(task);
        return;
    }

    /* Read full response body */
    mem = g_memory_output_stream_new_resizable();
    written = g_output_stream_splice(mem, stream,
                                     G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE |
                                     G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET,
                                     NULL, &error);
    g_object_unref(stream);

    if (written < 0) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_TTS_FAILED,
                                "Failed to read ElevenLabs response: %s",
                                error->message);
        g_error_free(error);
        g_object_unref(mem);
        g_object_unref(task);
        return;
    }

    len = g_memory_output_stream_get_data_size(G_MEMORY_OUTPUT_STREAM(mem));
    data = g_memory_output_stream_steal_data(G_MEMORY_OUTPUT_STREAM(mem));
    g_object_unref(mem);

    if (len == 0) {
        g_free(data);
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_TTS_FAILED,
                                "ElevenLabs returned empty response");
        g_object_unref(task);
        return;
    }

    audio = g_bytes_new_take(data, len);
    g_task_return_pointer(task, audio, (GDestroyNotify)g_bytes_unref);
    g_object_unref(task);
}

static void
elevenlabs_synthesize_async(LcTtsProvider       *provider,
                            const gchar         *text,
                            const gchar         *voice,
                            GHashTable          *options,
                            GCancellable        *cancellable,
                            GAsyncReadyCallback  callback,
                            gpointer             user_data)
{
    LcElevenlabsTts *self = LC_ELEVENLABS_TTS(provider);
    GTask           *task;
    SoupSession     *session;
    SoupMessage     *msg;
    const gchar     *api_key;
    const gchar     *voice_id;
    g_autofree gchar *url = NULL;
    g_autofree gchar *auth = NULL;
    JsonBuilder     *builder;
    JsonGenerator   *gen;
    JsonNode        *root;
    g_autofree gchar *body = NULL;
    gsize             body_len;
    GBytes           *body_bytes;

    (void)options;

    task = g_task_new(self, cancellable, callback, user_data);

    api_key = g_getenv(self->api_key_env);
    if (api_key == NULL || *api_key == '\0') {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_TTS_FAILED,
                                "ElevenLabs: API key env '%s' not set",
                                self->api_key_env);
        g_object_unref(task);
        return;
    }

    /* Use provided voice or default */
    voice_id = (voice != NULL) ? voice : self->default_voice_id;
    url = g_strdup_printf(
        "https://api.elevenlabs.io/v1/text-to-speech/%s", voice_id);

    /* Build JSON body */
    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "text");
    json_builder_add_string_value(builder, text);
    json_builder_set_member_name(builder, "model_id");
    json_builder_add_string_value(builder, self->model_id);
    json_builder_end_object(builder);

    gen = json_generator_new();
    root = json_builder_get_root(builder);
    json_generator_set_root(gen, root);
    body = json_generator_to_data(gen, &body_len);
    json_node_free(root);
    g_object_unref(gen);
    g_object_unref(builder);

    /* Build HTTP request */
    /* Carries xi-api-key: never redirected. */
    msg = lc_http_message_new("POST", url, LC_HTTP_CARRIES_CREDENTIALS);
    auth = g_strdup_printf("xi-api-key: %s", api_key);

    soup_message_headers_replace(
        soup_message_get_request_headers(msg),
        "xi-api-key", api_key);
    soup_message_headers_replace(
        soup_message_get_request_headers(msg),
        "Content-Type", "application/json");

    body_bytes = g_bytes_new(body, body_len);
    soup_message_set_request_body_from_bytes(msg, "application/json",
                                             body_bytes);
    g_bytes_unref(body_bytes);

    /* Defensive HTTP timeouts so an unreachable elevenlabs endpoint
     * errors out on its own; LcAudioManager wraps this in a sync
     * deadline as well. */
    session = soup_session_new();
    soup_session_set_timeout(session, 30);
    soup_session_set_idle_timeout(session, 30);
    soup_session_send_async(session, msg, G_PRIORITY_DEFAULT,
                            cancellable, on_tts_send_complete, task);
    g_object_unref(msg);
    g_object_unref(session);
}

static GBytes *
elevenlabs_synthesize_finish(LcTtsProvider  *self,
                             GAsyncResult   *result,
                             GError        **error)
{
    (void)self;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
lc_elevenlabs_tts_tts_iface_init(LcTtsProviderInterface *iface)
{
    iface->get_name             = elevenlabs_get_name;
    iface->get_supported_voices = elevenlabs_get_supported_voices;
    iface->get_output_mime_type = elevenlabs_get_output_mime_type;
    iface->synthesize_async     = elevenlabs_synthesize_async;
    iface->synthesize_finish    = elevenlabs_synthesize_finish;
}
