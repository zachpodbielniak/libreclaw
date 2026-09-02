/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-secret.c - A credential nobody can guess, and comparing one
 *
 * The API server minted its bearer secrets with g_uuid_string_random(),
 * which draws from GLib's global #GRand -- a Mersenne Twister whose
 * internal state is recoverable from a few hundred consecutive outputs.
 *
 * The decisive test is not "two secrets differ", which a counter would
 * pass.  It is that the sequence does not repeat when the global #GRand
 * is reseeded: that is exactly what made an observed value an
 * observation of the stream the secret was drawn from, and it is the
 * property g_uuid_string_random() fails.
 */

#include <libreclaw.h>

#include "util/lc-secret.h"

#include <string.h>

/*
 * Reseeding the global GRand must not reproduce the secret.
 *
 * g_uuid_string_random() does: seed the generator the same way twice and
 * it emits the identical UUIDs, which is the whole vulnerability.
 */
static void
test_a_secret_does_not_come_from_the_global_prng(void)
{
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    g_autoptr(GError) error = NULL;

    g_random_set_seed(42);
    first = lc_secret_new_hex(32, &error);
    g_assert_no_error(error);
    g_assert_nonnull(first);

    g_random_set_seed(42);
    second = lc_secret_new_hex(32, &error);
    g_assert_no_error(error);
    g_assert_nonnull(second);

    g_assert_cmpstr(first, !=, second);

    /* And a UUID from the same seed *is* reproducible, which is the
     * control: without it this test would pass against a generator that
     * simply ignored the seed for an unrelated reason. */
    {
        g_autofree gchar *uuid_a = NULL;
        g_autofree gchar *uuid_b = NULL;

        g_random_set_seed(42);
        uuid_a = g_uuid_string_random();
        g_random_set_seed(42);
        uuid_b = g_uuid_string_random();

        g_assert_cmpstr(uuid_a, ==, uuid_b);
    }
}

/* The length asked for is the length drawn, hex-encoded. */
static void
test_a_secret_is_the_size_asked_for(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *small = lc_secret_new_hex(16, &error);
    g_autofree gchar *large = NULL;

    g_assert_no_error(error);
    g_assert_cmpuint(strlen(small), ==, 32);

    large = lc_secret_new_hex(32, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(strlen(large), ==, 64);

    /* Hex, so it is safe in a header, a URL and a filename. */
    g_assert_cmpuint(strspn(large, "0123456789abcdef"), ==, strlen(large));
}

/* Zero bytes is not a secret, and says so rather than returning "". */
static void
test_an_empty_secret_is_refused(void)
{
    g_autoptr(GError) error = NULL;

    g_assert_null(lc_secret_new_hex(0, &error));
    g_assert_nonnull(error);
}

/* And two draws differ, which is the weaker property but still required. */
static void
test_two_secrets_differ(void)
{
    guint i;
    g_autoptr(GHashTable) seen =
        g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    for (i = 0; i < 256; i++) {
        g_autoptr(GError) error = NULL;
        gchar *secret = lc_secret_new_hex(32, &error);

        g_assert_no_error(error);
        g_assert_false(g_hash_table_contains(seen, secret));
        g_hash_table_add(seen, secret);
    }
}

static void
test_comparing_secrets(void)
{
    g_assert_true(lc_secret_equals("abc", "abc"));
    g_assert_false(lc_secret_equals("abc", "abd"));

    /* A prefix is not a match, in either direction. */
    g_assert_false(lc_secret_equals("abc", "ab"));
    g_assert_false(lc_secret_equals("ab", "abc"));

    /* Empty and NULL are distinguishable and neither matches a value. */
    g_assert_true(lc_secret_equals("", ""));
    g_assert_false(lc_secret_equals("", "a"));
    g_assert_true(lc_secret_equals(NULL, NULL));
    g_assert_false(lc_secret_equals(NULL, "a"));
    g_assert_false(lc_secret_equals("a", NULL));
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/secret/not-from-the-global-prng",
                    test_a_secret_does_not_come_from_the_global_prng);
    g_test_add_func("/secret/size-asked-for",
                    test_a_secret_is_the_size_asked_for);
    g_test_add_func("/secret/empty-refused", test_an_empty_secret_is_refused);
    g_test_add_func("/secret/two-differ", test_two_secrets_differ);
    g_test_add_func("/secret/comparing", test_comparing_secrets);

    return g_test_run();
}
