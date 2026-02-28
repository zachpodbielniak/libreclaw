/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-api-types.c - Unit tests for LcApiKey and LcApiAlias boxed types
 */

#include "libreclaw.h"

/* ── LcApiKey tests ──────────────────────────────────────────────── */

static void
test_api_key_new(void)
{
    LcApiKey *ak;
    const gchar *scopes[] = { "read", "send", NULL };
    const gchar *ips[]    = { "192.168.1.0/24", NULL };
    GStrv got_scopes;

    ak = lc_api_key_new("test-key", "secret123",
                        (GStrv)scopes, "60/min", (GStrv)ips);
    g_assert_nonnull(ak);

    g_assert_cmpstr(lc_api_key_get_name(ak), ==, "test-key");
    g_assert_cmpstr(lc_api_key_get_key(ak), ==, "secret123");
    g_assert_cmpstr(lc_api_key_get_rate_limit(ak), ==, "60/min");

    got_scopes = lc_api_key_get_scopes(ak);
    g_assert_nonnull(got_scopes);
    g_assert_cmpstr(got_scopes[0], ==, "read");
    g_assert_cmpstr(got_scopes[1], ==, "send");
    g_assert_null(got_scopes[2]);

    g_assert_nonnull(lc_api_key_get_allowed_ips(ak));
    g_assert_cmpstr(lc_api_key_get_allowed_ips(ak)[0], ==,
                    "192.168.1.0/24");

    lc_api_key_free(ak);
}

static void
test_api_key_copy(void)
{
    LcApiKey *orig, *copy;
    const gchar *scopes[] = { "read", NULL };

    orig = lc_api_key_new("orig", "key1",
                          (GStrv)scopes, NULL, NULL);
    copy = lc_api_key_copy(orig);

    g_assert_nonnull(copy);
    g_assert_true(orig != copy);
    g_assert_cmpstr(lc_api_key_get_name(copy), ==, "orig");
    g_assert_cmpstr(lc_api_key_get_key(copy), ==, "key1");
    g_assert_null(lc_api_key_get_rate_limit(copy));
    g_assert_null(lc_api_key_get_allowed_ips(copy));

    lc_api_key_free(orig);
    lc_api_key_free(copy);
}

static void
test_api_key_has_scope(void)
{
    LcApiKey *ak;
    const gchar *scopes[] = { "read", "send", NULL };

    ak = lc_api_key_new("test", "key",
                        (GStrv)scopes, NULL, NULL);

    g_assert_true(lc_api_key_has_scope(ak, "read"));
    g_assert_true(lc_api_key_has_scope(ak, "send"));
    g_assert_false(lc_api_key_has_scope(ak, "inject"));
    g_assert_false(lc_api_key_has_scope(ak, "admin"));

    lc_api_key_free(ak);
}

static void
test_api_key_wildcard_scope(void)
{
    LcApiKey *ak;
    const gchar *scopes[] = { "*", NULL };

    ak = lc_api_key_new("admin", "key",
                        (GStrv)scopes, NULL, NULL);

    g_assert_true(lc_api_key_has_scope(ak, "read"));
    g_assert_true(lc_api_key_has_scope(ak, "send"));
    g_assert_true(lc_api_key_has_scope(ak, "inject"));
    g_assert_true(lc_api_key_has_scope(ak, "admin"));
    g_assert_true(lc_api_key_has_scope(ak, "anything"));

    lc_api_key_free(ak);
}

static void
test_api_key_null_optional(void)
{
    LcApiKey *ak;
    const gchar *scopes[] = { "read", NULL };

    ak = lc_api_key_new("minimal", "key",
                        (GStrv)scopes, NULL, NULL);
    g_assert_nonnull(ak);

    g_assert_null(lc_api_key_get_rate_limit(ak));
    g_assert_null(lc_api_key_get_allowed_ips(ak));

    lc_api_key_free(ak);
}

static void
test_api_key_free_null(void)
{
    lc_api_key_free(NULL);
}

/* ── LcApiAlias tests ────────────────────────────────────────────── */

static void
test_api_alias_new(void)
{
    LcApiAlias *a;

    a = lc_api_alias_new("main", "matrix", "!room:server.com");
    g_assert_nonnull(a);

    g_assert_cmpstr(lc_api_alias_get_name(a), ==, "main");
    g_assert_cmpstr(lc_api_alias_get_channel(a), ==, "matrix");
    g_assert_cmpstr(lc_api_alias_get_room(a), ==, "!room:server.com");

    lc_api_alias_free(a);
}

static void
test_api_alias_copy(void)
{
    LcApiAlias *orig, *copy;

    orig = lc_api_alias_new("alerts", "email", NULL);
    copy = lc_api_alias_copy(orig);

    g_assert_nonnull(copy);
    g_assert_true(orig != copy);
    g_assert_cmpstr(lc_api_alias_get_name(copy), ==, "alerts");
    g_assert_cmpstr(lc_api_alias_get_channel(copy), ==, "email");
    g_assert_null(lc_api_alias_get_room(copy));

    lc_api_alias_free(orig);
    lc_api_alias_free(copy);
}

static void
test_api_alias_nullable_room(void)
{
    LcApiAlias *a;

    a = lc_api_alias_new("dm", "email", NULL);
    g_assert_nonnull(a);
    g_assert_null(lc_api_alias_get_room(a));

    lc_api_alias_free(a);
}

static void
test_api_alias_free_null(void)
{
    lc_api_alias_free(NULL);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* LcApiKey tests */
    g_test_add_func("/api-key/new",
                    test_api_key_new);
    g_test_add_func("/api-key/copy",
                    test_api_key_copy);
    g_test_add_func("/api-key/has-scope",
                    test_api_key_has_scope);
    g_test_add_func("/api-key/wildcard-scope",
                    test_api_key_wildcard_scope);
    g_test_add_func("/api-key/null-optional",
                    test_api_key_null_optional);
    g_test_add_func("/api-key/free-null",
                    test_api_key_free_null);

    /* LcApiAlias tests */
    g_test_add_func("/api-alias/new",
                    test_api_alias_new);
    g_test_add_func("/api-alias/copy",
                    test_api_alias_copy);
    g_test_add_func("/api-alias/nullable-room",
                    test_api_alias_nullable_room);
    g_test_add_func("/api-alias/free-null",
                    test_api_alias_free_null);

    return g_test_run();
}
