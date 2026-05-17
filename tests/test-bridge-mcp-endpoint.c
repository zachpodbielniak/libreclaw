/*
 * test-bridge-mcp-endpoint.c - Unit tests for LcBridgeMcpEndpointInfo
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "libreclaw.h"

#include <string.h>

/* ── construction ─────────────────────────────────────────────────── */

static void
test_new_basic (void)
{
    g_autoptr(LcBridgeMcpEndpointInfo) info =
        lc_bridge_mcp_endpoint_info_new ("cmacs", "cmacs editor", 7, 2, 1);

    g_assert_cmpstr (lc_bridge_mcp_endpoint_info_get_endpoint_id (info),
                     ==, "cmacs");
    g_assert_cmpstr (lc_bridge_mcp_endpoint_info_get_display_name (info),
                     ==, "cmacs editor");
    g_assert_cmpint (lc_bridge_mcp_endpoint_info_get_tool_count (info),
                     ==, 7);
    g_assert_cmpint (lc_bridge_mcp_endpoint_info_get_resource_count (info),
                     ==, 2);
    g_assert_cmpint (lc_bridge_mcp_endpoint_info_get_prompt_count (info),
                     ==, 1);
    g_assert_cmpint (lc_bridge_mcp_endpoint_info_get_last_seen (info),
                     >, 0);
}

static void
test_new_null_display_name_defaults_to_id (void)
{
    /* When display_name is NULL the endpoint_id doubles as the
     * human label.  Important for clients that don't advertise one. */
    g_autoptr(LcBridgeMcpEndpointInfo) info =
        lc_bridge_mcp_endpoint_info_new ("agent-x", NULL, 0, 0, 0);

    g_assert_cmpstr (lc_bridge_mcp_endpoint_info_get_display_name (info),
                     ==, "agent-x");
}

static void
test_new_unknown_counts (void)
{
    /* -1 sentinels mean "we don't know yet"; getters should reflect
     * the input verbatim. */
    g_autoptr(LcBridgeMcpEndpointInfo) info =
        lc_bridge_mcp_endpoint_info_new ("e", "e", -1, -1, -1);

    g_assert_cmpint (lc_bridge_mcp_endpoint_info_get_tool_count    (info),
                     ==, -1);
    g_assert_cmpint (lc_bridge_mcp_endpoint_info_get_resource_count (info),
                     ==, -1);
    g_assert_cmpint (lc_bridge_mcp_endpoint_info_get_prompt_count  (info),
                     ==, -1);
}

static void
test_new_null_endpoint_id_rejected (void)
{
    /* The endpoint id is the only field that can't be NULL — it's
     * the wire identifier.  The constructor returns NULL. */
    g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_CRITICAL,
                            "*endpoint_id != NULL*");
    g_assert_null (lc_bridge_mcp_endpoint_info_new (NULL, "x", 0, 0, 0));
    g_test_assert_expected_messages ();
}

/* ── copy / free ──────────────────────────────────────────────────── */

static void
test_copy_roundtrip (void)
{
    g_autoptr(LcBridgeMcpEndpointInfo) src =
        lc_bridge_mcp_endpoint_info_new ("src", "Source", 3, 4, 5);
    g_autoptr(LcBridgeMcpEndpointInfo) dst =
        lc_bridge_mcp_endpoint_info_copy (src);

    /* Deep copy: same content, different addresses. */
    g_assert_true (src != dst);
    g_assert_cmpstr (lc_bridge_mcp_endpoint_info_get_endpoint_id (dst),
                     ==, "src");
    g_assert_cmpstr (lc_bridge_mcp_endpoint_info_get_display_name (dst),
                     ==, "Source");
    g_assert_cmpint (lc_bridge_mcp_endpoint_info_get_tool_count (dst),
                     ==, 3);
    g_assert_cmpint (lc_bridge_mcp_endpoint_info_get_resource_count (dst),
                     ==, 4);
    g_assert_cmpint (lc_bridge_mcp_endpoint_info_get_prompt_count (dst),
                     ==, 5);
    g_assert_cmpint (lc_bridge_mcp_endpoint_info_get_last_seen (dst),
                     ==,
                     lc_bridge_mcp_endpoint_info_get_last_seen (src));
}

static void
test_copy_null_returns_null (void)
{
    g_assert_null (lc_bridge_mcp_endpoint_info_copy (NULL));
}

static void
test_free_null_safe (void)
{
    /* NULL must be tolerated — matches glib's free-of-NULL convention. */
    lc_bridge_mcp_endpoint_info_free (NULL);
}

/* ── touch ────────────────────────────────────────────────────────── */

static void
test_touch_updates_last_seen (void)
{
    g_autoptr(LcBridgeMcpEndpointInfo) info =
        lc_bridge_mcp_endpoint_info_new ("x", "x", 0, 0, 0);
    gint64 before, after;

    before = lc_bridge_mcp_endpoint_info_get_last_seen (info);
    /* Monotonic time has microsecond resolution; sleep long enough
     * for a guaranteed tick. */
    g_usleep (2000);
    lc_bridge_mcp_endpoint_info_touch (info);
    after = lc_bridge_mcp_endpoint_info_get_last_seen (info);

    g_assert_cmpint (after, >, before);
}

/* ── getter guards ────────────────────────────────────────────────── */

static void
test_getter_null_info_returns_null (void)
{
    g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_CRITICAL,
                            "*info != NULL*");
    g_assert_null (lc_bridge_mcp_endpoint_info_get_endpoint_id (NULL));
    g_test_assert_expected_messages ();
}

static void
test_getter_null_info_returns_sentinel (void)
{
    g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_CRITICAL,
                            "*info != NULL*");
    g_assert_cmpint (lc_bridge_mcp_endpoint_info_get_tool_count (NULL),
                     ==, -1);
    g_test_assert_expected_messages ();
}

static void
test_touch_null_info_safe (void)
{
    g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_CRITICAL,
                            "*info != NULL*");
    lc_bridge_mcp_endpoint_info_touch (NULL);
    g_test_assert_expected_messages ();
}

/* ── GType / boxed registration ───────────────────────────────────── */

static void
test_gtype_registered (void)
{
    /* The boxed GType must be registered with copy/free so g_value_*
     * and language bindings work.  Cheap proxy: call get_type and
     * verify it's non-zero. */
    g_assert_cmpuint ((guint) LC_TYPE_BRIDGE_MCP_ENDPOINT_INFO, !=, 0);
    g_assert_cmpuint ((guint) lc_bridge_mcp_endpoint_info_get_type (),
                     ==, (guint) LC_TYPE_BRIDGE_MCP_ENDPOINT_INFO);
}

static void
test_autoptr_cleanup_runs_free (void)
{
    /* This test exists primarily to exercise the autoptr cleanup —
     * if it crashed or leaked, valgrind/asan would catch.  We just
     * verify control flow continues. */
    {
        g_autoptr(LcBridgeMcpEndpointInfo) info =
            lc_bridge_mcp_endpoint_info_new ("auto", "auto", 1, 1, 1);
        g_assert_nonnull (info);
    }
}

/* ── main ─────────────────────────────────────────────────────────── */

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);

    g_test_add_func ("/lc/bridge/endpoint/new/basic",
                     test_new_basic);
    g_test_add_func ("/lc/bridge/endpoint/new/null-display-name-defaults",
                     test_new_null_display_name_defaults_to_id);
    g_test_add_func ("/lc/bridge/endpoint/new/unknown-counts",
                     test_new_unknown_counts);
    g_test_add_func ("/lc/bridge/endpoint/new/null-endpoint-id-rejected",
                     test_new_null_endpoint_id_rejected);

    g_test_add_func ("/lc/bridge/endpoint/copy/roundtrip",
                     test_copy_roundtrip);
    g_test_add_func ("/lc/bridge/endpoint/copy/null-returns-null",
                     test_copy_null_returns_null);
    g_test_add_func ("/lc/bridge/endpoint/free/null-safe",
                     test_free_null_safe);

    g_test_add_func ("/lc/bridge/endpoint/touch/updates-last-seen",
                     test_touch_updates_last_seen);

    g_test_add_func ("/lc/bridge/endpoint/guard/getter-null-returns-null",
                     test_getter_null_info_returns_null);
    g_test_add_func ("/lc/bridge/endpoint/guard/getter-null-returns-sentinel",
                     test_getter_null_info_returns_sentinel);
    g_test_add_func ("/lc/bridge/endpoint/guard/touch-null-safe",
                     test_touch_null_info_safe);

    g_test_add_func ("/lc/bridge/endpoint/gtype/registered",
                     test_gtype_registered);
    g_test_add_func ("/lc/bridge/endpoint/gtype/autoptr-cleanup",
                     test_autoptr_cleanup_runs_free);

    return g_test_run ();
}
