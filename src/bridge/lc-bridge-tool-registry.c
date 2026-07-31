/*
 * lc-bridge-tool-registry.c - Aggregator implementation
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "libreclaw.h"

typedef struct
{
    LcBridge *bridge;              /* borrowed */
    gulong    endpoints_handler;
    gulong    disconnected_handler;
} BridgeRecord;

typedef struct
{
    LcBridgeToolRegistryChangedFn fn;
    gpointer                      user_data;
    gulong                        token;
} Listener;

struct _LcBridgeToolRegistry
{
    gatomicrefcount refcount;

    /* bridge-id (gchar*, owned) → BridgeRecord* (owned).
     * Bridges show up here on register and are removed on
     * unregister or "disconnected". */
    GHashTable     *bridges;

    /* Listener list.  Tokens are allocated monotonically. */
    GSList         *listeners;
    gulong          next_token;
};

static void
bridge_record_free (gpointer data)
{
    BridgeRecord *rec = data;

    if (rec == NULL)
        return;
    /* The bridge weak-pointer auto-clears to NULL on bridge finalize,
     * so a registry that outlives any of its bridges still cleans up
     * gracefully — no signal_handler_disconnect on a dead pointer. */
    if (rec->bridge != NULL)
    {
        g_object_remove_weak_pointer (G_OBJECT (rec->bridge),
                                       (gpointer *) &rec->bridge);
        if (rec->endpoints_handler != 0)
            g_signal_handler_disconnect (rec->bridge,
                                          rec->endpoints_handler);
        if (rec->disconnected_handler != 0)
            g_signal_handler_disconnect (rec->bridge,
                                          rec->disconnected_handler);
    }
    g_free (rec);
}

G_DEFINE_BOXED_TYPE (LcBridgeToolRegistry,
                     lc_bridge_tool_registry,
                     lc_bridge_tool_registry_ref,
                     lc_bridge_tool_registry_unref)

/* ── lifecycle ─────────────────────────────────────────────────────── */

LcBridgeToolRegistry *
lc_bridge_tool_registry_new (void)
{
    LcBridgeToolRegistry *self = g_new0 (LcBridgeToolRegistry, 1);

    g_atomic_ref_count_init (&self->refcount);
    self->bridges = g_hash_table_new_full (g_str_hash, g_str_equal,
                                            g_free, bridge_record_free);
    self->listeners  = NULL;
    self->next_token = 1;
    return self;
}

LcBridgeToolRegistry *
lc_bridge_tool_registry_ref (LcBridgeToolRegistry *self)
{
    g_return_val_if_fail (self != NULL, NULL);
    g_atomic_ref_count_inc (&self->refcount);
    return self;
}

void
lc_bridge_tool_registry_unref (LcBridgeToolRegistry *self)
{
    if (self == NULL)
        return;
    if (!g_atomic_ref_count_dec (&self->refcount))
        return;
    g_clear_pointer (&self->bridges, g_hash_table_unref);
    g_slist_free_full (self->listeners, g_free);
    g_free (self);
}

/* ── notification helpers ─────────────────────────────────────────── */

static void
notify_listeners (LcBridgeToolRegistry *self)
{
    GSList *l;

    for (l = self->listeners; l != NULL; l = l->next)
    {
        Listener *li = l->data;
        if (li->fn != NULL)
            li->fn (self, li->user_data);
    }
}

/* ── bridge signal handlers ───────────────────────────────────────── */

static void
on_bridge_endpoints_changed (LcBridge *bridge, gpointer user_data)
{
    LcBridgeToolRegistry *self = user_data;

    (void) bridge;
    notify_listeners (self);
}

static void
on_bridge_disconnected (LcBridge *bridge, gpointer user_data)
{
    LcBridgeToolRegistry *self = user_data;

    lc_bridge_tool_registry_unregister_bridge (self, bridge);
}

/* ── register / unregister ─────────────────────────────────────────── */

void
lc_bridge_tool_registry_register_bridge (LcBridgeToolRegistry *self,
                                         LcBridge             *bridge)
{
    BridgeRecord *rec;
    const gchar  *bid;

    g_return_if_fail (self != NULL);
    g_return_if_fail (LC_IS_BRIDGE (bridge));

    bid = lc_bridge_get_id (bridge);
    if (bid == NULL)
        return;
    if (g_hash_table_contains (self->bridges, bid))
        return;

    rec = g_new0 (BridgeRecord, 1);
    rec->bridge = bridge;     /* borrowed, tracked via weak pointer */
    g_object_add_weak_pointer (G_OBJECT (bridge),
                                (gpointer *) &rec->bridge);
    rec->endpoints_handler = g_signal_connect (bridge,
                                                "mcp-endpoints-changed",
                                                G_CALLBACK (on_bridge_endpoints_changed),
                                                self);
    rec->disconnected_handler = g_signal_connect (bridge,
                                                   "disconnected",
                                                   G_CALLBACK (on_bridge_disconnected),
                                                   self);
    g_hash_table_insert (self->bridges, g_strdup (bid), rec);
    notify_listeners (self);
}

void
lc_bridge_tool_registry_unregister_bridge (LcBridgeToolRegistry *self,
                                           LcBridge             *bridge)
{
    const gchar *bid;

    g_return_if_fail (self != NULL);
    g_return_if_fail (LC_IS_BRIDGE (bridge));

    bid = lc_bridge_get_id (bridge);
    if (bid == NULL)
        return;
    if (g_hash_table_remove (self->bridges, bid))
        notify_listeners (self);
}

/* ── tool list / route ─────────────────────────────────────────────── */

/* Build a namespaced tool name "<bridge>__<endpoint>__<tool>". */
static gchar *
ns_tool_name (const gchar *bridge_id,
              const gchar *endpoint_id,
              const gchar *tool_name)
{
    return g_strdup_printf ("%s__%s__%s", bridge_id, endpoint_id, tool_name);
}

/* The current iteration uses endpoint metadata only — full tool
 * schemas would require holding an McpClient handle and listing
 * tools on demand.  That belongs in #LcBridgeChannel which knows
 * its McpClient roster; we surface a stub entry per endpoint here
 * so the caller can decide whether to drill in. */
JsonNode *
lc_bridge_tool_registry_list_tools (LcBridgeToolRegistry *self)
{
    g_autoptr(JsonBuilder) b = json_builder_new ();
    GHashTableIter         it;
    gpointer               key, value;

    g_return_val_if_fail (self != NULL, NULL);

    json_builder_begin_array (b);

    g_hash_table_iter_init (&it, self->bridges);
    while (g_hash_table_iter_next (&it, &key, &value))
    {
        const gchar  *bid = key;
        BridgeRecord *rec = value;
        GList        *eps;
        GList        *l;

        eps = lc_bridge_list_mcp_endpoints (rec->bridge);
        for (l = eps; l != NULL; l = l->next)
        {
            LcBridgeMcpEndpointInfo *ep = l->data;
            const gchar *eid = lc_bridge_mcp_endpoint_info_get_endpoint_id (ep);

            json_builder_begin_object (b);
            json_builder_set_member_name (b, "bridge_id");
            json_builder_add_string_value (b, bid);
            json_builder_set_member_name (b, "endpoint_id");
            json_builder_add_string_value (b, eid);
            json_builder_set_member_name (b, "name");
            {
                g_autofree gchar *nsname = ns_tool_name (bid, eid, "*");
                json_builder_add_string_value (b, nsname);
            }
            json_builder_set_member_name (b, "display_name");
            json_builder_add_string_value (b,
                lc_bridge_mcp_endpoint_info_get_display_name (ep));
            json_builder_set_member_name (b, "tool_count");
            json_builder_add_int_value (b,
                lc_bridge_mcp_endpoint_info_get_tool_count (ep));
            json_builder_end_object (b);
        }
        g_list_free_full (eps,
                          (GDestroyNotify) lc_bridge_mcp_endpoint_info_free);
    }

    json_builder_end_array (b);
    return json_builder_get_root (b);
}

LcBridge *
lc_bridge_tool_registry_lookup_route (LcBridgeToolRegistry  *self,
                                      const gchar           *namespaced_tool_name,
                                      const gchar          **out_endpoint_id)
{
    g_auto(GStrv) parts = NULL;
    BridgeRecord *rec;

    g_return_val_if_fail (self != NULL, NULL);
    g_return_val_if_fail (namespaced_tool_name != NULL, NULL);

    parts = g_strsplit (namespaced_tool_name, "__", 3);
    if (parts == NULL || g_strv_length (parts) < 2)
        return NULL;

    rec = g_hash_table_lookup (self->bridges, parts[0]);
    if (rec == NULL)
        return NULL;

    if (out_endpoint_id != NULL)
    {
        /* The caller asked for a pointer to the endpoint id — to
         * keep its lifetime tied to something stable we can't hand
         * back a stack-local strdup.  Return the literal substring
         * from the registry's interned bridge-id table is not
         * possible; instead we intern the second component into the
         * registry's quark table for the caller's convenience. */
        *out_endpoint_id = g_intern_string (parts[1]);
    }
    return rec->bridge;
}

/* ── listeners ─────────────────────────────────────────────────────── */

gulong
lc_bridge_tool_registry_add_listener (LcBridgeToolRegistry          *self,
                                      LcBridgeToolRegistryChangedFn  fn,
                                      gpointer                       user_data)
{
    Listener *li;

    g_return_val_if_fail (self != NULL, 0);
    g_return_val_if_fail (fn != NULL, 0);

    li = g_new0 (Listener, 1);
    li->fn        = fn;
    li->user_data = user_data;
    li->token     = self->next_token++;
    self->listeners = g_slist_append (self->listeners, li);
    return li->token;
}

void
lc_bridge_tool_registry_remove_listener (LcBridgeToolRegistry *self,
                                         gulong                token)
{
    GSList *l;

    g_return_if_fail (self != NULL);
    for (l = self->listeners; l != NULL; l = l->next)
    {
        Listener *li = l->data;
        if (li->token == token)
        {
            self->listeners = g_slist_remove_link (self->listeners, l);
            g_free (li);
            g_slist_free_1 (l);
            return;
        }
    }
}

/* ── live tools/list aggregation ───────────────────────────────────
 *
 * Fan out tools/list to every (bridge, endpoint) pair, then return
 * a flat list of LcBridgeToolInfo once all sub-calls finish.
 *
 * The aggregation context tracks an outstanding-call counter and a
 * GList accumulator.  Each sub-call's completion decrements the
 * counter; when it hits zero we complete the user's GTask.  Bridges
 * that error out are skipped silently — one bridge failing
 * shouldn't take down the whole REST endpoint.  */

typedef struct
{
    GTask  *task;          /* owned ref */
    gint    pending;       /* outstanding async sub-calls */
    GList  *infos;         /* element-type LcBridgeToolInfo (owned) */
    GMutex  lock;          /* guards pending + infos */
} ListLiveCtx;

static ListLiveCtx *
list_live_ctx_new (GTask *task)
{
    ListLiveCtx *ctx = g_new0 (ListLiveCtx, 1);
    ctx->task    = g_object_ref (task);
    ctx->pending = 0;
    ctx->infos   = NULL;
    g_mutex_init (&ctx->lock);
    return ctx;
}

static void
list_live_ctx_free (gpointer data)
{
    ListLiveCtx *ctx = data;
    if (ctx == NULL) return;
    g_list_free_full (ctx->infos, (GDestroyNotify) lc_bridge_tool_info_free);
    g_clear_object (&ctx->task);
    g_mutex_clear (&ctx->lock);
    g_free (ctx);
}

typedef struct
{
    ListLiveCtx *parent;   /* borrowed */
    gchar       *bridge_id;
    gchar       *endpoint_id;
} SubCallCtx;

static void
sub_call_ctx_free (gpointer data)
{
    SubCallCtx *s = data;
    if (s == NULL) return;
    g_free (s->bridge_id);
    g_free (s->endpoint_id);
    g_free (s);
}

/* Free helper: shed each LcBridgeToolInfo, then free the list. */
static void
free_info_list (gpointer data)
{
    g_list_free_full ((GList *) data,
                       (GDestroyNotify) lc_bridge_tool_info_free);
}

/* Complete the user's task with whatever's accumulated.  Called
 * after every sub-call completion; returns early if there are
 * still outstanding sub-calls.  The single GDestroyNotify
 * (free_info_list) deals with both list-and-elements. */
static void
maybe_complete (ListLiveCtx *ctx)
{
    GList *taken;
    GTask *task;

    g_mutex_lock (&ctx->lock);
    if (ctx->pending > 0)
    {
        g_mutex_unlock (&ctx->lock);
        return;
    }
    taken      = ctx->infos;
    ctx->infos = NULL;
    task       = ctx->task;
    ctx->task  = NULL;
    g_mutex_unlock (&ctx->lock);

    g_task_return_pointer (task, taken, free_info_list);
    g_object_unref (task);
}

static void
on_sub_list_done (GObject      *source,
                  GAsyncResult *result,
                  gpointer      user_data)
{
    SubCallCtx       *sub    = user_data;
    ListLiveCtx      *parent = sub->parent;
    g_autoptr(GError) error  = NULL;
    g_autoptr(JsonNode) response = NULL;

    response = lc_bridge_call_mcp_finish (LC_BRIDGE (source), result, &error);
    if (response != NULL && JSON_NODE_HOLDS_OBJECT (response))
    {
        JsonObject *resp_obj = json_node_get_object (response);
        JsonObject *result_obj = NULL;
        JsonArray  *tools_arr  = NULL;

        if (json_object_has_member (resp_obj, "result"))
            result_obj = json_object_get_object_member (resp_obj, "result");
        if (result_obj != NULL
            && json_object_has_member (result_obj, "tools"))
            tools_arr = json_object_get_array_member (result_obj, "tools");

        if (tools_arr != NULL)
        {
            guint n = json_array_get_length (tools_arr);
            guint i;
            for (i = 0; i < n; i++)
            {
                JsonObject *t = json_array_get_object_element (tools_arr, i);
                const gchar *name;
                const gchar *desc = NULL;
                JsonObject  *schema = NULL;
                LcBridgeToolInfo *info;

                if (t == NULL || !json_object_has_member (t, "name"))
                    continue;
                name = json_object_get_string_member (t, "name");
                if (json_object_has_member (t, "description"))
                    desc = json_object_get_string_member (t, "description");
                if (json_object_has_member (t, "inputSchema"))
                {
                    JsonNode *sn = json_object_get_member (t, "inputSchema");
                    if (sn != NULL && JSON_NODE_HOLDS_OBJECT (sn))
                        schema = json_node_get_object (sn);
                }
                info = lc_bridge_tool_info_new (sub->bridge_id,
                                                 sub->endpoint_id,
                                                 name, desc, schema);
                g_mutex_lock (&parent->lock);
                parent->infos = g_list_prepend (parent->infos, info);
                g_mutex_unlock (&parent->lock);
            }
        }
    }
    else if (error != NULL)
    {
        g_info ("bridge-tool-registry: %s/%s tools/list failed: %s",
                sub->bridge_id, sub->endpoint_id, error->message);
    }

    g_mutex_lock (&parent->lock);
    parent->pending--;
    g_mutex_unlock (&parent->lock);

    sub_call_ctx_free (sub);
    maybe_complete (parent);
}

/* Build a JSON-RPC tools/list request for a given correlation id. */
static JsonNode *
build_tools_list_request (const gchar *id)
{
    g_autoptr(JsonBuilder) b = json_builder_new ();
    json_builder_begin_object (b);
    json_builder_set_member_name (b, "jsonrpc");
    json_builder_add_string_value (b, "2.0");
    json_builder_set_member_name (b, "id");
    json_builder_add_string_value (b, id);
    json_builder_set_member_name (b, "method");
    json_builder_add_string_value (b, "tools/list");
    json_builder_set_member_name (b, "params");
    json_builder_begin_object (b);
    json_builder_end_object (b);
    json_builder_end_object (b);
    return json_builder_get_root (b);
}

void
lc_bridge_tool_registry_list_tools_live_async (
    LcBridgeToolRegistry *self,
    GCancellable         *cancellable,
    GAsyncReadyCallback   callback,
    gpointer              user_data)
{
    /* Our own reference, dropped on every return path.  g_task_new()
     * hands back a ref; ctx takes a second one and maybe_complete()
     * releases only that one, so without this the GTask (and through
     * its task-data, the whole ListLiveCtx) leaks on every call. */
    g_autoptr(GTask) task = NULL;
    ListLiveCtx     *ctx;
    GHashTableIter   it;
    gpointer         key, value;
    guint64          corr = 1;

    g_return_if_fail (self != NULL);

    /* LcBridgeToolRegistry is a boxed type, not a GObject, so we
     * pass NULL as the source-object — GTask requires a GObject* or
     * NULL.  Callers retrieve the registry via their own context. */
    task = g_task_new (NULL, cancellable, callback, user_data);
    ctx  = list_live_ctx_new (task);
    g_task_set_task_data (task, ctx, list_live_ctx_free);

    /* Iterate every (bridge, endpoint) pair, dispatch tools/list.
     * Increment pending under the lock before each call so a
     * synchronous error path can't race us to maybe_complete. */
    g_mutex_lock (&ctx->lock);
    g_hash_table_iter_init (&it, self->bridges);
    while (g_hash_table_iter_next (&it, &key, &value))
    {
        BridgeRecord *rec = value;
        GList        *eps;
        GList        *l;

        if (rec->bridge == NULL)
            continue;
        eps = lc_bridge_list_mcp_endpoints (rec->bridge);
        for (l = eps; l != NULL; l = l->next)
        {
            LcBridgeMcpEndpointInfo *ep = l->data;
            const gchar *eid = lc_bridge_mcp_endpoint_info_get_endpoint_id (ep);
            SubCallCtx  *sub;
            g_autoptr(JsonNode) req = NULL;
            g_autofree gchar *id_str = NULL;

            sub = g_new0 (SubCallCtx, 1);
            sub->parent      = ctx;
            sub->bridge_id   = g_strdup (lc_bridge_get_id (rec->bridge));
            sub->endpoint_id = g_strdup (eid);

            id_str = g_strdup_printf ("tl-%" G_GUINT64_FORMAT, corr++);
            req    = build_tools_list_request (id_str);

            ctx->pending++;
            lc_bridge_call_mcp_async (rec->bridge, eid, req,
                                       cancellable,
                                       on_sub_list_done, sub);
        }
        g_list_free_full (eps,
                          (GDestroyNotify) lc_bridge_mcp_endpoint_info_free);
    }
    /* If there were zero (bridge, endpoint) pairs, complete now
     * with the empty list. */
    if (ctx->pending == 0)
    {
        g_mutex_unlock (&ctx->lock);
        maybe_complete (ctx);
        return;
    }
    g_mutex_unlock (&ctx->lock);
}

GList *
lc_bridge_tool_registry_list_tools_live_finish (
    LcBridgeToolRegistry *self,
    GAsyncResult         *result,
    GError              **error)
{
    /* @self is accepted for API symmetry with the async starter but
     * is intentionally NOT load-bearing — the GTask carries the
     * aggregated list as its propagate-pointer payload, and the
     * registry isn't a GObject so it cannot be the task's source
     * (boxed types can't be GTask source-objects).  Callers that
     * receive the GAsyncResult from a different context (no
     * registry handle nearby) may pass NULL. */
    (void) self;
    g_return_val_if_fail (G_IS_TASK (result), NULL);
    return g_task_propagate_pointer (G_TASK (result), error);
}
