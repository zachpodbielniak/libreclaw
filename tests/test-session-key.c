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

/*
 * lc_session_key_parse() reads the form lc_session_key_to_string() writes
 * for a key with no thread, and the room takes every middle colon: a
 * clawtilla session room is `session:<agent>:<sid>` and a Matrix room is
 * `!id:server`.  Writing the parsed key back gives the input again, which
 * is what lets an explicit key be stored and matched as a plain string.
 */
static void
test_session_key_parse(void)
{
    static const gchar *const good[] = {
        "clawtilla:dm:chief:operator",
        "clawtilla:session:chief:01m9abc:operator",
        "matrix:!abc:example.org:@zach:example.org",
        "clawtilla:r:s",
        NULL
    };
    guint i;

    for (i = 0; good[i] != NULL; i++) {
        g_autoptr(LcSessionKey) key = NULL;
        g_autoptr(GError) error = NULL;
        g_autofree gchar *back = NULL;

        key = lc_session_key_parse(good[i], &error);
        g_assert_no_error(error);
        g_assert_nonnull(key);
        g_assert_null(lc_session_key_get_thread(key));

        back = lc_session_key_to_string(key);
        g_assert_cmpstr(back, ==, good[i]);
    }

    /* The split: first colon, last colon, the room in between */
    {
        g_autoptr(LcSessionKey) key = NULL;

        key = lc_session_key_parse("clawtilla:session:chief:01m9abc:operator",
                                   NULL);
        g_assert_cmpstr(lc_session_key_get_channel(key), ==, "clawtilla");
        g_assert_cmpstr(lc_session_key_get_room(key), ==,
                        "session:chief:01m9abc");
        g_assert_cmpstr(lc_session_key_get_sender(key), ==, "operator");
    }
}

/* What does not parse is refused with a reason, never half-read. */
static void
test_session_key_parse_refuses(void)
{
    static const gchar *const bad[] = {
        "",
        "clawtilla",
        "clawtilla:agent",           /* two parts: agent mode's own key */
        ":room:sender",              /* empty channel */
        "clawtilla::sender",         /* empty room */
        "clawtilla:room:",           /* empty sender */
        "clawtilla:ro\nom:sender",   /* a control character */
        "clawtilla:\xff\xfe:sender", /* not UTF-8 */
        NULL
    };
    g_autofree gchar *long_key = NULL;
    g_autoptr(GError) error = NULL;
    guint i;

    for (i = 0; bad[i] != NULL; i++) {
        g_autoptr(LcSessionKey) key = NULL;
        g_autoptr(GError) bad_error = NULL;

        key = lc_session_key_parse(bad[i], &bad_error);
        g_assert_null(key);
        g_assert_error(bad_error, LC_ERROR, LC_ERROR_CONFIG_INVALID);
    }

    g_assert_null(lc_session_key_parse(NULL, &error));
    g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID);
    g_clear_error(&error);

    /* Bounded: one byte over the limit is refused, the limit is not */
    long_key = g_strnfill(LC_SESSION_KEY_MAX_LENGTH + 1, 'x');
    long_key[9] = ':';
    long_key[20] = ':';
    g_assert_null(lc_session_key_parse(long_key, &error));
    g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID);
    g_clear_error(&error);

    long_key[LC_SESSION_KEY_MAX_LENGTH] = '\0';
    {
        g_autoptr(LcSessionKey) key = lc_session_key_parse(long_key, &error);

        g_assert_no_error(error);
        g_assert_nonnull(key);
    }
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
    g_test_add_func("/session-key/parse", test_session_key_parse);
    g_test_add_func("/session-key/parse-refuses",
                    test_session_key_parse_refuses);

    return g_test_run();
}
