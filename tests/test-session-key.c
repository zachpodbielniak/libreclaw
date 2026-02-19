/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session-key.c - Unit tests for LcSessionKey boxed type
 */

#include "libreclaw.h"

/**
 * test_session_key_new:
 *
 * Creates a session key with all fields populated and verifies each
 * getter returns the expected value.
 */
static void
test_session_key_new(void)
{
    LcSessionKey *key;

    key = lc_session_key_new(
        "matrix",               /* channel */
        "!room:example.com",    /* room    */
        "@alice:example.com",   /* sender  */
        "$thread1"              /* thread  */
    );
    g_assert_nonnull(key);

    g_assert_cmpstr(lc_session_key_get_channel(key), ==, "matrix");
    g_assert_cmpstr(lc_session_key_get_room(key), ==, "!room:example.com");
    g_assert_cmpstr(lc_session_key_get_sender(key), ==, "@alice:example.com");
    g_assert_cmpstr(lc_session_key_get_thread(key), ==, "$thread1");

    lc_session_key_free(key);
}

/**
 * test_session_key_to_string_with_thread:
 *
 * Verifies the "channel:room:sender:thread" format when the thread
 * field is non-%NULL.
 */
static void
test_session_key_to_string_with_thread(void)
{
    LcSessionKey *key;
    g_autofree gchar *str = NULL;

    key = lc_session_key_new("matrix", "room1", "sender1", "thread1");
    g_assert_nonnull(key);

    str = lc_session_key_to_string(key);
    g_assert_cmpstr(str, ==, "matrix:room1:sender1:thread1");

    lc_session_key_free(key);
}

/**
 * test_session_key_to_string_without_thread:
 *
 * Verifies the "channel:room:sender" format when the thread field
 * is %NULL.
 */
static void
test_session_key_to_string_without_thread(void)
{
    LcSessionKey *key;
    g_autofree gchar *str = NULL;

    key = lc_session_key_new("local", "room1", "sender1", NULL);
    g_assert_nonnull(key);

    str = lc_session_key_to_string(key);
    g_assert_cmpstr(str, ==, "local:room1:sender1");

    lc_session_key_free(key);
}

/**
 * test_session_key_hash_equal:
 *
 * Two session keys with identical fields must produce the same hash
 * and compare equal. Two keys that differ in at least one field must
 * not compare equal.
 */
static void
test_session_key_hash_equal(void)
{
    LcSessionKey *key_a;
    LcSessionKey *key_b;
    LcSessionKey *key_diff;

    key_a = lc_session_key_new("matrix", "room1", "sender1", "thread1");
    key_b = lc_session_key_new("matrix", "room1", "sender1", "thread1");
    key_diff = lc_session_key_new("local", "room2", "sender2", NULL);

    g_assert_nonnull(key_a);
    g_assert_nonnull(key_b);
    g_assert_nonnull(key_diff);

    /* identical keys: same hash, equal */
    g_assert_cmpuint(lc_session_key_hash(key_a), ==, lc_session_key_hash(key_b));
    g_assert_true(lc_session_key_equal(key_a, key_b));

    /* different keys: not equal */
    g_assert_false(lc_session_key_equal(key_a, key_diff));

    lc_session_key_free(key_a);
    lc_session_key_free(key_b);
    lc_session_key_free(key_diff);
}

/**
 * test_session_key_copy:
 *
 * Copies a session key and verifies the copy is an independent
 * allocation with identical field values.
 */
static void
test_session_key_copy(void)
{
    LcSessionKey *orig;
    LcSessionKey *copy;

    orig = lc_session_key_new("matrix", "room1", "sender1", "thread1");
    g_assert_nonnull(orig);

    copy = lc_session_key_copy(orig);
    g_assert_nonnull(copy);
    g_assert_true(orig != copy);

    /* all fields match */
    g_assert_cmpstr(lc_session_key_get_channel(copy), ==,
                    lc_session_key_get_channel(orig));
    g_assert_cmpstr(lc_session_key_get_room(copy), ==,
                    lc_session_key_get_room(orig));
    g_assert_cmpstr(lc_session_key_get_sender(copy), ==,
                    lc_session_key_get_sender(orig));
    g_assert_cmpstr(lc_session_key_get_thread(copy), ==,
                    lc_session_key_get_thread(orig));

    /* they are equal in value */
    g_assert_true(lc_session_key_equal(orig, copy));

    lc_session_key_free(orig);
    lc_session_key_free(copy);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/session-key/new", test_session_key_new);
    g_test_add_func("/session-key/to-string-with-thread",
                    test_session_key_to_string_with_thread);
    g_test_add_func("/session-key/to-string-without-thread",
                    test_session_key_to_string_without_thread);
    g_test_add_func("/session-key/hash-equal", test_session_key_hash_equal);
    g_test_add_func("/session-key/copy", test_session_key_copy);

    return g_test_run();
}
