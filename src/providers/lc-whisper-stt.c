/*
 * lc-whisper-stt.c - OpenAI Whisper STT provider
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
#include <string.h>

/* ================================================================= */
/* Private structure                                                  */
/* ================================================================= */

struct _LcWhisperStt {
    GObject  parent_instance;
    gchar   *api_key_env;    /* default "OPENAI_API_KEY" */
    gchar   *model;          /* default "whisper-1" */
    gchar   *base_url;       /* default "https://api.openai.com/v1" */
};

static void lc_whisper_stt_stt_iface_init(LcSttProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LcWhisperStt, lc_whisper_stt,
    G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_STT_PROVIDER, lc_whisper_stt_stt_iface_init))

/* ================================================================= */
/* Helpers                                                            */
/* ================================================================= */

/*
 * Map a MIME type to a plausible file extension for the Whisper API.
 * The API uses the filename extension to determine the audio format.
 */
static const gchar *
mime_to_extension(const gchar *mime_type)
{
    if (mime_type == NULL)
        return "ogg";
    if (strcmp(mime_type, "audio/ogg") == 0)
        return "ogg";
    if (strcmp(mime_type, "audio/mpeg") == 0)
        return "mp3";
    if (strcmp(mime_type, "audio/mp4") == 0)
        return "mp4";
    if (strcmp(mime_type, "audio/webm") == 0)
        return "webm";
    if (strcmp(mime_type, "audio/wav") == 0)
        return "wav";
    if (strcmp(mime_type, "audio/flac") == 0)
        return "flac";
    return "ogg";
}

/* ================================================================= */
/* Interface: get_name                                                */
/* ================================================================= */

static const gchar *
whisper_get_name(LcSttProvider *self)
{
    (void)self;
    return "whisper";
}

/* ================================================================= */
/* Interface: get_supported_formats                                   */
/* ================================================================= */

static const gchar * const *
whisper_get_supported_formats(LcSttProvider *self)
{
    static const gchar *formats[] = {
        "audio/ogg",
        "audio/mpeg",
        "audio/mp4",
        "audio/webm",
        "audio/wav",
        "audio/flac",
        NULL
    };

    (void)self;
    return formats;
}

/* ================================================================= */
/* Interface: transcribe_async                                        */
/* ================================================================= */

typedef struct {
    SoupSession *session;
    GBytes      *audio_data;
    gchar       *mime_type;
} TranscribeData;

static void
transcribe_data_free(gpointer data)
{
    TranscribeData *td = data;

    g_clear_object(&td->session);
    g_clear_pointer(&td->audio_data, g_bytes_unref);
    g_free(td->mime_type);
    g_free(td);
}

static void
on_send_complete(GObject      *source,
                 GAsyncResult *result,
                 gpointer      user_data)
{
    GTask          *task = G_TASK(user_data);
    SoupSession    *session = SOUP_SESSION(source);
    GInputStream   *stream;
    GError         *error = NULL;

    stream = lc_http_send_ok_finish(session, result, &error);
    if (stream == NULL) {
        g_task_return_error(task, error);
        g_object_unref(task);
        return;
    }

    /* Store the stream on the task so transcribe_finish can read it */
    g_task_return_pointer(task, stream, g_object_unref);
    g_object_unref(task);
}

static void
whisper_transcribe_async(LcSttProvider       *base,
                         GBytes              *audio_data,
                         const gchar         *mime_type,
                         GHashTable          *options,
                         GCancellable        *cancellable,
                         GAsyncReadyCallback  callback,
                         gpointer             user_data)
{
    LcWhisperStt   *self = LC_WHISPER_STT(base);
    GTask          *task;
    TranscribeData *td;
    SoupSession    *session;
    SoupMultipart  *multipart;
    SoupMessage    *msg;
    g_autofree gchar *url = NULL;
    g_autofree gchar *auth_header = NULL;
    g_autofree gchar *filename = NULL;
    const gchar    *api_key;
    const gchar    *ext;

    (void)options;

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, whisper_transcribe_async);

    /* Look up the API key from the environment */
    api_key = g_getenv(self->api_key_env);
    if (api_key == NULL || *api_key == '\0') {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_STT_FAILED,
                                "Environment variable '%s' is not set",
                                self->api_key_env);
        g_object_unref(task);
        return;
    }

    /* Build endpoint URL */
    url = g_strdup_printf("%s/audio/transcriptions", self->base_url);

    /* Build multipart form data */
    multipart = soup_multipart_new(SOUP_FORM_MIME_TYPE_MULTIPART);

    ext = mime_to_extension(mime_type);
    filename = g_strdup_printf("audio.%s", ext);
    soup_multipart_append_form_file(multipart, "file",
                                    filename,
                                    mime_type != NULL ? mime_type : "audio/ogg",
                                    audio_data);

    soup_multipart_append_form_string(multipart, "model", self->model);

    /* Carries the API key as a bearer: never redirected. */
    msg = lc_http_message_new("POST", url, LC_HTTP_CARRIES_CREDENTIALS);
    if (msg == NULL) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_STT_FAILED,
                                "Failed to create HTTP message for URL: %s",
                                url);
        soup_multipart_free(multipart);
        g_object_unref(task);
        return;
    }

    {
        GBytes *mp_body = NULL;
        soup_multipart_to_message(multipart,
                                  soup_message_get_request_headers(msg),
                                  &mp_body);
        soup_message_set_request_body_from_bytes(msg, NULL, mp_body);
        g_bytes_unref(mp_body);
    }
    soup_multipart_free(multipart);

    /* Set authorization header */
    auth_header = g_strdup_printf("Bearer %s", api_key);
    soup_message_headers_replace(soup_message_get_request_headers(msg),
                                 "Authorization", auth_header);

    /* Store task data for cleanup */
    td = g_new0(TranscribeData, 1);
    td->session = NULL;
    td->audio_data = g_bytes_ref(audio_data);
    td->mime_type = g_strdup(mime_type);
    g_task_set_task_data(task, td, transcribe_data_free);

    /* Create session and send */
    session = soup_session_new();
    td->session = g_object_ref(session);

    soup_session_send_async(session, msg, G_PRIORITY_DEFAULT,
                            cancellable, on_send_complete, task);

    g_object_unref(msg);
    g_object_unref(session);
}

/* ================================================================= */
/* Interface: transcribe_finish                                       */
/* ================================================================= */

static gchar *
whisper_transcribe_finish(LcSttProvider  *base,
                          GAsyncResult   *result,
                          GError        **error)
{
    GInputStream *stream;
    GOutputStream *mem_stream;
    gssize        written;
    GError       *local_error = NULL;
    GBytes       *body_bytes;
    const gchar  *body;
    gsize         body_len;
    JsonParser   *parser;
    JsonNode     *root;
    JsonObject   *obj;
    const gchar  *text;
    gchar        *ret;

    (void)base;

    stream = g_task_propagate_pointer(G_TASK(result), error);
    if (stream == NULL)
        return NULL;

    /* Read the entire response body into memory */
    mem_stream = g_memory_output_stream_new_resizable();
    written = g_output_stream_splice(mem_stream, stream,
                                     G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE |
                                     G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET,
                                     NULL, &local_error);
    g_object_unref(stream);

    if (written < 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_STT_FAILED,
                    "Failed to read Whisper API response: %s",
                    local_error->message);
        g_error_free(local_error);
        g_object_unref(mem_stream);
        return NULL;
    }

    body_bytes = g_memory_output_stream_steal_as_bytes(
        G_MEMORY_OUTPUT_STREAM(mem_stream));
    g_object_unref(mem_stream);

    body = g_bytes_get_data(body_bytes, &body_len);

    /* Parse JSON response: {"text": "..."} */
    parser = json_parser_new();
    if (!json_parser_load_from_data(parser, body, (gssize)body_len,
                                    &local_error)) {
        g_set_error(error, LC_ERROR, LC_ERROR_STT_FAILED,
                    "Failed to parse Whisper API JSON: %s",
                    local_error->message);
        g_error_free(local_error);
        g_object_unref(parser);
        g_bytes_unref(body_bytes);
        return NULL;
    }

    root = json_parser_get_root(parser);
    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
        g_set_error(error, LC_ERROR, LC_ERROR_STT_FAILED,
                    "Whisper API returned invalid JSON (expected object)");
        g_object_unref(parser);
        g_bytes_unref(body_bytes);
        return NULL;
    }

    obj = json_node_get_object(root);

    /* Check for error response */
    if (json_object_has_member(obj, "error")) {
        JsonObject *err_obj;
        const gchar *err_msg;

        err_obj = json_object_get_object_member(obj, "error");
        err_msg = json_object_get_string_member_with_default(
            err_obj, "message", "unknown error");
        g_set_error(error, LC_ERROR, LC_ERROR_STT_FAILED,
                    "Whisper API error: %s", err_msg);
        g_object_unref(parser);
        g_bytes_unref(body_bytes);
        return NULL;
    }

    if (!json_object_has_member(obj, "text")) {
        g_set_error(error, LC_ERROR, LC_ERROR_STT_FAILED,
                    "Whisper API response missing 'text' field");
        g_object_unref(parser);
        g_bytes_unref(body_bytes);
        return NULL;
    }

    text = json_object_get_string_member(obj, "text");
    ret = g_strdup(text);

    g_object_unref(parser);
    g_bytes_unref(body_bytes);

    return ret;
}

/* ================================================================= */
/* GObject boilerplate                                                */
/* ================================================================= */

static void
lc_whisper_stt_finalize(GObject *object)
{
    LcWhisperStt *self = LC_WHISPER_STT(object);

    g_free(self->api_key_env);
    g_free(self->model);
    g_free(self->base_url);

    G_OBJECT_CLASS(lc_whisper_stt_parent_class)->finalize(object);
}

static void
lc_whisper_stt_class_init(LcWhisperSttClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->finalize = lc_whisper_stt_finalize;
}

static void
lc_whisper_stt_init(LcWhisperStt *self)
{
    self->api_key_env = g_strdup("OPENAI_API_KEY");
    self->model       = g_strdup("whisper-1");
    self->base_url    = g_strdup("https://api.openai.com/v1");
}

static void
lc_whisper_stt_stt_iface_init(LcSttProviderInterface *iface)
{
    iface->get_name              = whisper_get_name;
    iface->get_supported_formats = whisper_get_supported_formats;
    iface->transcribe_async      = whisper_transcribe_async;
    iface->transcribe_finish     = whisper_transcribe_finish;
}

LcWhisperStt *
lc_whisper_stt_new(const gchar *api_key_env,
                   const gchar *model,
                   const gchar *base_url)
{
    LcWhisperStt *self;

    self = g_object_new(LC_TYPE_WHISPER_STT, NULL);

    if (api_key_env != NULL) {
        g_free(self->api_key_env);
        self->api_key_env = g_strdup(api_key_env);
    }
    if (model != NULL) {
        g_free(self->model);
        self->model = g_strdup(model);
    }
    if (base_url != NULL) {
        g_free(self->base_url);
        self->base_url = g_strdup(base_url);
    }

    return self;
}
