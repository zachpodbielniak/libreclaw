/*
 * lc-pod-filter-private.h - message rules whose end is waited for
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#include "libreclaw.h"

G_BEGIN_DECLS

/* Which message: on_message or on_response. */
typedef enum {
	LC_POD_FILTER_INBOUND,
	LC_POD_FILTER_OUTBOUND
} LcPodFilterKind;

/*
 * LcPodFilterVerdict:
 * @LC_POD_FILTER_PASS: the message goes on, with a new body if there is one
 * @LC_POD_FILTER_BLOCK: a rule blocked it
 * @LC_POD_FILTER_UNDECIDED: its rules did not all run, and
 *   podomation.message_rules.on_unfiltered says "block"
 */
typedef enum {
	LC_POD_FILTER_PASS,
	LC_POD_FILTER_BLOCK,
	LC_POD_FILTER_UNDECIDED
} LcPodFilterVerdict;

/* One message on its way through its rules. */
typedef struct _LcPodFilter LcPodFilter;

/* All of them, of one LcPodomation: limits, order, deadline, breaker. */
typedef struct _LcPodFilters LcPodFilters;

/*
 * LcPodFilterDone:
 * @verdict: what became of the message
 * @body: (nullable): the body a rule gave it, when it passes
 * @user_data: as supplied
 *
 * Told once, from the main context and from nothing else: never from inside
 * lc_pod_filters_begin(), nor from inside the engine's stop or reload.
 */
typedef void (*LcPodFilterDone)(LcPodFilterVerdict  verdict,
                                const gchar        *body,
                                gpointer            user_data);

/* What one message is filtered under, read when it arrives. */
typedef struct {
	gboolean pass;         /* on_unfiltered: pass */
	guint    deadline_ms;
} LcPodFilterRules;

/*
 * lc_pod_filters_new:
 * @engine: a started engine
 * @module: the lc_event template whose pods are asked
 * @context: (nullable): where @done is called
 *
 * Returns: (transfer full): free with lc_pod_filters_stop()
 */
LcPodFilters *lc_pod_filters_new(PodEngine    *engine,
                                 LcPodModule  *module,
                                 GMainContext *context);

/*
 * lc_pod_filters_stop:
 * @self: (transfer full): the filters
 *
 * Gives up every message on its way; each is told of, from the main context,
 * as one whose rules did not finish, unless its owner cancelled it.
 *
 * Returns: how many there were
 */
guint lc_pod_filters_stop(LcPodFilters *self);

/*
 * lc_pod_filters_needed:
 *
 * Returns: %FALSE when it is certain that no rule is on such a message
 */
gboolean lc_pod_filters_needed(LcPodFilters    *self,
                               LcPodFilterKind  kind);

/*
 * lc_pod_filters_begin:
 * @kind: which message
 * @session: its session's key: messages of one start in order
 * @fields: (transfer floating): the event's data, an a{sv}
 * @rules: what applies to this message
 * @request: (out) (nullable): what lc_pod_filter_cancel() takes.  Set before
 *   the first rule runs and %NULL again when this returns %TRUE, so it must
 *   stay where it is until this returns.  %NULL for a caller that cannot
 *   wait: what does not finish at once is then given up
 * @verdict: (out): what became of it, when this returns %TRUE
 * @body: (out) (transfer full) (nullable): the same
 * @done: (nullable): told when it is decided later
 *
 * Runs the rules for a message, or puts it behind those that have to come
 * first.  A rule's handler may wait in a main loop of its own in here, so
 * anything may have happened when this returns.
 *
 * Returns: %TRUE when it is decided, %FALSE when @done will be called
 */
gboolean lc_pod_filters_begin(LcPodFilters           *self,
                              LcPodFilterKind         kind,
                              const gchar            *session,
                              GVariant               *fields,
                              const LcPodFilterRules *rules,
                              LcPodFilter           **request,
                              LcPodFilterVerdict     *verdict,
                              gchar                 **body,
                              LcPodFilterDone         done,
                              gpointer                user_data);

/*
 * lc_pod_filter_cancel:
 * @self: (transfer full): a message on its way
 * @verdict: (out) (optional): what it is without the rules that are left: a
 *   block that was recorded holds, or else on_unfiltered decides
 * @body: (out) (optional) (transfer full) (nullable): its new body
 *
 * Gives a message up at once.  Its #LcPodFilterDone is not called.
 */
void lc_pod_filter_cancel(LcPodFilter         *self,
                          LcPodFilterVerdict  *verdict,
                          gchar              **body);

/* How long the breaker stays open.  For tests. */
void lc_pod_filters_set_pause(LcPodFilters *self,
                              gint64        pause_us);

/*
 * lc_pod_filters_advance:
 * @us: microseconds
 *
 * For tests: time goes on by @us, and from the first call on only by this.
 * Deadlines that pass do so in here, in their order; whoever waits for one of
 * them is told from the main context, as ever.  To be called with no message
 * on its way the first time.
 */
void lc_pod_filters_advance(LcPodFilters *self,
                            gint64        us);

G_END_DECLS
