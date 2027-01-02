/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-job-work.h - The slow part of a job's message, on a worker.
 *
 * What a finished subagent job spent and wrote is in files, and a long text
 * takes cmark a while: 0.1 ms for a KiB, more for what is nested.  Both were
 * done on the main loop, in the handler of the job's signal (VENTURE #1178).
 * An LcJobWork does them on a worker and keeps the result until the loop
 * takes it.  It is given copies and knows nothing of LcApp, which decides
 * what becomes of the result, and in which order.
 *
 * Library-internal: not installed, not in the GIR.
 */

#pragma once

#ifndef __GI_SCANNER__

#include "libreclaw.h"

G_BEGIN_DECLS

/* A text no longer than this is rendered where it is: 2 ms at the most, for
 * text made to be slow, and a third of one for a log. */
#define LC_JOB_RENDER_INLINE_MAX ((gsize)8 * 1024)

typedef struct _LcJobWork LcJobWork;

/* What a job spent, from its usage file. */
typedef struct {
	gchar  *provider;     /* nullable */
	gchar  *model;        /* nullable: the one that answered */
	gchar  *asked_model;  /* nullable: the one that was asked */
	gint64  input_tokens;
	gint64  output_tokens;
} LcJobUsage;

typedef enum {
	LC_JOB_USAGE_UNREAD,  /* not read yet */
	LC_JOB_USAGE_NONE,    /* the job spent nothing, or was asked before */
	LC_JOB_USAGE_READ
} LcJobUsageState;

void lc_job_usage_clear(LcJobUsage *usage);

/*
 * lc_job_work_new_render:
 * @text: markdown (copied)
 *
 * Returns: (transfer full): the rendering of @text; its text is %NULL
 */
LcJobWork *lc_job_work_new_render(const gchar *text);

/*
 * lc_job_work_new_report:
 * @subagent: whose job it is (referenced)
 * @job: a finished job (copied)
 * @report: whether its output is wanted too, and not only what it spent
 *
 * Returns: (transfer full): the reading of @job's files
 */
LcJobWork *lc_job_work_new_report(LcSubagent          *subagent,
                                  const LcSubagentJob *job,
                                  gboolean             report);

LcJobWork *lc_job_work_ref(LcJobWork *self);
void lc_job_work_unref(LcJobWork *self);

/*
 * lc_job_work_start:
 *
 * Starts it, once.  @callback is called on the thread-default context of
 * now when it is done, also if its result was taken before.
 */
void lc_job_work_start(LcJobWork           *self,
                       GAsyncReadyCallback  callback,
                       gpointer             user_data);

/*
 * lc_job_work_wait:
 * @end_time: until when, in g_get_monotonic_time()
 *
 * Blocks until it is done.  For the way down, where no callback comes any
 * more.
 *
 * Returns: %FALSE when it was not in time
 */
gboolean lc_job_work_wait(LcJobWork *self, gint64 end_time);

/*
 * lc_job_work_take_usage:
 * @usage: (out): what the job spent, for %LC_JOB_USAGE_READ
 *
 * It is given once, so a job cannot be billed twice.  It can be had before
 * the output is read.
 */
LcJobUsageState lc_job_work_take_usage(LcJobWork *self, LcJobUsage *usage);

/*
 * lc_job_work_take_text:
 * @text: (out) (transfer full) (nullable): the report
 * @html: (out) (transfer full) (nullable): it, or the text it was given,
 *   rendered
 *
 * For one that is done.
 */
void lc_job_work_take_text(LcJobWork *self, gchar **text, gchar **html);

/*
 * lc_job_render:
 * @text: markdown
 *
 * Returns: (transfer full): HTML
 */
gchar *lc_job_render(const gchar *text);

/*
 * lc_job_work_test_set_stall_ms:
 * @ms: how long a worker waits before it renders a text, 0 for not
 *
 * Test seam: a text that takes long, however fast the machine is.
 */
void lc_job_work_test_set_stall_ms(guint ms);

/*
 * lc_job_report_text:
 * @output: (nullable): the end of what @job wrote, valid UTF-8
 * @omitted: how many bytes came before it
 * @trouble: (nullable): why there is no output to show
 *
 * Returns: (transfer full): what the room is told of @job
 */
gchar *lc_job_report_text(LcSubagentJob *job,
                          const gchar   *output,
                          guint64        omitted,
                          const gchar   *trouble);

G_END_DECLS

#endif /* __GI_SCANNER__ */
