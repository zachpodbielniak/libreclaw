/*
 * lc-webhook-channel.c - HTTP webhook channel implementation
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "util/lc-guarded-file.h"
#include "channel/lc-webhook-channel-private.h"
#include "util/lc-secret.h"

#include <libsoup/soup.h>
#include <yaml-glib.h>
#include <string.h>
#include "util/lc-source.h"

/* ------------------------------------------------------------------ */
/* Token entry — one named bearer token                                */
/* ------------------------------------------------------------------ */

typedef struct {
    gchar *name;
    gchar *value;
} TokenEntry;

static void
token_entry_free(TokenEntry *t)
{
    if (t == NULL)
        return;
    g_free(t->name);
    g_free(t->value);
    g_slice_free(TokenEntry, t);
}

/* ------------------------------------------------------------------ */
/* LcChannel interface forward declaration                             */
/* ------------------------------------------------------------------ */

static void lc_webhook_channel_iface_init(LcChannelInterface *iface);

/* ------------------------------------------------------------------ */
/* Instance struct                                                     */
/* ------------------------------------------------------------------ */

struct _LcWebhookChannel
{
    GObject       parent_instance;

    SoupServer   *server;
    guint         port;
    gchar        *bind_address;   /* NULL means every interface */
    gchar        *default_credentials_file;
    GPtrArray    *endpoints;     /* (element-type LcWebhookEndpoint) */
    GPtrArray    *tokens;        /* (element-type TokenEntry) */
    gboolean      connected;
    gsize         max_body;      /* request body cap, 0 = none (#800) */
    GMainContext *context;       /* the server's; worker results return here */
};

G_DEFINE_FINAL_TYPE_WITH_CODE(
    LcWebhookChannel, lc_webhook_channel, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, lc_webhook_channel_iface_init))

enum {
    SIGNAL_REQUEST_RECEIVED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

/* ------------------------------------------------------------------ */
/* Token helpers                                                       */
/* ------------------------------------------------------------------ */

/**
 * load_tokens_from_file:
 * @path: path to a YAML file with a "tokens" sequence
 * @tokens: array to append loaded tokens to
 * @error: return location for errors
 *
 * Parses a YAML credentials file of the form:
 *   tokens:
 *     - name: "my-service"
 *       value: "secret_token_here"
 *
 * Returns: %TRUE on success
 */
static gboolean
load_tokens_from_file(
    const gchar  *path,
    GPtrArray    *tokens,
    GError      **error
){
    g_autoptr(YamlParser)   parser   = NULL;
    g_autoptr(YamlDocument) document = NULL;
    YamlNode    *root_node;
    YamlMapping *root_map;
    YamlSequence *seq;
    guint         len;
    guint         i;
    g_autofree gchar *expanded = NULL;

    if (path == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Webhook credentials file path is NULL");
        return FALSE;
    }

    /* Expand ~ to home dir */
    if (path[0] == '~' && (path[1] == '/' || path[1] == '\0')) {
        const gchar *home = g_get_home_dir();
        expanded = g_build_filename(home, path + 2, NULL);
        path = expanded;
    }

    parser = yaml_parser_new();
    if (!lc_guarded_yaml_load(parser, path, error))
        return FALSE;

    document = yaml_parser_dup_document(parser, 0);
    if (document == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "Webhook credentials YAML is empty or invalid");
        return FALSE;
    }

    root_node = yaml_document_get_root(document);
    if (root_node == NULL ||
        yaml_node_get_node_type(root_node) != YAML_NODE_MAPPING) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "Webhook credentials must be a YAML mapping");
        return FALSE;
    }

    root_map = yaml_node_get_mapping(root_node);
    seq = yaml_mapping_get_sequence_member(root_map, "tokens");
    if (seq == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "Webhook credentials missing 'tokens' sequence");
        return FALSE;
    }

    len = yaml_sequence_get_length(seq);
    for (i = 0; i < len; i++) {
        YamlNode    *node;
        YamlMapping *entry;
        const gchar *name;
        const gchar *value;
        TokenEntry  *te;

        node = yaml_sequence_get_element(seq, i);
        if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING) {
            g_warning("Webhook token entry %u: not a mapping, skipping", i);
            continue;
        }

        entry = yaml_node_get_mapping(node);
        name  = yaml_mapping_get_string_member(entry, "name");
        value = yaml_mapping_get_string_member(entry, "value");

        if (name == NULL || value == NULL) {
            g_warning("Webhook token entry %u: missing name/value, skipping", i);
            continue;
        }

        /* An empty secret is no secret: "token=" would match it. */
        if (value[0] == '\0') {
            g_warning("Webhook token entry %u ('%s'): the value is empty, "
                      "skipping", i, name);
            continue;
        }

        /* Nothing expands it in this file, so it is a secret anybody can
         * read in the documentation the entry was copied from. */
        if (g_regex_match_simple("\\$\\{[^}]*\\}", value, 0, 0)) {
            g_warning("Webhook token entry %u ('%s'): the value is a "
                      "placeholder that was never filled in, skipping",
                      i, name);
            continue;
        }

        te = g_slice_new0(TokenEntry);
        te->name  = g_strdup(name);
        te->value = g_strdup(value);
        g_ptr_array_add(tokens, te);
    }

    return TRUE;
}

/*
 * find_token_name:
 * @tokens: (element-type TokenEntry): the tokens to try
 * @token: the bearer token presented
 *
 * The name of the token in @tokens equal to @token, compared with
 * lc_secret_equals() and against every entry whatever matched: a
 * g_strcmp0() that stops at the first differing byte (VENTURE #800)
 * times how much of a token the caller already has.
 *
 * Returns: (nullable): the name, owned by @tokens
 */
static const gchar *
find_token_name(
    GPtrArray   *tokens,
    const gchar *token
){
    const gchar *name = NULL;
    guint i;

    if (token == NULL || tokens == NULL)
        return NULL;

    for (i = 0; i < tokens->len; i++) {
        TokenEntry *te = g_ptr_array_index(tokens, i);

        if (lc_secret_equals(te->value, token) && name == NULL)
            name = te->name;
    }
    return name;
}

/**
 * find_endpoint_for_path:
 * @self: the webhook channel
 * @path: the request URL path
 *
 * Finds the endpoint registered for the given path.
 *
 * Returns: (transfer none) (nullable): the matching endpoint
 */
static LcWebhookEndpoint *
find_endpoint_for_path(LcWebhookChannel *self, const gchar *path)
{
    guint i;

    for (i = 0; i < self->endpoints->len; i++) {
        LcWebhookEndpoint *ep = g_ptr_array_index(self->endpoints, i);
        if (g_strcmp0(lc_webhook_endpoint_get_path(ep), path) == 0)
            return ep;
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/* SoupServer request handler                                          */
/* ------------------------------------------------------------------ */

static void
send_json(SoupServerMessage *msg, guint status, const gchar *json)
{
    soup_server_message_set_status(msg, status, NULL);
    soup_server_message_set_response(msg,
        "application/json",
        SOUP_MEMORY_COPY,
        json, strlen(json));
}

/* ------------------------------------------------------------------ */
/* Request body cap (VENTURE #800)                                     */
/*                                                                     */
/* libsoup accumulates a request body of any size before a handler     */
/* runs, and this one ran before authentication -- so anybody who      */
/* could reach the port could make the daemon hold any amount of       */
/* memory.  The API server's pattern (#704): a Content-Length over the  */
/* cap is answered from the early handler without reading the body,    */
/* and a chunked body stops being kept once it passes the cap.          */
/* ------------------------------------------------------------------ */

#define WEBHOOK_BODY_TOO_LARGE_KEY "lc-webhook-body-too-large"
#define WEBHOOK_BODY_SEEN_KEY      "lc-webhook-body-seen"

static void
on_request_got_chunk(
    SoupServerMessage *msg,
    GBytes            *chunk,
    gpointer           user_data
){
    gsize cap = GPOINTER_TO_SIZE(user_data);
    gsize seen;

    seen = GPOINTER_TO_SIZE(g_object_get_data(G_OBJECT(msg),
                                              WEBHOOK_BODY_SEEN_KEY));
    seen += g_bytes_get_size(chunk);
    g_object_set_data(G_OBJECT(msg), WEBHOOK_BODY_SEEN_KEY,
                      GSIZE_TO_POINTER(seen));

    if (seen > cap &&
        g_object_get_data(G_OBJECT(msg), WEBHOOK_BODY_TOO_LARGE_KEY) == NULL)
    {
        SoupMessageBody *body = soup_server_message_get_request_body(msg);

        g_object_set_data(G_OBJECT(msg), WEBHOOK_BODY_TOO_LARGE_KEY,
                          GINT_TO_POINTER(1));
        soup_message_body_set_accumulate(body, FALSE);
        soup_message_body_truncate(body);
    }
}

static void
on_http_request_early(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    LcWebhookChannel *self = LC_WEBHOOK_CHANNEL(user_data);
    SoupMessageHeaders *hdrs;

    (void)server;
    (void)path;
    (void)query;

    /* Nothing but a POST is read at all. */
    if (soup_server_message_get_method(msg) != SOUP_METHOD_POST) {
        send_json(msg, 405, "{\"error\":\"Method not allowed\"}");
        return;
    }
    if (self->max_body == 0)
        return;

    hdrs = soup_server_message_get_request_headers(msg);
    if (soup_message_headers_get_encoding(hdrs) ==
            SOUP_ENCODING_CONTENT_LENGTH &&
        soup_message_headers_get_content_length(hdrs) >
            (goffset)self->max_body)
    {
        /* A status set here is answered without reading the body. */
        send_json(msg, 413, "{\"error\":\"Request body too large\"}");
        return;
    }

    g_signal_connect(msg, "got-chunk", G_CALLBACK(on_request_got_chunk),
                     GSIZE_TO_POINTER(self->max_body));
}

/*
 * The body as a string, or %NULL after answering why not: empty, or
 * past the cap.
 */
static gchar *
request_body_or_answer(
    LcWebhookChannel  *self,
    SoupServerMessage *msg
){
    SoupMessageBody *body;
    g_autoptr(GBytes) body_bytes = NULL;
    const gchar *data;
    gsize len;

    if (g_object_get_data(G_OBJECT(msg), WEBHOOK_BODY_TOO_LARGE_KEY) != NULL) {
        send_json(msg, 413, "{\"error\":\"Request body too large\"}");
        return NULL;
    }
    body = soup_server_message_get_request_body(msg);
    if (body == NULL) {
        send_json(msg, 400, "{\"error\":\"Empty request body\"}");
        return NULL;
    }
    if (self->max_body > 0 && (gsize)body->length > self->max_body) {
        send_json(msg, 413, "{\"error\":\"Request body too large\"}");
        return NULL;
    }
    body_bytes = soup_message_body_flatten(body);
    data = body_bytes != NULL ? g_bytes_get_data(body_bytes, &len) : NULL;
    if (data == NULL || len == 0) {
        send_json(msg, 400, "{\"error\":\"Empty request body\"}");
        return NULL;
    }
    return g_strndup(data, len);
}

/* Hands an authenticated request on and answers it. */
static void
accept_request(
    LcWebhookChannel  *self,
    SoupServerMessage *msg,
    LcWebhookEndpoint *ep,
    const gchar       *body,
    const gchar       *token_name
){
    g_info("Webhook '%s': received %zu bytes (token: %s)",
           lc_webhook_endpoint_get_name(ep), strlen(body),
           token_name != NULL ? token_name : "unknown");

    /* Emit signal — lc-app.c handles all processing and routing */
    g_signal_emit(self, signals[SIGNAL_REQUEST_RECEIVED], 0,
                  ep, body, token_name);

    /* Respond 200 immediately (processing is async) */
    send_json(msg, 200, "{\"status\":\"accepted\"}");
}

/*
 * An endpoint with a credentials file of its own: the file is read on a
 * worker (VENTURE #800), and the message paused until the answer is in.
 * It used to be parsed on the loop for every request, authenticated or
 * not -- so a stream of bad tokens was a stream of file reads and YAML
 * parses on the thread every channel shares.  Still read per request,
 * so a rotated token works at once, as it always has.
 */
typedef struct {
    LcWebhookChannel  *self;     /* (owned) */
    SoupServer        *server;   /* (owned): a paused message's server */
    SoupServerMessage *msg;      /* (owned) */
    LcWebhookEndpoint *ep;       /* (owned) copy */
    gchar             *creds;
    gchar             *token;
    gchar             *body;
} EndpointAuth;

static void
endpoint_auth_free(EndpointAuth *a)
{
    g_object_unref(a->self);
    g_object_unref(a->server);
    g_object_unref(a->msg);
    lc_webhook_endpoint_free(a->ep);
    g_free(a->creds);
    g_free(a->token);
    g_free(a->body);
    g_free(a);
}

static void
endpoint_auth_thread(
    GTask        *task,
    gpointer      source,
    gpointer      task_data,
    GCancellable *cancellable
){
    EndpointAuth *a = task_data;
    g_autoptr(GPtrArray) tokens = g_ptr_array_new_with_free_func(
        (GDestroyNotify)token_entry_free);
    GError *error = NULL;
    const gchar *name;

    (void)source;
    (void)cancellable;

    if (!load_tokens_from_file(a->creds, tokens, &error)) {
        g_task_return_error(task, error);
        return;
    }
    name = find_token_name(tokens, a->token);
    /* "" for no match: the task's pointer result cannot be NULL here. */
    g_task_return_pointer(task, g_strdup(name != NULL ? name : ""), g_free);
}

static void
endpoint_auth_done(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    EndpointAuth *a = g_task_get_task_data(G_TASK(res));
    g_autoptr(GError) error = NULL;
    g_autofree gchar *name = NULL;

    (void)source;
    (void)user_data;

    name = g_task_propagate_pointer(G_TASK(res), &error);
    if (name == NULL) {
        g_warning("Webhook '%s': failed to load endpoint credentials: %s",
                  lc_webhook_endpoint_get_name(a->ep),
                  error != NULL ? error->message : "unknown");
        send_json(a->msg, 500, "{\"error\":\"Credential loading failed\"}");
    } else if (*name == '\0') {
        g_info("Webhook '%s': invalid token from endpoint credentials",
               lc_webhook_endpoint_get_name(a->ep));
        send_json(a->msg, 401, "{\"error\":\"Invalid token\"}");
    } else if (!a->self->connected) {
        /* Disconnected while the file was read: deliver nothing. */
        send_json(a->msg, 503, "{\"error\":\"Shutting down\"}");
    } else {
        accept_request(a->self, a->msg, a->ep, a->body, name);
    }
    soup_server_message_unpause(a->msg);
}

static void
on_http_request_dispatch(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
);

/*
 * A SoupServer handler runs from a socket source on the app's context
 * with nothing pushed, so what the request starts (a turn's GTask, an
 * lc_ timer) would report to the global default under an embedded host
 * on its own context (VENTURE #887).  The handler runs inside that
 * context instead.
 */
static void
on_http_request(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    GMainContext *pushed = lc_source_enter_dispatch_context();

    on_http_request_dispatch(server, msg, path, query, user_data);
    lc_source_leave_dispatch_context(pushed);
}

static void
on_http_request_dispatch(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    LcWebhookChannel *self = LC_WEBHOOK_CHANNEL(user_data);
    LcWebhookEndpoint *ep;
    SoupMessageHeaders *req_headers;
    const gchar *auth_header;
    const gchar *token = NULL;
    const gchar *ep_creds;
    g_autofree gchar *body_str = NULL;

    /* Only accept POST (the early handler answered anything else) */
    if (soup_server_message_get_method(msg) != SOUP_METHOD_POST) {
        send_json(msg, 405, "{\"error\":\"Method not allowed\"}");
        return;
    }

    /* Find matching endpoint */
    ep = find_endpoint_for_path(self, path);
    if (ep == NULL) {
        send_json(msg, 404, "{\"error\":\"Unknown endpoint\"}");
        return;
    }

    /* The cap first: a body past it is refused whoever sent it. */
    body_str = request_body_or_answer(self, msg);
    if (body_str == NULL)
        return;

    /* Extract bearer token from header or query param */
    req_headers = soup_server_message_get_request_headers(msg);
    auth_header = soup_message_headers_get_one(req_headers, "Authorization");
    if (auth_header != NULL && g_str_has_prefix(auth_header, "Bearer ")) {
        token = auth_header + 7; /* skip "Bearer " */
    }

    if (token == NULL && query != NULL) {
        token = g_hash_table_lookup(query, "token");
    }

    if (token == NULL || token[0] == '\0') {
        send_json(msg, 401, "{\"error\":\"Missing authentication token\"}");
        return;
    }

    /* Validate token — per-endpoint file first, read off the loop */
    ep_creds = lc_webhook_endpoint_get_credentials_file(ep);
    if (ep_creds != NULL) {
        EndpointAuth *a = g_new0(EndpointAuth, 1);
        GTask *task;

        a->self   = g_object_ref(self);
        a->server = g_object_ref(server);
        a->msg    = g_object_ref(msg);
        a->ep     = lc_webhook_endpoint_copy(ep);
        a->creds  = g_strdup(ep_creds);
        a->token  = g_strdup(token);
        a->body   = g_steal_pointer(&body_str);

        soup_server_message_pause(msg);
        /* The result comes back on the server's context, named here. */
        if (self->context != NULL)
            g_main_context_push_thread_default(self->context);
        task = g_task_new(NULL, NULL, endpoint_auth_done, NULL);
        if (self->context != NULL)
            g_main_context_pop_thread_default(self->context);
        g_task_set_source_tag(task, on_http_request);
        g_task_set_task_data(task, a, (GDestroyNotify)endpoint_auth_free);
        g_task_run_in_thread(task, endpoint_auth_thread);
        g_object_unref(task);
        return;
    }

    {
        /* Default channel-level tokens, in memory */
        const gchar *token_name = find_token_name(self->tokens, token);

        if (token_name == NULL) {
            g_info("Webhook: invalid token for endpoint '%s'",
                   lc_webhook_endpoint_get_name(ep));
            send_json(msg, 401, "{\"error\":\"Invalid token\"}");
            return;
        }
        accept_request(self, msg, ep, body_str, token_name);
    }
}

/* ------------------------------------------------------------------ */
/* LcChannel interface methods                                         */
/* ------------------------------------------------------------------ */

static const gchar *
lc_webhook_channel_get_id(LcChannel *channel)
{
    (void)channel;
    return "webhook";
}

static const gchar *
lc_webhook_channel_get_display_name(LcChannel *channel)
{
    (void)channel;
    return "Webhook";
}

static gboolean
lc_webhook_channel_is_connected(LcChannel *channel)
{
    LcWebhookChannel *self = LC_WEBHOOK_CHANNEL(channel);
    return self->connected;
}

/* ------------------------------------------------------------------ */
/* connect_async / connect_finish                                      */
/* ------------------------------------------------------------------ */

/*
 * The default credentials file, read on a worker (VENTURE #800) and
 * handed back as the array of tokens it holds.
 */
static void
load_default_tokens_thread(
    GTask        *task,
    gpointer      source,
    gpointer      task_data,
    GCancellable *cancellable
){
    const gchar *path = task_data;
    GPtrArray *tokens = g_ptr_array_new_with_free_func(
        (GDestroyNotify)token_entry_free);
    GError *error = NULL;

    (void)source;
    (void)cancellable;

    if (path != NULL && !load_tokens_from_file(path, tokens, &error)) {
        g_ptr_array_unref(tokens);
        g_task_return_error(task, error);
        return;
    }
    g_task_return_pointer(task, tokens, (GDestroyNotify)g_ptr_array_unref);
}

/* With the tokens in: listen, and finish the connect. */
static void
connect_tokens_loaded(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    LcWebhookChannel *self = LC_WEBHOOK_CHANNEL(source);
    g_autoptr(GTask) task = G_TASK(user_data);
    GPtrArray *tokens;
    GError *error = NULL;

    tokens = g_task_propagate_pointer(G_TASK(res), &error);
    if (tokens == NULL) {
        g_warning("Webhook: failed to load credentials: %s",
                  error->message);
        g_task_return_error(task, error);
        return;
    }
    g_ptr_array_extend_and_steal(self->tokens, tokens);
    if (self->default_credentials_file != NULL)
        g_message("Webhook: loaded %u tokens from %s",
                  self->tokens->len, self->default_credentials_file);

    if (self->tokens->len == 0) {
        g_warning("Webhook: no tokens loaded — all requests will be rejected");
    }

    /* Create SoupServer and register handlers */
    self->server = soup_server_new(NULL, NULL);
    g_clear_pointer(&self->context, g_main_context_unref);
    self->context = g_main_context_ref_thread_default();

    /* Register a catch-all handler; we route by path in the callback */
    soup_server_add_early_handler(self->server, "/",
                                  on_http_request_early, self, NULL);
    soup_server_add_handler(self->server, "/",
                            on_http_request, self, NULL);

    /*
     * Where to listen.
     *
     * Every interface unless told otherwise, which is what this has
     * always done -- but it is now something a deployment can say,
     * because bearer tokens were the only thing between the open
     * internet and an endpoint that runs a shell command.  A named
     * address that does not parse is an error rather than a silent
     * widening: a listener that ignored where it was told to bind and
     * started anyway is running somewhere nobody knows about.
     */
    {
        g_autoptr(GSocketAddress) addr = NULL;
        g_autoptr(GInetAddress) inet_addr = NULL;

        if (self->bind_address != NULL) {
            inet_addr = g_inet_address_new_from_string(self->bind_address);

            if (inet_addr == NULL) {
                g_set_error(&error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "bind_address '%s' is not an IP address",
                            self->bind_address);
                g_warning("Webhook: %s", error->message);
                g_clear_object(&self->server);
                g_task_return_error(task, error);
                return;
            }
        } else {
            inet_addr = g_inet_address_new_any(G_SOCKET_FAMILY_IPV4);
        }

        addr = g_inet_socket_address_new(inet_addr, (guint16)self->port);

        if (!soup_server_listen(self->server, addr, 0, &error)) {
            g_warning("Webhook: failed to listen on port %u: %s",
                      self->port, error->message);
            g_clear_object(&self->server);
            g_task_return_error(task, error);
            return;
        }
    }

    self->connected = TRUE;
    g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", TRUE);

    /*
     * The address as well as the port.  "listening on port 9100" does
     * not say whether that is the loopback or every interface, which is
     * the one thing somebody reading this line wants to know.
     */
    g_message("Webhook channel listening on %s:%u with %u endpoint(s)",
              self->bind_address != NULL ? self->bind_address : "0.0.0.0",
              lc_webhook_channel_get_bound_port(self),
              self->endpoints->len);

    g_task_return_boolean(task, TRUE);
}

static void
lc_webhook_channel_connect_async(
    LcChannel          *channel,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    LcWebhookChannel *self = LC_WEBHOOK_CHANNEL(channel);
    GTask *task;
    GTask *load;

    (void)cancellable;

    task = g_task_new(self, NULL, cb, data);
    g_task_set_source_tag(task, lc_webhook_channel_connect_async);

    /* A reconnect starts from the file again, not from both copies. */
    g_ptr_array_set_size(self->tokens, 0);

    load = g_task_new(self, NULL, connect_tokens_loaded, task);
    g_task_set_task_data(load, g_strdup(self->default_credentials_file),
                         g_free);
    g_task_run_in_thread(load, load_default_tokens_thread);
    g_object_unref(load);
}

static gboolean
lc_webhook_channel_connect_finish(
    LcChannel    *channel,
    GAsyncResult *res,
    GError      **err
){
    (void)channel;
    return g_task_propagate_boolean(G_TASK(res), err);
}

/* ------------------------------------------------------------------ */
/* disconnect_async / disconnect_finish                                */
/* ------------------------------------------------------------------ */

static void
lc_webhook_channel_disconnect_async(
    LcChannel          *channel,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    LcWebhookChannel *self = LC_WEBHOOK_CHANNEL(channel);
    g_autoptr(GTask) task = NULL;

    (void)cancellable;

    task = g_task_new(self, NULL, cb, data);
    g_task_set_source_tag(task, lc_webhook_channel_disconnect_async);

    if (self->server != NULL) {
        soup_server_disconnect(self->server);
        g_clear_object(&self->server);
    }

    self->connected = FALSE;
    g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", FALSE);

    g_message("Webhook channel disconnected");
    g_task_return_boolean(task, TRUE);
}

static gboolean
lc_webhook_channel_disconnect_finish(
    LcChannel    *channel,
    GAsyncResult *res,
    GError      **err
){
    (void)channel;
    return g_task_propagate_boolean(G_TASK(res), err);
}

/* ------------------------------------------------------------------ */
/* send_message_async / send_message_finish — input-only, no-op        */
/* ------------------------------------------------------------------ */

static void
lc_webhook_channel_send_message_async(
    LcChannel          *channel,
    LcOutboundMessage  *msg,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    g_autoptr(GTask) task = NULL;

    (void)msg;
    (void)cancellable;

    task = g_task_new(channel, NULL, cb, data);
    g_task_set_source_tag(task, lc_webhook_channel_send_message_async);
    g_task_return_boolean(task, TRUE);
}

static gboolean
lc_webhook_channel_send_message_finish(
    LcChannel    *channel,
    GAsyncResult *res,
    GError      **err
){
    (void)channel;
    return g_task_propagate_boolean(G_TASK(res), err);
}

/* ------------------------------------------------------------------ */
/* Interface init                                                      */
/* ------------------------------------------------------------------ */

static void
lc_webhook_channel_iface_init(LcChannelInterface *iface)
{
    iface->get_id              = lc_webhook_channel_get_id;
    iface->get_display_name    = lc_webhook_channel_get_display_name;
    iface->is_connected        = lc_webhook_channel_is_connected;
    iface->connect_async       = lc_webhook_channel_connect_async;
    iface->connect_finish      = lc_webhook_channel_connect_finish;
    iface->disconnect_async    = lc_webhook_channel_disconnect_async;
    iface->disconnect_finish   = lc_webhook_channel_disconnect_finish;
    iface->send_message_async  = lc_webhook_channel_send_message_async;
    iface->send_message_finish = lc_webhook_channel_send_message_finish;
}

/* ------------------------------------------------------------------ */
/* GObject lifecycle                                                   */
/* ------------------------------------------------------------------ */

static void
lc_webhook_channel_dispose(GObject *object)
{
    LcWebhookChannel *self = LC_WEBHOOK_CHANNEL(object);

    if (self->server != NULL) {
        soup_server_disconnect(self->server);
        g_clear_object(&self->server);
    }

    G_OBJECT_CLASS(lc_webhook_channel_parent_class)->dispose(object);
}

static void
lc_webhook_channel_finalize(GObject *object)
{
    LcWebhookChannel *self = LC_WEBHOOK_CHANNEL(object);

    g_free(self->default_credentials_file);
    g_free(self->bind_address);
    g_clear_pointer(&self->endpoints, g_ptr_array_unref);
    g_clear_pointer(&self->tokens, g_ptr_array_unref);
    g_clear_pointer(&self->context, g_main_context_unref);

    G_OBJECT_CLASS(lc_webhook_channel_parent_class)->finalize(object);
}

static void
lc_webhook_channel_class_init(LcWebhookChannelClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose  = lc_webhook_channel_dispose;
    object_class->finalize = lc_webhook_channel_finalize;

    /**
     * LcWebhookChannel::request-received:
     * @self: the webhook channel
     * @endpoint: the matched #LcWebhookEndpoint
     * @body: the request body text
     * @token_name: the name of the token used for authentication
     *
     * Emitted when a valid, authenticated webhook request is received.
     * The handler is responsible for processing the request according
     * to the endpoint's mode and routing the output to the target
     * channel.
     */
    signals[SIGNAL_REQUEST_RECEIVED] =
        g_signal_new("request-received",
                     G_TYPE_FROM_CLASS(klass),
                     G_SIGNAL_RUN_LAST,
                     0,
                     NULL, NULL, NULL,
                     G_TYPE_NONE, 3,
                     LC_TYPE_WEBHOOK_ENDPOINT,
                     G_TYPE_STRING,
                     G_TYPE_STRING);
}

static void
lc_webhook_channel_init(LcWebhookChannel *self)
{
    self->port         = 9100;
    self->bind_address = NULL;
    self->server       = NULL;
    self->connected = FALSE;
    self->default_credentials_file = NULL;
    self->endpoints = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_webhook_endpoint_free);
    self->tokens = g_ptr_array_new_with_free_func(
        (GDestroyNotify)token_entry_free);
    self->max_body = LC_WEBHOOK_BODY_MAX_DEFAULT;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

LcWebhookChannel *
lc_webhook_channel_new(guint port)
{
    LcWebhookChannel *self;

    self = (LcWebhookChannel *)g_object_new(LC_TYPE_WEBHOOK_CHANNEL, NULL);
    self->port = port;

    return self;
}

void
lc_webhook_channel_set_bind_address(
    LcWebhookChannel *self,
    const gchar      *address
){
    g_return_if_fail(LC_IS_WEBHOOK_CHANNEL(self));

    g_free(self->bind_address);
    self->bind_address = g_strdup(address);
}

void
lc_webhook_channel_set_credentials_file(
    LcWebhookChannel *self,
    const gchar      *path
){
    g_return_if_fail(LC_IS_WEBHOOK_CHANNEL(self));

    g_free(self->default_credentials_file);
    self->default_credentials_file = g_strdup(path);
}

void
lc_webhook_channel_add_endpoint(
    LcWebhookChannel  *self,
    LcWebhookEndpoint *ep
){
    g_return_if_fail(LC_IS_WEBHOOK_CHANNEL(self));
    g_return_if_fail(ep != NULL);

    g_ptr_array_add(self->endpoints, lc_webhook_endpoint_copy(ep));
}

/*
 * lc_webhook_channel_set_max_body:
 *
 * See the header.
 */
void
lc_webhook_channel_set_max_body(
    LcWebhookChannel *self,
    gsize             max_body
){
    g_return_if_fail(LC_IS_WEBHOOK_CHANNEL(self));
    self->max_body = max_body;
}

/*
 * lc_webhook_channel_get_bound_port:
 *
 * See lc-webhook-channel-private.h.
 */
guint
lc_webhook_channel_get_bound_port(LcWebhookChannel *self)
{
    GSList *uris;
    guint port;

    g_return_val_if_fail(LC_IS_WEBHOOK_CHANNEL(self), 0);

    if (self->server == NULL)
        return self->port;
    uris = soup_server_get_uris(self->server);
    port = uris != NULL ? (guint)g_uri_get_port(uris->data) : self->port;
    g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
    return port;
}
