/*
 * test-text-split.c - Cutting a long markdown text into messages.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <glib.h>
#include <string.h>

#include "util/lc-text-split.h"

static gboolean
at_most(const gchar *part, gpointer user_data)
{
    return strlen(part) <= *(gsize *)user_data;
}

/* Every part of @text, none over @limit bytes. */
static GPtrArray *
split(const gchar *text, gsize limit)
{
    g_autoptr(LcTextSplitter) splitter = lc_text_splitter_new(text);
    GPtrArray *parts = g_ptr_array_new_with_free_func(g_free);
    gboolean last = FALSE;

    while (!last) {
        gchar *part = lc_text_splitter_peek(splitter, at_most, &limit);

        g_assert_nonnull(part);
        g_assert_cmpuint(strlen(part), <=, limit);
        g_assert_true(g_utf8_validate(part, -1, NULL));
        g_ptr_array_add(parts, part);
        last = lc_text_splitter_is_last(splitter);
        lc_text_splitter_advance(splitter);
        g_assert_cmpuint(parts->len, <, 10000);
    }
    return parts;
}

static void
assert_parts(const gchar *text, gsize limit, ...)
{
    g_autoptr(GPtrArray) parts = split(text, limit);
    const gchar *want;
    va_list args;
    guint i = 0;

    va_start(args, limit);
    while ((want = va_arg(args, const gchar *)) != NULL) {
        g_assert_cmpuint(i, <, parts->len);
        g_assert_cmpstr(g_ptr_array_index(parts, i), ==, want);
        i++;
    }
    va_end(args);
    g_assert_cmpuint(parts->len, ==, i);
}

/* What fits is one part, byte for byte, whatever it holds. */
static void
test_whole(void)
{
    assert_parts("", 10, "", NULL);
    assert_parts("  hi \n\n", 10, "  hi \n\n", NULL);
    assert_parts("```\nnever closed", 100, "```\nnever closed", NULL);
}

static void
test_boundaries(void)
{
    /* a paragraph, before a line */
    assert_parts("one one one\n\ntwo two\nthree", 20, "one one one", "two two\nthree",
                 NULL);
    /* several blank lines are one gap */
    assert_parts("one one one\n\n\n\n  two", 15, "one one one", "  two", NULL);
    /* a line, before a space */
    assert_parts("one two x\nthree four", 16, "one two x", "three four", NULL);
    /* a space, before a letter */
    assert_parts("one two three", 9, "one two", "three", NULL);
    /* no place at all */
    assert_parts("aaaaaaaa", 5, "aaaaa", "aaa", NULL);
    /* an early line, rather than a word cut */
    assert_parts("ab\nccccccccccccccc", 15, "ab", "ccccccccccccccc", NULL);
    /* only white space is left: no part of its own */
    assert_parts("one two\n\n  \n", 9, "one two", NULL);
}

/* No character is cut in two, whatever the limit. */
static void
test_utf8(void)
{
    gsize limit;

    for (limit = 4; limit < 20; limit++) {
        g_autoptr(GPtrArray) parts = split(
            "\xf0\x9f\xa5\xa9\xc3\xa9\xe2\x82\xac\xf0\x9f\xa5\xa9\xc3\xa9", limit);
        g_autoptr(GString) joined = g_string_new(NULL);
        guint i;

        for (i = 0; i < parts->len; i++)
            g_string_append(joined, g_ptr_array_index(parts, i));
        g_assert_cmpstr(joined->str, ==,
                        "\xf0\x9f\xa5\xa9\xc3\xa9\xe2\x82\xac\xf0\x9f\xa5\xa9\xc3\xa9");
    }
}

static void
test_fences(void)
{
    /* closed in one part, opened again with its language in the next */
    assert_parts("```c\nint a;\nint b;\n```\nend", 18,
                 "```c\nint a;\n```", "```c\nint b;\n```", "end", NULL);
    /* tildes, longer runs and an indented block keep their own fence */
    assert_parts("  ~~~~ x\n  ``` a\n  bbb\n  ~~~~", 24,
                 "  ~~~~ x\n  ``` a\n  ~~~~", "  ~~~~ x\n  bbb\n  ~~~~",
                 NULL);
    /* code that ends where the part does: no empty block follows */
    assert_parts("```\naaaaaaa\n```\n\nafter that", 16,
                 "```\naaaaaaa\n```", "after that", NULL);
    /* never an empty block at the end: the cut goes before the fence */
    assert_parts("words here\n```c\nint a;\n```", 19, "words here",
                 "```c\nint a;\n```", NULL);
    /* a blank line in code is not a paragraph's end; it is kept */
    assert_parts("```\naa\n\nbb\n```", 13, "```\naa\n\n```", "```\nbb\n```",
                 NULL);
    /* a code span is no fence */
    assert_parts("```x``` y\nsecond line", 15, "```x``` y", "second line",
                 NULL);
}

/* A long mixed text: no word is lost, the order holds, every part's
 * fences are balanced and the parts are not wastefully short. */
static void
test_long(void)
{
    g_autoptr(GString) text = g_string_new(NULL);
    g_autoptr(GPtrArray) parts = NULL;
    guint next = 0;
    guint i;

    for (i = 0; i < 20000; i++) {
        if (i % 1000 == 100)
            g_string_append(text, "\n```python\n");
        g_string_append_printf(text, "w%u%s", i,
                               i % 50 == 49 ? "\n\n" : i % 9 == 8 ? "\n" : " ");
        if (i % 1000 == 700)
            g_string_append(text, "\n```\n");
    }
    parts = split(text->str, 8000);
    g_assert_cmpuint(parts->len, >, text->len / 8000);
    g_assert_cmpuint(parts->len, <, text->len / 4000);
    for (i = 0; i < parts->len; i++) {
        const gchar *part = g_ptr_array_index(parts, i);
        const gchar *at;
        guint fences = 0;

        for (at = part; (at = strstr(at, "```")) != NULL; at += 3)
            fences++;
        g_assert_cmpuint(fences % 2, ==, 0);
        for (at = part; (at = strchr(at, 'w')) != NULL; at++) {
            g_assert_cmpuint(g_ascii_strtoull(at + 1, NULL, 10), ==, next);
            next++;
        }
    }
    g_assert_cmpuint(next, ==, 20000);
}

/* Asked again with less room: a shorter part from the same place.  And
 * where nothing fits, the answer is NULL, not a loop. */
static void
test_retry_smaller(void)
{
    g_autoptr(LcTextSplitter) splitter = lc_text_splitter_new("one two three");
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    gsize limit = 100;

    first = lc_text_splitter_peek(splitter, at_most, &limit);
    g_assert_cmpstr(first, ==, "one two three");
    g_assert_true(lc_text_splitter_is_last(splitter));
    limit = 4;
    second = lc_text_splitter_peek(splitter, at_most, &limit);
    g_assert_cmpstr(second, ==, "one");
    g_assert_false(lc_text_splitter_is_last(splitter));
    limit = 0;
    g_assert_null(lc_text_splitter_peek(splitter, at_most, &limit));
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/text-split/whole", test_whole);
    g_test_add_func("/text-split/boundaries", test_boundaries);
    g_test_add_func("/text-split/utf8", test_utf8);
    g_test_add_func("/text-split/fences", test_fences);
    g_test_add_func("/text-split/long", test_long);
    g_test_add_func("/text-split/retry-smaller", test_retry_smaller);
    return g_test_run();
}
