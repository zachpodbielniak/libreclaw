/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-mention-pill.c - Matrix mention links ("pills") in a reply
 */

#include "lc-mention-pill-private.h"

#include <string.h>

/*
 * match_folded:
 *
 * The bytes of @text that equal the case-folded @folded, or 0 when it
 * does not start with it.  Folded one character at a time: folding can
 * change how many bytes a character takes, so an offset into a folded
 * copy is not an offset into the text.
 */
static gsize
match_folded(
    const gchar *text,
    const gchar *folded
){
    const gchar *p = text;

    while (*folded != '\0') {
        const gchar *next;
        g_autofree gchar *one = NULL;

        if (*p == '\0')
            return 0;
        next = g_utf8_next_char(p);
        one = g_utf8_casefold(p, next - p);
        if (!g_str_has_prefix(folded, one))
            return 0;
        folded += strlen(one);
        p = next;
    }

    return (gsize)(p - text);
}

/* @text as a Markdown renderer writes it: an apostrophe stays as it is. */
static gchar *
html_text(const gchar *text)
{
    g_autoptr(GString) html = g_string_new(NULL);

    for (; *text != '\0'; text++) {
        switch (*text) {
        case '&': g_string_append(html, "&amp;");  break;
        case '<': g_string_append(html, "&lt;");   break;
        case '>': g_string_append(html, "&gt;");   break;
        case '"': g_string_append(html, "&quot;"); break;
        default:  g_string_append_c(html, *text);  break;
        }
    }

    return g_strdup(html->str);
}

/*
 * find_mention:
 *
 * Finds "@token" (or @token itself when it starts with '@') in @html,
 * where the token is written escaped.  With @space_is_end FALSE a
 * following space does not end it: a localpart followed by a space may be
 * the start of somebody else's display name.
 */
static gboolean
find_mention(
    const gchar *html,
    const gchar *token,
    gboolean     space_is_end,
    gsize       *offset,
    gsize       *length
){
    g_autofree gchar *escaped = NULL;
    g_autofree gchar *folded = NULL;
    const gchar *pos;

    if (token == NULL || token[0] == '\0')
        return FALSE;

    escaped = html_text(token[0] == '@' ? token + 1 : token);
    folded = g_utf8_casefold(escaped, -1);

    for (pos = html; (pos = strchr(pos, '@')) != NULL; pos++) {
        gsize matched = match_folded(pos + 1, folded);
        gchar next_ch;

        if (matched == 0)
            continue;

        next_ch = pos[1 + matched];
        if (g_ascii_isalnum(next_ch) ||
            (!space_is_end && g_ascii_isspace(next_ch)))
            continue;

        *offset = (gsize)(pos - html);
        *length = 1 + matched;
        return TRUE;
    }

    return FALSE;
}

/* "zach" of "@zach:example.com", or NULL when @user_id is not an id. */
static gchar *
localpart_of(const gchar *user_id)
{
    const gchar *colon;

    if (user_id[0] != '@')
        return NULL;
    colon = strchr(user_id, ':');
    if (colon == NULL || colon == user_id + 1)
        return NULL;

    return g_strndup(user_id + 1, (gsize)(colon - user_id - 1));
}

gchar *
lc_mention_pill_inject(
    const gchar *html,
    GPtrArray   *mentions,
    GHashTable  *names
){
    g_autoptr(GHashTable) seen = NULL;
    gchar *result;
    guint i;

    result = g_strdup(html);
    if (html == NULL || mentions == NULL || mentions->len == 0)
        return result;

    seen = g_hash_table_new(g_str_hash, g_str_equal);

    for (i = 0; i < mentions->len; i++) {
        const gchar *user_id = g_ptr_array_index(mentions, i);
        const gchar *display_name = NULL;
        const gchar *best_token = NULL;
        g_autofree gchar *localpart = NULL;
        g_autofree gchar *href = NULL;
        g_autofree gchar *shown = NULL;
        g_autofree gchar *before = NULL;
        gsize best_offset = 0;
        gsize best_length = 0;
        guint attempt;
        gchar *joined;

        /* A second pass would match inside the link already written. */
        if (user_id == NULL || g_hash_table_contains(seen, user_id))
            continue;
        g_hash_table_add(seen, (gpointer)user_id);

        if (names != NULL)
            display_name = g_hash_table_lookup(names, user_id);
        if (display_name != NULL && display_name[0] == '\0')
            display_name = NULL;
        localpart = localpart_of(user_id);

        for (attempt = 0; attempt < 3; attempt++) {
            const gchar *token;
            gsize offset;
            gsize length;

            token = attempt == 0 ? display_name
                  : attempt == 1 ? user_id : localpart;
            if (!find_mention(result, token, attempt != 2, &offset, &length))
                continue;
            if (best_token != NULL &&
                (offset > best_offset ||
                 (offset == best_offset && length <= best_length)))
                continue;

            best_token = token;
            best_offset = offset;
            best_length = length;
        }

        if (best_token == NULL)
            continue;

        /* A display name is whatever its owner typed. */
        href = html_text(user_id);
        shown = html_text(display_name != NULL ? display_name : best_token);
        before = g_strndup(result, best_offset);
        joined = g_strconcat(before, "<a href=\"https://matrix.to/#/", href,
                             "\">", shown, "</a>",
                             result + best_offset + best_length, NULL);
        g_free(result);
        result = joined;
    }

    return result;
}
