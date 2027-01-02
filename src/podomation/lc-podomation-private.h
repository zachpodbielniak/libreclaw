/*
 * lc-podomation-private.h - message filters for a caller that can wait
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#include "podomation/lc-pod-filter-private.h"

G_BEGIN_DECLS

/*
 * lc_podomation_filter_needed:
 *
 * Returns: %FALSE when a message of @kind certainly passes: no rule is on
 *   it.  %TRUE also when that cannot be told, as of rules that are not
 *   running although the configuration has them
 */
gboolean lc_podomation_filter_needed(LcPodomation    *self,
                                     LcPodFilterKind  kind);

/*
 * lc_podomation_filter_begin_inbound:
 * @msg: the message
 * @transcribed: how many of its audio files @msg has a transcript of
 * @session: its session's key
 *
 * lc_pod_filters_begin() for @msg, under the configuration as it is now.
 */
gboolean lc_podomation_filter_begin_inbound(LcPodomation            *self,
                                            const LcInboundMessage  *msg,
                                            guint                    transcribed,
                                            const gchar             *session,
                                            LcPodFilter            **request,
                                            LcPodFilterVerdict      *verdict,
                                            gchar                  **body,
                                            LcPodFilterDone          done,
                                            gpointer                 user_data);

/* The same for a reply, which @model wrote. */
gboolean lc_podomation_filter_begin_outbound(LcPodomation             *self,
                                             const LcOutboundMessage  *msg,
                                             const gchar              *session,
                                             const gchar              *model,
                                             LcPodFilter             **request,
                                             LcPodFilterVerdict       *verdict,
                                             gchar                   **body,
                                             LcPodFilterDone           done,
                                             gpointer                  user_data);

/* A copy of @msg that says @body, as a rule's modify_message wants it. */
LcOutboundMessage *lc_podomation_outbound_with_body(const LcOutboundMessage *msg,
                                                    const gchar             *body);

/* For tests: a deadline in milliseconds, 0 for the configured one, and how
 * long messages are not waited for after three that ran out. */
void lc_podomation_set_filter_times(LcPodomation *self,
                                    guint         deadline_ms,
                                    gint64        pause_us);

G_END_DECLS
