/*
 * lc-turn-step.h - One step of a turn that is still running
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LcTurnStepKind:
 * @LC_TURN_STEP_TEXT: prose the model wrote, usually between two tool
 *   calls.  It is part of the answer being assembled, not the answer.
 * @LC_TURN_STEP_THINKING: reasoning.  Shown separately because it is
 *   explicitly not what the model is telling anybody.
 * @LC_TURN_STEP_TOOL: a tool the model reached for, and how it went.
 * @LC_TURN_STEP_STATUS: the backend saying something about itself --
 *   a compaction, a retry.  No fixed vocabulary.
 *
 * What one step of a running turn was.
 *
 * Deliberately smaller than ai-glib's #AiEventKind, which this is
 * folded down from.  The distinctions ai-glib draws that are missing
 * here -- a tool's arguments arriving in fragments, usage counts, the
 * stream's own boundaries -- are answers to questions a person reading
 * a conversation is not asking, and every one of them would be a shape
 * two clients then have to render.
 */
typedef enum {
    LC_TURN_STEP_TEXT,
    LC_TURN_STEP_THINKING,
    LC_TURN_STEP_TOOL,
    LC_TURN_STEP_STATUS
} LcTurnStepKind;

#define LC_TYPE_TURN_STEP (lc_turn_step_get_type())

GType lc_turn_step_get_type(void) G_GNUC_CONST;

/**
 * lc_turn_step_new:
 * @kind: what this step was
 * @text: (nullable): the prose, for a text, thinking or status step
 * @tool_name: (nullable): the tool, for a %LC_TURN_STEP_TOOL step
 * @detail: (nullable): a one-line rendering of what the tool was asked
 *   to do -- a command line, a path.  Never the whole argument object:
 *   this is read by a person glancing at a conversation.
 * @failed: whether the tool reported failure.  Meaningless for the
 *   other kinds, which have no notion of failing.
 *
 * Creates a step.
 *
 * A step is telemetry about a turn in flight.  It is not a message: it
 * has no sender, no id and no thread, so there is nothing about it a
 * router could deliver or a reader could reply to.  That is the whole
 * safety property, and it is structural rather than a flag -- a flag on
 * a message is something a later caller can forget to read.
 *
 * Returns: (transfer full): a new #LcTurnStep
 */
LcTurnStep *
lc_turn_step_new(
    LcTurnStepKind  kind,
    const gchar    *text,
    const gchar    *tool_name,
    const gchar    *detail,
    gboolean        failed
);

/**
 * lc_turn_step_copy:
 * @self: a step
 *
 * Returns: (transfer full): a deep copy
 */
LcTurnStep *lc_turn_step_copy(LcTurnStep *self);

/**
 * lc_turn_step_free:
 * @self: (transfer full): a step
 *
 * Frees @self.
 */
void lc_turn_step_free(LcTurnStep *self);

/**
 * lc_turn_step_get_kind:
 * @self: a step
 *
 * Returns: what this step was
 */
LcTurnStepKind lc_turn_step_get_kind(LcTurnStep *self);

/**
 * lc_turn_step_get_text:
 * @self: a step
 *
 * Returns: (nullable) (transfer none): the prose, or %NULL
 */
const gchar *lc_turn_step_get_text(LcTurnStep *self);

/**
 * lc_turn_step_get_tool_name:
 * @self: a step
 *
 * Returns: (nullable) (transfer none): the tool, or %NULL
 */
const gchar *lc_turn_step_get_tool_name(LcTurnStep *self);

/**
 * lc_turn_step_get_detail:
 * @self: a step
 *
 * Returns: (nullable) (transfer none): the one-line detail, or %NULL
 */
const gchar *lc_turn_step_get_detail(LcTurnStep *self);

/**
 * lc_turn_step_get_failed:
 * @self: a step
 *
 * Returns: %TRUE if the tool reported failure
 */
gboolean lc_turn_step_get_failed(LcTurnStep *self);

/**
 * lc_turn_step_kind_to_string:
 * @kind: a step kind
 *
 * The wire spelling, which is also what the bridge frame carries.
 *
 * Returns: (transfer none): a constant string
 */
const gchar *lc_turn_step_kind_to_string(LcTurnStepKind kind);

/**
 * lc_turn_step_kind_from_string:
 * @s: (nullable): a wire spelling
 *
 * Reverse of lc_turn_step_kind_to_string().  An unrecognised or %NULL
 * spelling reads as %LC_TURN_STEP_STATUS rather than as text, because
 * a kind this build does not know is something the backend said about
 * itself as far as this build is concerned -- and status is the kind a
 * client renders most conservatively.
 *
 * Returns: the matching kind
 */
LcTurnStepKind lc_turn_step_kind_from_string(const gchar *s);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcTurnStep, lc_turn_step_free)

G_END_DECLS
