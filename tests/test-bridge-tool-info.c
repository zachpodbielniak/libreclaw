/*
 * test-bridge-tool-info.c - Unit tests for LcBridgeToolInfo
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
    g_autoptr(JsonBuilder) b = json_builder_new ();
    g_autoptr(JsonNode)    node = NULL;
    g_autoptr(LcBridgeToolInfo) info = NULL;

    json_builder_begin_object (b);
    json_builder_set_member_name (b, "type");
    json_builder_add_string_value (b, "object");
    json_builder_end_object (b);
    node = json_builder_get_root (b);

    info = lc_bridge_tool_info_new ("bridge:foo:1", "cmacs", "ping",
                                     "Returns pong",
                                     json_node_get_object (node));

    g_assert_cmpstr (lc_bridge_tool_info_get_bridge_id   (info),
                     ==, "bridge:foo:1");
    g_assert_cmpstr (lc_bridge_tool_info_get_endpoint_id (info),
                     ==, "cmacs");
    g_assert_cmpstr (lc_bridge_tool_info_get_tool_name   (info),
                     ==, "ping");
    g_assert_cmpstr (lc_bridge_tool_info_get_description (info),
                     ==, "Returns pong");
    g_assert_nonnull (lc_bridge_tool_info_get_input_schema (info));
}

static void
test_new_nullable_fields (void)
{
    g_autoptr(LcBridgeToolInfo) info =
        lc_bridge_tool_info_new ("b", "e", "t", NULL, NULL);

    g_assert_null (lc_bridge_tool_info_get_description  (info));
    g_assert_null (lc_bridge_tool_info_get_input_schema (info));
}

static void
test_new_null_required_rejected (void)
{
    g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_CRITICAL,
                            "*bridge_id*");
    g_assert_null (lc_bridge_tool_info_new (NULL, "e", "t", NULL, NULL));
    g_test_assert_expected_messages ();

    g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_CRITICAL,
                            "*endpoint_id*");
    g_assert_null (lc_bridge_tool_info_new ("b", NULL, "t", NULL, NULL));
    g_test_assert_expected_messages ();

    g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_CRITICAL,
                            "*tool_name*");
    g_assert_null (lc_bridge_tool_info_new ("b", "e", NULL, NULL, NULL));
    g_test_assert_expected_messages ();
}

/* ── copy / free ──────────────────────────────────────────────────── */

static void
test_copy_roundtrip (void)
{
    g_autoptr(JsonBuilder) b = json_builder_new ();
    g_autoptr(JsonNode) node = NULL;
    g_autoptr(LcBridgeToolInfo) src = NULL;
    g_autoptr(LcBridgeToolInfo) dst = NULL;

    json_builder_begin_object (b);
    json_builder_set_member_name (b, "k");
    json_builder_add_string_value (b, "v");
    json_builder_end_object (b);
    node = json_builder_get_root (b);

    src = lc_bridge_tool_info_new ("b1", "e1", "t1", "desc",
                                    json_node_get_object (node));
    dst = lc_bridge_tool_info_copy (src);

    /* Deep copy: same content, distinct pointers. */
    g_assert_true (src != dst);
    g_assert_cmpstr (lc_bridge_tool_info_get_bridge_id (dst),
                     ==, "b1");
    g_assert_cmpstr (lc_bridge_tool_info_get_description (dst),
                     ==, "desc");
    g_assert_nonnull (lc_bridge_tool_info_get_input_schema (dst));
    /* Schema is ref-counted, so the same JsonObject pointer is shared
     * across src and dst — verify they point at the same underlying. */
    g_assert_true (lc_bridge_tool_info_get_input_schema (src)
                   == lc_bridge_tool_info_get_input_schema (dst));
}

static void
test_copy_null (void)
{
    g_assert_null (lc_bridge_tool_info_copy (NULL));
}

static void
test_free_null_safe (void)
{
    lc_bridge_tool_info_free (NULL);
}

/* ── qualified name ───────────────────────────────────────────────── */

static void
test_qualified_name (void)
{
    g_autoptr(LcBridgeToolInfo) info =
        lc_bridge_tool_info_new ("bridge:cmacs-zach:1", "cmacs",
                                  "cmacs-eval", NULL, NULL);
    g_autofree gchar *q = lc_bridge_tool_info_get_qualified_name (info);
    g_assert_cmpstr (q, ==, "bridge:cmacs-zach:1__cmacs__cmacs-eval");
}

static void
test_qualified_name_null_safe (void)
{
    g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_CRITICAL, "*info*");
    g_assert_null (lc_bridge_tool_info_get_qualified_name (NULL));
    g_test_assert_expected_messages ();
}

/* ── getter guards ────────────────────────────────────────────────── */

static void
test_getter_null_returns_null (void)
{
    g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_CRITICAL, "*info*");
    g_assert_null (lc_bridge_tool_info_get_bridge_id (NULL));
    g_test_assert_expected_messages ();
}

/* ── GType / autoptr ─────────────────────────────────────────────── */

static void
test_gtype_registered (void)
{
    g_assert_cmpuint ((guint) LC_TYPE_BRIDGE_TOOL_INFO, !=, 0);
    g_assert_cmpuint ((guint) lc_bridge_tool_info_get_type (),
                     ==, (guint) LC_TYPE_BRIDGE_TOOL_INFO);
}

static void
test_autoptr_cleanup (void)
{
    /* Exercises G_DEFINE_AUTOPTR_CLEANUP_FUNC — if the cleanup
     * function were missing or wrong this would leak or crash. */
    {
        g_autoptr(LcBridgeToolInfo) info =
            lc_bridge_tool_info_new ("b", "e", "t", "d", NULL);
        g_assert_nonnull (info);
    }
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);

    g_test_add_func ("/lc/bridge/tool-info/new/basic",
                     test_new_basic);
    g_test_add_func ("/lc/bridge/tool-info/new/nullable-fields",
                     test_new_nullable_fields);
    g_test_add_func ("/lc/bridge/tool-info/new/null-required-rejected",
                     test_new_null_required_rejected);

    g_test_add_func ("/lc/bridge/tool-info/copy/roundtrip",
                     test_copy_roundtrip);
    g_test_add_func ("/lc/bridge/tool-info/copy/null-returns-null",
                     test_copy_null);
    g_test_add_func ("/lc/bridge/tool-info/free/null-safe",
                     test_free_null_safe);

    g_test_add_func ("/lc/bridge/tool-info/qualified-name/basic",
                     test_qualified_name);
    g_test_add_func ("/lc/bridge/tool-info/qualified-name/null-safe",
                     test_qualified_name_null_safe);

    g_test_add_func ("/lc/bridge/tool-info/guard/getter-null",
                     test_getter_null_returns_null);

    g_test_add_func ("/lc/bridge/tool-info/gtype/registered",
                     test_gtype_registered);
    g_test_add_func ("/lc/bridge/tool-info/gtype/autoptr-cleanup",
                     test_autoptr_cleanup);

    return g_test_run ();
}
