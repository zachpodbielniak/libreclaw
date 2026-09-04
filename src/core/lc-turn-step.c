/*
 * lc-turn-step.c - One step of a turn that is still running
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include <libreclaw.h>

struct _LcTurnStep {
    LcTurnStepKind  kind;
    gchar          *text;
    gchar          *tool_name;
    gchar          *detail;
    gboolean        failed;
};

G_DEFINE_BOXED_TYPE(LcTurnStep, lc_turn_step,
                    lc_turn_step_copy, lc_turn_step_free)

/*
 * Positional, so the order must match LcTurnStepKind.  Small enough to
 * read in one glance, which is the only reason it is a table rather
 * than a switch.
 */
static const gchar * const KIND_STRINGS[] = {
    "text",
    "thinking",
    "tool",
    "status"
};

LcTurnStep *
lc_turn_step_new(
    LcTurnStepKind  kind,
    const gchar    *text,
    const gchar    *tool_name,
    const gchar    *detail,
    gboolean        failed
){
    LcTurnStep *self;

    self = g_new0(LcTurnStep, 1);

    self->kind      = kind;
    self->text      = g_strdup(text);
    self->tool_name = g_strdup(tool_name);
    self->detail    = g_strdup(detail);
    self->failed    = failed;

    return self;
}

LcTurnStep *
lc_turn_step_copy(LcTurnStep *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return lc_turn_step_new(self->kind, self->text, self->tool_name,
                            self->detail, self->failed);
}

void
lc_turn_step_free(LcTurnStep *self)
{
    if (self == NULL)
        return;

    g_free(self->text);
    g_free(self->tool_name);
    g_free(self->detail);
    g_free(self);
}

LcTurnStepKind
lc_turn_step_get_kind(LcTurnStep *self)
{
    g_return_val_if_fail(self != NULL, LC_TURN_STEP_STATUS);

    return self->kind;
}

const gchar *
lc_turn_step_get_text(LcTurnStep *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->text;
}

const gchar *
lc_turn_step_get_tool_name(LcTurnStep *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->tool_name;
}

const gchar *
lc_turn_step_get_detail(LcTurnStep *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->detail;
}

gboolean
lc_turn_step_get_failed(LcTurnStep *self)
{
    g_return_val_if_fail(self != NULL, FALSE);

    return self->failed;
}

const gchar *
lc_turn_step_kind_to_string(LcTurnStepKind kind)
{
    if ((guint)kind >= G_N_ELEMENTS(KIND_STRINGS))
        return KIND_STRINGS[LC_TURN_STEP_STATUS];

    return KIND_STRINGS[kind];
}

LcTurnStepKind
lc_turn_step_kind_from_string(const gchar *s)
{
    guint i;

    if (s == NULL)
        return LC_TURN_STEP_STATUS;

    for (i = 0; i < G_N_ELEMENTS(KIND_STRINGS); i++) {
        if (g_strcmp0(s, KIND_STRINGS[i]) == 0)
            return (LcTurnStepKind)i;
    }

    return LC_TURN_STEP_STATUS;
}
