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
 * LcPodOrigin:
 * @LC_POD_ORIGIN_MESSAGE: somebody wrote it in a channel, or it is the reply
 *   to that
 * @LC_POD_ORIGIN_CRON: a cron job's
 * @LC_POD_ORIGIN_WEBHOOK: a request to a webhook endpoint, or what came of it
 * @LC_POD_ORIGIN_HEARTBEAT: the heartbeat's
 * @LC_POD_ORIGIN_COMMAND: a command's of the configuration
 * @LC_POD_ORIGIN_SUBAGENT: a subagent job's
 *
 * The `origin` of on_message and on_response.  Whoever begins the rules
 * knows it; it is never taken from a text, a name or a channel's id.
 */
typedef enum {
	LC_POD_ORIGIN_MESSAGE,
	LC_POD_ORIGIN_CRON,
	LC_POD_ORIGIN_WEBHOOK,
	LC_POD_ORIGIN_HEARTBEAT,
	LC_POD_ORIGIN_COMMAND,
	LC_POD_ORIGIN_SUBAGENT
} LcPodOrigin;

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
                                            LcPodOrigin              origin,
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
                                             LcPodOrigin               origin,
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

/* For tests: see lc_pod_filters_advance(). */
void lc_podomation_advance_filters(LcPodomation *self,
                                   gint64        us);

G_END_DECLS
