/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-local-channel.c - Unit tests for LcLocalChannel
 *
 * Tests the local channel's construction, prompt accessors, and
 * interface conformance. Actual connect/send tests are skipped
 * since they require live stdin/stdout file descriptors.
 */

#include "libreclaw.h"

/**
 * test_local_channel_new:
 *
 * Verifies construction and default values: the channel should
 * have ID "local", display name "Local CLI", default prompt "> ",
 * and start disconnected.
 */
static void
test_local_channel_new(void)
{
    g_autoptr(LcLocalChannel) local = NULL;

    local = lc_local_channel_new();
    g_assert_nonnull(local);

    /* LcChannel interface conformance */
    g_assert_true(LC_IS_CHANNEL(local));

    g_assert_cmpstr(lc_channel_get_id(LC_CHANNEL(local)), ==, "local");
    g_assert_cmpstr(lc_channel_get_display_name(LC_CHANNEL(local)), ==,
                    "Local CLI");

    /* Starts disconnected */
    g_assert_false(lc_channel_is_connected(LC_CHANNEL(local)));
}

/**
 * test_local_channel_prompt:
 *
 * Exercises the prompt getter/setter and verifies the default value.
 */
static void
test_local_channel_prompt(void)
{
    g_autoptr(LcLocalChannel) local = NULL;

    local = lc_local_channel_new();
    g_assert_nonnull(local);

    /* Default prompt */
    g_assert_cmpstr(lc_local_channel_get_prompt(local), ==, "> ");

    /* Custom prompt */
    lc_local_channel_set_prompt(local, "clawd> ");
    g_assert_cmpstr(lc_local_channel_get_prompt(local), ==, "clawd> ");

    /* NULL prompt */
    lc_local_channel_set_prompt(local, NULL);
    g_assert_null(lc_local_channel_get_prompt(local));
}

/**
 * test_local_channel_interface_type:
 *
 * Verifies that the LcLocalChannel properly implements the LcChannel
 * GInterface (type checking).
 */
static void
test_local_channel_interface_type(void)
{
    g_autoptr(LcLocalChannel) local = NULL;

    local = lc_local_channel_new();
    g_assert_nonnull(local);

    g_assert_true(G_TYPE_CHECK_INSTANCE_TYPE(local, LC_TYPE_CHANNEL));
    g_assert_true(G_TYPE_CHECK_INSTANCE_TYPE(local, LC_TYPE_LOCAL_CHANNEL));
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/local-channel/new", test_local_channel_new);
    g_test_add_func("/local-channel/prompt", test_local_channel_prompt);
    g_test_add_func("/local-channel/interface-type",
                    test_local_channel_interface_type);

    return g_test_run();
}
