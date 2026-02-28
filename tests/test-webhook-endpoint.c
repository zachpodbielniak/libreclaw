/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-webhook-endpoint.c - Unit tests for LcWebhookTarget and
 *                           LcWebhookEndpoint boxed types
 */

#include "libreclaw.h"

/* ── Helper: build a single-target array ──────────────────────────── */

static GPtrArray *
make_single_target(const gchar *channel,
                   GPtrArray   *rooms,
                   GPtrArray   *users)
{
    GPtrArray *targets;

    targets = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_webhook_target_free);
    g_ptr_array_add(targets,
                    lc_webhook_target_new(channel, rooms, users));
    return targets;
}

/* ── LcWebhookTarget tests ────────────────────────────────────────── */

/**
 * test_webhook_target_new:
 *
 * Creates a target with rooms and users, verifies getters.
 */
static void
test_webhook_target_new(void)
{
    LcWebhookTarget *t;
    g_autoptr(GPtrArray) rooms = NULL;
    g_autoptr(GPtrArray) users = NULL;
    GPtrArray *got_rooms;
    GPtrArray *got_users;

    rooms = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(rooms, g_strdup("!room1:server.com"));
    g_ptr_array_add(rooms, g_strdup("!room2:server.com"));

    users = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(users, g_strdup("alice@example.com"));

    t = lc_webhook_target_new("matrix", rooms, users);
    g_assert_nonnull(t);

    g_assert_cmpstr(lc_webhook_target_get_channel(t), ==, "matrix");

    got_rooms = lc_webhook_target_get_rooms(t);
    g_assert_nonnull(got_rooms);
    g_assert_cmpint(got_rooms->len, ==, 2);
    g_assert_cmpstr((const gchar *)g_ptr_array_index(got_rooms, 0), ==,
                    "!room1:server.com");
    g_assert_cmpstr((const gchar *)g_ptr_array_index(got_rooms, 1), ==,
                    "!room2:server.com");

    got_users = lc_webhook_target_get_users(t);
    g_assert_nonnull(got_users);
    g_assert_cmpint(got_users->len, ==, 1);
    g_assert_cmpstr((const gchar *)g_ptr_array_index(got_users, 0), ==,
                    "alice@example.com");

    lc_webhook_target_free(t);
}

/**
 * test_webhook_target_nullable:
 *
 * Creates a target with NULL rooms and users.
 */
static void
test_webhook_target_nullable(void)
{
    LcWebhookTarget *t;

    t = lc_webhook_target_new("email", NULL, NULL);
    g_assert_nonnull(t);
    g_assert_cmpstr(lc_webhook_target_get_channel(t), ==, "email");
    g_assert_null(lc_webhook_target_get_rooms(t));
    g_assert_null(lc_webhook_target_get_users(t));

    lc_webhook_target_free(t);
}

/**
 * test_webhook_target_copy:
 *
 * Copies a target and verifies independence.
 */
static void
test_webhook_target_copy(void)
{
    LcWebhookTarget *orig;
    LcWebhookTarget *copy;
    g_autoptr(GPtrArray) rooms = NULL;

    rooms = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(rooms, g_strdup("!room:server.com"));

    orig = lc_webhook_target_new("matrix", rooms, NULL);
    copy = lc_webhook_target_copy(orig);

    g_assert_nonnull(copy);
    g_assert_true(orig != copy);
    g_assert_cmpstr(lc_webhook_target_get_channel(copy), ==, "matrix");
    g_assert_nonnull(lc_webhook_target_get_rooms(copy));
    g_assert_cmpint(lc_webhook_target_get_rooms(copy)->len, ==, 1);

    lc_webhook_target_free(orig);
    lc_webhook_target_free(copy);
}

/* ── LcWebhookEndpoint tests ──────────────────────────────────────── */

/**
 * test_webhook_endpoint_new:
 *
 * Creates a webhook endpoint with a single matrix target and
 * verifies every getter returns the expected value.
 */
static void
test_webhook_endpoint_new(void)
{
    LcWebhookEndpoint *ep;
    g_autoptr(GPtrArray) rooms = NULL;
    g_autoptr(GPtrArray) targets = NULL;
    GPtrArray *got_targets;
    LcWebhookTarget *t;

    rooms = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(rooms, g_strdup("!room:server.com"));

    targets = make_single_target("matrix", rooms, NULL);

    ep = lc_webhook_endpoint_new(
        "gitlab-ci",
        "/webhook/gitlab",
        targets,
        "shell_command",
        "echo '{{body}}'",
        NULL,
        "~/.libreclaw/gitlab-creds.yaml"
    );
    g_assert_nonnull(ep);

    g_assert_cmpstr(lc_webhook_endpoint_get_name(ep), ==, "gitlab-ci");
    g_assert_cmpstr(lc_webhook_endpoint_get_path(ep), ==, "/webhook/gitlab");
    g_assert_cmpstr(lc_webhook_endpoint_get_mode(ep), ==, "shell_command");
    g_assert_cmpstr(lc_webhook_endpoint_get_shell_command(ep), ==,
                    "echo '{{body}}'");
    g_assert_null(lc_webhook_endpoint_get_prompt(ep));
    g_assert_cmpstr(lc_webhook_endpoint_get_credentials_file(ep), ==,
                    "~/.libreclaw/gitlab-creds.yaml");

    /* Verify target */
    got_targets = lc_webhook_endpoint_get_targets(ep);
    g_assert_nonnull(got_targets);
    g_assert_cmpint(got_targets->len, ==, 1);

    t = (LcWebhookTarget *)g_ptr_array_index(got_targets, 0);
    g_assert_cmpstr(lc_webhook_target_get_channel(t), ==, "matrix");

    lc_webhook_endpoint_free(ep);
}

/**
 * test_webhook_endpoint_nullable:
 *
 * Creates a webhook endpoint with nullable fields set to NULL.
 */
static void
test_webhook_endpoint_nullable(void)
{
    LcWebhookEndpoint *ep;
    g_autoptr(GPtrArray) targets = NULL;

    targets = make_single_target("matrix", NULL, NULL);

    ep = lc_webhook_endpoint_new(
        "raw-relay",
        "/webhook/relay",
        targets,
        "raw",
        NULL,
        NULL,
        NULL
    );
    g_assert_nonnull(ep);

    g_assert_cmpstr(lc_webhook_endpoint_get_name(ep), ==, "raw-relay");
    g_assert_cmpstr(lc_webhook_endpoint_get_mode(ep), ==, "raw");
    g_assert_null(lc_webhook_endpoint_get_shell_command(ep));
    g_assert_null(lc_webhook_endpoint_get_prompt(ep));
    g_assert_null(lc_webhook_endpoint_get_credentials_file(ep));

    lc_webhook_endpoint_free(ep);
}

/**
 * test_webhook_endpoint_prompt_mode:
 *
 * Creates a prompt-mode endpoint and verifies the prompt getter.
 */
static void
test_webhook_endpoint_prompt_mode(void)
{
    LcWebhookEndpoint *ep;
    g_autoptr(GPtrArray) rooms = NULL;
    g_autoptr(GPtrArray) targets = NULL;

    rooms = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(rooms, g_strdup("!alerts:server.com"));

    targets = make_single_target("matrix", rooms, NULL);

    ep = lc_webhook_endpoint_new(
        "uptime-monitor",
        "/webhook/uptime",
        targets,
        "prompt",
        NULL,
        "Summarize this alert: {{body}}",
        NULL
    );
    g_assert_nonnull(ep);

    g_assert_cmpstr(lc_webhook_endpoint_get_mode(ep), ==, "prompt");
    g_assert_cmpstr(lc_webhook_endpoint_get_prompt(ep), ==,
                    "Summarize this alert: {{body}}");
    g_assert_null(lc_webhook_endpoint_get_shell_command(ep));

    lc_webhook_endpoint_free(ep);
}

/**
 * test_webhook_endpoint_multi_target:
 *
 * Creates a webhook with multiple targets (matrix + email) and
 * verifies both are present with correct fields.
 */
static void
test_webhook_endpoint_multi_target(void)
{
    LcWebhookEndpoint *ep;
    GPtrArray *targets;
    g_autoptr(GPtrArray) rooms = NULL;
    g_autoptr(GPtrArray) users = NULL;
    GPtrArray *got;
    LcWebhookTarget *t;

    rooms = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(rooms, g_strdup("!room1:server.com"));
    g_ptr_array_add(rooms, g_strdup("!room2:server.com"));

    users = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(users, g_strdup("alice@example.com"));
    g_ptr_array_add(users, g_strdup("bob@example.com"));

    targets = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_webhook_target_free);
    g_ptr_array_add(targets, lc_webhook_target_new("matrix", rooms, NULL));
    g_ptr_array_add(targets, lc_webhook_target_new("email", NULL, users));

    ep = lc_webhook_endpoint_new(
        "multi-webhook", "/webhook/multi", targets,
        "raw", NULL, NULL, NULL
    );
    g_assert_nonnull(ep);

    got = lc_webhook_endpoint_get_targets(ep);
    g_assert_cmpint(got->len, ==, 2);

    /* First target: matrix with 2 rooms */
    t = (LcWebhookTarget *)g_ptr_array_index(got, 0);
    g_assert_cmpstr(lc_webhook_target_get_channel(t), ==, "matrix");
    g_assert_nonnull(lc_webhook_target_get_rooms(t));
    g_assert_cmpint(lc_webhook_target_get_rooms(t)->len, ==, 2);
    g_assert_null(lc_webhook_target_get_users(t));

    /* Second target: email with 2 users */
    t = (LcWebhookTarget *)g_ptr_array_index(got, 1);
    g_assert_cmpstr(lc_webhook_target_get_channel(t), ==, "email");
    g_assert_null(lc_webhook_target_get_rooms(t));
    g_assert_nonnull(lc_webhook_target_get_users(t));
    g_assert_cmpint(lc_webhook_target_get_users(t)->len, ==, 2);
    g_assert_cmpstr((const gchar *)g_ptr_array_index(
                        lc_webhook_target_get_users(t), 0),
                    ==, "alice@example.com");
    g_assert_cmpstr((const gchar *)g_ptr_array_index(
                        lc_webhook_target_get_users(t), 1),
                    ==, "bob@example.com");

    g_ptr_array_unref(targets);
    lc_webhook_endpoint_free(ep);
}

/**
 * test_webhook_endpoint_copy:
 *
 * Copies a webhook endpoint and verifies independence.
 */
static void
test_webhook_endpoint_copy(void)
{
    LcWebhookEndpoint *orig;
    LcWebhookEndpoint *copy;
    g_autoptr(GPtrArray) rooms = NULL;
    g_autoptr(GPtrArray) targets = NULL;
    GPtrArray *got;

    rooms = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(rooms, g_strdup("!room:ex.com"));

    targets = make_single_target("matrix", rooms, NULL);

    orig = lc_webhook_endpoint_new(
        "test-ep", "/webhook/test", targets,
        "shell_command", "echo '{{body}}'", NULL, NULL
    );
    g_assert_nonnull(orig);

    copy = lc_webhook_endpoint_copy(orig);
    g_assert_nonnull(copy);
    g_assert_true(orig != copy);

    g_assert_cmpstr(lc_webhook_endpoint_get_name(copy), ==,
                    lc_webhook_endpoint_get_name(orig));
    g_assert_cmpstr(lc_webhook_endpoint_get_path(copy), ==,
                    lc_webhook_endpoint_get_path(orig));
    g_assert_cmpstr(lc_webhook_endpoint_get_mode(copy), ==,
                    lc_webhook_endpoint_get_mode(orig));
    g_assert_cmpstr(lc_webhook_endpoint_get_shell_command(copy), ==,
                    lc_webhook_endpoint_get_shell_command(orig));
    g_assert_null(lc_webhook_endpoint_get_prompt(copy));
    g_assert_null(lc_webhook_endpoint_get_credentials_file(copy));

    got = lc_webhook_endpoint_get_targets(copy);
    g_assert_cmpint(got->len, ==, 1);
    g_assert_cmpstr(lc_webhook_target_get_channel(
                        (LcWebhookTarget *)g_ptr_array_index(got, 0)),
                    ==, "matrix");

    lc_webhook_endpoint_free(orig);
    lc_webhook_endpoint_free(copy);
}

/**
 * test_webhook_endpoint_free_null:
 *
 * Verifies that lc_webhook_endpoint_free(NULL) is safe.
 */
static void
test_webhook_endpoint_free_null(void)
{
    lc_webhook_endpoint_free(NULL);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* LcWebhookTarget tests */
    g_test_add_func("/webhook-target/new",
                    test_webhook_target_new);
    g_test_add_func("/webhook-target/nullable",
                    test_webhook_target_nullable);
    g_test_add_func("/webhook-target/copy",
                    test_webhook_target_copy);

    /* LcWebhookEndpoint tests */
    g_test_add_func("/webhook-endpoint/new",
                    test_webhook_endpoint_new);
    g_test_add_func("/webhook-endpoint/nullable",
                    test_webhook_endpoint_nullable);
    g_test_add_func("/webhook-endpoint/prompt-mode",
                    test_webhook_endpoint_prompt_mode);
    g_test_add_func("/webhook-endpoint/multi-target",
                    test_webhook_endpoint_multi_target);
    g_test_add_func("/webhook-endpoint/copy",
                    test_webhook_endpoint_copy);
    g_test_add_func("/webhook-endpoint/free-null",
                    test_webhook_endpoint_free_null);

    return g_test_run();
}
