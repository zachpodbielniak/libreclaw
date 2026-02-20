/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-channel-info.c - Unit tests for LcChannelInfo boxed type
 */

#include "libreclaw.h"

/**
 * test_channel_info_new:
 *
 * Creates an LcChannelInfo and verifies that every getter returns the
 * expected value. Tests both the connected=TRUE and connected=FALSE
 * cases.
 */
static void
test_channel_info_new(void)
{
    LcChannelInfo *info_on;
    LcChannelInfo *info_off;

    info_on = lc_channel_info_new("matrix", "Matrix Chat", TRUE,
                                   LC_CHANNEL_CAPABILITY_RICH_TEXT |
                                   LC_CHANNEL_CAPABILITY_THREADING);
    g_assert_nonnull(info_on);

    g_assert_cmpstr(lc_channel_info_get_id(info_on), ==, "matrix");
    g_assert_cmpstr(lc_channel_info_get_display_name(info_on), ==, "Matrix Chat");
    g_assert_true(lc_channel_info_get_connected(info_on));
    g_assert_cmphex(lc_channel_info_get_capabilities(info_on), ==,
                    LC_CHANNEL_CAPABILITY_RICH_TEXT |
                    LC_CHANNEL_CAPABILITY_THREADING);

    lc_channel_info_free(info_on);

    info_off = lc_channel_info_new("local", "Local Channel", FALSE,
                                   LC_CHANNEL_CAPABILITY_NONE);
    g_assert_nonnull(info_off);

    g_assert_cmpstr(lc_channel_info_get_id(info_off), ==, "local");
    g_assert_cmpstr(lc_channel_info_get_display_name(info_off), ==, "Local Channel");
    g_assert_false(lc_channel_info_get_connected(info_off));
    g_assert_cmphex(lc_channel_info_get_capabilities(info_off), ==,
                    LC_CHANNEL_CAPABILITY_NONE);

    lc_channel_info_free(info_off);
}

/**
 * test_channel_info_copy:
 *
 * Copies an LcChannelInfo and verifies that the copy is an
 * independent allocation with identical field values.
 */
static void
test_channel_info_copy(void)
{
    LcChannelInfo *orig;
    LcChannelInfo *copy;

    orig = lc_channel_info_new("matrix", "Matrix Chat", TRUE,
                               LC_CHANNEL_CAPABILITY_ATTACHMENTS);
    g_assert_nonnull(orig);

    copy = lc_channel_info_copy(orig);
    g_assert_nonnull(copy);
    g_assert_true(orig != copy);

    g_assert_cmpstr(lc_channel_info_get_id(copy), ==,
                    lc_channel_info_get_id(orig));
    g_assert_cmpstr(lc_channel_info_get_display_name(copy), ==,
                    lc_channel_info_get_display_name(orig));
    g_assert_cmpint(lc_channel_info_get_connected(copy), ==,
                    lc_channel_info_get_connected(orig));
    g_assert_cmphex(lc_channel_info_get_capabilities(copy), ==,
                    lc_channel_info_get_capabilities(orig));

    lc_channel_info_free(orig);
    lc_channel_info_free(copy);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/channel-info/new", test_channel_info_new);
    g_test_add_func("/channel-info/copy", test_channel_info_copy);

    return g_test_run();
}
