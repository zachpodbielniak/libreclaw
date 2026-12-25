/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-text-split.c - One long markdown text as several messages.
 */

#include "util/lc-text-split.h"

#include <string.h>

/* No Matrix event is larger, so no part is worth trying above it. */
#define WINDOW_MAX       (64 * 1024)
/* A longer run of backticks is not a fence anybody closes. */
#define FENCE_RUN_MAX    (64)
/* An opening line longer than this is repeated without its info string. */
#define FENCE_LINE_MAX   (128)

/* The fenced code block a place in the text is in; it points into the
 * text and owns nothing. */
typedef struct {
    gboolean     on;
    const gchar *line;     /* the opening line, for the next part */
    gsize        line_len;
    gsize        indent;   /* bytes of white space before the fence */
    gsize        run;      /* how many fence characters */
    gchar        ch;       /* '`' or '~' */
} Fence;

/* Where a part ends and the next one starts, from the splitter's place. */
typedef struct {
    gsize end;
    gsize next;
    Fence fence;           /* open at the cut */
} Cut;

struct _LcTextSplitter {
    gchar       *text;
    const gchar *rest;       /* not sent yet */
    Fence        open;       /* the block `rest` starts in */
    const gchar *next_rest;  /* `rest` after the part peeked last */
    Fence        next_open;
};

LcTextSplitter *
lc_text_splitter_new(const gchar *text)
{
    LcTextSplitter *self = g_new0(LcTextSplitter, 1);

    self->text = g_strdup(text != NULL ? text : "");
    self->rest = self->text;
    self->next_rest = self->rest;
    return self;
}

void
lc_text_splitter_free(LcTextSplitter *self)
{
    if (self == NULL)
        return;
    g_free(self->text);
    g_free(self);
}

static gboolean
is_blank(
    const gchar *line,
    gsize        len
){
    gsize i;

    for (i = 0; i < len; i++)
        if (!g_ascii_isspace(line[i]))
            return FALSE;
    return TRUE;
}

/*
 * fence_step:
 *
 * What @line (without its newline) does to @fence, by CommonMark's rules
 * except that any indentation counts: a fence inside a list item is
 * indented as deep as the item.
 */
static void
fence_step(
    Fence       *fence,
    const gchar *line,
    gsize        len
){
    gsize indent = 0;
    gsize run = 0;
    gchar ch;

    while (indent < len && (line[indent] == ' ' || line[indent] == '\t'))
        indent++;
    if (indent == len)
        return;
    ch = line[indent];
    if (ch != '`' && ch != '~')
        return;
    while (indent + run < len && line[indent + run] == ch)
        run++;

    if (fence->on) {
        if (ch == fence->ch && run >= fence->run &&
            is_blank(line + indent + run, len - indent - run))
            memset(fence, 0, sizeof *fence);
        return;
    }
    if (run < 3 || run > FENCE_RUN_MAX)
        return;
    /* ```this``` is a code span */
    if (ch == '`' &&
        memchr(line + indent + run, '`', len - indent - run) != NULL)
        return;
    fence->on = TRUE;
    fence->line = line;
    fence->line_len = len <= FENCE_LINE_MAX ? len : indent + run;
    fence->indent = indent;
    fence->run = run;
    fence->ch = ch;
}

/* The last character boundary of @text at or before @at, and never 0: a
 * part has at least one character. */
static gsize
char_boundary(
    const gchar *text,
    gsize        at
){
    gsize i = at;

    while (i > 0 && ((guchar)text[i] & 0xC0) == 0x80)
        i--;
    if (i == 0)
        i = (gsize)(g_utf8_next_char(text) - text);
    return i;
}

/*
 * find_cut:
 *
 * The best place to cut the first @window bytes of @text (which goes on
 * after them): the end of the last paragraph in the second half, else of
 * the last line there, else the last space there, else the last line at
 * all, else a character.  Half, so that a short first paragraph does not
 * become a part of its own in front of a long one.
 */
static Cut
find_cut(
    const gchar *text,
    gsize        window,
    const Fence *open
){
    Cut para = { 0, 0, { 0 } };
    Cut line = { 0, 0, { 0 } };
    Cut other = { 0, 0, { 0 } };
    Fence fence = *open;
    gsize half = window / 2;
    gsize pos = 0;
    gsize words_end = 0;   /* the end of the last line that is not blank */
    gsize i;

    while (pos < window) {
        const gchar *eol = memchr(text + pos, '\n', window - pos);
        gboolean was_on = fence.on;
        gsize len;
        gsize after;

        if (eol == NULL)
            break;
        len = (gsize)(eol - (text + pos));
        after = pos + len + 1;
        fence_step(&fence, text + pos, len);

        if (!is_blank(text + pos, len)) {
            words_end = pos + len;
        } else if (!fence.on && words_end > 0) {
            para.end = words_end;
            para.next = after;
            para.fence = fence;
        }
        /* Not behind an opening fence: the part would end in an empty
         * block. */
        if (words_end > 0 && (was_on || !fence.on)) {
            line.end = fence.on ? pos + len : words_end;
            line.next = after;
            line.fence = fence;
        }
        pos = after;
    }

    if (para.next > half)
        return para;
    if (line.next > half)
        return line;
    for (i = window; i-- > MAX(pos, half) && i > 0;) {
        if (text[i] == ' ' && !is_blank(text + pos, i - pos)) {
            other.end = i;
            other.next = i + 1;
            other.fence = fence;
            return other;
        }
    }
    if (line.next > 0)
        return line;
    other.end = char_boundary(text, window);
    other.next = other.end;
    other.fence = fence;
    return other;
}

/*
 * skip_gap:
 *
 * Moves over what would only be waste at the start of the next part:
 * blank lines between paragraphs, and the closing fence of a block whose
 * last line of code went out in this part (it is closed there already).
 */
static void
skip_gap(
    const gchar **rest,
    Fence        *fence
){
    const gchar *at = *rest;

    for (;;) {
        const gchar *eol = strchr(at, '\n');
        gsize len = eol != NULL ? (gsize)(eol - at) : strlen(at);

        if (at[0] == '\0')
            break;
        if (fence->on) {
            fence_step(fence, at, len);
            if (fence->on)
                return;
        } else if (!is_blank(at, len)) {
            break;
        }
        at += eol != NULL ? len + 1 : len;
        *rest = at;
    }
    *rest = at;
}

/* The part of at most @window bytes of the text; notes what comes after
 * it, and in @taken how much of the text it holds. */
static gchar *
compose(
    LcTextSplitter *self,
    gsize           window,
    gsize          *taken
){
    GString *part = g_string_new(NULL);
    gsize left = strlen(self->rest);

    if (self->open.on) {
        g_string_append_len(part, self->open.line,
                            (gssize)self->open.line_len);
        g_string_append_c(part, '\n');
    }

    if (left <= window) {
        g_string_append(part, self->rest);
        self->next_rest = self->rest + left;
        memset(&self->next_open, 0, sizeof self->next_open);
        *taken = left;
        return g_string_free(part, FALSE);
    }

    {
        Cut cut = find_cut(self->rest, window, &self->open);

        g_string_append_len(part, self->rest, (gssize)cut.end);
        if (cut.fence.on) {
            gsize i;

            g_string_append_c(part, '\n');
            g_string_append_len(part, cut.fence.line,
                                (gssize)cut.fence.indent);
            for (i = 0; i < cut.fence.run; i++)
                g_string_append_c(part, cut.fence.ch);
        }
        self->next_rest = self->rest + cut.next;
        self->next_open = cut.fence;
        if (cut.next > cut.end)
            skip_gap(&self->next_rest, &self->next_open);
        /* White space alone is not a message. */
        if (is_blank(self->next_rest, strlen(self->next_rest)))
            self->next_rest += strlen(self->next_rest);
        *taken = cut.next;
    }
    return g_string_free(part, FALSE);
}

gchar *
lc_text_splitter_peek(
    LcTextSplitter *self,
    LcTextFits      fits,
    gpointer        user_data
){
    gsize window;

    g_return_val_if_fail(self != NULL, NULL);
    g_return_val_if_fail(fits != NULL, NULL);

    window = MIN(strlen(self->rest), WINDOW_MAX);
    for (;;) {
        g_autofree gchar *part = NULL;
        gsize taken = 0;

        part = compose(self, window, &taken);
        if (fits(part, user_data))
            return g_steal_pointer(&part);
        /* One character was too much already. */
        if (window <= 1)
            return NULL;
        /* A tenth at a time: the parts stay close to what fits. */
        window = MIN(window, MAX(taken, 1));
        window -= MAX(window / 10, 1);
        window = MAX(window, 1);
    }
}

gboolean
lc_text_splitter_is_last(LcTextSplitter *self)
{
    g_return_val_if_fail(self != NULL, TRUE);
    return self->next_rest[0] == '\0';
}

void
lc_text_splitter_advance(LcTextSplitter *self)
{
    g_return_if_fail(self != NULL);
    self->rest = self->next_rest;
    self->open = self->next_open;
}
