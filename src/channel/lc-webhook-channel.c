/*
 * lc-webhook-channel.c - HTTP webhook channel implementation
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

#include <libsoup/soup.h>
#include <yaml-glib.h>
#include <string.h>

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
    if (!yaml_parser_load_from_file(parser, path, error))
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

        te = g_slice_new0(TokenEntry);
        te->name  = g_strdup(name);
        te->value = g_strdup(value);
        g_ptr_array_add(tokens, te);
    }

    return TRUE;
}

/**
 * validate_token:
 * @self: the webhook channel
 * @token: the bearer token to validate
 *
 * Checks the token against all loaded tokens.
 *
 * Returns: the token name if valid, or %NULL if invalid
 */
static const gchar *
validate_token(LcWebhookChannel *self, const gchar *token)
{
    guint i;

    if (token == NULL || self->tokens == NULL)
        return NULL;

    for (i = 0; i < self->tokens->len; i++) {
        TokenEntry *te = g_ptr_array_index(self->tokens, i);
        if (g_strcmp0(te->value, token) == 0)
            return te->name;
    }

    return NULL;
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

static void
on_http_request(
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
    const gchar *token_name = NULL;
    g_autofree gchar *owned_token_name = NULL;
    SoupMessageBody *body;
    g_autoptr(GBytes) body_bytes = NULL;
    const gchar *body_data;
    gsize body_len;
    g_autofree gchar *body_str = NULL;

    (void)server;

    /* Only accept POST */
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

    /* Extract bearer token from header or query param */
    req_headers = soup_server_message_get_request_headers(msg);
    auth_header = soup_message_headers_get_one(req_headers, "Authorization");
    if (auth_header != NULL && g_str_has_prefix(auth_header, "Bearer ")) {
        token = auth_header + 7; /* skip "Bearer " */
    }

    if (token == NULL && query != NULL) {
        token = g_hash_table_lookup(query, "token");
    }

    if (token == NULL) {
        send_json(msg, 401, "{\"error\":\"Missing authentication token\"}");
        return;
    }

    /* Validate token — check per-endpoint override first */
    {
        const gchar *ep_creds = lc_webhook_endpoint_get_credentials_file(ep);

        if (ep_creds != NULL) {
            /* Per-endpoint tokens: load on-demand (credential files
             * are small and webhook requests are typically infrequent) */
            g_autoptr(GPtrArray) ep_tokens =
                g_ptr_array_new_with_free_func(
                    (GDestroyNotify)token_entry_free);
            GError *err = NULL;

            if (!load_tokens_from_file(ep_creds, ep_tokens, &err)) {
                g_warning("Webhook '%s': failed to load endpoint credentials: %s",
                          lc_webhook_endpoint_get_name(ep),
                          err ? err->message : "unknown");
                g_clear_error(&err);
                send_json(msg, 500, "{\"error\":\"Credential loading failed\"}");
                return;
            }

            {
                guint ti;
                for (ti = 0; ti < ep_tokens->len; ti++) {
                    TokenEntry *te = g_ptr_array_index(ep_tokens, ti);
                    if (g_strcmp0(te->value, token) == 0) {
                        owned_token_name = g_strdup(te->name);
                        break;
                    }
                }
            }

            if (owned_token_name == NULL) {
                g_info("Webhook '%s': invalid token from endpoint credentials",
                       lc_webhook_endpoint_get_name(ep));
                send_json(msg, 401, "{\"error\":\"Invalid token\"}");
                return;
            }

            token_name = owned_token_name;

        } else {
            /* Default channel-level tokens */
            token_name = validate_token(self, token);
            if (token_name == NULL) {
                g_info("Webhook: invalid token for endpoint '%s'",
                       lc_webhook_endpoint_get_name(ep));
                send_json(msg, 401, "{\"error\":\"Invalid token\"}");
                return;
            }
        }
    }

    /* Extract request body */
    body = soup_server_message_get_request_body(msg);
    if (body == NULL) {
        send_json(msg, 400, "{\"error\":\"Empty request body\"}");
        return;
    }

    body_bytes = soup_message_body_flatten(body);
    if (body_bytes == NULL) {
        send_json(msg, 400, "{\"error\":\"Empty request body\"}");
        return;
    }

    body_data = g_bytes_get_data(body_bytes, &body_len);
    if (body_data == NULL || body_len == 0) {
        send_json(msg, 400, "{\"error\":\"Empty request body\"}");
        return;
    }

    /* NUL-terminate the body */
    body_str = g_strndup(body_data, body_len);

    g_info("Webhook '%s': received %zu bytes (token: %s)",
           lc_webhook_endpoint_get_name(ep), body_len,
           token_name ? token_name : "unknown");

    /* Emit signal — lc-app.c handles all processing and routing */
    g_signal_emit(self, signals[SIGNAL_REQUEST_RECEIVED], 0,
                  ep, body_str, token_name);

    /* Respond 200 immediately (processing is async) */
    send_json(msg, 200, "{\"status\":\"accepted\"}");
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

static void
lc_webhook_channel_connect_async(
    LcChannel          *channel,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    LcWebhookChannel *self = LC_WEBHOOK_CHANNEL(channel);
    g_autoptr(GTask) task = NULL;
    GError *error = NULL;

    (void)cancellable;

    task = g_task_new(self, NULL, cb, data);
    g_task_set_source_tag(task, lc_webhook_channel_connect_async);

    /* Load default tokens */
    if (self->default_credentials_file != NULL) {
        if (!load_tokens_from_file(self->default_credentials_file,
                                   self->tokens, &error)) {
            g_warning("Webhook: failed to load credentials: %s",
                      error->message);
            g_task_return_error(task, error);
            return;
        }
        g_message("Webhook: loaded %u tokens from %s",
                  self->tokens->len, self->default_credentials_file);
    }

    if (self->tokens->len == 0) {
        g_warning("Webhook: no tokens loaded — all requests will be rejected");
    }

    /* Create SoupServer and register handlers */
    self->server = soup_server_new(NULL, NULL);

    /* Register a catch-all handler; we route by path in the callback */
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
              self->port, self->endpoints->len);

    g_task_return_boolean(task, TRUE);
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
