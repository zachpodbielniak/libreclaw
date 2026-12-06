/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-emoji.c - Emoji detection, :shortcode: lookup and search over the
 * generated table (lc-emoji-table.c).
 *
 * Recognising an emoji is done against the table, not by Unicode
 * property tests: Unicode's emoji-test.txt lists every sequence that is
 * one emoji -- ZWJ families, skin tones, flags, keycaps, tag flags -- in
 * all its qualification forms, so a longest match at each position
 * finds whole grapheme clusters without a segmentation algorithm.  Two
 * leniencies cover what the list does not: a stray VS16 or skin-tone
 * modifier after a match is absorbed into it, and any two regional
 * indicators are one flag.
 */

#include "lc-emoji.h"
#include "lc-emoji-private.h"

#include <string.h>

/* Text longer than this is never "only emoji" (it is checked before any
 * work is done, so a long reply costs nothing). */
#define LC_EMOJI_MAX_SCAN_BYTES (1024)

/* The longest sequence in the table, in code points; computed once. */
#define LC_EMOJI_MAX_SEQ_GUESS (16)

/* The opaque public type is a pointer to a row of the static table. */
#define ROW(info) ((const LcEmojiRow *)(info))
#define INFO(row) ((const LcEmojiInfo *)(row))

/* ------------------------------------------------------------------ */
/* Boxed type                                                          */
/* ------------------------------------------------------------------ */

/* Rows are static: a "copy" is the same pointer and "free" does nothing. */
static gpointer
emoji_info_copy(gpointer info)
{
    return info;
}

static void
emoji_info_free(gpointer info)
{
    (void)info;
}

G_DEFINE_BOXED_TYPE(LcEmojiInfo, lc_emoji_info,
                    emoji_info_copy, emoji_info_free)

/* ------------------------------------------------------------------ */
/* Indexes, built once                                                 */
/* ------------------------------------------------------------------ */

typedef struct
{
    GHashTable *by_glyph;    /* glyph bytes -> row index + 1 */
    GHashTable *full_by_bare;/* glyph without FE0F -> FULL row index + 1 */
    guint       max_cps;     /* longest sequence, in code points */
} EmojiIndex;

/* The glyph with every U+FE0F removed: the key that ties an unqualified
 * or minimally-qualified form to its fully-qualified row. */
static gchar *
bare_glyph(const gchar *glyph)
{
    GString *out;
    const gchar *p;

    out = g_string_new(NULL);
    for (p = glyph; *p != '\0'; p = g_utf8_next_char(p))
    {
        if (g_utf8_get_char(p) != 0xFE0F)
            g_string_append_len(out, p, g_utf8_next_char(p) - p);
    }
    return g_string_free(out, FALSE);
}

static const EmojiIndex *
emoji_index(void)
{
    static gsize once = 0;
    static EmojiIndex index;

    if (g_once_init_enter(&once))
    {
        guint i;

        index.by_glyph = g_hash_table_new(g_str_hash, g_str_equal);
        index.full_by_bare = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                   g_free, NULL);
        index.max_cps = 1;

        for (i = 0; i < lc_emoji_n_rows; i++)
        {
            const LcEmojiRow *row = &lc_emoji_rows[i];
            glong cps = g_utf8_strlen(row->glyph, -1);

            /* The first row for a glyph wins (CLDR order lists the
             * fully-qualified form first). */
            if (!g_hash_table_contains(index.by_glyph, row->glyph))
            {
                g_hash_table_insert(index.by_glyph, (gpointer)row->glyph,
                                    GUINT_TO_POINTER(i + 1));
            }
            if (row->status == LC_EMOJI_STATUS_FULL ||
                row->status == LC_EMOJI_STATUS_COMPONENT)
            {
                gchar *bare = bare_glyph(row->glyph);

                if (!g_hash_table_contains(index.full_by_bare, bare))
                    g_hash_table_insert(index.full_by_bare, bare,
                                        GUINT_TO_POINTER(i + 1));
                else
                    g_free(bare);
            }
            if ((guint)cps > index.max_cps)
                index.max_cps = (guint)cps;
        }
        g_once_init_leave(&once, 1);
    }
    return &index;
}

/* ------------------------------------------------------------------ */
/* Matching                                                            */
/* ------------------------------------------------------------------ */

static gboolean
is_regional_indicator(gunichar c)
{
    return c >= 0x1F1E6 && c <= 0x1F1FF;
}

static gboolean
is_skin_tone(gunichar c)
{
    return c >= 0x1F3FB && c <= 0x1F3FF;
}

/*
 * The byte length of the emoji that starts at P (P < END), or 0 when
 * none does.  Tries the longest run of code points the table could hold
 * first, then shorter ones, so a ZWJ family wins over its first member.
 */
static gsize
match_at(
    const gchar *p,
    const gchar *end
){
    const EmojiIndex *index = emoji_index();
    const gchar *offs[LC_EMOJI_MAX_SEQ_GUESS + 2];
    guint n;
    guint limit;
    gint k;
    const gchar *q;

    /* Offsets of the next code points, up to the longest sequence. */
    limit = MIN(index->max_cps, (guint)LC_EMOJI_MAX_SEQ_GUESS);
    offs[0] = p;
    n = 0;
    for (q = p; q < end && n < limit; )
    {
        q = g_utf8_next_char(q);
        if (q > end)
            break;
        offs[++n] = q;
    }

    /* Longest first. */
    for (k = (gint)n; k >= 1; k--)
    {
        gsize len = (gsize)(offs[k] - p);
        gchar key[LC_EMOJI_MAX_SEQ_GUESS * 4 + 1];

        if (len >= sizeof(key))
            continue;
        memcpy(key, p, len);
        key[len] = '\0';
        if (g_hash_table_contains(index->by_glyph, key))
            return len;
    }

    /* Any two regional indicators are one flag, listed or not. */
    if (n >= 2 &&
        is_regional_indicator(g_utf8_get_char(offs[0])) &&
        is_regional_indicator(g_utf8_get_char(offs[1])))
    {
        return (gsize)(offs[2] - p);
    }

    return 0;
}

/*
 * Split TEXT into its emoji, or return NULL when it holds anything but
 * emoji and whitespace (or nothing at all).  Shortcodes are not expanded
 * here.
 */
static GPtrArray *
split_emoji(const gchar *text)
{
    g_autoptr(GPtrArray) out = NULL;
    const gchar *p;
    const gchar *end;
    gsize len;

    if (text == NULL)
        return NULL;
    len = strlen(text);
    if (len == 0 || len > LC_EMOJI_MAX_SCAN_BYTES ||
        !g_utf8_validate(text, (gssize)len, NULL))
        return NULL;

    out = g_ptr_array_new_with_free_func(g_free);
    p = text;
    end = text + len;
    while (p < end)
    {
        gsize m;
        const gchar *start;

        /* Whitespace between emoji (and around them) is allowed. */
        if (g_unichar_isspace(g_utf8_get_char(p)))
        {
            p = g_utf8_next_char(p);
            continue;
        }

        start = p;
        m = match_at(p, end);
        if (m == 0)
            return NULL;
        p += m;

        /* Absorb a redundant VS16 or a skin tone the table did not list
         * with this base: still one emoji on screen. */
        while (p < end)
        {
            gunichar c = g_utf8_get_char(p);

            if (c != 0xFE0F && !is_skin_tone(c))
                break;
            p = g_utf8_next_char(p);
        }

        g_ptr_array_add(out, g_strndup(start, (gsize)(p - start)));
    }

    if (out->len == 0)
        return NULL;
    return g_steal_pointer(&out);
}

/*
 * The fully-qualified form of GLYPH when the table has one (so "👍" and
 * "👍️" are one reaction), otherwise GLYPH itself.
 */
static gchar *
normalize_glyph(const gchar *glyph)
{
    const EmojiIndex *index = emoji_index();
    g_autofree gchar *bare = bare_glyph(glyph);
    gpointer hit;

    hit = g_hash_table_lookup(index->full_by_bare, bare);
    if (hit != NULL)
        return g_strdup(lc_emoji_rows[GPOINTER_TO_UINT(hit) - 1].glyph);
    return g_strdup(glyph);
}

/* ------------------------------------------------------------------ */
/* LcEmojiInfo accessors                                               */
/* ------------------------------------------------------------------ */

/**
 * lc_emoji_info_get_glyph:
 * @info: an #LcEmojiInfo
 *
 * Returns: (transfer none): the emoji itself, as UTF-8
 *
 * Since: 0.32.0
 */
const gchar *
lc_emoji_info_get_glyph(const LcEmojiInfo *info)
{
    g_return_val_if_fail(info != NULL, NULL);
    return ROW(info)->glyph;
}

/**
 * lc_emoji_info_get_name:
 * @info: an #LcEmojiInfo
 *
 * Returns: (transfer none): the emoji's CLDR name, e.g. "thumbs up"
 *
 * Since: 0.32.0
 */
const gchar *
lc_emoji_info_get_name(const LcEmojiInfo *info)
{
    g_return_val_if_fail(info != NULL, NULL);
    return ROW(info)->name;
}

/**
 * lc_emoji_info_get_group:
 * @info: an #LcEmojiInfo
 *
 * Returns: (transfer none): the emoji's CLDR group, e.g. "People & Body"
 *
 * Since: 0.32.0
 */
const gchar *
lc_emoji_info_get_group(const LcEmojiInfo *info)
{
    g_return_val_if_fail(info != NULL, NULL);
    return ROW(info)->group;
}

/**
 * lc_emoji_info_dup_shortcode:
 * @info: an #LcEmojiInfo
 *
 * The emoji's first gemoji alias, without colons ("+1" for thumbs up).
 *
 * Returns: (transfer full) (nullable): the shortcode, or %NULL when the
 *   emoji has none
 *
 * Since: 0.32.0
 */
gchar *
lc_emoji_info_dup_shortcode(const LcEmojiInfo *info)
{
    const gchar *aliases;
    const gchar *space;

    g_return_val_if_fail(info != NULL, NULL);

    aliases = ROW(info)->aliases;
    if (aliases == NULL)
        return NULL;
    space = strchr(aliases, ' ');
    return space != NULL ? g_strndup(aliases, (gsize)(space - aliases))
                         : g_strdup(aliases);
}

/**
 * lc_emoji_info_dup_aliases:
 * @info: an #LcEmojiInfo
 *
 * Every gemoji alias of the emoji, without colons.
 *
 * Returns: (transfer full) (array zero-terminated=1): the aliases; empty
 *   when the emoji has none
 *
 * Since: 0.32.0
 */
gchar **
lc_emoji_info_dup_aliases(const LcEmojiInfo *info)
{
    g_return_val_if_fail(info != NULL, NULL);

    if (ROW(info)->aliases == NULL)
        return g_new0(gchar *, 1);
    return g_strsplit(ROW(info)->aliases, " ", -1);
}

/* ------------------------------------------------------------------ */
/* Detection                                                           */
/* ------------------------------------------------------------------ */

/**
 * lc_emoji_count:
 * @text: (nullable): UTF-8 text
 *
 * Counts the emoji in @text when it holds nothing else.  Whitespace
 * around and between them is allowed, and a complete known
 * ":shortcode:" counts as its emoji.  An emoji is one grapheme cluster
 * as Unicode lists it: a ZWJ sequence, a skin-tone variant, a flag or a
 * keycap is one.
 *
 * Returns: the number of emoji, or 0 when @text is empty or holds
 *   anything that is not an emoji
 *
 * Since: 0.32.0
 */
guint
lc_emoji_count(const gchar *text)
{
    g_autofree gchar *expanded = NULL;
    g_autoptr(GPtrArray) parts = NULL;

    if (text == NULL || strlen(text) > LC_EMOJI_MAX_SCAN_BYTES)
        return 0;

    expanded = lc_emoji_expand_shortcodes(text);
    parts = split_emoji(expanded);
    return parts != NULL ? parts->len : 0;
}

/**
 * lc_emoji_is_reaction:
 * @text: (nullable): UTF-8 text, typically an agent's whole reply
 *
 * Whether @text is a reaction rather than a message: one to
 * %LC_EMOJI_REACTION_MAX emoji and nothing else.  "👍" and "👍 🎉" are;
 * "👍 done" and an empty reply are not.
 *
 * Returns: %TRUE when @text is a reaction
 *
 * Since: 0.32.0
 */
gboolean
lc_emoji_is_reaction(const gchar *text)
{
    guint n = lc_emoji_count(text);

    return n >= 1 && n <= LC_EMOJI_REACTION_MAX;
}

/**
 * lc_emoji_split_reaction:
 * @text: (nullable): UTF-8 text that lc_emoji_is_reaction() accepts
 *
 * The reaction keys @text stands for: one per distinct emoji, each in
 * its fully-qualified form, in order.  A reply of "👍🎉" is two
 * reactions, "👍" and "🎉"; "👍👍" is one.
 *
 * Returns: (transfer full) (array zero-terminated=1) (nullable): the
 *   keys, or %NULL when @text is not a reaction
 *
 * Since: 0.32.0
 */
gchar **
lc_emoji_split_reaction(const gchar *text)
{
    g_autofree gchar *expanded = NULL;
    g_autoptr(GPtrArray) parts = NULL;
    GPtrArray *keys;
    guint i;

    if (text == NULL || strlen(text) > LC_EMOJI_MAX_SCAN_BYTES)
        return NULL;

    expanded = lc_emoji_expand_shortcodes(text);
    parts = split_emoji(expanded);
    if (parts == NULL || parts->len > LC_EMOJI_REACTION_MAX)
        return NULL;

    keys = g_ptr_array_new();
    for (i = 0; i < parts->len; i++)
    {
        gchar *key = normalize_glyph(g_ptr_array_index(parts, i));
        guint j;
        gboolean seen = FALSE;

        for (j = 0; j < keys->len; j++)
        {
            if (g_strcmp0(g_ptr_array_index(keys, j), key) == 0)
            {
                seen = TRUE;
                break;
            }
        }
        if (seen)
            g_free(key);
        else
            g_ptr_array_add(keys, key);
    }
    g_ptr_array_add(keys, NULL);
    return (gchar **)g_ptr_array_free(keys, FALSE);
}

/**
 * lc_emoji_reaction_key:
 * @text: (nullable): one emoji, or one ":shortcode:", with or without
 *   surrounding whitespace
 *
 * Normalises what a person or an agent gave as a reaction to the key
 * that is stored and sent: the fully-qualified emoji.  ":+1:", "+1",
 * "👍" and "👍️" all give "👍".  A bare shortcode without colons is
 * accepted here because a tool argument is unambiguous.
 *
 * Returns: (transfer full) (nullable): the key, or %NULL when @text is
 *   not exactly one emoji
 *
 * Since: 0.32.0
 */
gchar *
lc_emoji_reaction_key(const gchar *text)
{
    g_autofree gchar *trimmed = NULL;
    g_autofree gchar *expanded = NULL;
    g_autoptr(GPtrArray) parts = NULL;
    const LcEmojiInfo *by_code;

    if (text == NULL || strlen(text) > LC_EMOJI_MAX_SCAN_BYTES)
        return NULL;

    trimmed = g_strstrip(g_strdup(text));

    /* A shortcode, with or without its colons. */
    by_code = lc_emoji_lookup_shortcode(trimmed);
    if (by_code != NULL)
        return g_strdup(lc_emoji_info_get_glyph(by_code));

    expanded = lc_emoji_expand_shortcodes(trimmed);
    parts = split_emoji(expanded);
    if (parts == NULL || parts->len != 1)
        return NULL;
    return normalize_glyph(g_ptr_array_index(parts, 0));
}

/* ------------------------------------------------------------------ */
/* Lookup                                                              */
/* ------------------------------------------------------------------ */

/**
 * lc_emoji_lookup:
 * @glyph: one emoji, as UTF-8
 *
 * Finds @glyph's row.  Any qualification form finds the fully-qualified
 * row when there is one, so the name and shortcode are always there.
 *
 * Returns: (transfer none) (nullable): the emoji, or %NULL when @glyph
 *   is not one emoji of the table
 *
 * Since: 0.32.0
 */
const LcEmojiInfo *
lc_emoji_lookup(const gchar *glyph)
{
    const EmojiIndex *index;
    g_autofree gchar *bare = NULL;
    gpointer hit;

    if (glyph == NULL || *glyph == '\0')
        return NULL;

    index = emoji_index();
    bare = bare_glyph(glyph);
    hit = g_hash_table_lookup(index->full_by_bare, bare);
    if (hit == NULL)
        hit = g_hash_table_lookup(index->by_glyph, glyph);
    if (hit == NULL)
        return NULL;
    return INFO(&lc_emoji_rows[GPOINTER_TO_UINT(hit) - 1]);
}

static gint
code_cmp(
    gconstpointer key,
    gconstpointer elem
){
    return strcmp((const gchar *)key, ((const LcEmojiCode *)elem)->code);
}

/**
 * lc_emoji_lookup_shortcode:
 * @code: a gemoji shortcode, with or without its colons ("joy", ":joy:")
 *
 * Returns: (transfer none) (nullable): the emoji, or %NULL for an
 *   unknown shortcode
 *
 * Since: 0.32.0
 */
const LcEmojiInfo *
lc_emoji_lookup_shortcode(const gchar *code)
{
    g_autofree gchar *bare = NULL;
    const LcEmojiCode *hit;
    gsize len;

    if (code == NULL)
        return NULL;

    /* Strip one pair of colons. */
    len = strlen(code);
    if (len >= 2 && code[0] == ':' && code[len - 1] == ':')
        bare = g_strndup(code + 1, len - 2);
    else
        bare = g_strdup(code);
    if (*bare == '\0')
        return NULL;

    hit = bsearch(bare, lc_emoji_codes, lc_emoji_n_codes,
                  sizeof(LcEmojiCode), code_cmp);
    return hit != NULL ? INFO(&lc_emoji_rows[hit->row]) : NULL;
}

/* Index of the first code >= PREFIX in the sorted alias table. */
static guint
first_code_at_or_after(const gchar *prefix)
{
    guint lo = 0;
    guint hi = lc_emoji_n_codes;

    while (lo < hi)
    {
        guint mid = lo + (hi - lo) / 2;

        if (strcmp(lc_emoji_codes[mid].code, prefix) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

/* Whether some word of NAME starts with QUERY (both ASCII-lowercase). */
static gboolean
name_has_word_prefix(
    const gchar *name,
    const gchar *query
){
    const gchar *p = name;
    gsize qlen = strlen(query);

    while (*p != '\0')
    {
        if (g_ascii_strncasecmp(p, query, qlen) == 0)
            return TRUE;
        /* Next word. */
        while (*p != '\0' && *p != ' ' && *p != '-')
            p++;
        while (*p == ' ' || *p == '-')
            p++;
    }
    return FALSE;
}

/**
 * lc_emoji_search:
 * @query: what was typed after the ':' (a leading or trailing colon is
 *   ignored), e.g. "jo"
 * @max: the most results to return, or 0 for no limit
 *
 * The emoji a ":shortcode:" completion offers for @query: first every
 * emoji with a shortcode that starts with @query (an exact shortcode
 * first, then in shortcode order), then every emoji with a word of its
 * name starting with @query, in Unicode's order.  Each emoji appears
 * once.  Matching ignores ASCII case.
 *
 * Returns: (transfer container) (element-type LcEmojiInfo): the
 *   matches; empty for an empty @query
 *
 * Since: 0.32.0
 */
GPtrArray *
lc_emoji_search(
    const gchar *query,
    guint        max
){
    GPtrArray *out;
    g_autofree gchar *q = NULL;
    g_autoptr(GHashTable) seen = NULL;
    const LcEmojiInfo *exact;
    guint i;
    gsize qlen;

    out = g_ptr_array_new();
    if (query == NULL)
        return out;

    /* Normalise: no colons, lower case. */
    q = g_ascii_strdown(query, -1);
    g_strdelimit(q, ":", ' ');
    g_strstrip(q);
    qlen = strlen(q);
    if (qlen == 0)
        return out;

    seen = g_hash_table_new(g_direct_hash, g_direct_equal);

#define WANT_MORE() (max == 0 || out->len < max)
#define OFFER(row_ptr) G_STMT_START { \
        const LcEmojiRow *r_ = (row_ptr); \
        if (r_->status == LC_EMOJI_STATUS_FULL && \
            !g_hash_table_contains(seen, r_)) { \
            g_hash_table_add(seen, (gpointer)r_); \
            g_ptr_array_add(out, (gpointer)r_); \
        } \
    } G_STMT_END

    /* 1. The exact shortcode. */
    exact = lc_emoji_lookup_shortcode(q);
    if (exact != NULL)
        OFFER(ROW(exact));

    /* 2. Shortcodes with the prefix: a contiguous run of the sorted
     *    table. */
    for (i = first_code_at_or_after(q);
         i < lc_emoji_n_codes && WANT_MORE() &&
         strncmp(lc_emoji_codes[i].code, q, qlen) == 0;
         i++)
    {
        OFFER(&lc_emoji_rows[lc_emoji_codes[i].row]);
    }

    /* 3. Names with a word that starts with it. */
    for (i = 0; i < lc_emoji_n_rows && WANT_MORE(); i++)
    {
        if (name_has_word_prefix(lc_emoji_rows[i].name, q))
            OFFER(&lc_emoji_rows[i]);
    }

#undef OFFER
#undef WANT_MORE

    if (max > 0 && out->len > max)
        g_ptr_array_set_size(out, max);
    return out;
}

/* ------------------------------------------------------------------ */
/* Shortcode expansion                                                 */
/* ------------------------------------------------------------------ */

static gboolean
is_shortcode_char(gchar c)
{
    return g_ascii_isalnum(c) || c == '_' || c == '+' || c == '-';
}

/**
 * lc_emoji_expand_shortcodes:
 * @text: (nullable): UTF-8 text
 *
 * Replaces every complete, known ":shortcode:" in @text with its emoji:
 * "nice :tada:" becomes "nice 🎉".  An unknown ":word:" is left as
 * typed, and so is everything inside a Markdown code span or fence.  A
 * shortcode of digits only (":100:") is not expanded right after a
 * digit, so a time like "10:100:5" stays as it is.
 *
 * Returns: (transfer full) (nullable): the expanded text, or %NULL when
 *   @text is %NULL
 *
 * Since: 0.32.0
 */
gchar *
lc_emoji_expand_shortcodes(const gchar *text)
{
    GString *out;
    const gchar *p;

    if (text == NULL)
        return NULL;
    if (strchr(text, ':') == NULL)
        return g_strdup(text);

    out = g_string_sized_new(strlen(text));
    p = text;
    while (*p != '\0')
    {
        /* Code spans and fences: copy through to the matching run of
         * backticks (or to the end when it is never closed). */
        if (*p == '`')
        {
            const gchar *run = p;
            gsize ticks = 0;
            const gchar *close;
            g_autofree gchar *fence = NULL;

            while (*p == '`')
            {
                p++;
                ticks++;
            }
            fence = g_strnfill(ticks, '`');
            close = strstr(p, fence);
            if (close == NULL)
            {
                g_string_append(out, run);
                break;
            }
            g_string_append_len(out, run, (close + ticks) - run);
            p = close + ticks;
            continue;
        }

        if (*p == ':')
        {
            const gchar *q = p + 1;

            while (is_shortcode_char(*q))
                q++;

            /* ":code:" with 1..64 shortcode characters between. */
            if (*q == ':' && q - p > 1 && q - p <= 65)
            {
                g_autofree gchar *code = g_strndup(p + 1, (gsize)(q - p - 1));
                const LcEmojiInfo *info = lc_emoji_lookup_shortcode(code);

                /* Digits-only codes need a non-digit before the colon,
                 * so "12:30:45" stays a time. */
                gboolean digits = TRUE;
                const gchar *c;

                for (c = code; *c != '\0'; c++)
                {
                    if (!g_ascii_isdigit(*c))
                    {
                        digits = FALSE;
                        break;
                    }
                }
                if (digits && p > text && g_ascii_isdigit(p[-1]))
                    info = NULL;

                if (info != NULL)
                {
                    g_string_append(out, lc_emoji_info_get_glyph(info));
                    p = q + 1;
                    continue;
                }
            }
            g_string_append_c(out, ':');
            p++;
            continue;
        }

        g_string_append_c(out, *p);
        p++;
    }
    return g_string_free(out, FALSE);
}

/**
 * lc_emoji_describe:
 * @glyphs: (nullable): one or more emoji
 *
 * Names the emoji in @glyphs for a reader who cannot see them, e.g.
 * "thumbs up" or "thumbs up, party popper".  Used where a reaction is
 * reported in words: a notice to an agent, a text-only channel's log.
 *
 * Returns: (transfer full) (nullable): the names, or %NULL when @glyphs
 *   is not only emoji
 *
 * Since: 0.32.0
 */
gchar *
lc_emoji_describe(const gchar *glyphs)
{
    g_autoptr(GPtrArray) parts = NULL;
    GString *out;
    guint i;

    parts = split_emoji(glyphs);
    if (parts == NULL)
        return NULL;

    out = g_string_new(NULL);
    for (i = 0; i < parts->len; i++)
    {
        const LcEmojiInfo *info = lc_emoji_lookup(g_ptr_array_index(parts, i));

        if (out->len > 0)
            g_string_append(out, ", ");
        g_string_append(out, info != NULL ? lc_emoji_info_get_name(info)
                                          : "flag");
    }
    return g_string_free(out, FALSE);
}
