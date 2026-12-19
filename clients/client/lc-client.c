/*
 * lc-client.c - GObject client library for the LibreClaw REST API
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of liblc-client.
 *
 * Implements synchronous and asynchronous wrappers for every endpoint
 * in the LibreClaw REST API. Uses libsoup-3.0 for HTTP transport and
 * json-glib for JSON serialization/deserialization.
 *
 * Async methods follow GLib's GTask pattern:
 *   - _async: creates GTask, stores SoupMessage as task_data, calls
 *             soup_session_send_async with shared callback
 *   - shared callback: reads the body in bounded chunks without
 *             blocking (on_send_complete()), parses, g_task_return_*
 *   - _finish: calls g_task_propagate_*
 *
 * All complex responses return JsonNode* (transfer full) — caller must
 * json_node_unref(). Simple success/fail returns gboolean.
 */

#include "lc-client.h"
#include "lc-http.h"

#include <libsoup/soup.h>
#include <json-glib/json-glib.h>
#include <string.h>

/* ===================================================================== */
/* Private struct                                                         */
/* ===================================================================== */

struct _LcClient {
    GObject       parent_instance;

    gchar        *base_url;   /* e.g. "http://127.0.0.1:8081" */
    gchar        *api_key;    /* Bearer token, may be NULL */
    guint         timeout;    /* request timeout in seconds, default 30 */

    SoupSession  *session;    /* shared libsoup session */
};

G_DEFINE_FINAL_TYPE (LcClient, lc_client, G_TYPE_OBJECT)

/* ===================================================================== */
/* Properties                                                             */
/* ===================================================================== */

typedef enum {
    PROP_BASE_URL = 1,
    PROP_API_KEY,
    PROP_TIMEOUT,
    N_PROPS
} LcClientProperty;

static GParamSpec *props[N_PROPS];

/* ===================================================================== */
/* GObject lifecycle                                                      */
/* ===================================================================== */

static void
lc_client_dispose (GObject *object)
{
    LcClient *self = LC_CLIENT (object);

    g_clear_object (&self->session);

    G_OBJECT_CLASS (lc_client_parent_class)->dispose (object);
}

static void
lc_client_finalize (GObject *object)
{
    LcClient *self = LC_CLIENT (object);

    g_free (self->base_url);
    g_free (self->api_key);

    G_OBJECT_CLASS (lc_client_parent_class)->finalize (object);
}

static void
lc_client_set_property (GObject      *object,
                         guint         prop_id,
                         const GValue *value,
                         GParamSpec   *pspec)
{
    LcClient *self = LC_CLIENT (object);

    switch ((LcClientProperty) prop_id) {
    case PROP_BASE_URL:
        g_free (self->base_url);
        self->base_url = g_value_dup_string (value);
        break;
    case PROP_API_KEY:
        g_free (self->api_key);
        self->api_key = g_value_dup_string (value);
        break;
    case PROP_TIMEOUT:
        self->timeout = g_value_get_uint (value);
        if (self->session)
            g_object_set (self->session,
                          "timeout", self->timeout, NULL);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
lc_client_get_property (GObject    *object,
                         guint       prop_id,
                         GValue     *value,
                         GParamSpec *pspec)
{
    LcClient *self = LC_CLIENT (object);

    switch ((LcClientProperty) prop_id) {
    case PROP_BASE_URL:
        g_value_set_string (value, self->base_url);
        break;
    case PROP_API_KEY:
        g_value_set_string (value, self->api_key);
        break;
    case PROP_TIMEOUT:
        g_value_set_uint (value, self->timeout);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
lc_client_class_init (LcClientClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);

    object_class->dispose      = lc_client_dispose;
    object_class->finalize     = lc_client_finalize;
    object_class->set_property = lc_client_set_property;
    object_class->get_property = lc_client_get_property;

    props[PROP_BASE_URL] =
        g_param_spec_string ("base-url", "Base URL",
                             "Base URL of the LibreClaw API server",
                             "http://127.0.0.1:8081",
                             G_PARAM_READWRITE |
                             G_PARAM_CONSTRUCT_ONLY |
                             G_PARAM_STATIC_STRINGS);

    props[PROP_API_KEY] =
        g_param_spec_string ("api-key", "API Key",
                             "Bearer token for authentication",
                             NULL,
                             G_PARAM_READWRITE |
                             G_PARAM_STATIC_STRINGS);

    props[PROP_TIMEOUT] =
        g_param_spec_uint ("timeout", "Timeout",
                           "Request timeout in seconds",
                           0, G_MAXUINT, 30,
                           G_PARAM_READWRITE |
                           G_PARAM_STATIC_STRINGS);

    g_object_class_install_properties (object_class, N_PROPS, props);
}

static void
lc_client_init (LcClient *self)
{
    self->base_url = g_strdup ("http://127.0.0.1:8081");
    self->api_key  = NULL;
    self->timeout  = 30;
    self->session  = soup_session_new_with_options ("timeout", self->timeout, NULL);
}

/* ===================================================================== */
/* Constructor                                                            */
/* ===================================================================== */

/**
 * lc_client_new:
 * @base_url: base URL, e.g. "http://127.0.0.1:8081"
 * @api_key: (nullable): Bearer token for authenticated endpoints
 *
 * Returns: (transfer full): a new #LcClient
 */
LcClient *
lc_client_new (const gchar *base_url,
                const gchar *api_key)
{
    return (LcClient *) g_object_new (LC_TYPE_CLIENT,
                                      "base-url", base_url,
                                      "api-key",  api_key,
                                      NULL);
}

/* ===================================================================== */
/* Internal helpers                                                       */
/* ===================================================================== */

/*
 * build_request:
 *
 * Creates a SoupMessage with method, full URL, optional JSON body,
 * and Authorization header. Returns (transfer full).
 */
static SoupMessage *
build_request (LcClient    *self,
               const gchar *method,
               const gchar *path,
               JsonNode    *body_json)
{
    g_autofree gchar *url = NULL;
    SoupMessage      *msg;

    /* Strip trailing slash from base_url to avoid double-slash with path */
    {
        gsize blen = strlen (self->base_url);
        if (blen > 0 && self->base_url[blen - 1] == '/')
            url = g_strdup_printf ("%.*s%s", (int)(blen - 1), self->base_url, path);
        else
            url = g_strconcat (self->base_url, path, NULL);
    }
    /* The API key rides in Authorization, so a keyed request is never
     * redirected; lc_http_send*() turns a refused 3xx into an error
     * naming where it pointed, instead of a body parsed as the answer. */
    msg = lc_http_message_new (method, url,
                               self->api_key != NULL
                                   ? LC_HTTP_CARRIES_CREDENTIALS
                                   : LC_HTTP_NO_CREDENTIALS);

    if (self->api_key != NULL) {
        g_autofree gchar *auth = g_strconcat ("Bearer ", self->api_key, NULL);
        soup_message_headers_append (soup_message_get_request_headers (msg),
                                     "Authorization", auth);
    }

    if (body_json != NULL) {
        g_autoptr(JsonGenerator) gen  = json_generator_new ();
        g_autofree gchar        *body = NULL;
        GBytes                  *bytes;
        gsize                    len;

        json_generator_set_root (gen, body_json);
        body  = json_generator_to_data (gen, &len);
        bytes = g_bytes_new (body, len);

        soup_message_set_request_body_from_bytes (msg, "application/json", bytes);
        g_bytes_unref (bytes);
    }

    return msg;
}

/*
 * set_error_from_status:
 *
 * Maps an HTTP status code and optional error body to an LcClientError.
 */
static void
set_error_from_status (guint    status,
                        gchar   *body,
                        GError **error)
{
    g_autofree gchar *parsed_msg = NULL;
    const gchar      *msg        = "Unknown error";
    LcClientError     code;

    /* Try to extract "error" field from JSON body.
     * Must g_strdup the string before the parser is freed. */
    if (body != NULL && body[0] != '\0') {
        g_autoptr(JsonParser) parser = json_parser_new ();
        if (json_parser_load_from_data (parser, body, -1, NULL)) {
            JsonNode   *root = json_parser_get_root (parser);
            JsonObject *obj;

            if (root != NULL && JSON_NODE_HOLDS_OBJECT (root)) {
                obj = json_node_get_object (root);
                if (json_object_has_member (obj, "error")) {
                    parsed_msg = g_strdup (json_object_get_string_member (obj, "error"));
                    msg        = parsed_msg;
                }
            }
        }
    }

    switch (status) {
    case 400: code = LC_CLIENT_ERROR_BAD_REQUEST;  break;
    case 401: code = LC_CLIENT_ERROR_AUTH;          break;
    case 403: code = LC_CLIENT_ERROR_FORBIDDEN;     break;
    case 404: code = LC_CLIENT_ERROR_NOT_FOUND;     break;
    case 429: code = LC_CLIENT_ERROR_RATE_LIMITED;  break;
    default:
        if (status >= 500)
            code = LC_CLIENT_ERROR_SERVER;
        else
            code = LC_CLIENT_ERROR_SERVER;
        break;
    }

    g_set_error (error, LC_CLIENT_ERROR, code,
                 "HTTP %u: %s", status, msg);
}

/*
 * read_body:
 *
 * Reads the full input stream into a NUL-terminated string.
 * Returns (transfer full) on success, NULL on error.
 */
static gchar *
read_body (GInputStream *stream,
            gsize        *out_len,
            GError      **error)
{
    GOutputStream *mem;
    gssize         written;
    gpointer       data;
    gsize          len;

    mem     = g_memory_output_stream_new_resizable ();
    written = g_output_stream_splice (mem, stream,
                                      G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE |
                                      G_OUTPUT_STREAM_SPLICE_CLOSE_TARGET,
                                      NULL, error);

    if (written < 0) {
        g_object_unref (mem);
        return NULL;
    }

    len  = g_memory_output_stream_get_data_size (G_MEMORY_OUTPUT_STREAM (mem));
    data = g_memory_output_stream_steal_data (G_MEMORY_OUTPUT_STREAM (mem));
    g_object_unref (mem);

    /* Ensure NUL termination */
    data = g_realloc (data, len + 1);
    ((gchar *) data)[len] = '\0';

    if (out_len != NULL)
        *out_len = len;

    return (gchar *) data;
}

/*
 * parse_response_json:
 *
 * Reads the full response body, checks HTTP status, parses JSON.
 * Returns (transfer full) JsonNode* on success, NULL on error.
 */
static JsonNode *
parse_body_json (SoupMessage  *msg,
                 gchar        *body,
                 GError      **error)
{
    guint                  status;
    g_autoptr(JsonParser)  parser = NULL;
    JsonNode              *root;

    status = soup_message_get_status (msg);

    if (status >= 400) {
        set_error_from_status (status, body, error);
        return NULL;
    }

    parser = json_parser_new ();
    if (!json_parser_load_from_data (parser, body, -1, error)) {
        if (error != NULL && *error != NULL) {
            g_prefix_error (error, "JSON parse error: ");
            (*error)->domain = LC_CLIENT_ERROR;
            (*error)->code   = LC_CLIENT_ERROR_PARSE;
        }
        return NULL;
    }

    root = json_parser_get_root (parser);
    if (root == NULL) {
        g_set_error (error, LC_CLIENT_ERROR, LC_CLIENT_ERROR_PARSE,
                     "Empty JSON response");
        return NULL;
    }

    return json_node_copy (root);
}

static JsonNode *
parse_response_json (SoupMessage  *msg,
                      GInputStream *stream,
                      GError      **error)
{
    g_autofree gchar *body = read_body (stream, NULL, error);

    if (body == NULL)
        return NULL;
    return parse_body_json (msg, body, error);
}

/*
 * check_response_ok:
 *
 * Reads the response body and checks the HTTP status.
 * Returns TRUE on 2xx, FALSE with error set on failure.
 */
static gboolean
check_response_ok (SoupMessage  *msg,
                    GInputStream *stream,
                    GError      **error)
{
    g_autofree gchar *body   = NULL;
    guint             status;

    body = read_body (stream, NULL, error);
    if (body == NULL)
        return FALSE;

    status = soup_message_get_status (msg);

    if (status >= 400) {
        set_error_from_status (status, body, error);
        return FALSE;
    }

    return TRUE;
}

/*
 * read_response_string:
 *
 * Reads body and checks status. Returns (transfer full) raw body string
 * on success. Caller must g_free().
 */
static gchar *
read_response_string (SoupMessage  *msg,
                       GInputStream *stream,
                       GError      **error)
{
    gchar *body;
    guint  status;
    gsize  len;

    body = read_body (stream, &len, error);
    if (body == NULL)
        return NULL;

    status = soup_message_get_status (msg);

    if (status >= 400) {
        set_error_from_status (status, body, error);
        g_free (body);
        return NULL;
    }

    return body;
}

/* ===================================================================== */
/* Shared async callbacks                                                 */
/* ===================================================================== */

/*
 * The async paths read the body with g_input_stream_read_bytes_async(),
 * a chunk at a time, into a buffer capped at LC_CLIENT_MAX_RESPONSE_BYTES.
 * They used read_body() -- g_output_stream_splice(), synchronous -- from
 * the completion callback, so an *_async request blocked the caller's
 * main loop for as long as the body took to stream (VENTURE #704); and
 * nothing bounded what the splice accumulated.
 */
#define LC_CLIENT_MAX_RESPONSE_BYTES  (32 * 1024 * 1024)
#define LC_CLIENT_READ_CHUNK          (64 * 1024)

typedef enum {
    BODY_JSON,      /* a JsonNode, or the error */
    BODY_BOOL,      /* TRUE on 2xx */
    BODY_STRING     /* the raw body on 2xx */
} BodyKind;

typedef struct {
    GTask        *task;     /* owned */
    SoupMessage  *msg;      /* borrowed from the task's data */
    GInputStream *stream;   /* owned */
    GByteArray   *buf;      /* owned */
    BodyKind      kind;
} BodyRead;

static void
body_read_free (BodyRead *br)
{
    g_object_unref (br->task);
    g_object_unref (br->stream);
    g_byte_array_unref (br->buf);
    g_free (br);
}

/* The whole body is in: the same status check and parse the sync path
 * does, on a body that is already bounded. */
static void
body_read_complete (BodyRead *br)
{
    GError           *error = NULL;
    g_autofree gchar *body  = NULL;
    guint             status;

    g_byte_array_append (br->buf, (const guint8 *) "", 1);  /* NUL */
    body = (gchar *) g_byte_array_free (g_steal_pointer (&br->buf), FALSE);
    br->buf = g_byte_array_new ();

    switch (br->kind) {
    case BODY_JSON: {
        JsonNode *node = parse_body_json (br->msg, body, &error);

        if (node == NULL)
            g_task_return_error (br->task, error);
        else
            g_task_return_pointer (br->task, node,
                                   (GDestroyNotify) json_node_unref);
        break;
    }
    case BODY_BOOL:
    case BODY_STRING:
        status = soup_message_get_status (br->msg);
        if (status >= 400) {
            set_error_from_status (status, body, &error);
            g_task_return_error (br->task, error);
        } else if (br->kind == BODY_BOOL) {
            g_task_return_boolean (br->task, TRUE);
        } else {
            g_task_return_pointer (br->task, g_steal_pointer (&body),
                                   g_free);
        }
        break;
    default:
        g_assert_not_reached ();
    }
    body_read_free (br);
}

static void
on_body_chunk (GObject      *source,
               GAsyncResult *result,
               gpointer      user_data)
{
    BodyRead         *br    = user_data;
    GError           *error = NULL;
    g_autoptr(GBytes) chunk = NULL;
    gsize             len;

    chunk = g_input_stream_read_bytes_finish (G_INPUT_STREAM (source),
                                              result, &error);
    if (chunk == NULL) {
        g_task_return_error (br->task, error);
        body_read_free (br);
        return;
    }

    len = g_bytes_get_size (chunk);
    if (len == 0) {
        body_read_complete (br);
        return;
    }

    /* Refuse before appending: the cap bounds what is held. */
    if (br->buf->len + len > LC_CLIENT_MAX_RESPONSE_BYTES) {
        g_task_return_new_error (br->task, LC_CLIENT_ERROR,
                                 LC_CLIENT_ERROR_PARSE,
                                 "response larger than %u bytes",
                                 (guint) LC_CLIENT_MAX_RESPONSE_BYTES);
        body_read_free (br);
        return;
    }
    g_byte_array_append (br->buf, g_bytes_get_data (chunk, NULL), len);

    g_input_stream_read_bytes_async (br->stream, LC_CLIENT_READ_CHUNK,
                                     G_PRIORITY_DEFAULT,
                                     g_task_get_cancellable (br->task),
                                     on_body_chunk, br);
}

/*
 * on_send_complete:
 *
 * The headers are in; the body is read without blocking (see above).
 * Takes the task's reference; @msg is the task data or inside it.
 */
static void
on_send_complete (GObject      *source,
                  GAsyncResult *result,
                  GTask        *task,
                  SoupMessage  *msg,
                  BodyKind      kind)
{
    GInputStream *stream;
    GError       *error = NULL;
    BodyRead     *br;

    stream = lc_http_send_finish (SOUP_SESSION (source), result, &error);
    if (stream == NULL) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }

    br = g_new0 (BodyRead, 1);
    br->task   = task;
    br->msg    = msg;
    br->stream = stream;
    br->buf    = g_byte_array_new ();
    br->kind   = kind;
    g_input_stream_read_bytes_async (stream, LC_CLIENT_READ_CHUNK,
                                     G_PRIORITY_DEFAULT,
                                     g_task_get_cancellable (task),
                                     on_body_chunk, br);
}

/*
 * on_get_json_complete:
 * Shared async callback for endpoints that return JsonNode*.
 * task_data must be the SoupMessage.
 */
static void
on_get_json_complete (GObject      *source,
                       GAsyncResult *result,
                       gpointer      user_data)
{
    GTask *task = G_TASK (user_data);

    on_send_complete (source, result, task,
                      SOUP_MESSAGE (g_task_get_task_data (task)), BODY_JSON);
}

/*
 * on_get_bool_complete:
 * Shared async callback for endpoints that return gboolean.
 * task_data must be the SoupMessage.
 */
static void
on_get_bool_complete (GObject      *source,
                       GAsyncResult *result,
                       gpointer      user_data)
{
    GTask *task = G_TASK (user_data);

    on_send_complete (source, result, task,
                      SOUP_MESSAGE (g_task_get_task_data (task)), BODY_BOOL);
}

/*
 * on_get_string_complete:
 * Shared async callback for the metrics endpoint (returns gchar*).
 * task_data must be the SoupMessage.
 */
static void
on_get_string_complete (GObject      *source,
                         GAsyncResult *result,
                         gpointer      user_data)
{
    GTask *task = G_TASK (user_data);

    on_send_complete (source, result, task,
                      SOUP_MESSAGE (g_task_get_task_data (task)),
                      BODY_STRING);
}

/* ===================================================================== */
/* Convenience macros for sync GET → JsonNode* methods                   */
/* ===================================================================== */

#define DEFINE_SYNC_GET_JSON(func_name, path_str)                        \
JsonNode *                                                               \
func_name (LcClient *self, GError **error)                               \
{                                                                        \
    g_autoptr(SoupMessage) msg    = NULL;                                \
    g_autoptr(GInputStream) stream = NULL;                               \
    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);                   \
    msg    = build_request (self, "GET", path_str, NULL);                \
    stream = lc_http_send (self->session, msg, NULL, error);        \
    if (stream == NULL) return NULL;                                     \
    return parse_response_json (msg, stream, error);                     \
}

#define DEFINE_ASYNC_GET_JSON(func_name, path_str)                       \
void                                                                     \
func_name##_async (LcClient            *self,                            \
                    GCancellable        *cancellable,                    \
                    GAsyncReadyCallback  callback,                       \
                    gpointer             user_data)                      \
{                                                                        \
    GTask       *task;                                                   \
    SoupMessage *msg;                                                    \
    g_return_if_fail (LC_IS_CLIENT (self));                              \
    msg  = build_request (self, "GET", path_str, NULL);                  \
    task = g_task_new (self, cancellable, callback, user_data);          \
    g_task_set_task_data (task, msg, g_object_unref);                    \
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,     \
                              cancellable, on_get_json_complete, task);  \
}                                                                        \
JsonNode *                                                               \
func_name##_finish (LcClient     *self,                                  \
                     GAsyncResult *result,                               \
                     GError      **error)                                \
{                                                                        \
    g_return_val_if_fail (g_task_is_valid (result, self), NULL);        \
    return g_task_propagate_pointer (G_TASK (result), error);            \
}

/* ===================================================================== */
/* Unauthenticated endpoints                                              */
/* ===================================================================== */

DEFINE_SYNC_GET_JSON  (lc_client_health, "/health")
DEFINE_ASYNC_GET_JSON (lc_client_health, "/health")

DEFINE_SYNC_GET_JSON  (lc_client_ready, "/ready")
DEFINE_ASYNC_GET_JSON (lc_client_ready, "/ready")

/* ===================================================================== */
/* Read scope — simple GET endpoints                                      */
/* ===================================================================== */

DEFINE_SYNC_GET_JSON  (lc_client_get_status,     "/api/v1/status")
DEFINE_ASYNC_GET_JSON (lc_client_get_status,     "/api/v1/status")

DEFINE_SYNC_GET_JSON  (lc_client_get_stats,      "/api/v1/stats")
DEFINE_ASYNC_GET_JSON (lc_client_get_stats,      "/api/v1/stats")

DEFINE_SYNC_GET_JSON  (lc_client_list_channels,  "/api/v1/channels")
DEFINE_ASYNC_GET_JSON (lc_client_list_channels,  "/api/v1/channels")

DEFINE_SYNC_GET_JSON  (lc_client_list_sessions,  "/api/v1/sessions")
DEFINE_ASYNC_GET_JSON (lc_client_list_sessions,  "/api/v1/sessions")

DEFINE_SYNC_GET_JSON  (lc_client_list_messages,  "/api/v1/messages")
DEFINE_ASYNC_GET_JSON (lc_client_list_messages,  "/api/v1/messages")

DEFINE_SYNC_GET_JSON  (lc_client_list_cron_jobs, "/api/v1/cron")
DEFINE_ASYNC_GET_JSON (lc_client_list_cron_jobs, "/api/v1/cron")

DEFINE_SYNC_GET_JSON  (lc_client_list_aliases,   "/api/v1/aliases")
DEFINE_ASYNC_GET_JSON (lc_client_list_aliases,   "/api/v1/aliases")

/* ===================================================================== */
/* Read scope — endpoints with path parameters                            */
/* ===================================================================== */

JsonNode *
lc_client_get_session (LcClient    *self,
                        const gchar *key,
                        GError     **error)
{
    g_autofree gchar       *path   = NULL;
    g_autofree gchar       *enc    = NULL;
    g_autoptr(SoupMessage)  msg    = NULL;
    g_autoptr(GInputStream) stream = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);
    g_return_val_if_fail (key != NULL, NULL);

    enc    = g_uri_escape_string (key, NULL, FALSE);
    path   = g_strconcat ("/api/v1/sessions/", enc, NULL);
    msg    = build_request (self, "GET", path, NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

void
lc_client_get_session_async (LcClient            *self,
                               const gchar         *key,
                               GCancellable        *cancellable,
                               GAsyncReadyCallback  callback,
                               gpointer             user_data)
{
    g_autofree gchar *enc  = NULL;
    g_autofree gchar *path = NULL;
    GTask            *task;
    SoupMessage      *msg;

    g_return_if_fail (LC_IS_CLIENT (self));
    g_return_if_fail (key != NULL);

    enc  = g_uri_escape_string (key, NULL, FALSE);
    path = g_strconcat ("/api/v1/sessions/", enc, NULL);
    msg  = build_request (self, "GET", path, NULL);
    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, msg, g_object_unref);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                              cancellable, on_get_json_complete, task);
}

JsonNode *
lc_client_get_session_finish (LcClient     *self,
                                GAsyncResult *result,
                                GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), NULL);
    return g_task_propagate_pointer (G_TASK (result), error);
}

JsonNode *
lc_client_get_alias (LcClient    *self,
                      const gchar *name,
                      GError     **error)
{
    g_autofree gchar       *enc    = NULL;
    g_autofree gchar       *path   = NULL;
    g_autoptr(SoupMessage)  msg    = NULL;
    g_autoptr(GInputStream) stream = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);
    g_return_val_if_fail (name != NULL, NULL);

    enc    = g_uri_escape_string (name, NULL, FALSE);
    path   = g_strconcat ("/api/v1/aliases/", enc, NULL);
    msg    = build_request (self, "GET", path, NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

void
lc_client_get_alias_async (LcClient            *self,
                             const gchar         *name,
                             GCancellable        *cancellable,
                             GAsyncReadyCallback  callback,
                             gpointer             user_data)
{
    g_autofree gchar *enc  = NULL;
    g_autofree gchar *path = NULL;
    GTask            *task;
    SoupMessage      *msg;

    g_return_if_fail (LC_IS_CLIENT (self));
    g_return_if_fail (name != NULL);

    enc  = g_uri_escape_string (name, NULL, FALSE);
    path = g_strconcat ("/api/v1/aliases/", enc, NULL);
    msg  = build_request (self, "GET", path, NULL);
    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, msg, g_object_unref);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                              cancellable, on_get_json_complete, task);
}

JsonNode *
lc_client_get_alias_finish (LcClient     *self,
                              GAsyncResult *result,
                              GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), NULL);
    return g_task_propagate_pointer (G_TASK (result), error);
}

/* ===================================================================== */
/* Metrics scope                                                          */
/* ===================================================================== */

gchar *
lc_client_get_metrics (LcClient *self,
                         GError  **error)
{
    g_autoptr(SoupMessage)  msg    = NULL;
    g_autoptr(GInputStream) stream = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);

    msg    = build_request (self, "GET", "/api/v1/metrics", NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return read_response_string (msg, stream, error);
}

void
lc_client_get_metrics_async (LcClient            *self,
                               GCancellable        *cancellable,
                               GAsyncReadyCallback  callback,
                               gpointer             user_data)
{
    GTask       *task;
    SoupMessage *msg;

    g_return_if_fail (LC_IS_CLIENT (self));

    msg  = build_request (self, "GET", "/api/v1/metrics", NULL);
    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, msg, g_object_unref);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                              cancellable, on_get_string_complete, task);
}

gchar *
lc_client_get_metrics_finish (LcClient     *self,
                                GAsyncResult *result,
                                GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), NULL);
    return g_task_propagate_pointer (G_TASK (result), error);
}

/* ===================================================================== */
/* Send scope                                                             */
/* ===================================================================== */

gboolean
lc_client_send (LcClient    *self,
                 const gchar *alias,
                 const gchar *channel,
                 const gchar *room,
                 const gchar *message,
                 const gchar *send_at,
                 GError     **error)
{
    g_autoptr(JsonBuilder)  builder = NULL;
    g_autoptr(JsonNode)     body    = NULL;
    g_autoptr(SoupMessage)  msg     = NULL;
    g_autoptr(GInputStream) stream  = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), FALSE);
    g_return_val_if_fail (message != NULL, FALSE);

    builder = json_builder_new ();
    json_builder_begin_object (builder);

    if (alias != NULL) {
        json_builder_set_member_name (builder, "alias");
        json_builder_add_string_value (builder, alias);
    } else {
        if (channel != NULL) {
            json_builder_set_member_name (builder, "channel");
            json_builder_add_string_value (builder, channel);
        }
        if (room != NULL) {
            json_builder_set_member_name (builder, "room");
            json_builder_add_string_value (builder, room);
        }
    }

    json_builder_set_member_name (builder, "message");
    json_builder_add_string_value (builder, message);

    if (send_at != NULL) {
        json_builder_set_member_name (builder, "send_at");
        json_builder_add_string_value (builder, send_at);
    }

    json_builder_end_object (builder);
    body = json_builder_get_root (builder);

    msg    = build_request (self, "POST", "/api/v1/send", body);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return FALSE;
    return check_response_ok (msg, stream, error);
}

void
lc_client_send_async (LcClient            *self,
                       const gchar         *alias,
                       const gchar         *channel,
                       const gchar         *room,
                       const gchar         *message,
                       const gchar         *send_at,
                       GCancellable        *cancellable,
                       GAsyncReadyCallback  callback,
                       gpointer             user_data)
{
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(JsonNode)    body    = NULL;
    GTask                 *task;
    SoupMessage           *msg;

    g_return_if_fail (LC_IS_CLIENT (self));
    g_return_if_fail (message != NULL);

    builder = json_builder_new ();
    json_builder_begin_object (builder);

    if (alias != NULL) {
        json_builder_set_member_name (builder, "alias");
        json_builder_add_string_value (builder, alias);
    } else {
        if (channel != NULL) {
            json_builder_set_member_name (builder, "channel");
            json_builder_add_string_value (builder, channel);
        }
        if (room != NULL) {
            json_builder_set_member_name (builder, "room");
            json_builder_add_string_value (builder, room);
        }
    }

    json_builder_set_member_name (builder, "message");
    json_builder_add_string_value (builder, message);

    if (send_at != NULL) {
        json_builder_set_member_name (builder, "send_at");
        json_builder_add_string_value (builder, send_at);
    }

    json_builder_end_object (builder);
    body = json_builder_get_root (builder);
    msg  = build_request (self, "POST", "/api/v1/send", body);
    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, msg, g_object_unref);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                              cancellable, on_get_bool_complete, task);
}

gboolean
lc_client_send_finish (LcClient     *self,
                        GAsyncResult *result,
                        GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
    return g_task_propagate_boolean (G_TASK (result), error);
}

gboolean
lc_client_set_typing (LcClient    *self,
                       const gchar *alias,
                       gboolean     typing,
                       GError     **error)
{
    g_autofree gchar       *enc    = NULL;
    g_autofree gchar       *path   = NULL;
    g_autoptr(JsonBuilder)  builder = NULL;
    g_autoptr(JsonNode)     body    = NULL;
    g_autoptr(SoupMessage)  msg     = NULL;
    g_autoptr(GInputStream) stream  = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), FALSE);
    g_return_val_if_fail (alias != NULL, FALSE);

    enc  = g_uri_escape_string (alias, NULL, FALSE);
    path = g_strconcat ("/api/v1/channels/", enc, "/typing", NULL);

    builder = json_builder_new ();
    json_builder_begin_object (builder);
    json_builder_set_member_name (builder, "timeout_ms");
    json_builder_add_int_value (builder, typing ? 5000 : 0);
    json_builder_end_object (builder);
    body = json_builder_get_root (builder);

    msg    = build_request (self, "POST", path, body);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return FALSE;
    return check_response_ok (msg, stream, error);
}

void
lc_client_set_typing_async (LcClient            *self,
                              const gchar         *alias,
                              gboolean             typing,
                              GCancellable        *cancellable,
                              GAsyncReadyCallback  callback,
                              gpointer             user_data)
{
    g_autofree gchar      *enc     = NULL;
    g_autofree gchar      *path    = NULL;
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(JsonNode)    body    = NULL;
    GTask                 *task;
    SoupMessage           *msg;

    g_return_if_fail (LC_IS_CLIENT (self));
    g_return_if_fail (alias != NULL);

    enc  = g_uri_escape_string (alias, NULL, FALSE);
    path = g_strconcat ("/api/v1/channels/", enc, "/typing", NULL);

    builder = json_builder_new ();
    json_builder_begin_object (builder);
    json_builder_set_member_name (builder, "timeout_ms");
    json_builder_add_int_value (builder, typing ? 5000 : 0);
    json_builder_end_object (builder);
    body = json_builder_get_root (builder);
    msg  = build_request (self, "POST", path, body);
    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, msg, g_object_unref);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                              cancellable, on_get_bool_complete, task);
}

gboolean
lc_client_set_typing_finish (LcClient     *self,
                               GAsyncResult *result,
                               GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
    return g_task_propagate_boolean (G_TASK (result), error);
}

/* ===================================================================== */
/* Broadcast scope                                                        */
/* ===================================================================== */

JsonNode *
lc_client_broadcast (LcClient           *self,
                      const gchar        *message,
                      const gchar *const *aliases,
                      GError            **error)
{
    g_autoptr(JsonBuilder)  builder = NULL;
    g_autoptr(JsonNode)     body    = NULL;
    g_autoptr(SoupMessage)  msg     = NULL;
    g_autoptr(GInputStream) stream  = NULL;
    guint                   i;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);
    g_return_val_if_fail (message != NULL, NULL);
    g_return_val_if_fail (aliases != NULL, NULL);

    builder = json_builder_new ();
    json_builder_begin_object (builder);

    json_builder_set_member_name (builder, "message");
    json_builder_add_string_value (builder, message);

    json_builder_set_member_name (builder, "aliases");
    json_builder_begin_array (builder);
    for (i = 0; aliases[i] != NULL; i++) {
        json_builder_add_string_value (builder, aliases[i]);
    }
    json_builder_end_array (builder);

    json_builder_end_object (builder);
    body = json_builder_get_root (builder);

    msg    = build_request (self, "POST", "/api/v1/broadcast", body);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

void
lc_client_broadcast_async (LcClient            *self,
                             const gchar         *message,
                             const gchar *const  *aliases,
                             GCancellable        *cancellable,
                             GAsyncReadyCallback  callback,
                             gpointer             user_data)
{
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(JsonNode)    body    = NULL;
    GTask                 *task;
    SoupMessage           *msg;
    guint                  i;

    g_return_if_fail (LC_IS_CLIENT (self));
    g_return_if_fail (message != NULL);
    g_return_if_fail (aliases != NULL);

    builder = json_builder_new ();
    json_builder_begin_object (builder);

    json_builder_set_member_name (builder, "message");
    json_builder_add_string_value (builder, message);

    json_builder_set_member_name (builder, "aliases");
    json_builder_begin_array (builder);
    for (i = 0; aliases[i] != NULL; i++) {
        json_builder_add_string_value (builder, aliases[i]);
    }
    json_builder_end_array (builder);

    json_builder_end_object (builder);
    body = json_builder_get_root (builder);
    msg  = build_request (self, "POST", "/api/v1/broadcast", body);
    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, msg, g_object_unref);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                              cancellable, on_get_json_complete, task);
}

JsonNode *
lc_client_broadcast_finish (LcClient     *self,
                              GAsyncResult *result,
                              GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), NULL);
    return g_task_propagate_pointer (G_TASK (result), error);
}

/* ===================================================================== */
/* rooms.create scope (VENTURE #478)                                      */
/* ===================================================================== */

/* The answer is read like every other async answer: in bounded chunks,
 * off the caller's loop (on_get_json_complete()).  It used
 * soup_session_send_and_read_async(), which bounds nothing. */

void
lc_client_create_room_async (LcClient            *self,
                             JsonObject          *request,
                             GCancellable        *cancellable,
                             GAsyncReadyCallback  callback,
                             gpointer             user_data)
{
    g_autoptr(JsonNode) body = NULL;
    SoupMessage        *msg;
    GTask              *task;

    g_return_if_fail (LC_IS_CLIENT (self));
    g_return_if_fail (request != NULL);

    body = json_node_init_object (json_node_alloc (), request);
    msg  = build_request (self, "POST", "/api/v1/rooms", body);
    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_source_tag (task, lc_client_create_room_async);
    g_task_set_task_data (task, msg, g_object_unref);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                             cancellable, on_get_json_complete, task);
}

JsonNode *
lc_client_create_room_finish (LcClient     *self,
                              GAsyncResult *result,
                              GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), NULL);
    return g_task_propagate_pointer (G_TASK (result), error);
}

/* ===================================================================== */
/* Inject scope                                                           */
/* ===================================================================== */

JsonNode *
lc_client_inject (LcClient    *self,
                   const gchar *alias,
                   const gchar *channel,
                   const gchar *room,
                   const gchar *message,
                   const gchar *sender,
                   const gchar *reply_alias,
                   GError     **error)
{
    g_autoptr(JsonBuilder)  builder = NULL;
    g_autoptr(JsonNode)     body    = NULL;
    g_autoptr(SoupMessage)  msg     = NULL;
    g_autoptr(GInputStream) stream  = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);
    g_return_val_if_fail (message != NULL, NULL);

    builder = json_builder_new ();
    json_builder_begin_object (builder);

    if (alias != NULL) {
        json_builder_set_member_name (builder, "alias");
        json_builder_add_string_value (builder, alias);
    } else {
        if (channel != NULL) {
            json_builder_set_member_name (builder, "channel");
            json_builder_add_string_value (builder, channel);
        }
        if (room != NULL) {
            json_builder_set_member_name (builder, "room");
            json_builder_add_string_value (builder, room);
        }
    }

    json_builder_set_member_name (builder, "message");
    json_builder_add_string_value (builder, message);

    if (sender != NULL) {
        json_builder_set_member_name (builder, "sender");
        json_builder_add_string_value (builder, sender);
    }

    if (reply_alias != NULL) {
        json_builder_set_member_name (builder, "reply_alias");
        json_builder_add_string_value (builder, reply_alias);
    }

    json_builder_end_object (builder);
    body = json_builder_get_root (builder);

    msg    = build_request (self, "POST", "/api/v1/inject", body);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

void
lc_client_inject_async (LcClient            *self,
                          const gchar         *alias,
                          const gchar         *channel,
                          const gchar         *room,
                          const gchar         *message,
                          const gchar         *sender,
                          const gchar         *reply_alias,
                          GCancellable        *cancellable,
                          GAsyncReadyCallback  callback,
                          gpointer             user_data)
{
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(JsonNode)    body    = NULL;
    GTask                 *task;
    SoupMessage           *msg;

    g_return_if_fail (LC_IS_CLIENT (self));
    g_return_if_fail (message != NULL);

    builder = json_builder_new ();
    json_builder_begin_object (builder);

    if (alias != NULL) {
        json_builder_set_member_name (builder, "alias");
        json_builder_add_string_value (builder, alias);
    } else {
        if (channel != NULL) {
            json_builder_set_member_name (builder, "channel");
            json_builder_add_string_value (builder, channel);
        }
        if (room != NULL) {
            json_builder_set_member_name (builder, "room");
            json_builder_add_string_value (builder, room);
        }
    }

    json_builder_set_member_name (builder, "message");
    json_builder_add_string_value (builder, message);

    if (sender != NULL) {
        json_builder_set_member_name (builder, "sender");
        json_builder_add_string_value (builder, sender);
    }

    if (reply_alias != NULL) {
        json_builder_set_member_name (builder, "reply_alias");
        json_builder_add_string_value (builder, reply_alias);
    }

    json_builder_end_object (builder);
    body = json_builder_get_root (builder);
    msg  = build_request (self, "POST", "/api/v1/inject", body);
    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, msg, g_object_unref);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                              cancellable, on_get_json_complete, task);
}

JsonNode *
lc_client_inject_finish (LcClient     *self,
                           GAsyncResult *result,
                           GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), NULL);
    return g_task_propagate_pointer (G_TASK (result), error);
}

/* ===================================================================== */
/* Aliases.manage scope                                                   */
/* ===================================================================== */

static gboolean
do_alias_write (LcClient    *self,
                 const gchar *method,
                 const gchar *path,
                 const gchar *channel,
                 const gchar *room,
                 GError     **error)
{
    g_autoptr(JsonBuilder)  builder = NULL;
    g_autoptr(JsonNode)     body    = NULL;
    g_autoptr(SoupMessage)  msg     = NULL;
    g_autoptr(GInputStream) stream  = NULL;

    builder = json_builder_new ();
    json_builder_begin_object (builder);
    if (channel != NULL) {
        json_builder_set_member_name (builder, "channel");
        json_builder_add_string_value (builder, channel);
    }
    if (room != NULL) {
        json_builder_set_member_name (builder, "room");
        json_builder_add_string_value (builder, room);
    }
    json_builder_end_object (builder);
    body = json_builder_get_root (builder);

    msg    = build_request (self, method, path, body);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return FALSE;
    return check_response_ok (msg, stream, error);
}

gboolean
lc_client_create_alias (LcClient    *self,
                          const gchar *name,
                          const gchar *channel,
                          const gchar *room,
                          GError     **error)
{
    g_autoptr(JsonBuilder)  builder = NULL;
    g_autoptr(JsonNode)     body    = NULL;
    g_autoptr(SoupMessage)  msg     = NULL;
    g_autoptr(GInputStream) stream  = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), FALSE);
    g_return_val_if_fail (name != NULL, FALSE);

    builder = json_builder_new ();
    json_builder_begin_object (builder);
    json_builder_set_member_name (builder, "name");
    json_builder_add_string_value (builder, name);
    if (channel != NULL) {
        json_builder_set_member_name (builder, "channel");
        json_builder_add_string_value (builder, channel);
    }
    if (room != NULL) {
        json_builder_set_member_name (builder, "room");
        json_builder_add_string_value (builder, room);
    }
    json_builder_end_object (builder);
    body = json_builder_get_root (builder);

    msg    = build_request (self, "POST", "/api/v1/aliases", body);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return FALSE;
    return check_response_ok (msg, stream, error);
}

gboolean
lc_client_update_alias (LcClient    *self,
                          const gchar *name,
                          const gchar *channel,
                          const gchar *room,
                          GError     **error)
{
    g_autofree gchar *enc  = NULL;
    g_autofree gchar *path = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), FALSE);
    g_return_val_if_fail (name != NULL, FALSE);

    enc  = g_uri_escape_string (name, NULL, FALSE);
    path = g_strconcat ("/api/v1/aliases/", enc, NULL);
    return do_alias_write (self, "PUT", path, channel, room, error);
}

gboolean
lc_client_delete_alias (LcClient    *self,
                          const gchar *name,
                          GError     **error)
{
    g_autofree gchar       *enc    = NULL;
    g_autofree gchar       *path   = NULL;
    g_autoptr(SoupMessage)  msg    = NULL;
    g_autoptr(GInputStream) stream = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), FALSE);
    g_return_val_if_fail (name != NULL, FALSE);

    enc    = g_uri_escape_string (name, NULL, FALSE);
    path   = g_strconcat ("/api/v1/aliases/", enc, NULL);
    msg    = build_request (self, "DELETE", path, NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return FALSE;
    return check_response_ok (msg, stream, error);
}

/* --- Alias async helpers --- */

typedef struct {
    SoupMessage *msg;
} AliasBoolCtx;

static void
alias_bool_ctx_free (gpointer data)
{
    AliasBoolCtx *ctx = data;
    g_object_unref (ctx->msg);
    g_slice_free (AliasBoolCtx, ctx);
}

static void
on_alias_bool_complete (GObject      *source,
                         GAsyncResult *result,
                         gpointer      user_data)
{
    GTask        *task = G_TASK (user_data);
    AliasBoolCtx *ctx  = g_task_get_task_data (task);

    on_send_complete (source, result, task, ctx->msg, BODY_BOOL);
}

void
lc_client_create_alias_async (LcClient            *self,
                                const gchar         *name,
                                const gchar         *channel,
                                const gchar         *room,
                                GCancellable        *cancellable,
                                GAsyncReadyCallback  callback,
                                gpointer             user_data)
{
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(JsonNode)    body    = NULL;
    AliasBoolCtx          *ctx;
    GTask                 *task;
    SoupMessage           *msg;

    g_return_if_fail (LC_IS_CLIENT (self));
    g_return_if_fail (name != NULL);

    builder = json_builder_new ();
    json_builder_begin_object (builder);
    json_builder_set_member_name (builder, "name");
    json_builder_add_string_value (builder, name);
    if (channel != NULL) {
        json_builder_set_member_name (builder, "channel");
        json_builder_add_string_value (builder, channel);
    }
    if (room != NULL) {
        json_builder_set_member_name (builder, "room");
        json_builder_add_string_value (builder, room);
    }
    json_builder_end_object (builder);
    body = json_builder_get_root (builder);
    msg  = build_request (self, "POST", "/api/v1/aliases", body);

    ctx      = g_slice_new0 (AliasBoolCtx);
    ctx->msg = g_object_ref (msg);
    task     = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, ctx, alias_bool_ctx_free);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                              cancellable, on_alias_bool_complete, task);
    g_object_unref (msg);
}

gboolean
lc_client_create_alias_finish (LcClient     *self,
                                 GAsyncResult *result,
                                 GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
    return g_task_propagate_boolean (G_TASK (result), error);
}

void
lc_client_update_alias_async (LcClient            *self,
                                const gchar         *name,
                                const gchar         *channel,
                                const gchar         *room,
                                GCancellable        *cancellable,
                                GAsyncReadyCallback  callback,
                                gpointer             user_data)
{
    g_autofree gchar      *enc     = NULL;
    g_autofree gchar      *path    = NULL;
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(JsonNode)    body    = NULL;
    AliasBoolCtx          *ctx;
    GTask                 *task;
    SoupMessage           *msg;

    g_return_if_fail (LC_IS_CLIENT (self));
    g_return_if_fail (name != NULL);

    enc  = g_uri_escape_string (name, NULL, FALSE);
    path = g_strconcat ("/api/v1/aliases/", enc, NULL);

    builder = json_builder_new ();
    json_builder_begin_object (builder);
    if (channel != NULL) {
        json_builder_set_member_name (builder, "channel");
        json_builder_add_string_value (builder, channel);
    }
    if (room != NULL) {
        json_builder_set_member_name (builder, "room");
        json_builder_add_string_value (builder, room);
    }
    json_builder_end_object (builder);
    body = json_builder_get_root (builder);
    msg  = build_request (self, "PUT", path, body);

    ctx      = g_slice_new0 (AliasBoolCtx);
    ctx->msg = g_object_ref (msg);
    task     = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, ctx, alias_bool_ctx_free);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                              cancellable, on_alias_bool_complete, task);
    g_object_unref (msg);
}

gboolean
lc_client_update_alias_finish (LcClient     *self,
                                 GAsyncResult *result,
                                 GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
    return g_task_propagate_boolean (G_TASK (result), error);
}

void
lc_client_delete_alias_async (LcClient            *self,
                                const gchar         *name,
                                GCancellable        *cancellable,
                                GAsyncReadyCallback  callback,
                                gpointer             user_data)
{
    g_autofree gchar *enc  = NULL;
    g_autofree gchar *path = NULL;
    AliasBoolCtx     *ctx;
    GTask            *task;
    SoupMessage      *msg;

    g_return_if_fail (LC_IS_CLIENT (self));
    g_return_if_fail (name != NULL);

    enc  = g_uri_escape_string (name, NULL, FALSE);
    path = g_strconcat ("/api/v1/aliases/", enc, NULL);
    msg  = build_request (self, "DELETE", path, NULL);

    ctx      = g_slice_new0 (AliasBoolCtx);
    ctx->msg = g_object_ref (msg);
    task     = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, ctx, alias_bool_ctx_free);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                              cancellable, on_alias_bool_complete, task);
    g_object_unref (msg);
}

gboolean
lc_client_delete_alias_finish (LcClient     *self,
                                 GAsyncResult *result,
                                 GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
    return g_task_propagate_boolean (G_TASK (result), error);
}

/* ===================================================================== */
/* Sessions.manage scope                                                  */
/* ===================================================================== */

gboolean
lc_client_delete_session_history (LcClient    *self,
                                    const gchar *key,
                                    GError     **error)
{
    g_autofree gchar       *enc    = NULL;
    g_autofree gchar       *path   = NULL;
    g_autoptr(SoupMessage)  msg    = NULL;
    g_autoptr(GInputStream) stream = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), FALSE);
    g_return_val_if_fail (key != NULL, FALSE);

    enc    = g_uri_escape_string (key, NULL, FALSE);
    path   = g_strconcat ("/api/v1/sessions/", enc, "/history", NULL);
    msg    = build_request (self, "DELETE", path, NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return FALSE;
    return check_response_ok (msg, stream, error);
}

void
lc_client_delete_session_history_async (LcClient            *self,
                                          const gchar         *key,
                                          GCancellable        *cancellable,
                                          GAsyncReadyCallback  callback,
                                          gpointer             user_data)
{
    g_autofree gchar *enc  = NULL;
    g_autofree gchar *path = NULL;
    GTask            *task;
    SoupMessage      *msg;

    g_return_if_fail (LC_IS_CLIENT (self));
    g_return_if_fail (key != NULL);

    enc  = g_uri_escape_string (key, NULL, FALSE);
    path = g_strconcat ("/api/v1/sessions/", enc, "/history", NULL);
    msg  = build_request (self, "DELETE", path, NULL);
    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, msg, g_object_unref);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                              cancellable, on_get_bool_complete, task);
}

gboolean
lc_client_delete_session_history_finish (LcClient     *self,
                                           GAsyncResult *result,
                                           GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
    return g_task_propagate_boolean (G_TASK (result), error);
}

/* ===================================================================== */
/* Cron.run scope                                                         */
/* ===================================================================== */

gboolean
lc_client_run_cron_job (LcClient    *self,
                          const gchar *name,
                          GError     **error)
{
    g_autofree gchar       *enc    = NULL;
    g_autofree gchar       *path   = NULL;
    g_autoptr(SoupMessage)  msg    = NULL;
    g_autoptr(GInputStream) stream = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), FALSE);
    g_return_val_if_fail (name != NULL, FALSE);

    enc    = g_uri_escape_string (name, NULL, FALSE);
    path   = g_strconcat ("/api/v1/cron/", enc, "/run", NULL);
    msg    = build_request (self, "POST", path, NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return FALSE;
    return check_response_ok (msg, stream, error);
}

void
lc_client_run_cron_job_async (LcClient            *self,
                                const gchar         *name,
                                GCancellable        *cancellable,
                                GAsyncReadyCallback  callback,
                                gpointer             user_data)
{
    g_autofree gchar *enc  = NULL;
    g_autofree gchar *path = NULL;
    GTask            *task;
    SoupMessage      *msg;

    g_return_if_fail (LC_IS_CLIENT (self));
    g_return_if_fail (name != NULL);

    enc  = g_uri_escape_string (name, NULL, FALSE);
    path = g_strconcat ("/api/v1/cron/", enc, "/run", NULL);
    msg  = build_request (self, "POST", path, NULL);
    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, msg, g_object_unref);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                              cancellable, on_get_bool_complete, task);
}

gboolean
lc_client_run_cron_job_finish (LcClient     *self,
                                 GAsyncResult *result,
                                 GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
    return g_task_propagate_boolean (G_TASK (result), error);
}

/* ===================================================================== */
/* Subagent scopes (Since 0.24.0)                                         */
/* ===================================================================== */

JsonNode *
lc_client_list_subagent_jobs (LcClient  *self,
                               GError   **error)
{
    g_autoptr(SoupMessage)  msg    = NULL;
    g_autoptr(GInputStream) stream = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);

    msg    = build_request (self, "GET", "/api/v1/subagent", NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

JsonNode *
lc_client_get_subagent_job (LcClient    *self,
                             const gchar *job_id,
                             GError     **error)
{
    g_autofree gchar       *enc    = NULL;
    g_autofree gchar       *path   = NULL;
    g_autoptr(SoupMessage)  msg    = NULL;
    g_autoptr(GInputStream) stream = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);
    g_return_val_if_fail (job_id != NULL, NULL);

    enc    = g_uri_escape_string (job_id, NULL, FALSE);
    path   = g_strconcat ("/api/v1/subagent/", enc, NULL);
    msg    = build_request (self, "GET", path, NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

JsonNode *
lc_client_dispatch_subagent (LcClient    *self,
                              const gchar *command,
                              const gchar *label,
                              const gchar *channel,
                              const gchar *room,
                              const gchar *thread,
                              const gchar *session_key,
                              GError     **error)
{
    g_autoptr(JsonBuilder)  builder = NULL;
    g_autoptr(JsonNode)     body    = NULL;
    g_autoptr(SoupMessage)  msg     = NULL;
    g_autoptr(GInputStream) stream  = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);
    g_return_val_if_fail (command != NULL, NULL);

    builder = json_builder_new ();
    json_builder_begin_object (builder);

    json_builder_set_member_name (builder, "command");
    json_builder_add_string_value (builder, command);

    if (label != NULL) {
        json_builder_set_member_name (builder, "label");
        json_builder_add_string_value (builder, label);
    }
    if (channel != NULL) {
        json_builder_set_member_name (builder, "channel");
        json_builder_add_string_value (builder, channel);
    }
    if (room != NULL) {
        json_builder_set_member_name (builder, "room");
        json_builder_add_string_value (builder, room);
    }
    if (thread != NULL) {
        json_builder_set_member_name (builder, "thread");
        json_builder_add_string_value (builder, thread);
    }
    if (session_key != NULL) {
        json_builder_set_member_name (builder, "session_key");
        json_builder_add_string_value (builder, session_key);
    }

    json_builder_end_object (builder);
    body = json_builder_get_root (builder);

    msg    = build_request (self, "POST", "/api/v1/subagent", body);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

JsonNode *
lc_client_reap_subagent_jobs (LcClient  *self,
                               GError   **error)
{
    g_autoptr(SoupMessage)  msg    = NULL;
    g_autoptr(GInputStream) stream = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);

    msg    = build_request (self, "POST", "/api/v1/subagent/reap", NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

/* ===================================================================== */
/* Costs / Skills / Bridge (Since 0.25.0)                                 */
/* ===================================================================== */

/*
 * build_query_path — append URL-encoded query parameters to a path.
 *
 * build_request() takes a bare path with no query support, so every
 * caller that needs parameters had to hand-roll this. Varargs are
 * (name, value) pairs terminated by NULL; NULL or empty values are
 * skipped so optional parameters can be passed straight through.
 */
static gchar *
build_query_path (const gchar *base, ...)
{
    g_autoptr(GString) out = NULL;
    va_list      args;
    const gchar *name;
    gboolean     first = TRUE;

    out = g_string_new (base);

    va_start (args, base);
    while ((name = va_arg (args, const gchar *)) != NULL)
    {
        const gchar *value = va_arg (args, const gchar *);
        g_autofree gchar *enc = NULL;

        if (value == NULL || value[0] == '\0')
            continue;

        enc = g_uri_escape_string (value, NULL, FALSE);
        g_string_append_printf (out, "%c%s=%s", first ? '?' : '&', name, enc);
        first = FALSE;
    }
    va_end (args);

    return g_strdup (out->str);
}

JsonNode *
lc_client_get_costs (LcClient    *self,
                      const gchar *group_by,
                      gint64       since,
                      GError     **error)
{
    g_autofree gchar       *since_str = NULL;
    g_autofree gchar       *path      = NULL;
    g_autoptr(SoupMessage)  msg       = NULL;
    g_autoptr(GInputStream) stream    = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);

    if (since > 0)
        since_str = g_strdup_printf ("%" G_GINT64_FORMAT, since);

    path   = build_query_path ("/api/v1/costs",
                               "group_by", group_by,
                               "since",    since_str,
                               NULL);
    msg    = build_request (self, "GET", path, NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

JsonNode *
lc_client_list_skills (LcClient  *self,
                        GError   **error)
{
    g_autoptr(SoupMessage)  msg    = NULL;
    g_autoptr(GInputStream) stream = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);

    msg    = build_request (self, "GET", "/api/v1/skills", NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

JsonNode *
lc_client_get_skill_runs (LcClient    *self,
                           const gchar *skill_name,
                           GError     **error)
{
    g_autofree gchar       *enc    = NULL;
    g_autofree gchar       *path   = NULL;
    g_autoptr(SoupMessage)  msg    = NULL;
    g_autoptr(GInputStream) stream = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);
    g_return_val_if_fail (skill_name != NULL, NULL);

    enc    = g_uri_escape_string (skill_name, NULL, FALSE);
    path   = g_strconcat ("/api/v1/skills/", enc, "/runs", NULL);
    msg    = build_request (self, "GET", path, NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

JsonNode *
lc_client_list_bridge_tools (LcClient  *self,
                              GError   **error)
{
    g_autoptr(SoupMessage)  msg    = NULL;
    g_autoptr(GInputStream) stream = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);

    msg    = build_request (self, "GET", "/api/v1/bridge/tools", NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

JsonNode *
lc_client_call_bridge_tool (LcClient    *self,
                             const gchar *name,
                             JsonNode    *arguments,
                             GError     **error)
{
    g_autoptr(JsonBuilder)  builder = NULL;
    g_autoptr(JsonNode)     body    = NULL;
    g_autoptr(SoupMessage)  msg     = NULL;
    g_autoptr(GInputStream) stream  = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);
    g_return_val_if_fail (name != NULL, NULL);

    builder = json_builder_new ();
    json_builder_begin_object (builder);
    json_builder_set_member_name (builder, "name");
    json_builder_add_string_value (builder, name);

    if (arguments != NULL)
    {
        json_builder_set_member_name (builder, "arguments");
        json_builder_add_value (builder, json_node_ref (arguments));
    }

    json_builder_end_object (builder);
    body = json_builder_get_root (builder);

    msg    = build_request (self, "POST", "/api/v1/bridge/tools/call", body);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

/* ===================================================================== */
/* Admin scope                                                            */
/* ===================================================================== */

gboolean
lc_client_reload (LcClient *self,
                   GError  **error)
{
    g_autoptr(SoupMessage)  msg    = NULL;
    g_autoptr(GInputStream) stream = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), FALSE);

    msg    = build_request (self, "POST", "/api/v1/reload", NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return FALSE;
    return check_response_ok (msg, stream, error);
}

void
lc_client_reload_async (LcClient            *self,
                          GCancellable        *cancellable,
                          GAsyncReadyCallback  callback,
                          gpointer             user_data)
{
    GTask       *task;
    SoupMessage *msg;

    g_return_if_fail (LC_IS_CLIENT (self));

    msg  = build_request (self, "POST", "/api/v1/reload", NULL);
    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, msg, g_object_unref);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                              cancellable, on_get_bool_complete, task);
}

gboolean
lc_client_reload_finish (LcClient     *self,
                           GAsyncResult *result,
                           GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), FALSE);
    return g_task_propagate_boolean (G_TASK (result), error);
}

/* ===================================================================== */
/* SSE — blocking event stream                                            */
/* ===================================================================== */

/**
 * lc_client_stream_events:
 * @self: the client
 * @cancellable: (nullable): cancellable to stop the stream
 * @callback: called for each received event
 * @user_data: data passed to callback
 * @error: (out): error location
 *
 * Connects to GET /api/v1/events and streams SSE events until cancelled
 * or an error occurs. Blocks the calling thread.
 *
 * Each event fires @callback with the event type and raw data string.
 *
 * Returns: FALSE if the connection failed, TRUE if ended by cancellation.
 */
gboolean
lc_client_stream_events (LcClient              *self,
                           GCancellable          *cancellable,
                           LcClientEventCallback  callback,
                           gpointer               user_data,
                           GError               **error)
{
    g_autoptr(SoupMessage)       msg     = NULL;
    g_autoptr(GInputStream)      stream  = NULL;
    g_autoptr(GDataInputStream)  dstream = NULL;
    gchar                       *line;
    gchar                       *event_type;
    GString                     *data_buf;
    guint                        status;

    g_return_val_if_fail (LC_IS_CLIENT (self), FALSE);
    g_return_val_if_fail (callback != NULL, FALSE);

    msg = build_request (self, "GET", "/api/v1/events", NULL);

    /* Unlimited timeout for SSE streaming */
    soup_message_headers_append (soup_message_get_request_headers (msg),
                                 "Accept", "text/event-stream");

    stream = lc_http_send (self->session, msg, cancellable, error);
    if (stream == NULL)
        return FALSE;

    status = soup_message_get_status (msg);
    if (status >= 400) {
        g_autofree gchar *body = read_body (stream, NULL, NULL);
        set_error_from_status (status, body, error);
        return FALSE;
    }

    dstream    = g_data_input_stream_new (stream);
    event_type = g_strdup ("message");
    data_buf   = g_string_new (NULL);

    while (TRUE) {
        gsize  len;
        GError *read_err = NULL;

        line = g_data_input_stream_read_line_utf8 (dstream, &len,
                                                    cancellable, &read_err);
        if (line == NULL) {
            /* Cancelled or EOF */
            if (read_err != NULL) {
                if (g_error_matches (read_err, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
                    g_error_free (read_err);
                } else {
                    g_propagate_error (error, read_err);
                }
            }
            break;
        }

        /* Parse SSE line */
        if (g_str_has_prefix (line, "event:")) {
            g_free (event_type);
            event_type = g_strstrip (g_strdup (line + 6));
        } else if (g_str_has_prefix (line, "data:")) {
            if (data_buf->len > 0)
                g_string_append_c (data_buf, '\n');
            g_string_append (data_buf, g_strstrip (line + 5));
        } else if (line[0] == '\0') {
            /* Blank line → dispatch event */
            if (data_buf->len > 0) {
                callback (event_type, data_buf->str, user_data);
                g_string_truncate (data_buf, 0);
            }
            g_free (event_type);
            event_type = g_strdup ("message");
        }

        g_free (line);
    }

    g_free (event_type);
    g_string_free (data_buf, TRUE);

    return TRUE;
}

/* ------------------------------------------------------------------ */
/* whoami / audit / skills.run / inbox (Since 0.25.0)                   */
/* ------------------------------------------------------------------ */

JsonNode *
lc_client_whoami (LcClient *self, GError **error)
{
    g_autoptr(SoupMessage)  msg    = NULL;
    g_autoptr(GInputStream) stream = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);

    msg    = build_request (self, "GET", "/api/v1/whoami", NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

JsonNode *
lc_client_query_audit (LcClient    *self,
                        const gchar *action,
                        const gchar *channel,
                        const gchar *sender,
                        gint64       since,
                        gint         limit,
                        GError     **error)
{
    g_autofree gchar       *since_str = NULL;
    g_autofree gchar       *limit_str = NULL;
    g_autofree gchar       *path      = NULL;
    g_autoptr(SoupMessage)  msg       = NULL;
    g_autoptr(GInputStream) stream    = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);

    if (since > 0)
        since_str = g_strdup_printf ("%" G_GINT64_FORMAT, since);
    if (limit > 0)
        limit_str = g_strdup_printf ("%d", limit);

    path   = build_query_path ("/api/v1/audit",
                               "action",  action,
                               "channel", channel,
                               "sender",  sender,
                               "since",   since_str,
                               "limit",   limit_str,
                               NULL);
    msg    = build_request (self, "GET", path, NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

JsonNode *
lc_client_run_skill (LcClient    *self,
                      const gchar *name,
                      const gchar *channel,
                      const gchar *room,
                      GError     **error)
{
    g_autoptr(JsonBuilder)  builder = NULL;
    g_autoptr(JsonNode)     body    = NULL;
    g_autofree gchar       *escaped = NULL;
    g_autofree gchar       *path    = NULL;
    g_autoptr(SoupMessage)  msg     = NULL;
    g_autoptr(GInputStream) stream  = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);
    g_return_val_if_fail (name != NULL, NULL);

    builder = json_builder_new ();
    json_builder_begin_object (builder);
    if (channel != NULL)
    {
        json_builder_set_member_name (builder, "channel");
        json_builder_add_string_value (builder, channel);
    }
    if (room != NULL)
    {
        json_builder_set_member_name (builder, "room");
        json_builder_add_string_value (builder, room);
    }
    json_builder_end_object (builder);
    body = json_builder_get_root (builder);

    /* A skill name is user-supplied and lands in the path, so it has to
     * be escaped -- a name with a '/' would otherwise reroute the call. */
    escaped = g_uri_escape_string (name, NULL, FALSE);
    path    = g_strdup_printf ("/api/v1/skills/%s/run", escaped);

    msg    = build_request (self, "POST", path, body);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

JsonNode *
lc_client_list_inbox (LcClient    *self,
                       const gchar *state,
                       const gchar *kind,
                       const gchar *session_key,
                       gint64       since,
                       gint         limit,
                       GError     **error)
{
    g_autofree gchar       *since_str = NULL;
    g_autofree gchar       *limit_str = NULL;
    g_autofree gchar       *path      = NULL;
    g_autoptr(SoupMessage)  msg       = NULL;
    g_autoptr(GInputStream) stream    = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);

    if (since > 0)
        since_str = g_strdup_printf ("%" G_GINT64_FORMAT, since);
    if (limit > 0)
        limit_str = g_strdup_printf ("%d", limit);

    path   = build_query_path ("/api/v1/inbox",
                               "state",       state,
                               "kind",        kind,
                               "session_key", session_key,
                               "since",       since_str,
                               "limit",       limit_str,
                               NULL);
    msg    = build_request (self, "GET", path, NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

JsonNode *
lc_client_get_inbox_item (LcClient *self, gint64 id, GError **error)
{
    g_autofree gchar       *path   = NULL;
    g_autoptr(SoupMessage)  msg    = NULL;
    g_autoptr(GInputStream) stream = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);

    path   = g_strdup_printf ("/api/v1/inbox/%" G_GINT64_FORMAT, id);
    msg    = build_request (self, "GET", path, NULL);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

JsonNode *
lc_client_create_inbox_item (LcClient    *self,
                              const gchar *kind,
                              const gchar *title,
                              const gchar *body_text,
                              const gchar *priority,
                              gint64       due_at,
                              const gchar *links,
                              GError     **error)
{
    g_autoptr(JsonBuilder)  builder = NULL;
    g_autoptr(JsonNode)     body    = NULL;
    g_autoptr(SoupMessage)  msg     = NULL;
    g_autoptr(GInputStream) stream  = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);
    g_return_val_if_fail (title != NULL, NULL);

    builder = json_builder_new ();
    json_builder_begin_object (builder);
    json_builder_set_member_name (builder, "title");
    json_builder_add_string_value (builder, title);
    if (kind != NULL)
    {
        json_builder_set_member_name (builder, "kind");
        json_builder_add_string_value (builder, kind);
    }
    if (body_text != NULL)
    {
        json_builder_set_member_name (builder, "body");
        json_builder_add_string_value (builder, body_text);
    }
    if (priority != NULL)
    {
        json_builder_set_member_name (builder, "priority");
        json_builder_add_string_value (builder, priority);
    }
    if (due_at > 0)
    {
        json_builder_set_member_name (builder, "due_at");
        json_builder_add_int_value (builder, due_at);
    }
    if (links != NULL)
    {
        json_builder_set_member_name (builder, "links");
        json_builder_add_string_value (builder, links);
    }
    json_builder_end_object (builder);
    body = json_builder_get_root (builder);

    msg    = build_request (self, "POST", "/api/v1/inbox", body);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}

gboolean
lc_client_update_inbox_item (LcClient    *self,
                              gint64       id,
                              const gchar *state,
                              const gchar *answer,
                              GError     **error)
{
    g_autoptr(JsonBuilder)  builder = NULL;
    g_autoptr(JsonNode)     body    = NULL;
    g_autofree gchar       *path    = NULL;
    g_autoptr(SoupMessage)  msg     = NULL;
    g_autoptr(GInputStream) stream  = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), FALSE);
    g_return_val_if_fail (state != NULL || answer != NULL, FALSE);

    builder = json_builder_new ();
    json_builder_begin_object (builder);
    if (state != NULL)
    {
        json_builder_set_member_name (builder, "state");
        json_builder_add_string_value (builder, state);
    }
    if (answer != NULL)
    {
        json_builder_set_member_name (builder, "answer");
        json_builder_add_string_value (builder, answer);
    }
    json_builder_end_object (builder);
    body = json_builder_get_root (builder);

    path   = g_strdup_printf ("/api/v1/inbox/%" G_GINT64_FORMAT, id);
    msg    = build_request (self, "PATCH", path, body);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return FALSE;
    return check_response_ok (msg, stream, error);
}

/* ------------------------------------------------------------------ */
/* Subagent: async variants (Since 0.25.0)                             */
/* ------------------------------------------------------------------ */

/*
 * The four subagent calls were sync-only, which meant an embedder on a
 * GMainLoop -- cmacs, or anything driving this from a UI thread --
 * blocked its loop for the length of an HTTP round trip just to poll a
 * job list.
 *
 * All four share on_get_json_complete and the same _finish shape, so the
 * finishers below are interchangeable; they exist separately only
 * because GObject-Introspection pairs finish functions by name.
 */

void
lc_client_list_subagent_jobs_async (LcClient            *self,
                                     GCancellable        *cancellable,
                                     GAsyncReadyCallback  callback,
                                     gpointer             user_data)
{
    GTask       *task;
    SoupMessage *msg;

    g_return_if_fail (LC_IS_CLIENT (self));

    msg  = build_request (self, "GET", "/api/v1/subagent", NULL);
    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, msg, g_object_unref);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                              cancellable, on_get_json_complete, task);
}

JsonNode *
lc_client_list_subagent_jobs_finish (LcClient     *self,
                                      GAsyncResult *result,
                                      GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), NULL);
    return g_task_propagate_pointer (G_TASK (result), error);
}

void
lc_client_get_subagent_job_async (LcClient            *self,
                                   const gchar         *job_id,
                                   GCancellable        *cancellable,
                                   GAsyncReadyCallback  callback,
                                   gpointer             user_data)
{
    g_autofree gchar *enc  = NULL;
    g_autofree gchar *path = NULL;
    GTask            *task;
    SoupMessage      *msg;

    g_return_if_fail (LC_IS_CLIENT (self));
    g_return_if_fail (job_id != NULL);

    enc  = g_uri_escape_string (job_id, NULL, FALSE);
    path = g_strconcat ("/api/v1/subagent/", enc, NULL);
    msg  = build_request (self, "GET", path, NULL);
    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, msg, g_object_unref);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                              cancellable, on_get_json_complete, task);
}

JsonNode *
lc_client_get_subagent_job_finish (LcClient     *self,
                                    GAsyncResult *result,
                                    GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), NULL);
    return g_task_propagate_pointer (G_TASK (result), error);
}

void
lc_client_dispatch_subagent_async (LcClient            *self,
                                    const gchar         *command,
                                    const gchar         *label,
                                    const gchar         *channel,
                                    const gchar         *room,
                                    const gchar         *thread,
                                    const gchar         *session_key,
                                    GCancellable        *cancellable,
                                    GAsyncReadyCallback  callback,
                                    gpointer             user_data)
{
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(JsonNode)    body    = NULL;
    GTask                 *task;
    SoupMessage           *msg;

    g_return_if_fail (LC_IS_CLIENT (self));
    g_return_if_fail (command != NULL);

    builder = json_builder_new ();
    json_builder_begin_object (builder);
    json_builder_set_member_name (builder, "command");
    json_builder_add_string_value (builder, command);
    if (label != NULL)
    {
        json_builder_set_member_name (builder, "label");
        json_builder_add_string_value (builder, label);
    }
    if (channel != NULL)
    {
        json_builder_set_member_name (builder, "channel");
        json_builder_add_string_value (builder, channel);
    }
    if (room != NULL)
    {
        json_builder_set_member_name (builder, "room");
        json_builder_add_string_value (builder, room);
    }
    if (thread != NULL)
    {
        json_builder_set_member_name (builder, "thread");
        json_builder_add_string_value (builder, thread);
    }
    if (session_key != NULL)
    {
        json_builder_set_member_name (builder, "session_key");
        json_builder_add_string_value (builder, session_key);
    }
    json_builder_end_object (builder);
    body = json_builder_get_root (builder);

    msg  = build_request (self, "POST", "/api/v1/subagent", body);
    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, msg, g_object_unref);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                              cancellable, on_get_json_complete, task);
}

JsonNode *
lc_client_dispatch_subagent_finish (LcClient     *self,
                                     GAsyncResult *result,
                                     GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), NULL);
    return g_task_propagate_pointer (G_TASK (result), error);
}

void
lc_client_reap_subagent_jobs_async (LcClient            *self,
                                     GCancellable        *cancellable,
                                     GAsyncReadyCallback  callback,
                                     gpointer             user_data)
{
    GTask       *task;
    SoupMessage *msg;

    g_return_if_fail (LC_IS_CLIENT (self));

    msg  = build_request (self, "POST", "/api/v1/subagent/reap", NULL);
    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_task_data (task, msg, g_object_unref);
    soup_session_send_async (self->session, msg, G_PRIORITY_DEFAULT,
                              cancellable, on_get_json_complete, task);
}

JsonNode *
lc_client_reap_subagent_jobs_finish (LcClient     *self,
                                      GAsyncResult *result,
                                      GError      **error)
{
    g_return_val_if_fail (g_task_is_valid (result, self), NULL);
    return g_task_propagate_pointer (G_TASK (result), error);
}

/* ------------------------------------------------------------------ */
/* Subagent: prompt jobs (Since 0.25.2)                                */
/* ------------------------------------------------------------------ */

JsonNode *
lc_client_dispatch_subagent_prompt (LcClient    *self,
                                     const gchar *prompt,
                                     const gchar *model,
                                     const gchar *label,
                                     const gchar *channel,
                                     const gchar *room,
                                     const gchar *thread,
                                     const gchar *session_key,
                                     gboolean     ephemeral,
                                     GError     **error)
{
    g_autoptr(JsonBuilder)  builder = NULL;
    g_autoptr(JsonNode)     body    = NULL;
    g_autoptr(SoupMessage)  msg     = NULL;
    g_autoptr(GInputStream) stream  = NULL;

    g_return_val_if_fail (LC_IS_CLIENT (self), NULL);
    g_return_val_if_fail (prompt != NULL, NULL);

    builder = json_builder_new ();
    json_builder_begin_object (builder);
    /* "prompt", never "command": the server rejects both together, so a
     * mix-up here is a 400 rather than a shell string built from text. */
    json_builder_set_member_name (builder, "prompt");
    json_builder_add_string_value (builder, prompt);
    if (model != NULL)
    {
        json_builder_set_member_name (builder, "model");
        json_builder_add_string_value (builder, model);
    }
    if (label != NULL)
    {
        json_builder_set_member_name (builder, "label");
        json_builder_add_string_value (builder, label);
    }
    if (channel != NULL)
    {
        json_builder_set_member_name (builder, "channel");
        json_builder_add_string_value (builder, channel);
    }
    if (room != NULL)
    {
        json_builder_set_member_name (builder, "room");
        json_builder_add_string_value (builder, room);
    }
    if (thread != NULL)
    {
        json_builder_set_member_name (builder, "thread");
        json_builder_add_string_value (builder, thread);
    }
    if (session_key != NULL)
    {
        json_builder_set_member_name (builder, "session_key");
        json_builder_add_string_value (builder, session_key);
    }
    if (ephemeral)
    {
        json_builder_set_member_name (builder, "ephemeral");
        json_builder_add_boolean_value (builder, TRUE);
    }
    json_builder_end_object (builder);
    body = json_builder_get_root (builder);

    msg    = build_request (self, "POST", "/api/v1/subagent", body);
    stream = lc_http_send (self->session, msg, NULL, error);
    if (stream == NULL) return NULL;
    return parse_response_json (msg, stream, error);
}
