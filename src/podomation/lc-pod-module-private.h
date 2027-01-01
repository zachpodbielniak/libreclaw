/*
 * lc-pod-module-private.h - which message a rule's verdict belongs to
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#include "libreclaw.h"

G_BEGIN_DECLS

/*
 * lc_pod_verdict_open:
 * @event_data: the event's data, referenced by the caller until
 *   lc_pod_verdict_close()
 * @ctx: where block_message and modify_message record their verdict
 *
 * A handler is given the data of the event it answers, by every module
 * instance and however late it runs.  So that pointer, and nothing kept
 * on a module, names the message a verdict is for.
 */
void lc_pod_verdict_open(GVariant          *event_data,
                         LcPodInterceptCtx *ctx);

/*
 * lc_pod_verdict_close:
 * @event_data: the data given to lc_pod_verdict_open()
 *
 * Ends the interception.  When this returns no handler writes to the
 * context again, on any thread, and the caller may read and free it.
 */
void lc_pod_verdict_close(GVariant *event_data);

/*
 * lc_pod_verdict_set_log_interval:
 * @interval_us: microseconds between two log lines about late verdicts
 *
 * One minute unless a test says otherwise.
 */
void lc_pod_verdict_set_log_interval(gint64 interval_us);

/*
 * lc_pod_module_get_root:
 * @self: an #LcPodModule
 *
 * Returns: (transfer none) (nullable): the template the pod's instance
 *   @self was made from, or %NULL for a template.  On a shared engine
 *   there may be one for each app
 */
LcPodModule *lc_pod_module_get_root(LcPodModule *self);

/*
 * lc_pod_module_disconnect_signals:
 * @self: an #LcPodModule
 *
 * Drops every handler registered with lc_pod_module_track_signal().
 * pod_module_deactivate() does that only for an active module, and a
 * template registered after its engine started never is one.
 */
void lc_pod_module_disconnect_signals(LcPodModule *self);

G_END_DECLS
