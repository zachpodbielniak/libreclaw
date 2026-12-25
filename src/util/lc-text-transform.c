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
#include "util/lc-guarded-file.h"

#include <glib/gstdio.h>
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

    /* Output shape: preserve the H-O-H structure the user typed,
     * just lowercase it and cap the run lengths so Chatterbox doesn't
     * choke on a 30-char shout: "h" + N "o"s + optional trailing "h"
     * iff the input ended in H. N = clamp(o_count, 3, 8). Whatever
     * Chatterbox does with "hooooh" is whatever it does — no more
     * trying to phonemize creatively. */
    {
        gboolean trailing_h;
        gsize    len = strlen(token);
        gchar    last = token[len - 1];

        trailing_h = (last == 'H' || last == 'h');

        extras = o_count;
        if (extras < 3) extras = 3;
        if (extras > 8) extras = 8;

        g_string_append_c(out, 'h');
        for (i = 0; i < extras; i++) {
            g_string_append_c(out, 'o');
        }
        if (trailing_h) {
            g_string_append_c(out, 'h');
        }
    }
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

/* URL matcher: scheme + "://" + a run of non-whitespace/bracket chars,
 * with trailing common punctuation excluded so it stays in the
 * sentence. */
#define URL_PATTERN \
    "https?://[^\\s<>]+?(?=[.,;:!?]*(?:\\s|<|>|$))"

#define URL_DEFAULT_REPLACEMENT "link in message"

static GRegex *
url_regex(void)
{
    static gsize once = 0;
    static GRegex *re = NULL;

    if (g_once_init_enter(&once)) {
        GError *err = NULL;
        re = g_regex_new(URL_PATTERN,
                         G_REGEX_CASELESS | G_REGEX_OPTIMIZE,
                         0, &err);
        if (re == NULL) {
            g_critical("lc-text-transform: url regex failed: %s",
                       err ? err->message : "(unknown)");
            g_clear_error(&err);
        }
        g_once_init_leave(&once, 1);
    }
    return re;
}

gchar *
lc_text_strip_urls(const gchar *text, const gchar *replacement)
{
    GRegex *re;
    gchar  *replaced;
    GError *err = NULL;

    if (text == NULL) {
        return NULL;
    }

    if (replacement == NULL) {
        replacement = URL_DEFAULT_REPLACEMENT;
    }

    re = url_regex();
    if (re == NULL) {
        return g_strdup(text);
    }

    replaced = g_regex_replace_literal(re, text, -1, 0, replacement,
                                       0, &err);
    if (replaced == NULL) {
        g_warning("lc-text-transform: url replace failed: %s",
                  err ? err->message : "(unknown)");
        g_clear_error(&err);
        return g_strdup(text);
    }
    return replaced;
}

/* Pronunciation regex callback: look up the matched token (lowercased)
 * in the dictionary and emit the replacement. */
static gboolean
pron_eval(const GMatchInfo *info, GString *out, gpointer user_data)
{
    GHashTable       *dict = user_data;
    g_autofree gchar *token = g_match_info_fetch(info, 0);
    g_autofree gchar *key   = NULL;
    const gchar      *replacement;

    if (token == NULL) {
        return FALSE;
    }

    key = g_ascii_strdown(token, -1);
    replacement = g_hash_table_lookup(dict, key);
    if (replacement == NULL) {
        g_string_append(out, token);
    } else {
        g_string_append(out, replacement);
    }
    return FALSE;
}

/* Build an alternation regex from the dict's keys. Boundary is
 * "not preceded/followed by an ASCII letter or digit" so hyphens
 * inside keys are honoured naturally. Keys are escaped to keep regex
 * metacharacters in user input from breaking the pattern. */
static GRegex *
build_pron_regex(GHashTable *dict, GHashTable **out_lower_dict)
{
    GHashTableIter iter;
    gpointer       k, v;
    GString       *pattern;
    GHashTable    *lower_dict;
    GRegex        *re;
    GError        *err = NULL;
    gboolean       first = TRUE;

    if (dict == NULL || g_hash_table_size(dict) == 0) {
        return NULL;
    }

    pattern = g_string_new("(?<![A-Za-z0-9])(?:");
    lower_dict = g_hash_table_new_full(g_str_hash, g_str_equal,
                                       g_free, g_free);

    g_hash_table_iter_init(&iter, dict);
    while (g_hash_table_iter_next(&iter, &k, &v)) {
        const gchar *key  = k;
        const gchar *val  = v;
        gchar       *esc  = g_regex_escape_string(key, -1);
        gchar       *low  = g_ascii_strdown(key, -1);

        if (!first)
            g_string_append_c(pattern, '|');
        g_string_append(pattern, esc);
        first = FALSE;

        g_hash_table_insert(lower_dict, low, g_strdup(val));
        g_free(esc);
    }
    g_string_append(pattern, ")(?![A-Za-z0-9])");

    re = g_regex_new(pattern->str,
                     G_REGEX_CASELESS | G_REGEX_OPTIMIZE,
                     0, &err);
    g_string_free(pattern, TRUE);

    if (re == NULL) {
        g_warning("lc-text-transform: pron regex build failed: %s",
                  err ? err->message : "(unknown)");
        g_clear_error(&err);
        g_hash_table_unref(lower_dict);
        return NULL;
    }

    *out_lower_dict = lower_dict;
    return re;
}

gchar *
lc_text_apply_pronunciation(const gchar *text, GHashTable *dict)
{
    GRegex     *re;
    GHashTable *lower_dict = NULL;
    gchar      *replaced;
    GError     *err = NULL;

    if (text == NULL) {
        return NULL;
    }
    if (dict == NULL || g_hash_table_size(dict) == 0) {
        return g_strdup(text);
    }

    re = build_pron_regex(dict, &lower_dict);
    if (re == NULL) {
        return g_strdup(text);
    }

    replaced = g_regex_replace_eval(re, text, -1, 0, 0,
                                    pron_eval, lower_dict, &err);
    g_regex_unref(re);
    g_hash_table_unref(lower_dict);

    if (replaced == NULL) {
        g_warning("lc-text-transform: pron replace failed: %s",
                  err ? err->message : "(unknown)");
        g_clear_error(&err);
        return g_strdup(text);
    }
    return replaced;
}

/* Path token: either a bare '~', a '~/...' home-relative path, or a
 * '/...' absolute path. Trailing sentence punctuation is excluded via
 * a non-capturing lookahead so it stays attached to the surrounding
 * sentence. Token must be followed by whitespace or end-of-string at
 * the outer boundary. */
#define PATH_PATTERN \
    "(?:~(?:/[^\\s]+?)?|/[^\\s]+?)(?=[.,;:!?]*(?:\\s|$))"

static GRegex *
path_regex(void)
{
    static gsize once = 0;
    static GRegex *re = NULL;

    if (g_once_init_enter(&once)) {
        GError *err = NULL;
        re = g_regex_new(PATH_PATTERN, G_REGEX_OPTIMIZE, 0, &err);
        if (re == NULL) {
            g_critical("lc-text-transform: path regex failed: %s",
                       err ? err->message : "(unknown)");
            g_clear_error(&err);
        }
        g_once_init_leave(&once, 1);
    }
    return re;
}

/* Per-match rewrite: ~ → "home", / → "slash", . → "dot" — all space
 * separated. Other characters pass through verbatim. */
static gboolean
path_eval(const GMatchInfo *info, GString *out, gpointer user_data)
{
    g_autofree gchar *token = g_match_info_fetch(info, 0);
    const gchar      *p;
    gboolean          first = TRUE;

    (void)user_data;

    if (token == NULL) {
        return FALSE;
    }

    for (p = token; *p != '\0'; ) {
        const gchar *word_start = NULL;
        const gchar *emit = NULL;

        if (*p == '~') {
            emit = "home";
            p++;
        } else if (*p == '/') {
            emit = "slash";
            p++;
        } else if (*p == '.') {
            emit = "dot";
            p++;
        } else {
            word_start = p;
            while (*p != '\0' && *p != '/' && *p != '.' && *p != '~') {
                p++;
            }
        }

        if (!first) {
            g_string_append_c(out, ' ');
        }
        first = FALSE;

        if (emit != NULL) {
            g_string_append(out, emit);
        } else {
            g_string_append_len(out, word_start, p - word_start);
        }
    }
    return FALSE;
}

gchar *
lc_text_speak_paths(const gchar *text)
{
    GRegex *re;
    gchar  *replaced;
    GError *err = NULL;

    if (text == NULL) {
        return NULL;
    }

    re = path_regex();
    if (re == NULL) {
        return g_strdup(text);
    }

    replaced = g_regex_replace_eval(re, text, -1, 0, 0,
                                    path_eval, NULL, &err);
    if (replaced == NULL) {
        g_warning("lc-text-transform: path rewrite failed: %s",
                  err ? err->message : "(unknown)");
        g_clear_error(&err);
        return g_strdup(text);
    }
    return replaced;
}

GHashTable *
lc_text_load_pronunciation_file(const gchar *path, GError **error)
{
    g_autofree gchar *content = NULL;
    gsize             len     = 0;
    GHashTable       *dict;
    gchar           **lines;
    gsize             i;

    g_return_val_if_fail(path != NULL, NULL);

    if (!lc_guarded_get_contents(path, LC_GUARDED_TEXT_MAX, &content, &len,
                                 error)) {
        return NULL;
    }

    dict = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    lines = g_strsplit(content, "\n", -1);

    for (i = 0; lines[i] != NULL; i++) {
        gchar *line = g_strstrip(lines[i]);
        gchar *tab;
        gchar *key;
        gchar *val;

        if (*line == '\0' || *line == '#') {
            continue;
        }

        tab = strchr(line, '\t');
        if (tab == NULL) {
            tab = strchr(line, ' ');
        }
        if (tab == NULL) {
            g_info("lc-text-transform: skipping malformed pron line: %s",
                   line);
            continue;
        }

        *tab = '\0';
        key  = g_strstrip(line);
        val  = g_strstrip(tab + 1);

        if (*key == '\0' || *val == '\0') {
            continue;
        }

        g_hash_table_insert(dict, g_strdup(key), g_strdup(val));
    }

    g_strfreev(lines);
    return dict;
}
