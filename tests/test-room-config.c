/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-room-config.c - Unit tests for LcRoomConfig boxed type
 */

#include "libreclaw.h"

/**
 * test_room_config_new:
 *
 * Creates a room config with all fields set and verifies getters.
 */
static void
test_room_config_new(void)
{
    LcRoomConfig *rc;

    rc = lc_room_config_new("!room1:example.com", "sonnet", NULL);
    g_assert_nonnull(rc);

    g_assert_cmpstr(lc_room_config_get_room_id(rc), ==,
                    "!room1:example.com");
    g_assert_cmpstr(lc_room_config_get_model(rc), ==, "sonnet");

    lc_room_config_free(rc);
}

/**
 * test_room_config_null_model:
 *
 * Creates a room config without a model override and verifies
 * the model getter returns NULL.
 */
static void
test_room_config_null_model(void)
{
    LcRoomConfig *rc;

    rc = lc_room_config_new("!room2:example.com", NULL, NULL);
    g_assert_nonnull(rc);

    g_assert_cmpstr(lc_room_config_get_room_id(rc), ==,
                    "!room2:example.com");
    g_assert_null(lc_room_config_get_model(rc));

    lc_room_config_free(rc);
}

/**
 * test_room_config_copy:
 *
 * Verifies that a deep copy produces independent strings with
 * identical values.
 */
static void
test_room_config_copy(void)
{
    LcRoomConfig *orig;
    LcRoomConfig *copy;

    orig = lc_room_config_new("!room3:example.com", "haiku", "eco");
    copy = lc_room_config_copy(orig);

    g_assert_nonnull(copy);
    g_assert_true(orig != copy);

    g_assert_cmpstr(lc_room_config_get_room_id(copy), ==,
                    "!room3:example.com");
    g_assert_cmpstr(lc_room_config_get_model(copy), ==, "haiku");

    /* Verify strings are independent copies */
    g_assert_true(lc_room_config_get_room_id(orig) !=
                  lc_room_config_get_room_id(copy));

    lc_room_config_free(orig);
    lc_room_config_free(copy);
}

/**
 * test_room_config_copy_null_model:
 *
 * Verifies that copying a room config with NULL model preserves
 * the NULL.
 */
static void
test_room_config_copy_null_model(void)
{
    LcRoomConfig *orig;
    LcRoomConfig *copy;

    orig = lc_room_config_new("!room4:example.com", NULL, NULL);
    copy = lc_room_config_copy(orig);

    g_assert_nonnull(copy);
    g_assert_null(lc_room_config_get_model(copy));

    lc_room_config_free(orig);
    lc_room_config_free(copy);
}

/**
 * test_room_config_free_null:
 *
 * Verifies that freeing NULL is safe.
 */
static void
test_room_config_free_null(void)
{
    lc_room_config_free(NULL);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/room-config/new", test_room_config_new);
    g_test_add_func("/room-config/null-model",
                    test_room_config_null_model);
    g_test_add_func("/room-config/copy", test_room_config_copy);
    g_test_add_func("/room-config/copy-null-model",
                    test_room_config_copy_null_model);
    g_test_add_func("/room-config/free-null",
                    test_room_config_free_null);

    return g_test_run();
}
