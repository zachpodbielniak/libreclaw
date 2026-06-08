/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-text-transform.c - Unit tests for text transformation helpers
 * used to fork Matrix-bound display text and TTS-bound audio text.
 */

#define LC_COMPILATION 1
#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>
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
assert_strip_urls_eq(const gchar *in, const gchar *replacement,
                     const gchar *expected)
{
    g_autofree gchar *got = lc_text_strip_urls(in, replacement);
    g_assert_cmpstr(got, ==, expected);
}

static void
assert_pron_eq(GHashTable *dict, const gchar *in, const gchar *expected)
{
    g_autofree gchar *got = lc_text_apply_pronunciation(in, dict);
    g_assert_cmpstr(got, ==, expected);
}

static void
assert_speak_paths_eq(const gchar *in, const gchar *expected)
{
    g_autofree gchar *got = lc_text_speak_paths(in);
    g_assert_cmpstr(got, ==, expected);
}

static void
test_speak_paths_home(void)
{
    assert_speak_paths_eq(
        "see ~/.libreclaw/pronunciations.txt now",
        "see home slash dot libreclaw slash pronunciations dot txt now");
}

static void
test_speak_paths_absolute(void)
{
    assert_speak_paths_eq("edit /etc/hosts please",
                          "edit slash etc slash hosts please");
    assert_speak_paths_eq("/usr/bin/ls",
                          "slash usr slash bin slash ls");
}

static void
test_speak_paths_tilde_alone(void)
{
    assert_speak_paths_eq("cd ~ now", "cd home now");
    assert_speak_paths_eq("~/foo", "home slash foo");
}

static void
test_speak_paths_preserves_non_paths(void)
{
    /* No slashes, no leading ~ — should NOT be path-transformed. */
    assert_speak_paths_eq("version 3.14 is pi", "version 3.14 is pi");
    assert_speak_paths_eq("domain example.com", "domain example.com");
    assert_speak_paths_eq("nothing here", "nothing here");
}

static void
test_speak_paths_trailing_punct(void)
{
    /* Trailing sentence punctuation should stay outside the path. */
    assert_speak_paths_eq("open /tmp/foo, ok?",
                          "open slash tmp slash foo, ok?");
    assert_speak_paths_eq("at /etc/passwd.",
                          "at slash etc slash passwd.");
}

static void
test_speak_paths_null_and_empty(void)
{
    g_autofree gchar *from_null = lc_text_speak_paths(NULL);
    g_assert_null(from_null);
    assert_speak_paths_eq("", "");
}

static void
test_strip_urls_basic(void)
{
    assert_strip_urls_eq("see http://example.com here", "[link]",
                         "see [link] here");
    assert_strip_urls_eq("https://example.com/path?q=1", "[link]",
                         "[link]");
    assert_strip_urls_eq("Check https://example.com/a/b and done.",
                         "link in message",
                         "Check link in message and done.");
}

static void
test_strip_urls_multiple(void)
{
    assert_strip_urls_eq(
        "https://a.com then https://b.com",
        "[link]",
        "[link] then [link]");
}

static void
test_strip_urls_no_url(void)
{
    assert_strip_urls_eq("nothing to see here", "[link]",
                         "nothing to see here");
}

static void
test_strip_urls_preserves_punctuation(void)
{
    /* URL inside sentence, trailing punctuation should stay outside */
    assert_strip_urls_eq("Open https://example.com, then close.",
                         "[link]",
                         "Open [link], then close.");
}

static void
test_strip_urls_null_and_empty(void)
{
    g_autofree gchar *from_null = lc_text_strip_urls(NULL, "[link]");
    g_assert_null(from_null);
    assert_strip_urls_eq("", "[link]", "");
    /* NULL replacement falls back to a sane default */
    g_autofree gchar *with_null_replace =
        lc_text_strip_urls("see http://x.com end", NULL);
    g_assert_nonnull(with_null_replace);
    /* Whatever the default is, the URL must be gone. */
    g_assert_null(g_strstr_len(with_null_replace, -1, "http://"));
}

static void
test_pron_basic(void)
{
    GHashTable *dict = g_hash_table_new_full(g_str_hash, g_str_equal,
                                             g_free, g_free);
    g_hash_table_insert(dict, g_strdup("foo"), g_strdup("bar"));
    assert_pron_eq(dict, "use foo here", "use bar here");
    assert_pron_eq(dict, "foo at start", "bar at start");
    assert_pron_eq(dict, "ends with foo", "ends with bar");
    g_hash_table_unref(dict);
}

static void
test_pron_case_insensitive(void)
{
    GHashTable *dict = g_hash_table_new_full(g_str_hash, g_str_equal,
                                             g_free, g_free);
    g_hash_table_insert(dict, g_strdup("foo"), g_strdup("bar"));
    assert_pron_eq(dict, "FOO and Foo and foo", "bar and bar and bar");
    g_hash_table_unref(dict);
}

static void
test_pron_word_boundary(void)
{
    GHashTable *dict = g_hash_table_new_full(g_str_hash, g_str_equal,
                                             g_free, g_free);
    g_hash_table_insert(dict, g_strdup("git"), g_strdup("get"));
    /* Whole-word only — "digit" must not be touched. */
    assert_pron_eq(dict, "use git on digit", "use get on digit");
    g_hash_table_unref(dict);
}

static void
test_pron_hyphenated_key(void)
{
    GHashTable *dict = g_hash_table_new_full(g_str_hash, g_str_equal,
                                             g_free, g_free);
    g_hash_table_insert(dict, g_strdup("fai-memory"),
                        g_strdup("fie memory"));
    assert_pron_eq(dict, "run fai-memory now", "run fie memory now");
    g_hash_table_unref(dict);
}

static void
test_pron_multiple_keys(void)
{
    GHashTable *dict = g_hash_table_new_full(g_str_hash, g_str_equal,
                                             g_free, g_free);
    g_hash_table_insert(dict, g_strdup("foo"), g_strdup("bar"));
    g_hash_table_insert(dict, g_strdup("baz"), g_strdup("qux"));
    assert_pron_eq(dict, "foo and baz", "bar and qux");
    g_hash_table_unref(dict);
}

static void
test_pron_empty_or_null(void)
{
    /* Null dict — no change. */
    assert_pron_eq(NULL, "hello world", "hello world");
    /* Empty dict — no change. */
    GHashTable *dict = g_hash_table_new_full(g_str_hash, g_str_equal,
                                             g_free, g_free);
    assert_pron_eq(dict, "hello world", "hello world");
    g_hash_table_unref(dict);
    /* Null text. */
    g_autofree gchar *from_null = lc_text_apply_pronunciation(NULL, NULL);
    g_assert_null(from_null);
}

static void
test_pron_load_file(void)
{
    GError *err = NULL;
    gint fd;
    g_autofree gchar *path = NULL;
    GHashTable *dict;

    /* Write a small dictionary file: TAB-separated word/replacement,
     * "#" comments and blank lines allowed. */
    fd = g_file_open_tmp("lc_pron_XXXXXX", &path, &err);
    g_assert_no_error(err);
    g_assert_cmpint(fd, >=, 0);
    const gchar *content =
        "# pronunciation overrides\n"
        "foo\tbar\n"
        "\n"
        "git\tget\n"
        "fai-memory\tfie memory\n";
    g_assert_cmpint(write(fd, content, strlen(content)), ==,
                    (gssize)strlen(content));
    close(fd);

    dict = lc_text_load_pronunciation_file(path, &err);
    g_assert_no_error(err);
    g_assert_nonnull(dict);
    g_assert_cmpstr(g_hash_table_lookup(dict, "foo"), ==, "bar");
    g_assert_cmpstr(g_hash_table_lookup(dict, "git"), ==, "get");
    g_assert_cmpstr(g_hash_table_lookup(dict, "fai-memory"), ==,
                    "fie memory");
    g_assert_cmpuint(g_hash_table_size(dict), ==, 3);

    g_hash_table_unref(dict);
    g_unlink(path);
}

static void
test_pron_load_missing_file(void)
{
    GError *err = NULL;
    GHashTable *dict = lc_text_load_pronunciation_file(
        "/nonexistent/path/that/should/not/exist", &err);
    g_assert_null(dict);
    g_assert_nonnull(err);
    g_clear_error(&err);
}

static void
test_strip_emojis_basic(void)
{
    /* Single basic-pictograph emoji (smirking devil 😈) */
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
    assert_strip_mentions_eq("tell @alice now", "tell alice now");
    assert_strip_mentions_eq("@bob said hi", "bob said hi");
    assert_strip_mentions_eq("ping @Carol please", "ping Carol please");
}

static void
test_strip_mentions_multiple(void)
{
    assert_strip_mentions_eq("@alice and @bob", "alice and bob");
}

static void
test_strip_mentions_preserves_emails(void)
{
    /* '@' inside an email (word char on the left) must NOT be stripped,
     * else "user@example.com" becomes "userexample.com". */
    assert_strip_mentions_eq(
        "email user@example.com here",
        "email user@example.com here");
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
    assert_strip_mentions_eq("@alice hi", "alice hi");
}

static void
test_howl_basic_scaling(void)
{
    /* Lowercase "whoo" + extra o's. Floor at 3 o's so short howls
     * still read as a shout, clamped above at 8 to keep it sane.
     * Extras = max(3, ceil(token_len / 2)). */
    assert_howl_eq("HOHH", "whooo");                      /* len 4  -> floor 3 */
    assert_howl_eq("HHHOOOHHHH", "whooooo");              /* len 10 -> 5 */
    assert_howl_eq("HOHHHHHHHHHHHHHH", "whoooooooo");     /* len 16 -> 8 clamp */
}

static void
test_howl_case_insensitive(void)
{
    assert_howl_eq("hohh", "whooo");
    assert_howl_eq("Hohhh", "whooo");
}

static void
test_howl_inside_sentence(void)
{
    assert_howl_eq("wow HOHHH yeah", "wow whooo yeah");
    assert_howl_eq("HHHOOOHHHH!", "whooooo!");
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

    g_test_add_func("/text-transform/urls/basic", test_strip_urls_basic);
    g_test_add_func("/text-transform/urls/multiple", test_strip_urls_multiple);
    g_test_add_func("/text-transform/urls/no-url", test_strip_urls_no_url);
    g_test_add_func("/text-transform/urls/punctuation",
                    test_strip_urls_preserves_punctuation);
    g_test_add_func("/text-transform/urls/null-empty",
                    test_strip_urls_null_and_empty);

    g_test_add_func("/text-transform/pron/basic", test_pron_basic);
    g_test_add_func("/text-transform/pron/case-insensitive",
                    test_pron_case_insensitive);
    g_test_add_func("/text-transform/pron/word-boundary",
                    test_pron_word_boundary);
    g_test_add_func("/text-transform/pron/hyphenated", test_pron_hyphenated_key);
    g_test_add_func("/text-transform/pron/multiple-keys",
                    test_pron_multiple_keys);
    g_test_add_func("/text-transform/pron/empty-or-null",
                    test_pron_empty_or_null);
    g_test_add_func("/text-transform/pron/load-file", test_pron_load_file);
    g_test_add_func("/text-transform/pron/load-missing",
                    test_pron_load_missing_file);

    g_test_add_func("/text-transform/paths/home", test_speak_paths_home);
    g_test_add_func("/text-transform/paths/absolute",
                    test_speak_paths_absolute);
    g_test_add_func("/text-transform/paths/tilde-alone",
                    test_speak_paths_tilde_alone);
    g_test_add_func("/text-transform/paths/preserves-non-paths",
                    test_speak_paths_preserves_non_paths);
    g_test_add_func("/text-transform/paths/trailing-punct",
                    test_speak_paths_trailing_punct);
    g_test_add_func("/text-transform/paths/null-empty",
                    test_speak_paths_null_and_empty);

    return g_test_run();
}
