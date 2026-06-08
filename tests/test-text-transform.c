/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-text-transform.c - Unit tests for text transformation helpers
 * used to fork Matrix-bound display text and TTS-bound audio text.
 */

#define LC_COMPILATION 1
#include <glib.h>
#include "util/lc-text-transform.h"

static void
assert_strip_speech_eq(const gchar *in, const gchar *expected)
{
    g_autofree gchar *got = lc_text_strip_speech_tags(in);
    g_assert_cmpstr(got, ==, expected);
}

static void
assert_strip_mentions_eq(const gchar *in, const gchar *expected)
{
    g_autofree gchar *got = lc_text_strip_mention_markers(in);
    g_assert_cmpstr(got, ==, expected);
}

static void
assert_howl_eq(const gchar *in, const gchar *expected)
{
    g_autofree gchar *got = lc_text_rewrite_hype_howls(in);
    g_assert_cmpstr(got, ==, expected);
}

static void
assert_strip_emojis_eq(const gchar *in, const gchar *expected)
{
    g_autofree gchar *got = lc_text_strip_emojis(in);
    g_assert_cmpstr(got, ==, expected);
}

static void
test_strip_emojis_basic(void)
{
    /* Single basic-pictograph emoji (Fai's smirk 😈) */
    assert_strip_emojis_eq("Hello \xf0\x9f\x98\x88 world", "Hello world");
    /* Multiple back-to-back: 🎉🎊 */
    assert_strip_emojis_eq("\xf0\x9f\x8e\x89\xf0\x9f\x8e\x8a party", "party");
    /* Trailing emoji */
    assert_strip_emojis_eq("done \xf0\x9f\x91\x8d", "done");
}

static void
test_strip_emojis_misc_symbols(void)
{
    /* U+2600..U+27BF block — ☀ (U+2600) sun, ✨ (U+2728) sparkles */
    assert_strip_emojis_eq("good \xe2\x98\x80 morning", "good morning");
    assert_strip_emojis_eq("nice \xe2\x9c\xa8 work", "nice work");
}

static void
test_strip_emojis_zwj_sequence(void)
{
    /* Family emoji 👨‍👩‍👧 = man + ZWJ + woman + ZWJ + girl. Whole
     * cluster including the joiners must go. */
    assert_strip_emojis_eq(
        "\xf0\x9f\x91\xa8\xe2\x80\x8d\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x91\xa7 cute",
        "cute");
}

static void
test_strip_emojis_flag(void)
{
    /* US flag 🇺🇸 = regional indicator U + S */
    assert_strip_emojis_eq("from \xf0\x9f\x87\xba\xf0\x9f\x87\xb8 with love",
                           "from with love");
}

static void
test_strip_emojis_variation_selector(void)
{
    /* ❤️ = U+2764 heart + U+FE0F variation selector (text→emoji) */
    assert_strip_emojis_eq("\xe2\x9d\xa4\xef\xb8\x8f thanks", "thanks");
}

static void
test_strip_emojis_preserves_plain_text(void)
{
    assert_strip_emojis_eq("no emojis here", "no emojis here");
    assert_strip_emojis_eq("punctuation: !?.,;", "punctuation: !?.,;");
    /* Accented letters must NOT be stripped (they aren't symbols). */
    assert_strip_emojis_eq("naïve résumé", "naïve résumé");
}

static void
test_strip_emojis_null_and_empty(void)
{
    g_autofree gchar *from_null = lc_text_strip_emojis(NULL);
    g_assert_null(from_null);
    assert_strip_emojis_eq("", "");
}

static void
test_strip_speech_basic(void)
{
    assert_strip_speech_eq("hello [sigh] world", "hello world");
    assert_strip_speech_eq("[laugh] funny", "funny");
    assert_strip_speech_eq("done [chuckle]", "done");
}

static void
test_strip_speech_all_tags(void)
{
    assert_strip_speech_eq(
        "[clear throat] hi [sigh] [laugh] [chuckle] [shush] [cough] "
        "[groan] [sniff] [gasp] bye",
        "hi bye");
}

static void
test_strip_speech_punctuation_adjacent(void)
{
    /* Leading bracket at sentence head shouldn't leave a stray space
     * before the next word, and a tag mid-sentence shouldn't leave
     * a double space. */
    assert_strip_speech_eq("amused. [chuckle] Like", "amused. Like");
    assert_strip_speech_eq("[sigh] Okay so.", "Okay so.");
    assert_strip_speech_eq("end.", "end.");
}

static void
test_strip_speech_preserves_unknown_brackets(void)
{
    /* Code-like brackets and unknown tags must pass through untouched. */
    assert_strip_speech_eq("array [0] is fine", "array [0] is fine");
    assert_strip_speech_eq("[TODO] keep this", "[TODO] keep this");
    assert_strip_speech_eq("see [section 2]", "see [section 2]");
}

static void
test_strip_speech_case_insensitive(void)
{
    assert_strip_speech_eq("[Sigh] hi", "hi");
    assert_strip_speech_eq("[LAUGH] yo", "yo");
}

static void
test_strip_speech_null_and_empty(void)
{
    g_autofree gchar *from_null = lc_text_strip_speech_tags(NULL);
    g_assert_null(from_null);
    assert_strip_speech_eq("", "");
}

static void
test_strip_mentions_basic(void)
{
    assert_strip_mentions_eq("tell @zach now", "tell zach now");
    assert_strip_mentions_eq("@ben said hi", "ben said hi");
    assert_strip_mentions_eq("ping @Fai please", "ping Fai please");
}

static void
test_strip_mentions_multiple(void)
{
    assert_strip_mentions_eq("@ben and @zach", "ben and zach");
}

static void
test_strip_mentions_preserves_emails(void)
{
    /* '@' inside an email (word char on the left) must NOT be stripped,
     * else "bdoty@anywareinteractive.com" becomes "bdotyanywareinteractive.com". */
    assert_strip_mentions_eq(
        "email bdoty@anywareinteractive.com here",
        "email bdoty@anywareinteractive.com here");
}

static void
test_strip_mentions_bare_at(void)
{
    /* A bare '@' not followed by a word char stays. */
    assert_strip_mentions_eq("rate is @ 5%", "rate is @ 5%");
    /* "@@bang" is malformed; behavior is the second @-name still gets
     * stripped, leaving the orphan @ — acceptable for TTS. */
    assert_strip_mentions_eq("@@bang", "@bang");
}

static void
test_strip_mentions_at_start(void)
{
    assert_strip_mentions_eq("@zach hi", "zach hi");
}

static void
test_howl_basic_scaling(void)
{
    /* "H" + ceil(token_len / 2) o's + "H", clamped to [2, 8] o's. */
    assert_howl_eq("HOHH", "HOOH");                       /* len 4  -> 2 o's */
    assert_howl_eq("HHHOOOHHHH", "HOOOOOH");              /* len 10 -> 5 o's */
    assert_howl_eq("HOHHHHHHHHHHHHHH", "HOOOOOOOOH");     /* len 16 -> 8 o's clamp */
}

static void
test_howl_case_insensitive(void)
{
    assert_howl_eq("hohh", "HOOH");
    assert_howl_eq("Hohhh", "HOOOH");
}

static void
test_howl_inside_sentence(void)
{
    assert_howl_eq("wow HOHHH yeah", "wow HOOOH yeah");
    assert_howl_eq("HHHOOOHHHH!", "HOOOOOH!");
}

static void
test_howl_skips_short_or_non_match(void)
{
    /* Too short — leave alone. */
    assert_howl_eq("HO", "HO");
    assert_howl_eq("HOO", "HOO");
    /* Contains a non-H/O letter — leave alone. */
    assert_howl_eq("HOSE", "HOSE");
    assert_howl_eq("OHH no", "OHH no");
    /* All H, no O — leave alone. */
    assert_howl_eq("HHHH", "HHHH");
}

static void
test_howl_null_and_empty(void)
{
    g_autofree gchar *from_null = lc_text_rewrite_hype_howls(NULL);
    g_assert_null(from_null);
    assert_howl_eq("", "");
}

static void
test_strip_mentions_null_and_empty(void)
{
    g_autofree gchar *from_null = lc_text_strip_mention_markers(NULL);
    g_assert_null(from_null);
    assert_strip_mentions_eq("", "");
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/text-transform/speech/basic", test_strip_speech_basic);
    g_test_add_func("/text-transform/speech/all-tags", test_strip_speech_all_tags);
    g_test_add_func("/text-transform/speech/punctuation",
                    test_strip_speech_punctuation_adjacent);
    g_test_add_func("/text-transform/speech/preserves-unknown",
                    test_strip_speech_preserves_unknown_brackets);
    g_test_add_func("/text-transform/speech/case-insensitive",
                    test_strip_speech_case_insensitive);
    g_test_add_func("/text-transform/speech/null-empty",
                    test_strip_speech_null_and_empty);

    g_test_add_func("/text-transform/mentions/basic", test_strip_mentions_basic);
    g_test_add_func("/text-transform/mentions/multiple",
                    test_strip_mentions_multiple);
    g_test_add_func("/text-transform/mentions/preserves-emails",
                    test_strip_mentions_preserves_emails);
    g_test_add_func("/text-transform/mentions/bare-at", test_strip_mentions_bare_at);
    g_test_add_func("/text-transform/mentions/at-start",
                    test_strip_mentions_at_start);
    g_test_add_func("/text-transform/mentions/null-empty",
                    test_strip_mentions_null_and_empty);

    g_test_add_func("/text-transform/howl/basic-scaling",
                    test_howl_basic_scaling);
    g_test_add_func("/text-transform/howl/case-insensitive",
                    test_howl_case_insensitive);
    g_test_add_func("/text-transform/howl/inside-sentence",
                    test_howl_inside_sentence);
    g_test_add_func("/text-transform/howl/skips-non-match",
                    test_howl_skips_short_or_non_match);
    g_test_add_func("/text-transform/howl/null-empty",
                    test_howl_null_and_empty);

    g_test_add_func("/text-transform/emojis/basic", test_strip_emojis_basic);
    g_test_add_func("/text-transform/emojis/misc-symbols",
                    test_strip_emojis_misc_symbols);
    g_test_add_func("/text-transform/emojis/zwj-sequence",
                    test_strip_emojis_zwj_sequence);
    g_test_add_func("/text-transform/emojis/flag", test_strip_emojis_flag);
    g_test_add_func("/text-transform/emojis/variation-selector",
                    test_strip_emojis_variation_selector);
    g_test_add_func("/text-transform/emojis/preserves-plain",
                    test_strip_emojis_preserves_plain_text);
    g_test_add_func("/text-transform/emojis/null-empty",
                    test_strip_emojis_null_and_empty);

    return g_test_run();
}
