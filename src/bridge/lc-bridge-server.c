/*
 * lc-bridge-server.c - Bridge listener (standalone SoupServer)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * v0.21.0 design choice: the bridge listens on its own libsoup3
 * SoupServer rather than attaching to the existing LcApiServer.
 * Keeps responsibility split (REST API vs realtime tunnel) and lets
 * deployments expose them on different network segments.  A future
 * version may add an attach() flavour that shares an api-server port.
 */

#include "libreclaw.h"
#include "util/lc-guarded-file.h"
#include "api/lc-api-key-private.h"
#include "util/lc-secret.h"

#include <libsoup/soup.h>
#include <string.h>
#include <yaml-glib.h>
#include "util/lc-source.h"

/* Forward-decl from lc-api-server (we only need the function ptr,
 * not the GObject struct — it lets us reuse the existing key loader
 * later).  We don't include lc-api-server.h here because that pulls
 * in a lot more than we need for v1's standalone-listener path. */

struct _LcBridgeServer
{
    GObject parent_instance;

    LcChannelManager     *channel_manager;     /* borrowed */
    LcBridgeToolRegistry *registry;            /* borrowed */
    SoupServer           *server;              /* owned */
    GPtrArray            *api_keys;            /* element-type LcApiKey, owned */

    gchar                *path;                /* owned */
    gchar                *agent_name;          /* owned; nullable */
    guint                 max_connections;
    guint                 active_connections;
    guint64               next_bridge_seq;
    LcApiRateLimiter     *rate_limiter;        /* owned (#799) */
};

G_DEFINE_TYPE (LcBridgeServer, lc_bridge_server, G_TYPE_OBJECT)

/* ── auth ─────────────────────────────────────────────────────────── */

/*
 * auth_lookup:
 *
 * The key @bearer names, compared in constant time against every key
 * (VENTURE #799: strcmp() stopped at the first differing byte, which
 * times how much of a key the caller already has).  An expired key is
 * no key.
 */
static LcApiKey *
auth_lookup (LcBridgeServer *self, const gchar *bearer)
{
    LcApiKey *found = NULL;
    guint i;

    if (bearer == NULL || bearer[0] == '\0' || self->api_keys == NULL)
        return NULL;
    for (i = 0; i < self->api_keys->len; i++)
    {
        LcApiKey *k = g_ptr_array_index (self->api_keys, i);

        if (lc_secret_equals (lc_api_key_get_key (k), bearer) &&
            found == NULL)
            found = k;
    }
    if (found != NULL && lc_api_key_is_expired (found, 0))
        return NULL;
    return found;
}

/*
 * A bridge's channel has gone: count it out, and take it out of the
 * channel manager and the tool registry.  The counter was incremented
 * on every accept and decremented never, so after max_connections
 * connects in the daemon's life every bridge was refused; and a dead
 * channel stayed registered, its tools still offered.
 */
static void
on_bridge_disconnected (LcBridge *bridge,
                        gpointer  user_data)
{
    LcBridgeServer *self = user_data;
    g_autoptr(LcBridgeChannel) hold = g_object_ref (LC_BRIDGE_CHANNEL (bridge));
    g_autofree gchar *id = g_strdup (lc_channel_get_id (LC_CHANNEL (bridge)));

    g_signal_handlers_disconnect_by_func (bridge, on_bridge_disconnected,
                                          self);
    if (self->active_connections > 0)
        self->active_connections--;
    if (self->registry != NULL)
        lc_bridge_tool_registry_unregister_bridge (self->registry, bridge);
    if (self->channel_manager != NULL)
        lc_channel_manager_unregister (self->channel_manager, id);
}

static const gchar *
extract_bearer (SoupServerMessage *msg)
{
    SoupMessageHeaders *headers;
    const gchar *auth;

    headers = soup_server_message_get_request_headers (msg);
    auth = soup_message_headers_get_one (headers, "Authorization");
    if (auth == NULL)
        return NULL;
    if (g_str_has_prefix (auth, "Bearer "))
        return auth + 7;
    return NULL;
}

/* ── upgrade handler ──────────────────────────────────────────────── */

static void
on_ws_connection_dispatch (SoupServer              *server,
                           SoupServerMessage       *msg,
                           const char              *path,
                           SoupWebsocketConnection *connection,
                           gpointer                 user_data);

/*
 * A SoupServer handler runs from a socket source on the app's context
 * with nothing pushed, so what the request starts (a turn's GTask, an
 * lc_ timer) would report to the global default under an embedded host
 * on its own context (VENTURE #887).  The handler runs inside that
 * context instead.
 */
static void
on_ws_connection (SoupServer              *server,
                  SoupServerMessage       *msg,
                  const char              *path,
                  SoupWebsocketConnection *connection,
                  gpointer                 user_data)
{
    GMainContext *pushed = lc_source_enter_dispatch_context();

    on_ws_connection_dispatch(server, msg, path, connection, user_data);
    lc_source_leave_dispatch_context(pushed);
}

static void
on_ws_connection_dispatch (SoupServer              *server,
                           SoupServerMessage       *msg,
                           const char              *path,
                           SoupWebsocketConnection *connection,
                           gpointer                 user_data)
{
    LcBridgeServer *self = user_data;
    g_autofree gchar *bid = NULL;
    LcBridgeChannel *ch;
    LcApiKey *key;
    const gchar *bearer;
    const gchar *key_name;

    (void) server;
    (void) msg;
    (void) path;

    bearer = extract_bearer (msg);
    key    = auth_lookup (self, bearer);
    if (key == NULL || !lc_api_key_has_scope (key, "bridge"))
    {
        soup_websocket_connection_close (connection,
                                          SOUP_WEBSOCKET_CLOSE_POLICY_VIOLATION,
                                          "auth required");
        return;
    }

    /* The key's own limits, as the API server holds it to them (#799). */
    if (!lc_api_key_allows_address (
            key, soup_server_message_get_remote_address (msg)))
    {
        soup_websocket_connection_close (connection,
                                          SOUP_WEBSOCKET_CLOSE_POLICY_VIOLATION,
                                          "address not allowed for this key");
        return;
    }
    if (!lc_api_rate_limiter_check (self->rate_limiter, key))
    {
        soup_websocket_connection_close (connection,
                                          SOUP_WEBSOCKET_CLOSE_POLICY_VIOLATION,
                                          "rate limit exceeded");
        return;
    }

    if (self->max_connections > 0
        && self->active_connections >= self->max_connections)
    {
        soup_websocket_connection_close (connection,
                                          SOUP_WEBSOCKET_CLOSE_SERVER_ERROR,
                                          "max bridges reached");
        return;
    }

    key_name = lc_api_key_get_name (key);
    bid = g_strdup_printf ("bridge:%s:%" G_GUINT64_FORMAT,
                            key_name != NULL ? key_name : "anon",
                            self->next_bridge_seq++);

    ch = lc_bridge_channel_new_for_connection (bid, connection);
    if (self->agent_name != NULL)
        lc_bridge_channel_set_agent_name (ch, self->agent_name);
    if (self->channel_manager != NULL)
        lc_channel_manager_register (self->channel_manager, LC_CHANNEL (ch));
    if (self->registry != NULL)
        lc_bridge_tool_registry_register_bridge (self->registry,
                                                  LC_BRIDGE (ch));

    self->active_connections++;
    g_signal_connect_object (ch, "disconnected",
                             G_CALLBACK (on_bridge_disconnected), self, 0);
    lc_bridge_channel_start (ch);

    /* The channel manager and registry now hold refs (channel manager
     * via its hashtable, registry via signal connections that borrow
     * — so we still need to drop our ref but channel manager ref'd it
     * via register).  The channel manager keeps it alive. */
    g_object_unref (ch);
}

/* ── public API ────────────────────────────────────────────────────── */

LcBridgeServer *
lc_bridge_server_new (LcChannelManager     *channel_manager,
                      LcBridgeToolRegistry *registry)
{
    LcBridgeServer *self = g_object_new (LC_TYPE_BRIDGE_SERVER, NULL);
    self->channel_manager = channel_manager;
    self->registry        = registry;
    return self;
}

/*
 * lc_bridge_server_set_api_keys:
 * @self: an #LcBridgeServer
 * @keys: (transfer none) (element-type LcApiKey): keys to accept
 *
 * Replaces the bridge's API key set.  Each key whose scope set
 * includes "bridge" may authenticate a bridge connection.  Deep-copies
 * the array.
 */
void
lc_bridge_server_set_api_keys (LcBridgeServer *self, GPtrArray *keys)
{
    guint i;

    g_return_if_fail (LC_IS_BRIDGE_SERVER (self));

    if (self->api_keys != NULL)
        g_ptr_array_unref (self->api_keys);
    self->api_keys = g_ptr_array_new_with_free_func (
        (GDestroyNotify) lc_api_key_free);

    if (keys == NULL)
        return;
    for (i = 0; i < keys->len; i++)
    {
        LcApiKey *k = g_ptr_array_index (keys, i);
        g_ptr_array_add (self->api_keys, lc_api_key_copy (k));
    }
}

/*
 * lc_bridge_server_start:
 * @self: an #LcBridgeServer
 * @bind_address: address to bind, e.g. "127.0.0.1" or "0.0.0.0"
 * @port: TCP port (0 = pick an ephemeral one)
 * @error: (nullable): return location
 *
 * Starts the underlying SoupServer.  Returns %FALSE on failure.
 *
 * Returns: %TRUE on success
 */
gboolean
lc_bridge_server_start (LcBridgeServer *self,
                        const gchar    *bind_address,
                        guint           port,
                        GError        **error)
{
    GSocketAddress *addr;
    GInetAddress   *inet;
    gboolean        ok;

    g_return_val_if_fail (LC_IS_BRIDGE_SERVER (self), FALSE);

    if (self->server == NULL)
        self->server = soup_server_new ("server-header", "libreclaw-bridge",
                                         NULL);

    /* Only register the websocket handler.  Registering a
     * conflicting plain-HTTP handler at the same path causes libsoup
     * to short-circuit before the Upgrade negotiation runs. */
    soup_server_add_websocket_handler (self->server,
                                        self->path != NULL
                                            ? self->path
                                            : "/api/v1/bridge",
                                        NULL, NULL,
                                        on_ws_connection, self, NULL);

    inet = g_inet_address_new_from_string (bind_address != NULL
                                              ? bind_address
                                              : "127.0.0.1");
    if (inet == NULL)
    {
        g_set_error (error, LC_BRIDGE_ERROR, LC_BRIDGE_ERROR_TRANSPORT,
                     "invalid bind address \"%s\"",
                     bind_address != NULL ? bind_address : "");
        return FALSE;
    }
    addr = g_inet_socket_address_new (inet, (guint16) port);
    g_object_unref (inet);

    /* SOUP_SERVER_LISTEN_IPV4_ONLY may NOT be combined with a fully
     * resolved GInetSocketAddress (libsoup asserts).  Pass 0 — the
     * address already encodes the family. */
    ok = soup_server_listen (self->server, addr, 0, error);
    g_object_unref (addr);
    return ok;
}

void
lc_bridge_server_stop (LcBridgeServer *self)
{
    g_return_if_fail (LC_IS_BRIDGE_SERVER (self));
    if (self->server != NULL)
        soup_server_disconnect (self->server);
}

/*
 * lc_bridge_server_get_port:
 * @self: an #LcBridgeServer
 *
 * Returns the TCP port the underlying SoupServer is listening on, or
 * 0 if not started.  Useful when started with port 0 (ephemeral) so
 * the caller can advertise the actual bound port.
 *
 * Returns: bound port, or 0 if not listening
 */
guint
lc_bridge_server_get_port (LcBridgeServer *self)
{
    GSList *uris;
    guint   port = 0;

    g_return_val_if_fail (LC_IS_BRIDGE_SERVER (self), 0);
    if (self->server == NULL)
        return 0;
    uris = soup_server_get_uris (self->server);
    if (uris != NULL)
    {
        GUri *uri = uris->data;
        gint  raw = g_uri_get_port (uri);
        if (raw > 0)
            port = (guint) raw;
        g_slist_free_full (uris, (GDestroyNotify) g_uri_unref);
    }
    return port;
}

gboolean
lc_bridge_server_load_credentials (LcBridgeServer *self,
                                   const gchar    *path,
                                   GError        **error)
{
    g_autoptr(YamlParser)   parser   = NULL;
    g_autoptr(YamlDocument) document = NULL;
    g_autoptr(GPtrArray)    keys     = NULL;
    g_autofree gchar       *expanded = NULL;
    YamlNode     *root_node;
    YamlMapping  *root_map;
    YamlSequence *keys_seq;
    guint         i, n;

    g_return_val_if_fail (LC_IS_BRIDGE_SERVER (self), FALSE);
    g_return_val_if_fail (path != NULL, FALSE);

    /* Tilde-expand to mirror the api-server credentials loader. */
    if (path[0] == '~' && (path[1] == '/' || path[1] == '\0'))
    {
        expanded = g_build_filename (g_get_home_dir (), path + 2, NULL);
        path = expanded;
    }

    parser = yaml_parser_new ();
    if (!lc_guarded_yaml_load (parser, path, error))
        return FALSE;

    document = yaml_parser_dup_document (parser, 0);
    if (document == NULL)
    {
        g_set_error_literal (error, LC_BRIDGE_ERROR,
                             LC_BRIDGE_ERROR_INVALID_PAYLOAD,
                             "bridge credentials file is empty or invalid");
        return FALSE;
    }

    root_node = yaml_document_get_root (document);
    if (root_node == NULL ||
        yaml_node_get_node_type (root_node) != YAML_NODE_MAPPING)
    {
        g_set_error_literal (error, LC_BRIDGE_ERROR,
                             LC_BRIDGE_ERROR_INVALID_PAYLOAD,
                             "bridge credentials file has no root mapping");
        return FALSE;
    }

    root_map = yaml_node_get_mapping (root_node);
    keys_seq = yaml_mapping_get_sequence_member (root_map, "keys");
    if (keys_seq == NULL)
    {
        g_set_error_literal (error, LC_BRIDGE_ERROR,
                             LC_BRIDGE_ERROR_INVALID_PAYLOAD,
                             "bridge credentials file has no 'keys' sequence");
        return FALSE;
    }

    keys = g_ptr_array_new_with_free_func ((GDestroyNotify) lc_api_key_free);
    n = yaml_sequence_get_length (keys_seq);
    for (i = 0; i < n; i++)
    {
        YamlMapping *entry;
        const gchar *name;
        const gchar *key;
        const gchar *rate_limit;
        GStrv        scopes      = NULL;
        GStrv        allowed_ips = NULL;
        LcApiKey    *ak;

        entry = yaml_sequence_get_mapping_element (keys_seq, i);
        if (entry == NULL)
            continue;

        name = yaml_mapping_get_string_member (entry, "name");
        key  = yaml_mapping_get_string_member (entry, "key");
        if (name == NULL || key == NULL)
        {
            g_warning ("bridge credentials: skipping entry %u "
                       "(missing name/key)", i);
            continue;
        }

        rate_limit = yaml_mapping_get_string_member (entry, "rate_limit");

        {
            YamlSequence *scope_seq;

            scope_seq = yaml_mapping_get_sequence_member (entry, "scopes");
            if (scope_seq != NULL)
            {
                guint j, slen = yaml_sequence_get_length (scope_seq);
                scopes = g_new0 (gchar *, slen + 1);
                for (j = 0; j < slen; j++)
                    scopes[j] = g_strdup (
                        yaml_sequence_get_string_element (scope_seq, j));
            }
        }

        {
            YamlSequence *ip_seq;

            ip_seq = yaml_mapping_get_sequence_member (entry, "allowed_ips");
            if (ip_seq != NULL)
            {
                guint j, ilen = yaml_sequence_get_length (ip_seq);
                allowed_ips = g_new0 (gchar *, ilen + 1);
                for (j = 0; j < ilen; j++)
                    allowed_ips[j] = g_strdup (
                        yaml_sequence_get_string_element (ip_seq, j));
            }
        }

        if (scopes == NULL)
        {
            /* Default to bridge-only when no scopes are listed.  Less
             * surprising for the bridge case than the api-server's
             * read-only default. */
            scopes = g_new0 (gchar *, 2);
            scopes[0] = g_strdup ("bridge");
        }

        ak = lc_api_key_new (name, key, scopes, rate_limit, allowed_ips);
        lc_api_key_warn_rate_limit (ak, path);
        g_ptr_array_add (keys, ak);

        g_strfreev (scopes);
        g_strfreev (allowed_ips);
    }

    lc_bridge_server_set_api_keys (self, keys);
    g_info ("Loaded %u bridge key(s) from %s", keys->len, path);
    return TRUE;
}

void
lc_bridge_server_attach (LcBridgeServer *self,
                         LcApiServer    *api_server,
                         const gchar    *path)
{
    /* v1 doesn't support attach-mode (see file header).  Store the
     * path so a later attach implementation can re-use it. */
    (void) api_server;
    g_return_if_fail (LC_IS_BRIDGE_SERVER (self));
    g_free (self->path);
    self->path = g_strdup (path != NULL ? path : "/api/v1/bridge");
}

void
lc_bridge_server_set_max_connections (LcBridgeServer *self,
                                      guint           max_connections)
{
    g_return_if_fail (LC_IS_BRIDGE_SERVER (self));
    self->max_connections = max_connections;
}

void
lc_bridge_server_set_agent_name (LcBridgeServer *self,
                                 const gchar    *agent_name)
{
    g_return_if_fail (LC_IS_BRIDGE_SERVER (self));

    g_free (self->agent_name);
    self->agent_name = (agent_name != NULL && agent_name[0] != '\0')
                          ? g_strdup (agent_name)
                          : NULL;
}

/* ── lifecycle ────────────────────────────────────────────────────── */

static void
lc_bridge_server_finalize (GObject *object)
{
    LcBridgeServer *self = LC_BRIDGE_SERVER (object);

    if (self->server != NULL)
        soup_server_disconnect (self->server);
    g_clear_object (&self->server);
    g_clear_pointer (&self->api_keys, g_ptr_array_unref);
    g_clear_pointer (&self->rate_limiter, lc_api_rate_limiter_free);
    g_free (self->path);
    g_free (self->agent_name);
    G_OBJECT_CLASS (lc_bridge_server_parent_class)->finalize (object);
}

static void
lc_bridge_server_class_init (LcBridgeServerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);
    object_class->finalize = lc_bridge_server_finalize;
}

static void
lc_bridge_server_init (LcBridgeServer *self)
{
    self->path             = g_strdup ("/api/v1/bridge");
    self->max_connections  = 0;
    self->next_bridge_seq  = 1;
    self->rate_limiter     = lc_api_rate_limiter_new ();
}
