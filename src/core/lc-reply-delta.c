/*
 * lc-reply-delta.c - A piece of a reply that is still being written
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include <libreclaw.h>

struct _LcReplyDelta {
    LcReplyDeltaKind  kind;
    guint             seq;
    guint             block;
    GString          *text;     /* nullable */
};

G_DEFINE_BOXED_TYPE(LcReplyDelta, lc_reply_delta,
                    lc_reply_delta_copy, lc_reply_delta_free)

LcReplyDelta *
lc_reply_delta_new(
    LcReplyDeltaKind  kind,
    guint             seq,
    guint             block,
    const gchar      *text
){
    LcReplyDelta *self = g_new0(LcReplyDelta, 1);

    self->kind  = kind;
    self->seq   = seq;
    self->block = block;
    self->text  = text != NULL ? g_string_new(text) : NULL;

    return self;
}

LcReplyDelta *
lc_reply_delta_copy(const LcReplyDelta *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return lc_reply_delta_new(self->kind, self->seq, self->block,
                              lc_reply_delta_get_text(self));
}

void
lc_reply_delta_free(LcReplyDelta *self)
{
    if (self == NULL)
        return;

    if (self->text != NULL)
        g_string_free(self->text, TRUE);
    g_free(self);
}

void
lc_reply_delta_append(LcReplyDelta *self, const gchar *text)
{
    g_return_if_fail(self != NULL);
    g_return_if_fail(text != NULL);

    if (self->text == NULL)
        self->text = g_string_new(NULL);
    g_string_append(self->text, text);
}

LcReplyDeltaKind
lc_reply_delta_get_kind(const LcReplyDelta *self)
{
    g_return_val_if_fail(self != NULL, LC_REPLY_DELTA_TEXT);

    return self->kind;
}

guint
lc_reply_delta_get_seq(const LcReplyDelta *self)
{
    g_return_val_if_fail(self != NULL, 0);

    return self->seq;
}

guint
lc_reply_delta_get_block(const LcReplyDelta *self)
{
    g_return_val_if_fail(self != NULL, 0);

    return self->block;
}

const gchar *
lc_reply_delta_get_text(const LcReplyDelta *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->text != NULL ? self->text->str : NULL;
}

const gchar *
lc_reply_delta_kind_to_string(LcReplyDeltaKind kind)
{
    switch (kind) {
    case LC_REPLY_DELTA_TEXT:     return "text";
    case LC_REPLY_DELTA_TOOL:     return "tool";
    case LC_REPLY_DELTA_TOOL_END: return "tool_end";
    case LC_REPLY_DELTA_RETRACT:  return "retract";
    }

    return "text";
}
