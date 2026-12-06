/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-emoji.c - LcEmoji: the emoji-only classifier, reaction keys,
 * shortcode lookup, search and expansion.
 */

#include "libreclaw.h"

#include <string.h>

/* The emoji used below, as UTF-8 escapes so the test reads the same in
 * any editor. */
#define THUMBS_UP        "\360\237\221\215"                 /* U+1F44D */
#define THUMBS_UP_MEDIUM "\360\237\221\215\360\237\217\275" /* + U+1F3FD */
#define PARTY            "\360\237\216\211"                 /* U+1F389 */
#define JOY              "\360\237\230\202"                 /* U+1F602 */
#define HEART_FULL       "\342\235\244\357\270\217"         /* U+2764 U+FE0F */
#define HEART_BARE       "\342\235\244"                     /* U+2764 */
#define FAMILY \
	"\360\237\221\250\342\200\215\360\237\221\251\342\200\215" \
	"\360\237\221\247\342\200\215\360\237\221\246"              /* man ZWJ woman ZWJ girl ZWJ boy */
#define FLAG_US          "\360\237\207\272\360\237\207\270" /* RI U + RI S */
#define FLAG_ENGLAND \
	"\360\237\217\264\363\240\201\247\363\240\201\242\363\240\201\245" \
	"\363\240\201\256\363\240\201\247\363\240\201\277"           /* black flag + tags */
#define KEYCAP_ONE       "1\357\270\217\342\203\243"        /* 1 FE0F 20E3 */
#define KEYCAP_ONE_BARE  "1\342\203\243"                    /* 1 20E3 */

/* ------------------------------------------------------------------ */
/* Counting and the reaction rule                                      */
/* ------------------------------------------------------------------ */

/* Every kind of multi-code-point emoji counts as one. */
static void
test_count_clusters(void)
{
	g_assert_cmpuint(lc_emoji_count(THUMBS_UP), ==, 1);
	g_assert_cmpuint(lc_emoji_count(THUMBS_UP_MEDIUM), ==, 1);
	g_assert_cmpuint(lc_emoji_count(HEART_FULL), ==, 1);
	g_assert_cmpuint(lc_emoji_count(HEART_BARE), ==, 1);
	g_assert_cmpuint(lc_emoji_count(FAMILY), ==, 1);
	g_assert_cmpuint(lc_emoji_count(FLAG_US), ==, 1);
	g_assert_cmpuint(lc_emoji_count(FLAG_ENGLAND), ==, 1);
	g_assert_cmpuint(lc_emoji_count(KEYCAP_ONE), ==, 1);
	g_assert_cmpuint(lc_emoji_count(KEYCAP_ONE_BARE), ==, 1);

	/* Adjacent and spaced, both count each emoji. */
	g_assert_cmpuint(lc_emoji_count(THUMBS_UP PARTY), ==, 2);
	g_assert_cmpuint(lc_emoji_count("  " THUMBS_UP " " FAMILY "\n"), ==, 2);
	g_assert_cmpuint(lc_emoji_count(FLAG_US FLAG_US FLAG_US FLAG_US), ==, 4);

	/* A redundant VS16 stays part of its emoji. */
	g_assert_cmpuint(lc_emoji_count(THUMBS_UP "\357\270\217"), ==, 1);
}

/* Anything that is not an emoji makes the whole text not emoji-only. */
static void
test_count_rejects_text(void)
{
	g_assert_cmpuint(lc_emoji_count(NULL), ==, 0);
	g_assert_cmpuint(lc_emoji_count(""), ==, 0);
	g_assert_cmpuint(lc_emoji_count("   "), ==, 0);
	g_assert_cmpuint(lc_emoji_count(THUMBS_UP " done"), ==, 0);
	g_assert_cmpuint(lc_emoji_count("ok " THUMBS_UP), ==, 0);
	g_assert_cmpuint(lc_emoji_count("1"), ==, 0);
	g_assert_cmpuint(lc_emoji_count("#"), ==, 0);
	g_assert_cmpuint(lc_emoji_count("a"), ==, 0);
	g_assert_cmpuint(lc_emoji_count(":not_a_real_code:"), ==, 0);
	/* Invalid UTF-8. */
	g_assert_cmpuint(lc_emoji_count("\377\376"), ==, 0);
}

/* 1..3 emoji is a reaction; 4 is a message. */
static void
test_is_reaction(void)
{
	g_assert_true(lc_emoji_is_reaction(THUMBS_UP));
	g_assert_true(lc_emoji_is_reaction(" " THUMBS_UP " "));
	g_assert_true(lc_emoji_is_reaction(THUMBS_UP PARTY JOY));
	g_assert_true(lc_emoji_is_reaction(FAMILY FLAG_ENGLAND KEYCAP_ONE));
	g_assert_true(lc_emoji_is_reaction(":+1:"));
	g_assert_true(lc_emoji_is_reaction(":tada: :joy:"));

	g_assert_false(lc_emoji_is_reaction(THUMBS_UP PARTY JOY HEART_FULL));
	g_assert_false(lc_emoji_is_reaction(THUMBS_UP " done"));
	g_assert_false(lc_emoji_is_reaction(""));
	g_assert_false(lc_emoji_is_reaction(NULL));
	g_assert_false(lc_emoji_is_reaction("+1"));
}

/* A reaction splits into one key per distinct emoji, fully qualified. */
static void
test_split_reaction(void)
{
	g_auto(GStrv) two = lc_emoji_split_reaction(THUMBS_UP " " PARTY);
	g_auto(GStrv) dup = lc_emoji_split_reaction(THUMBS_UP THUMBS_UP);
	g_auto(GStrv) heart = lc_emoji_split_reaction(HEART_BARE);
	g_auto(GStrv) codes = lc_emoji_split_reaction(":+1::tada:");
	g_auto(GStrv) none = lc_emoji_split_reaction(THUMBS_UP " yes");
	g_auto(GStrv) four = lc_emoji_split_reaction(JOY JOY JOY JOY);

	g_assert_nonnull(two);
	g_assert_cmpuint(g_strv_length(two), ==, 2);
	g_assert_cmpstr(two[0], ==, THUMBS_UP);
	g_assert_cmpstr(two[1], ==, PARTY);

	g_assert_cmpuint(g_strv_length(dup), ==, 1);

	/* The bare heart is stored as its fully-qualified form. */
	g_assert_cmpuint(g_strv_length(heart), ==, 1);
	g_assert_cmpstr(heart[0], ==, HEART_FULL);

	g_assert_cmpuint(g_strv_length(codes), ==, 2);
	g_assert_cmpstr(codes[0], ==, THUMBS_UP);

	g_assert_null(none);
	g_assert_null(four);
}

/* What a tool or a client hands in is normalised to one key. */
static void
test_reaction_key(void)
{
	g_autofree gchar *a = lc_emoji_reaction_key(":+1:");
	g_autofree gchar *b = lc_emoji_reaction_key("+1");
	g_autofree gchar *c = lc_emoji_reaction_key("thumbsup");
	g_autofree gchar *d = lc_emoji_reaction_key(" " THUMBS_UP "\357\270\217 ");
	g_autofree gchar *e = lc_emoji_reaction_key(HEART_BARE);
	g_autofree gchar *f = lc_emoji_reaction_key(THUMBS_UP_MEDIUM);
	g_autofree gchar *g = lc_emoji_reaction_key(THUMBS_UP PARTY);
	g_autofree gchar *h = lc_emoji_reaction_key("nope");
	g_autofree gchar *i = lc_emoji_reaction_key("");

	g_assert_cmpstr(a, ==, THUMBS_UP);
	g_assert_cmpstr(b, ==, THUMBS_UP);
	g_assert_cmpstr(c, ==, THUMBS_UP);
	g_assert_cmpstr(d, ==, THUMBS_UP);
	g_assert_cmpstr(e, ==, HEART_FULL);
	g_assert_cmpstr(f, ==, THUMBS_UP_MEDIUM);
	g_assert_null(g);
	g_assert_null(h);
	g_assert_null(i);
}

/* ------------------------------------------------------------------ */
/* Lookup, search, expansion                                           */
/* ------------------------------------------------------------------ */

static void
test_lookup(void)
{
	const LcEmojiInfo *joy = lc_emoji_lookup_shortcode(":joy:");
	const LcEmojiInfo *up = lc_emoji_lookup(THUMBS_UP);
	const LcEmojiInfo *heart = lc_emoji_lookup(HEART_BARE);
	g_autofree gchar *code = NULL;
	g_auto(GStrv) aliases = NULL;

	g_assert_nonnull(joy);
	g_assert_cmpstr(lc_emoji_info_get_glyph(joy), ==, JOY);
	g_assert_cmpstr(lc_emoji_info_get_name(joy), ==, "face with tears of joy");
	g_assert_cmpstr(lc_emoji_info_get_group(joy), ==, "Smileys & Emotion");
	g_assert_true(lc_emoji_lookup_shortcode("joy") == joy);

	g_assert_nonnull(up);
	code = lc_emoji_info_dup_shortcode(up);
	g_assert_cmpstr(code, ==, "+1");
	aliases = lc_emoji_info_dup_aliases(up);
	g_assert_true(g_strv_contains((const gchar * const *)aliases, "thumbsup"));

	/* An unqualified form finds the fully-qualified row. */
	g_assert_nonnull(heart);
	g_assert_cmpstr(lc_emoji_info_get_glyph(heart), ==, HEART_FULL);

	g_assert_null(lc_emoji_lookup_shortcode(":definitely_not:"));
	g_assert_null(lc_emoji_lookup_shortcode("::"));
	g_assert_null(lc_emoji_lookup_shortcode(NULL));
	g_assert_null(lc_emoji_lookup("a"));

	/* The boxed type exists for GIR. */
	g_assert_true(G_TYPE_IS_BOXED(LC_TYPE_EMOJI_INFO));
}

/* Order: exact shortcode, shortcode prefixes, then name words. */
static void
test_search(void)
{
	g_autoptr(GPtrArray) jo = lc_emoji_search("jo", 0);
	g_autoptr(GPtrArray) joy = lc_emoji_search(":joy", 5);
	g_autoptr(GPtrArray) capped = lc_emoji_search("s", 7);
	g_autoptr(GPtrArray) empty = lc_emoji_search(":", 0);
	g_autoptr(GPtrArray) by_name = lc_emoji_search("tears", 0);
	gboolean has_joy = FALSE;
	guint i;

	for (i = 0; i < jo->len; i++)
	{
		if (g_strcmp0(lc_emoji_info_get_glyph(g_ptr_array_index(jo, i)),
		              JOY) == 0)
			has_joy = TRUE;
	}
	g_assert_true(has_joy);

	/* The exact shortcode comes first, and no emoji repeats. */
	g_assert_cmpuint(joy->len, >=, 1);
	g_assert_cmpstr(lc_emoji_info_get_glyph(g_ptr_array_index(joy, 0)), ==, JOY);
	for (i = 1; i < joy->len; i++)
		g_assert_true(g_ptr_array_index(joy, i) != g_ptr_array_index(joy, 0));

	g_assert_cmpuint(capped->len, ==, 7);
	g_assert_cmpuint(empty->len, ==, 0);

	/* A name word finds an emoji whose shortcode does not match. */
	has_joy = FALSE;
	for (i = 0; i < by_name->len; i++)
	{
		if (g_strcmp0(lc_emoji_info_get_glyph(g_ptr_array_index(by_name, i)),
		              JOY) == 0)
			has_joy = TRUE;
	}
	g_assert_true(has_joy);
}

static void
test_expand_shortcodes(void)
{
	g_autofree gchar *a = lc_emoji_expand_shortcodes("nice :tada: work :+1:");
	g_autofree gchar *b = lc_emoji_expand_shortcodes("keep :unknown_word: as is");
	g_autofree gchar *c = lc_emoji_expand_shortcodes("in `code :joy:` stays");
	g_autofree gchar *d = lc_emoji_expand_shortcodes("```\n:joy:\n``` but :joy:");
	g_autofree gchar *e = lc_emoji_expand_shortcodes("at 10:100:5 and :100:");
	g_autofree gchar *f = lc_emoji_expand_shortcodes("no colons here");
	g_autofree gchar *g = lc_emoji_expand_shortcodes("a ::joy:: b");
	g_autofree gchar *h = lc_emoji_expand_shortcodes("open `tick :joy:");

	g_assert_cmpstr(a, ==, "nice " PARTY " work " THUMBS_UP);
	g_assert_cmpstr(b, ==, "keep :unknown_word: as is");
	g_assert_cmpstr(c, ==, "in `code :joy:` stays");
	g_assert_cmpstr(d, ==, "```\n:joy:\n``` but " JOY);
	g_assert_cmpstr(e, ==, "at 10:100:5 and \360\237\222\257");
	g_assert_cmpstr(f, ==, "no colons here");
	g_assert_cmpstr(g, ==, "a :" JOY ": b");
	g_assert_cmpstr(h, ==, "open `tick :joy:");
	g_assert_null(lc_emoji_expand_shortcodes(NULL));
}

static void
test_describe(void)
{
	g_autofree gchar *one = lc_emoji_describe(THUMBS_UP);
	g_autofree gchar *two = lc_emoji_describe(THUMBS_UP " " PARTY);
	g_autofree gchar *text = lc_emoji_describe("hi");

	g_assert_cmpstr(one, ==, "thumbs up");
	g_assert_cmpstr(two, ==, "thumbs up, party popper");
	g_assert_null(text);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/emoji/count/clusters", test_count_clusters);
	g_test_add_func("/emoji/count/rejects-text", test_count_rejects_text);
	g_test_add_func("/emoji/is-reaction", test_is_reaction);
	g_test_add_func("/emoji/split-reaction", test_split_reaction);
	g_test_add_func("/emoji/reaction-key", test_reaction_key);
	g_test_add_func("/emoji/lookup", test_lookup);
	g_test_add_func("/emoji/search", test_search);
	g_test_add_func("/emoji/expand-shortcodes", test_expand_shortcodes);
	g_test_add_func("/emoji/describe", test_describe);

	return g_test_run();
}
