/*
 * lc-subagent-private.h - Library-internal LcSubagent API.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Not installed and not part of the GIR.  Include after libreclaw.h.
 */

#ifndef LC_SUBAGENT_PRIVATE_H
#define LC_SUBAGENT_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/*
 * lc_subagent_read_tail:
 * @self: an #LcSubagent
 * @job_id: a finished job
 * @omitted: (out): how many bytes of its output came before
 * @error: return location for a #GError
 *
 * The end of a job's output, LC_JOB_REPORT_MAX bytes of it at most and valid
 * UTF-8.  No more than that is read, however long the output is or goes on
 * growing; of something that is no file with an end, the start is.  It
 * blocks for as long as the disk does, so call it on a worker.
 *
 * Returns: (transfer full) (nullable): the text, or %NULL with @error set
 */
gchar *lc_subagent_read_tail(LcSubagent   *self,
                             const gchar  *job_id,
                             guint64      *omitted,
                             GError      **error);

/*
 * lc_subagent_read_job_usage_all:
 * @out_asked_model: (out) (nullable): the model the job was asked for
 *
 * lc_subagent_read_job_usage_full() and lc_subagent_dup_job_asked_model() in
 * one reading of the file.
 *
 * Returns: %TRUE when the job says what it spent
 */
gboolean lc_subagent_read_job_usage_all(LcSubagent   *self,
                                        const gchar  *job_id,
                                        gchar       **out_provider,
                                        gchar       **out_model,
                                        gchar       **out_asked_model,
                                        gint64       *out_input_tokens,
                                        gint64       *out_output_tokens);

/*
 * lc_subagent_hold_reap:
 * lc_subagent_release_reap:
 * @self: an #LcSubagent
 *
 * For a ::job-completed handler that reads the job's files after it has
 * returned (VENTURE #1178): while it is held the sweep deletes nothing, and
 * the next one after it does.  Counted.  On the thread of the watch only.
 */
void lc_subagent_hold_reap(LcSubagent *self);
void lc_subagent_release_reap(LcSubagent *self);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_SUBAGENT_PRIVATE_H */
