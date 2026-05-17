/*
 * test-bridge-tool-registry.c - Unit tests for LcBridgeToolRegistry
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Uses an in-test mock LcBridge implementation so the registry's
 * behaviour can be exercised without bringing up real WebSocket
 * channels.
 */

#include "libreclaw.h"

#include <string.h>

/* ── mock LcBridge ────────────────────────────────────────────────── */

#define TEST_TYPE_MOCK_BRIDGE (test_mock_bridge_get_type ())
G_DECLARE_FINAL_TYPE (TestMockBridge, test_mock_bridge,
                      TEST, MOCK_BRIDGE, GObject)

struct _TestMockBridge
{
    GObject parent_instance;
    gchar  *id;
    GList  *endpoints;       /* element-type LcBridgeMcpEndpointInfo* (owned) */
};

static void test_mock_bridge_iface_init (LcBridgeInterface *iface);

G_DEFINE_TYPE_WITH_CODE (TestMockBridge, test_mock_bridge, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE (LC_TYPE_BRIDGE, test_mock_bridge_iface_init))

static void
test_mock_bridge_finalize (GObject *object)
{
    TestMockBridge *self = TEST_MOCK_BRIDGE (object);
    g_free (self->id);
    g_list_free_full (self->endpoints,
                       (GDestroyNotify) lc_bridge_mcp_endpoint_info_free);
    G_OBJECT_CLASS (test_mock_bridge_parent_class)->finalize (object);
}

static void
test_mock_bridge_class_init (TestMockBridgeClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);
    object_class->finalize = test_mock_bridge_finalize;
}

static void
test_mock_bridge_init (TestMockBridge *self)
{
    (void) self;
}

static const gchar *
mb_get_id (LcBridge *bridge)
{
    return TEST_MOCK_BRIDGE (bridge)->id;
}

static GList *
mb_list_mcp_endpoints (LcBridge *bridge)
{
    TestMockBridge *self = TEST_MOCK_BRIDGE (bridge);
    GList *out = NULL;
    GList *l;

    for (l = self->endpoints; l != NULL; l = l->next)
        out = g_list_prepend (out, lc_bridge_mcp_endpoint_info_copy (l->data));
    return g_list_reverse (out);
}

static void
mb_call_mcp_async (LcBridge            *bridge,
                   const gchar         *endpoint_id,
                   JsonNode            *request,
                   GCancellable        *cancellable,
                   GAsyncReadyCallback  callback,
                   gpointer             user_data)
{
    g_autoptr(GTask) task = g_task_new (bridge, cancellable, callback, user_data);
    (void) endpoint_id;
    (void) request;
    /* Return an empty success object — registry tests don't exercise
     * the call payload. */
    g_task_return_pointer (task, json_node_new (JSON_NODE_OBJECT),
                            (GDestroyNotify) json_node_unref);
}

static JsonNode *
mb_call_mcp_finish (LcBridge *bridge, GAsyncResult *result, GError **error)
{
    (void) bridge;
    return g_task_propagate_pointer (G_TASK (result), error);
}

static void
mb_disconnect_async (LcBridge            *bridge,
                     GCancellable        *cancellable,
                     GAsyncReadyCallback  callback,
                     gpointer             user_data)
{
    g_autoptr(GTask) task = g_task_new (bridge, cancellable, callback, user_data);
    lc_bridge_emit_disconnected (bridge);
    g_task_return_boolean (task, TRUE);
}

static gboolean
mb_disconnect_finish (LcBridge *bridge, GAsyncResult *result, GError **error)
{
    (void) bridge;
    return g_task_propagate_boolean (G_TASK (result), error);
}

static void
test_mock_bridge_iface_init (LcBridgeInterface *iface)
{
    iface->get_id             = mb_get_id;
    iface->list_mcp_endpoints = mb_list_mcp_endpoints;
    iface->call_mcp_async     = mb_call_mcp_async;
    iface->call_mcp_finish    = mb_call_mcp_finish;
    iface->disconnect_async   = mb_disconnect_async;
    iface->disconnect_finish  = mb_disconnect_finish;
}

static TestMockBridge *
mock_bridge_new (const gchar *id)
{
    TestMockBridge *self = g_object_new (TEST_TYPE_MOCK_BRIDGE, NULL);
    self->id = g_strdup (id);
    return self;
}

static void
mock_bridge_add_endpoint (TestMockBridge *self,
                          const gchar    *endpoint_id,
                          const gchar    *name)
{
    self->endpoints = g_list_append (self->endpoints,
        lc_bridge_mcp_endpoint_info_new (endpoint_id, name, 1, 0, 0));
}

/* ── listener counter ─────────────────────────────────────────────── */

typedef struct
{
    guint fires;
} ListenerCtx;

static void
listener_cb (LcBridgeToolRegistry *registry, gpointer user_data)
{
    ListenerCtx *ctx = user_data;
    (void) registry;
    ctx->fires++;
}

/* ── lifecycle / refcount ─────────────────────────────────────────── */

static void
test_new_initial_state (void)
{
    g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
    g_autoptr(JsonNode) tools;

    g_assert_nonnull (reg);
    tools = lc_bridge_tool_registry_list_tools (reg);
    g_assert_true (JSON_NODE_HOLDS_ARRAY (tools));
    g_assert_cmpuint (json_array_get_length (json_node_get_array (tools)),
                     ==, 0);
}

static void
test_ref_unref_lifecycle (void)
{
    LcBridgeToolRegistry *reg = lc_bridge_tool_registry_new ();
    LcBridgeToolRegistry *r2 = lc_bridge_tool_registry_ref (reg);

    g_assert_true (reg == r2);
    lc_bridge_tool_registry_unref (reg);   /* drops one ref          */
    /* Still alive — drop the second */
    lc_bridge_tool_registry_unref (r2);
}

static void
test_unref_null_safe (void)
{
    lc_bridge_tool_registry_unref (NULL);
}

/* ── register / unregister ────────────────────────────────────────── */

static void
test_register_then_list (void)
{
    g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
    g_autoptr(TestMockBridge) bridge = mock_bridge_new ("bridge-a");
    g_autoptr(JsonNode) tools;
    JsonArray *arr;
    JsonObject *first;

    mock_bridge_add_endpoint (bridge, "cmacs",  "cmacs editor");
    mock_bridge_add_endpoint (bridge, "shell",  NULL);

    lc_bridge_tool_registry_register_bridge (reg, LC_BRIDGE (bridge));

    tools = lc_bridge_tool_registry_list_tools (reg);
    g_assert_nonnull (tools);
    arr = json_node_get_array (tools);
    g_assert_cmpuint (json_array_get_length (arr), ==, 2);

    /* The registry surfaces each endpoint with its bridge id. */
    first = json_array_get_object_element (arr, 0);
    g_assert_cmpstr (json_object_get_string_member (first, "bridge_id"),
                     ==, "bridge-a");
}

static void
test_register_duplicate_is_noop (void)
{
    g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
    g_autoptr(TestMockBridge) bridge = mock_bridge_new ("dup");
    ListenerCtx ctx = { 0 };
    gulong tok;

    mock_bridge_add_endpoint (bridge, "e1", "ep one");

    tok = lc_bridge_tool_registry_add_listener (reg, listener_cb, &ctx);

    lc_bridge_tool_registry_register_bridge (reg, LC_BRIDGE (bridge));
    g_assert_cmpuint (ctx.fires, ==, 1);

    /* Second register of the same bridge id must be a no-op — no
     * extra listener fire, no duplicate tools listed. */
    lc_bridge_tool_registry_register_bridge (reg, LC_BRIDGE (bridge));
    g_assert_cmpuint (ctx.fires, ==, 1);

    {
        g_autoptr(JsonNode) tools =
            lc_bridge_tool_registry_list_tools (reg);
        g_assert_cmpuint (json_array_get_length (json_node_get_array (tools)),
                         ==, 1);
    }

    lc_bridge_tool_registry_remove_listener (reg, tok);
}

static void
test_unregister_drops_tools (void)
{
    g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
    g_autoptr(TestMockBridge) bridge = mock_bridge_new ("drop-me");
    ListenerCtx ctx = { 0 };

    mock_bridge_add_endpoint (bridge, "e1", "ep one");

    lc_bridge_tool_registry_register_bridge (reg, LC_BRIDGE (bridge));
    lc_bridge_tool_registry_add_listener (reg, listener_cb, &ctx);

    lc_bridge_tool_registry_unregister_bridge (reg, LC_BRIDGE (bridge));
    g_assert_cmpuint (ctx.fires, ==, 1);

    {
        g_autoptr(JsonNode) tools =
            lc_bridge_tool_registry_list_tools (reg);
        g_assert_cmpuint (json_array_get_length (json_node_get_array (tools)),
                         ==, 0);
    }
}

static void
test_unregister_unknown_bridge_is_noop (void)
{
    g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
    g_autoptr(TestMockBridge) bridge = mock_bridge_new ("ghost");
    ListenerCtx ctx = { 0 };

    lc_bridge_tool_registry_add_listener (reg, listener_cb, &ctx);
    /* Not registered.  Unregister must NOT fire the listener. */
    lc_bridge_tool_registry_unregister_bridge (reg, LC_BRIDGE (bridge));
    g_assert_cmpuint (ctx.fires, ==, 0);
}

/* ── auto-unregister on bridge "disconnected" signal ──────────────── */

static void
test_disconnect_signal_auto_unregisters (void)
{
    g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
    g_autoptr(TestMockBridge) bridge = mock_bridge_new ("auto-drop");
    ListenerCtx ctx = { 0 };

    mock_bridge_add_endpoint (bridge, "e1", "e1");
    lc_bridge_tool_registry_register_bridge (reg, LC_BRIDGE (bridge));
    lc_bridge_tool_registry_add_listener (reg, listener_cb, &ctx);

    /* The bridge emits "disconnected" on disconnect — the registry
     * should drop it without any explicit unregister call. */
    lc_bridge_emit_disconnected (LC_BRIDGE (bridge));
    g_assert_cmpuint (ctx.fires, ==, 1);

    {
        g_autoptr(JsonNode) tools =
            lc_bridge_tool_registry_list_tools (reg);
        g_assert_cmpuint (json_array_get_length (json_node_get_array (tools)),
                         ==, 0);
    }
}

/* ── endpoints-changed propagation ─────────────────────────────────── */

static void
test_endpoints_changed_propagates_to_listener (void)
{
    g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
    g_autoptr(TestMockBridge) bridge = mock_bridge_new ("bridge-c");
    ListenerCtx ctx = { 0 };

    lc_bridge_tool_registry_register_bridge (reg, LC_BRIDGE (bridge));
    /* Register fires once — start counting after. */
    ctx.fires = 0;
    lc_bridge_tool_registry_add_listener (reg, listener_cb, &ctx);

    lc_bridge_emit_mcp_endpoints_changed (LC_BRIDGE (bridge));
    g_assert_cmpuint (ctx.fires, ==, 1);

    lc_bridge_emit_mcp_endpoints_changed (LC_BRIDGE (bridge));
    g_assert_cmpuint (ctx.fires, ==, 2);
}

/* ── listener add / remove / multiple ─────────────────────────────── */

static void
test_listener_multiple_fire_all (void)
{
    g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
    g_autoptr(TestMockBridge) bridge = mock_bridge_new ("multi");
    ListenerCtx ctx_a = { 0 }, ctx_b = { 0 };

    lc_bridge_tool_registry_add_listener (reg, listener_cb, &ctx_a);
    lc_bridge_tool_registry_add_listener (reg, listener_cb, &ctx_b);

    lc_bridge_tool_registry_register_bridge (reg, LC_BRIDGE (bridge));

    g_assert_cmpuint (ctx_a.fires, ==, 1);
    g_assert_cmpuint (ctx_b.fires, ==, 1);
}

static void
test_listener_remove (void)
{
    g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
    g_autoptr(TestMockBridge) bridge = mock_bridge_new ("rm");
    ListenerCtx ctx = { 0 };
    gulong token;

    token = lc_bridge_tool_registry_add_listener (reg, listener_cb, &ctx);
    g_assert_cmpuint ((guint) token, !=, 0);

    lc_bridge_tool_registry_remove_listener (reg, token);

    lc_bridge_tool_registry_register_bridge (reg, LC_BRIDGE (bridge));
    g_assert_cmpuint (ctx.fires, ==, 0);
}

static void
test_listener_remove_unknown_token_safe (void)
{
    g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
    /* Should not crash or assert. */
    lc_bridge_tool_registry_remove_listener (reg, 999999);
}

/* ── lookup_route ─────────────────────────────────────────────────── */

static void
test_lookup_route_known (void)
{
    g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
    g_autoptr(TestMockBridge) bridge = mock_bridge_new ("rt");
    const gchar *out_endpoint = NULL;
    LcBridge *found;

    mock_bridge_add_endpoint (bridge, "ep", "ep");
    lc_bridge_tool_registry_register_bridge (reg, LC_BRIDGE (bridge));

    found = lc_bridge_tool_registry_lookup_route (reg, "rt__ep__tool",
                                                   &out_endpoint);
    g_assert_true (found == LC_BRIDGE (bridge));
    g_assert_cmpstr (out_endpoint, ==, "ep");
}

static void
test_lookup_route_unknown_bridge (void)
{
    g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
    g_assert_null (lc_bridge_tool_registry_lookup_route (reg,
                                                          "ghost__ep__x",
                                                          NULL));
}

static void
test_lookup_route_malformed_no_separator (void)
{
    g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
    /* "tool" alone has no namespace separators — should not match. */
    g_assert_null (lc_bridge_tool_registry_lookup_route (reg, "tool", NULL));
}

static void
test_lookup_route_null_out_endpoint (void)
{
    g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
    g_autoptr(TestMockBridge) bridge = mock_bridge_new ("rt2");

    mock_bridge_add_endpoint (bridge, "ep", "ep");
    lc_bridge_tool_registry_register_bridge (reg, LC_BRIDGE (bridge));

    /* Caller passes NULL for out_endpoint — must not crash. */
    g_assert_true (lc_bridge_tool_registry_lookup_route (reg,
                                                          "rt2__ep__t",
                                                          NULL)
                   == LC_BRIDGE (bridge));
}

/* ── multi-bridge registry ────────────────────────────────────────── */

static void
test_multiple_bridges_aggregate (void)
{
    g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
    g_autoptr(TestMockBridge) a = mock_bridge_new ("alpha");
    g_autoptr(TestMockBridge) b = mock_bridge_new ("beta");
    g_autoptr(JsonNode) tools;

    mock_bridge_add_endpoint (a, "e1", "alpha-e1");
    mock_bridge_add_endpoint (a, "e2", "alpha-e2");
    mock_bridge_add_endpoint (b, "e1", "beta-e1");

    lc_bridge_tool_registry_register_bridge (reg, LC_BRIDGE (a));
    lc_bridge_tool_registry_register_bridge (reg, LC_BRIDGE (b));

    tools = lc_bridge_tool_registry_list_tools (reg);
    g_assert_cmpuint (json_array_get_length (json_node_get_array (tools)),
                     ==, 3);
}

/* ── guard tests ──────────────────────────────────────────────────── */

static void
test_guard_register_null_self (void)
{
    g_autoptr(TestMockBridge) bridge = mock_bridge_new ("g");

    g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_CRITICAL,
                            "*self != NULL*");
    lc_bridge_tool_registry_register_bridge (NULL, LC_BRIDGE (bridge));
    g_test_assert_expected_messages ();
}

static void
test_guard_lookup_null_name (void)
{
    g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
    g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_CRITICAL,
                            "*namespaced_tool_name != NULL*");
    g_assert_null (lc_bridge_tool_registry_lookup_route (reg, NULL, NULL));
    g_test_assert_expected_messages ();
}

/* ── main ─────────────────────────────────────────────────────────── */

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);

    g_test_add_func ("/lc/bridge/registry/lifecycle/initial-state",
                     test_new_initial_state);
    g_test_add_func ("/lc/bridge/registry/lifecycle/ref-unref",
                     test_ref_unref_lifecycle);
    g_test_add_func ("/lc/bridge/registry/lifecycle/unref-null-safe",
                     test_unref_null_safe);

    g_test_add_func ("/lc/bridge/registry/register/then-list",
                     test_register_then_list);
    g_test_add_func ("/lc/bridge/registry/register/duplicate-is-noop",
                     test_register_duplicate_is_noop);
    g_test_add_func ("/lc/bridge/registry/unregister/drops-tools",
                     test_unregister_drops_tools);
    g_test_add_func ("/lc/bridge/registry/unregister/unknown-is-noop",
                     test_unregister_unknown_bridge_is_noop);
    g_test_add_func ("/lc/bridge/registry/auto-unregister/on-disconnect",
                     test_disconnect_signal_auto_unregisters);
    g_test_add_func ("/lc/bridge/registry/endpoints-changed/propagates",
                     test_endpoints_changed_propagates_to_listener);

    g_test_add_func ("/lc/bridge/registry/listener/multiple-fire-all",
                     test_listener_multiple_fire_all);
    g_test_add_func ("/lc/bridge/registry/listener/remove",
                     test_listener_remove);
    g_test_add_func ("/lc/bridge/registry/listener/remove-unknown-safe",
                     test_listener_remove_unknown_token_safe);

    g_test_add_func ("/lc/bridge/registry/lookup-route/known",
                     test_lookup_route_known);
    g_test_add_func ("/lc/bridge/registry/lookup-route/unknown-bridge",
                     test_lookup_route_unknown_bridge);
    g_test_add_func ("/lc/bridge/registry/lookup-route/malformed",
                     test_lookup_route_malformed_no_separator);
    g_test_add_func ("/lc/bridge/registry/lookup-route/null-out-endpoint",
                     test_lookup_route_null_out_endpoint);

    g_test_add_func ("/lc/bridge/registry/multi-bridge/aggregate",
                     test_multiple_bridges_aggregate);

    g_test_add_func ("/lc/bridge/registry/guard/register-null-self",
                     test_guard_register_null_self);
    g_test_add_func ("/lc/bridge/registry/guard/lookup-null-name",
                     test_guard_lookup_null_name);

    return g_test_run ();
}
