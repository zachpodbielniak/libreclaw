/*
 * lc-http-tts.c - Generic HTTP TTS provider
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * POSTs a JSON request to a configurable HTTP endpoint and returns
 * the raw audio response bytes. Compatible with any TTS daemon that
 * speaks HTTP (Qwen-TTS, Coqui, Bark, Piper, etc.).
 */

#include "libreclaw.h"
#include "util/lc-http.h"
#include <libsoup/soup.h>
#include <json-glib/json-glib.h>

static void lc_http_tts_tts_iface_init(LcTtsProviderInterface *iface);

/* ------------------------------------------------------------------ */
/* Private instance structure                                          */
/* ------------------------------------------------------------------ */

struct _LcHttpTts {
    GObject  parent_instance;
    gchar   *url;               /* HTTP endpoint (required) */
    gchar   *method;            /* HTTP method, default "POST" */
    gchar   *text_field;        /* JSON key for the text body, default "text" */
    gchar   *output_mime_type;  /* MIME type of returned audio, default "audio/wav" */
    gchar   *api_key_env;       /* env var for auth, nullable */
};

G_DEFINE_FINAL_TYPE_WITH_CODE(LcHttpTts, lc_http_tts,
    G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_TTS_PROVIDER,
                          lc_http_tts_tts_iface_init))

/* ------------------------------------------------------------------ */
/* GObject lifecycle                                                   */
/* ------------------------------------------------------------------ */

static void
lc_http_tts_finalize(GObject *object)
{
    LcHttpTts *self = LC_HTTP_TTS(object);

    g_free(self->url);
    g_free(self->method);
    g_free(self->text_field);
    g_free(self->output_mime_type);
    g_free(self->api_key_env);

    G_OBJECT_CLASS(lc_http_tts_parent_class)->finalize(object);
}

static void
lc_http_tts_class_init(LcHttpTtsClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->finalize = lc_http_tts_finalize;
}

static void
lc_http_tts_init(LcHttpTts *self)
{
    self->url              = NULL;
    self->method           = g_strdup("POST");
    self->text_field       = g_strdup("text");
    self->output_mime_type = g_strdup("audio/wav");
    self->api_key_env      = NULL;
}

/* ------------------------------------------------------------------ */
/* Public constructor                                                  */
/* ------------------------------------------------------------------ */

LcHttpTts *
lc_http_tts_new(const gchar *url,
                const gchar *method,
                const gchar *text_field,
                const gchar *output_mime_type,
                const gchar *api_key_env)
{
    LcHttpTts *self;

    g_return_val_if_fail(url != NULL, NULL);

    self = (LcHttpTts *)g_object_new(LC_TYPE_HTTP_TTS, NULL);

    self->url = g_strdup(url);

    if (method != NULL && method[0] != '\0') {
        g_free(self->method);
        self->method = g_strdup(method);
    }
    if (text_field != NULL && text_field[0] != '\0') {
        g_free(self->text_field);
        self->text_field = g_strdup(text_field);
    }
    if (output_mime_type != NULL && output_mime_type[0] != '\0') {
        g_free(self->output_mime_type);
        self->output_mime_type = g_strdup(output_mime_type);
    }
    if (api_key_env != NULL && api_key_env[0] != '\0') {
        g_free(self->api_key_env);
        self->api_key_env = g_strdup(api_key_env);
    }

    return self;
}

/* ================================================================= */
/* LcTtsProvider interface                                            */
/* ================================================================= */

static const gchar *
http_tts_get_name(LcTtsProvider *self)
{
    (void)self;
    return "http";
}

static const gchar * const *
http_tts_get_supported_voices(LcTtsProvider *self)
{
    (void)self;
    return NULL; /* voices are server-defined */
}

static const gchar *
http_tts_get_output_mime_type(LcTtsProvider *provider)
{
    LcHttpTts *self = LC_HTTP_TTS(provider);
    return self->output_mime_type;
}

/* ------------------------------------------------------------------ */
/* Async send callback                                                 */
/* ------------------------------------------------------------------ */

static void
on_http_tts_send_complete(GObject *source, GAsyncResult *result,
                          gpointer user_data)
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
                                "HTTP TTS request failed: %s",
                                error->message);
        g_error_free(error);
        g_object_unref(task);
        return;
    }

    /* Read full response body into memory */
    mem = g_memory_output_stream_new_resizable();
    written = g_output_stream_splice(mem, stream,
                                     G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE |
                                     G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET,
                                     NULL, &error);
    g_object_unref(stream);

    if (written < 0) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_TTS_FAILED,
                                "HTTP TTS: failed to read response: %s",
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
                                "HTTP TTS: server returned empty response");
        g_object_unref(task);
        return;
    }

    audio = g_bytes_new_take(data, len);
    g_task_return_pointer(task, audio, (GDestroyNotify)g_bytes_unref);
    g_object_unref(task);
}

/* ------------------------------------------------------------------ */
/* synthesize_async                                                    */
/* ------------------------------------------------------------------ */

static void
http_tts_synthesize_async(LcTtsProvider       *provider,
                          const gchar         *text,
                          const gchar         *voice,
                          GHashTable          *options,
                          GCancellable        *cancellable,
                          GAsyncReadyCallback  callback,
                          gpointer             user_data)
{
    LcHttpTts       *self = LC_HTTP_TTS(provider);
    GTask           *task;
    SoupSession     *session;
    SoupMessage     *msg;
    JsonBuilder     *builder;
    JsonGenerator   *gen;
    JsonNode        *root;
    g_autofree gchar *body = NULL;
    gsize             body_len;
    GBytes           *body_bytes;
    const gchar      *api_key = NULL;

    /* voice/room reach the server through the JSON body below, so that a
     * self-hosted synthesiser can pick a per-room voice.  Providers that do
     * not care simply ignore the extra members. */

    task = g_task_new(self, cancellable, callback, user_data);

    if (self->url == NULL) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_TTS_FAILED,
                                "HTTP TTS: no URL configured");
        g_object_unref(task);
        return;
    }

    /* Build JSON body: { "<text_field>": "<text>", ... }
     *
     * "room" and "voice" are added only when known.  Without the room a
     * self-hosted server cannot tell which channel it is speaking into, so
     * every room gets the same voice however the server is configured; the
     * caller passes it through @options under "room_id".  Both members are
     * optional and additive, so servers that ignore them are unaffected. */
    builder = json_builder_new();
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, self->text_field);
    json_builder_add_string_value(builder, text);

    if (options != NULL) {
        const gchar *room = g_hash_table_lookup(options, "room_id");

        if (room != NULL && room[0] != '\0') {
            json_builder_set_member_name(builder, "room");
            json_builder_add_string_value(builder, room);
        }
    }

    if (voice != NULL && voice[0] != '\0') {
        json_builder_set_member_name(builder, "voice");
        json_builder_add_string_value(builder, voice);
    }

    json_builder_end_object(builder);

    gen = json_generator_new();
    root = json_builder_get_root(builder);
    json_generator_set_root(gen, root);
    body = json_generator_to_data(gen, &body_len);
    json_node_free(root);
    g_object_unref(gen);
    g_object_unref(builder);

    /*
     * Optional Bearer token auth.  Resolved before the message exists,
     * because whether it carries one decides whether it may be
     * redirected -- and that has to be settled at construction.
     */
    if (self->api_key_env != NULL) {
        api_key = g_getenv(self->api_key_env);
        if (api_key == NULL || api_key[0] == '\0') {
            g_warning("HTTP TTS: api_key_env '%s' is set but empty",
                      self->api_key_env);
            api_key = NULL;
        }
    }

    /* Build HTTP request */
    msg = lc_http_message_new(self->method, self->url,
                              api_key != NULL
                                  ? LC_HTTP_CARRIES_CREDENTIALS
                                  : LC_HTTP_NO_CREDENTIALS);
    if (msg == NULL) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_TTS_FAILED,
                                "HTTP TTS: cannot build a %s request for "
                                "the configured URL", self->method);
        g_object_unref(task);
        return;
    }

    soup_message_headers_replace(
        soup_message_get_request_headers(msg),
        "Content-Type", "application/json");

    if (api_key != NULL) {
        g_autofree gchar *auth = g_strdup_printf("Bearer %s", api_key);

        soup_message_headers_replace(
            soup_message_get_request_headers(msg),
            "Authorization", auth);
    }

    body_bytes = g_bytes_new(body, body_len);
    soup_message_set_request_body_from_bytes(msg, "application/json",
                                             body_bytes);
    g_bytes_unref(body_bytes);

    /* Fire async request — session kept alive by GTask closure.
     * Set both connect/read timeouts so an unreachable server errors
     * out on its own rather than blocking forever.  LcAudioManager
     * also wraps this in a sync deadline (sync_timeout_ms); this is
     * defense-in-depth at the libsoup layer. */
    session = soup_session_new();
    soup_session_set_timeout(session, 30);
    soup_session_set_idle_timeout(session, 30);
    g_task_set_task_data(task, g_object_ref(session), g_object_unref);

    soup_session_send_async(session, msg, G_PRIORITY_DEFAULT,
                            cancellable, on_http_tts_send_complete, task);
    g_object_unref(msg);
    g_object_unref(session);
}

static GBytes *
http_tts_synthesize_finish(LcTtsProvider  *self,
                           GAsyncResult   *result,
                           GError        **error)
{
    (void)self;
    return (GBytes *)g_task_propagate_pointer(G_TASK(result), error);
}

/* ------------------------------------------------------------------ */
/* Interface init                                                      */
/* ------------------------------------------------------------------ */

static void
lc_http_tts_tts_iface_init(LcTtsProviderInterface *iface)
{
    iface->get_name             = http_tts_get_name;
    iface->get_supported_voices = http_tts_get_supported_voices;
    iface->get_output_mime_type = http_tts_get_output_mime_type;
    iface->synthesize_async     = http_tts_synthesize_async;
    iface->synthesize_finish    = http_tts_synthesize_finish;
}
