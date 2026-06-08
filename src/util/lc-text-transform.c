/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-text-transform.c - Text fork helpers for Matrix display vs TTS audio.
 *
 * Both helpers compile their regex on first use and cache it for the
 * process lifetime. They are pure with respect to their input: same
 * input string produces the same allocated output, no global state
 * beyond the cached compiled pattern.
 */

#include "util/lc-text-transform.h"

#include <string.h>

/* Known Chatterbox vocal tags. Case-insensitive match; the inner
 * whitespace in "clear throat" is hardcoded since it's the only
 * multi-word entry. Extend here if Chatterbox grows new tags. */
#define SPEECH_TAG_PATTERN \
    "\\[(?:sigh|laugh|chuckle|shush|cough|groan|sniff|gasp|clear throat)\\]"

/* Mention boundary: anchor either at the start of the string or after
 * a non-word character. This is what keeps "foo@bar.com" intact while
 * still firing on " @alice" and leading "@alice". The trailing capture
 * eats one or more word chars after the '@'. */
#define MENTION_PATTERN "(^|[^\\w])@(\\w+)"

static GRegex *
speech_tag_regex(void)
{
    static gsize once = 0;
    static GRegex *re = NULL;

    if (g_once_init_enter(&once)) {
        GError *err = NULL;
        re = g_regex_new(SPEECH_TAG_PATTERN,
                         G_REGEX_CASELESS | G_REGEX_OPTIMIZE,
                         0, &err);
        if (re == NULL) {
            g_critical("lc-text-transform: speech tag regex failed: %s",
                       err ? err->message : "(unknown)");
            g_clear_error(&err);
        }
        g_once_init_leave(&once, 1);
    }
    return re;
}

static GRegex *
mention_regex(void)
{
    static gsize once = 0;
    static GRegex *re = NULL;

    if (g_once_init_enter(&once)) {
        GError *err = NULL;
        re = g_regex_new(MENTION_PATTERN,
                         G_REGEX_OPTIMIZE,
                         0, &err);
        if (re == NULL) {
            g_critical("lc-text-transform: mention regex failed: %s",
                       err ? err->message : "(unknown)");
            g_clear_error(&err);
        }
        g_once_init_leave(&once, 1);
    }
    return re;
}

/* Collapse runs of ASCII space/tab to a single space, then trim
 * leading and trailing spaces. Other whitespace (newlines) is left
 * alone since multi-line replies still want to preserve their
 * paragraph breaks. Operates in place. */
static void
collapse_horizontal_whitespace(gchar *s)
{
    gchar *r = s;
    gchar *w = s;
    gboolean prev_space = TRUE;  /* leading-trim by treating start as space */

    while (*r != '\0') {
        if (*r == ' ' || *r == '\t') {
            if (!prev_space) {
                *w++ = ' ';
                prev_space = TRUE;
            }
            r++;
        } else if (*r == '\n') {
            /* Preserve newline; reset space tracking so the next line
             * also gets its leading whitespace trimmed. Also drop a
             * trailing space we may have just emitted. */
            if (w > s && *(w - 1) == ' ') {
                w--;
            }
            *w++ = '\n';
            prev_space = TRUE;
            r++;
        } else {
            *w++ = *r++;
            prev_space = FALSE;
        }
    }

    /* Trim a trailing space if we ended on one. */
    if (w > s && *(w - 1) == ' ') {
        w--;
    }
    *w = '\0';
}

gchar *
lc_text_strip_speech_tags(const gchar *text)
{
    GRegex *re;
    gchar  *replaced;
    GError *err = NULL;

    if (text == NULL) {
        return NULL;
    }

    re = speech_tag_regex();
    if (re == NULL) {
        return g_strdup(text);
    }

    replaced = g_regex_replace_literal(re, text, -1, 0, "", 0, &err);
    if (replaced == NULL) {
        g_warning("lc-text-transform: speech replace failed: %s",
                  err ? err->message : "(unknown)");
        g_clear_error(&err);
        return g_strdup(text);
    }

    collapse_horizontal_whitespace(replaced);
    return replaced;
}

gchar *
lc_text_strip_mention_markers(const gchar *text)
{
    GRegex *re;
    gchar  *replaced;
    GError *err = NULL;

    if (text == NULL) {
        return NULL;
    }

    re = mention_regex();
    if (re == NULL) {
        return g_strdup(text);
    }

    /* Replace with "boundary + name" — drop the '@' between them. */
    replaced = g_regex_replace(re, text, -1, 0, "\\1\\2", 0, &err);
    if (replaced == NULL) {
        g_warning("lc-text-transform: mention replace failed: %s",
                  err ? err->message : "(unknown)");
        g_clear_error(&err);
        return g_strdup(text);
    }
    return replaced;
}

/* Whole-token sequence of H's and O's, length >= 4. The constraint
 * "must contain both letters at the right counts" is enforced by the
 * eval callback below; the regex itself stays cheap. */
#define HOWL_PATTERN "(?i)\\b[HO]{4,}\\b"

static GRegex *
howl_regex(void)
{
    static gsize once = 0;
    static GRegex *re = NULL;

    if (g_once_init_enter(&once)) {
        GError *err = NULL;
        re = g_regex_new(HOWL_PATTERN, G_REGEX_OPTIMIZE, 0, &err);
        if (re == NULL) {
            g_critical("lc-text-transform: howl regex failed: %s",
                       err ? err->message : "(unknown)");
            g_clear_error(&err);
        }
        g_once_init_leave(&once, 1);
    }
    return re;
}

static gboolean
howl_eval(const GMatchInfo *info, GString *out, gpointer user_data)
{
    g_autofree gchar *token = g_match_info_fetch(info, 0);
    const gchar      *p;
    gsize             h_count = 0;
    gsize             o_count = 0;
    gsize             total;
    gsize             extras;
    gsize             i;

    (void)user_data;

    if (token == NULL) {
        return FALSE;
    }

    for (p = token; *p != '\0'; p++) {
        gchar c = *p;
        if (c == 'H' || c == 'h') {
            h_count++;
        } else if (c == 'O' || c == 'o') {
            o_count++;
        }
    }

    /* Guard rails: must have at least 2 H's and 1 O — otherwise it's
     * probably not a hype howl ("HHHH" alone, "OHHO" too small etc.) */
    if (h_count < 2 || o_count < 1) {
        g_string_append(out, token);
        return FALSE;
    }

    /* Output shape: H + N o's + H, where N = ceil(token_len / 2),
     * clamped to [2, 8]. Collapsing the H runs is the actual fix —
     * Chatterbox spells out multi-H clusters letter by letter, but a
     * single leading and trailing H phonemizes fine. Keeping the H's
     * (instead of dropping to lowercase "hooo") preserves the
     * speaker's intended shout intensity. */
    total = h_count + o_count;
    extras = (total + 1) / 2;
    if (extras < 2) extras = 2;
    if (extras > 8) extras = 8;

    g_string_append_c(out, 'H');
    for (i = 0; i < extras; i++) {
        g_string_append_c(out, 'O');
    }
    g_string_append_c(out, 'H');
    return FALSE;
}

gchar *
lc_text_rewrite_hype_howls(const gchar *text)
{
    GRegex *re;
    gchar  *replaced;
    GError *err = NULL;

    if (text == NULL) {
        return NULL;
    }

    re = howl_regex();
    if (re == NULL) {
        return g_strdup(text);
    }

    replaced = g_regex_replace_eval(re, text, -1, 0, 0,
                                    howl_eval, NULL, &err);
    if (replaced == NULL) {
        g_warning("lc-text-transform: howl rewrite failed: %s",
                  err ? err->message : "(unknown)");
        g_clear_error(&err);
        return g_strdup(text);
    }
    return replaced;
}

/* Emoji codepoint ranges, expressed as a PCRE character class:
 *   U+200D            zero-width joiner (binds emoji-ZWJ sequences)
 *   U+2600..U+27BF    misc symbols + dingbats (☀ ✨ ❤ etc.)
 *   U+FE00..U+FE0F    variation selectors (the emoji-style flag on
 *                     base codepoints like U+2764 ❤)
 *   U+1F000..U+1FFFF  emoticons + misc pictographs + transport +
 *                     supplemental symbols + regional indicators
 *                     (flag halves)
 * The `+` quantifier matches a whole run so multi-codepoint clusters
 * (ZWJ family, flags, heart+VS16) collapse in one shot. */
#define EMOJI_PATTERN \
    "[\\x{200D}\\x{2600}-\\x{27BF}\\x{FE00}-\\x{FE0F}\\x{1F000}-\\x{1FFFF}]+"

static GRegex *
emoji_regex(void)
{
    static gsize once = 0;
    static GRegex *re = NULL;

    if (g_once_init_enter(&once)) {
        GError *err = NULL;
        re = g_regex_new(EMOJI_PATTERN, G_REGEX_OPTIMIZE, 0, &err);
        if (re == NULL) {
            g_critical("lc-text-transform: emoji regex failed: %s",
                       err ? err->message : "(unknown)");
            g_clear_error(&err);
        }
        g_once_init_leave(&once, 1);
    }
    return re;
}

gchar *
lc_text_strip_emojis(const gchar *text)
{
    GRegex *re;
    gchar  *replaced;
    GError *err = NULL;

    if (text == NULL) {
        return NULL;
    }

    re = emoji_regex();
    if (re == NULL) {
        return g_strdup(text);
    }

    replaced = g_regex_replace_literal(re, text, -1, 0, "", 0, &err);
    if (replaced == NULL) {
        g_warning("lc-text-transform: emoji replace failed: %s",
                  err ? err->message : "(unknown)");
        g_clear_error(&err);
        return g_strdup(text);
    }

    collapse_horizontal_whitespace(replaced);
    return replaced;
}
