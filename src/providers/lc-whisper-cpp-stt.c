/*
 * lc-whisper-cpp-stt.c - whisper.cpp HTTP server STT provider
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

/* Forward declaration for the interface init */
static void lc_whisper_cpp_stt_stt_iface_init(LcSttProviderInterface *iface);

struct _LcWhisperCppStt {
    GObject   parent_instance;
    gchar    *host;       /* default "localhost" */
    guint     port;       /* default 8080 */
    gchar    *language;   /* nullable, auto-detect if NULL */
    gboolean  translate;  /* translate to English */
};

G_DEFINE_FINAL_TYPE_WITH_CODE(LcWhisperCppStt, lc_whisper_cpp_stt,
    G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_STT_PROVIDER,
                          lc_whisper_cpp_stt_stt_iface_init))

static void
lc_whisper_cpp_stt_finalize(GObject *object)
{
    LcWhisperCppStt *self = LC_WHISPER_CPP_STT(object);

    g_free(self->host);
    g_free(self->language);

    G_OBJECT_CLASS(lc_whisper_cpp_stt_parent_class)->finalize(object);
}

static void
lc_whisper_cpp_stt_class_init(LcWhisperCppSttClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->finalize = lc_whisper_cpp_stt_finalize;
}

static void
lc_whisper_cpp_stt_init(LcWhisperCppStt *self)
{
    self->host = g_strdup("localhost");
    self->port = 8080;
    self->translate = FALSE;
}

LcWhisperCppStt *
lc_whisper_cpp_stt_new(const gchar *host,
                       guint        port,
                       const gchar *language,
                       gboolean     translate)
{
    LcWhisperCppStt *self;

    self = g_object_new(LC_TYPE_WHISPER_CPP_STT, NULL);

    if (host != NULL) {
        g_free(self->host);
        self->host = g_strdup(host);
    }
    if (port != 0)
        self->port = port;
    if (language != NULL)
        self->language = g_strdup(language);
    self->translate = translate;

    return self;
}

/* ================================================================= */
/* LcSttProvider interface                                            */
/* ================================================================= */

static const gchar *
whisper_cpp_get_name(LcSttProvider *self)
{
    (void)self;
    return "whisper-cpp";
}

static const gchar * const *
whisper_cpp_get_supported_formats(LcSttProvider *self)
{
    static const gchar *formats[] = {
        "audio/ogg", "audio/mpeg", "audio/mp4",
        "audio/webm", "audio/wav", "audio/flac", NULL
    };
    (void)self;
    return formats;
}

static void
on_send_complete(GObject *source, GAsyncResult *result, gpointer user_data)
{
    GTask         *task = G_TASK(user_data);
    SoupSession   *session = SOUP_SESSION(source);
    GInputStream  *stream;
    GError        *error = NULL;
    GOutputStream *mem;
    gchar         *body;
    gsize          body_len;
    JsonParser    *parser;
    JsonNode      *root;
    JsonObject    *obj;
    const gchar   *text;

    stream = lc_http_send_ok_finish(session, result, &error);
    if (stream == NULL) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_STT_FAILED,
                                "whisper.cpp HTTP request failed: %s",
                                error->message);
        g_error_free(error);
        g_object_unref(task);
        return;
    }

    /* Read full response */
    mem = g_memory_output_stream_new_resizable();
    if (g_output_stream_splice(mem, stream,
                               G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE |
                               G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET,
                               NULL, &error) < 0) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_STT_FAILED,
                                "Failed to read whisper.cpp response: %s",
                                error->message);
        g_error_free(error);
        g_object_unref(stream);
        g_object_unref(mem);
        g_object_unref(task);
        return;
    }

    body_len = g_memory_output_stream_get_data_size(
        G_MEMORY_OUTPUT_STREAM(mem));
    body = g_strndup(g_memory_output_stream_get_data(
        G_MEMORY_OUTPUT_STREAM(mem)), body_len);
    g_object_unref(mem);
    g_object_unref(stream);

    /* Parse JSON */
    parser = json_parser_new();
    if (!json_parser_load_from_data(parser, body, body_len, &error)) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_STT_FAILED,
                                "Failed to parse whisper.cpp JSON: %s",
                                error->message);
        g_error_free(error);
        g_free(body);
        g_object_unref(parser);
        g_object_unref(task);
        return;
    }
    g_free(body);

    root = json_parser_get_root(parser);
    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_STT_FAILED,
                                "whisper.cpp: unexpected JSON structure");
        g_object_unref(parser);
        g_object_unref(task);
        return;
    }

    obj = json_node_get_object(root);
    text = json_object_get_string_member_with_default(obj, "text", NULL);
    if (text == NULL) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_STT_FAILED,
                                "whisper.cpp: no 'text' field in response");
        g_object_unref(parser);
        g_object_unref(task);
        return;
    }

    g_task_return_pointer(task, g_strdup(text), g_free);
    g_object_unref(parser);
    g_object_unref(task);
}

static void
whisper_cpp_transcribe_async(LcSttProvider       *provider,
                             GBytes              *audio_data,
                             const gchar         *mime_type,
                             GHashTable          *options,
                             GCancellable        *cancellable,
                             GAsyncReadyCallback  callback,
                             gpointer             user_data)
{
    LcWhisperCppStt *self = LC_WHISPER_CPP_STT(provider);
    GTask           *task;
    SoupSession     *session;
    SoupMessage     *msg;
    SoupMultipart   *mp;
    g_autofree gchar *url = NULL;
    GBytes          *body_bytes;

    (void)options;

    task = g_task_new(self, cancellable, callback, user_data);

    url = g_strdup_printf("http://%s:%u/inference", self->host, self->port);

    mp = soup_multipart_new(SOUP_FORM_MIME_TYPE_MULTIPART);
    soup_multipart_append_form_file(mp, "file", "audio.bin",
                                    mime_type, audio_data);

    if (self->language != NULL)
        soup_multipart_append_form_string(mp, "language", self->language);
    if (self->translate)
        soup_multipart_append_form_string(mp, "translate", "true");

    /* A local whisper.cpp server: no key, nothing to protect. */
    msg = lc_http_message_new("POST", url, LC_HTTP_NO_CREDENTIALS);
    body_bytes = NULL;
    soup_multipart_to_message(mp,
                              soup_message_get_request_headers(msg),
                              &body_bytes);
    soup_message_set_request_body_from_bytes(msg, NULL, body_bytes);
    g_bytes_unref(body_bytes);
    soup_multipart_free(mp);

    session = soup_session_new();
    soup_session_send_async(session, msg, G_PRIORITY_DEFAULT,
                            cancellable, on_send_complete, task);
    g_object_unref(msg);
    g_object_unref(session);
}

static gchar *
whisper_cpp_transcribe_finish(LcSttProvider  *self,
                              GAsyncResult   *result,
                              GError        **error)
{
    (void)self;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
lc_whisper_cpp_stt_stt_iface_init(LcSttProviderInterface *iface)
{
    iface->get_name              = whisper_cpp_get_name;
    iface->get_supported_formats = whisper_cpp_get_supported_formats;
    iface->transcribe_async      = whisper_cpp_transcribe_async;
    iface->transcribe_finish     = whisper_cpp_transcribe_finish;
}
