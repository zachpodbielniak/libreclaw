/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-job-work.c - The slow part of a job's message, on a worker.
 * See lc-job-work.h.
 */

#include "core/lc-job-work.h"
#include "agent/lc-subagent-private.h"
#include "util/lc-output.h"

#include <cmark.h>
#include <stdlib.h>
#include <string.h>

struct _LcJobWork {
	/* What to do: set before it starts, and read by the worker only */
	gchar         *markdown;   /* nullable: a text to render */
	LcSubagent    *subagent;   /* nullable: or a job to read */
	LcSubagentJob *job;
	gboolean       report;

	/* What came of it, under the lock */
	GMutex          mu;
	GCond           cond;
	LcJobUsageState usage_state;
	LcJobUsage      usage;
	gboolean        done;
	gchar          *text;
	gchar          *html;
};

static gint stall_ms = 0;  /* atomic; the test seam */

void
lc_job_work_test_set_stall_ms(guint ms)
{
	g_atomic_int_set(&stall_ms, (gint)MIN(ms, (guint)G_MAXINT));
}

void
lc_job_usage_clear(LcJobUsage *usage)
{
	g_clear_pointer(&usage->provider, g_free);
	g_clear_pointer(&usage->model, g_free);
	g_clear_pointer(&usage->asked_model, g_free);
}

static LcJobWork *
job_work_new(void)
{
	LcJobWork *self = g_atomic_rc_box_new0(LcJobWork);

	g_mutex_init(&self->mu);
	g_cond_init(&self->cond);
	return self;
}

static void
job_work_clear(gpointer data)
{
	LcJobWork *self = data;

	g_free(self->markdown);
	g_clear_object(&self->subagent);
	g_clear_pointer(&self->job, lc_subagent_job_free);
	lc_job_usage_clear(&self->usage);
	g_free(self->text);
	g_free(self->html);
	g_cond_clear(&self->cond);
	g_mutex_clear(&self->mu);
}

LcJobWork *
lc_job_work_new_render(const gchar *text)
{
	LcJobWork *self;

	g_return_val_if_fail(text != NULL, NULL);

	self = job_work_new();
	self->markdown = g_strdup(text);
	self->usage_state = LC_JOB_USAGE_NONE;
	return self;
}

LcJobWork *
lc_job_work_new_report(
	LcSubagent          *subagent,
	const LcSubagentJob *job,
	gboolean             report
){
	LcJobWork *self;

	g_return_val_if_fail(LC_IS_SUBAGENT(subagent) && job != NULL, NULL);

	self = job_work_new();
	self->subagent = g_object_ref(subagent);
	self->job = lc_subagent_job_copy(job);
	self->report = report;
	return self;
}

LcJobWork *
lc_job_work_ref(LcJobWork *self)
{
	return g_atomic_rc_box_acquire(self);
}

void
lc_job_work_unref(LcJobWork *self)
{
	g_atomic_rc_box_release_full(self, job_work_clear);
}

/* ── The worker ──────────────────────────────────────────────────── */

/*
 * What the job spent, before its output: whoever gives up waiting for a
 * long read can bill the job all the same.
 */
static void
job_work_read_usage(LcJobWork *self)
{
	const gchar *id = lc_subagent_job_get_id(self->job);
	LcJobUsage usage = { NULL, NULL, NULL, 0, 0 };
	gboolean found;

	/* A shell job has no such file: it ran a command, not a model */
	found = lc_subagent_read_job_usage_all(
		self->subagent, id, &usage.provider, &usage.model,
		&usage.asked_model, &usage.input_tokens,
		&usage.output_tokens);

	g_mutex_lock(&self->mu);
	self->usage = usage;
	self->usage_state = found ? LC_JOB_USAGE_READ : LC_JOB_USAGE_NONE;
	g_mutex_unlock(&self->mu);
}

static gchar *
job_work_read_report(LcJobWork *self)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *output = NULL;
	guint64 omitted = 0;

	output = lc_subagent_read_tail(self->subagent,
	                               lc_subagent_job_get_id(self->job),
	                               &omitted, &error);
	if (output == NULL)
		g_warning("Subagent job %s: cannot read output: %s",
		          lc_subagent_job_get_id(self->job), error->message);
	return lc_job_report_text(self->job, output, omitted,
	                          output == NULL
	                          ? "(its output could not be read)" : NULL);
}

static void
job_work_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	LcJobWork *self = data;
	g_autofree gchar *text = NULL;
	g_autofree gchar *html = NULL;

	(void)source;
	(void)cancellable;

	if (self->markdown != NULL && g_atomic_int_get(&stall_ms) > 0)
		g_usleep((gulong)g_atomic_int_get(&stall_ms) * 1000);

	if (self->job != NULL) {
		job_work_read_usage(self);
		if (self->report)
			text = job_work_read_report(self);
	}
	if (text != NULL || self->markdown != NULL)
		html = lc_job_render(text != NULL ? text : self->markdown);

	g_mutex_lock(&self->mu);
	self->text = g_steal_pointer(&text);
	self->html = g_steal_pointer(&html);
	self->done = TRUE;
	g_cond_broadcast(&self->cond);
	g_mutex_unlock(&self->mu);

	g_task_return_boolean(task, TRUE);
}

/* ── The loop ────────────────────────────────────────────────────── */

void
lc_job_work_start(
	LcJobWork           *self,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(self != NULL);

	task = g_task_new(NULL, NULL, callback, user_data);
	g_task_set_source_tag(task, lc_job_work_start);
	g_task_set_task_data(task, lc_job_work_ref(self),
	                     (GDestroyNotify)lc_job_work_unref);
	g_task_run_in_thread(task, job_work_thread);
}

gboolean
lc_job_work_wait(LcJobWork *self, gint64 end_time)
{
	gboolean done;

	g_mutex_lock(&self->mu);
	while (!self->done &&
	       g_cond_wait_until(&self->cond, &self->mu, end_time))
		;
	done = self->done;
	g_mutex_unlock(&self->mu);
	return done;
}

LcJobUsageState
lc_job_work_take_usage(LcJobWork *self, LcJobUsage *usage)
{
	LcJobUsageState state;

	g_return_val_if_fail(usage != NULL, LC_JOB_USAGE_NONE);

	g_mutex_lock(&self->mu);
	state = self->usage_state;
	*usage = self->usage;
	memset(&self->usage, 0, sizeof self->usage);
	if (state == LC_JOB_USAGE_READ)
		self->usage_state = LC_JOB_USAGE_NONE;
	g_mutex_unlock(&self->mu);
	return state;
}

void
lc_job_work_take_text(LcJobWork *self, gchar **text, gchar **html)
{
	g_mutex_lock(&self->mu);
	*text = g_steal_pointer(&self->text);
	*html = g_steal_pointer(&self->html);
	g_mutex_unlock(&self->mu);
}

/* ── The texts ───────────────────────────────────────────────────── */

gchar *
lc_job_render(const gchar *text)
{
	char *raw = cmark_markdown_to_html(text, strlen(text),
	                                   CMARK_OPT_DEFAULT);
	gchar *html = g_strdup(raw);

	free(raw);
	return html;
}

gchar *
lc_job_report_text(
	LcSubagentJob *job,
	const gchar   *output,
	guint64        omitted,
	const gchar   *trouble
){
	LcSubagentStatus status = lc_subagent_job_get_status(job);
	const gchar *label = lc_subagent_job_get_label(job);
	GString *out = g_string_new(NULL);

	if (label == NULL || label[0] == '\0')
		label = lc_subagent_job_get_command(job);

	g_string_append_printf(out, "Subagent job %s: %s",
	                       lc_subagent_job_get_id(job),
	                       lc_subagent_status_to_string(status));
	if (status == LC_SUBAGENT_STATUS_DONE)
		g_string_append_printf(out, " (exit %d)",
		                       lc_subagent_job_get_exit_code(job));
	else
		g_string_append(out,
		                " (killed or host restarted; no exit code)");
	if (label != NULL && label[0] != '\0')
		g_string_append_printf(out, "\n%s", label);

	if (output == NULL || output[0] == '\0') {
		g_string_append_printf(out, "\n\n%s",
		                       trouble != NULL ? trouble
		                                       : "(no output)");
		return g_string_free(out, FALSE);
	}

	/*
	 * The output is not fenced.  A prompt job's is markdown and has
	 * fences of its own, and the first of them closed ours: what came
	 * after was rendered inside out.  So it is rendered as markdown,
	 * which an agent's answer wants anyway, and a shell job's output
	 * with markdown in it is taken for that.  cmark leaves out raw HTML,
	 * so a job cannot put markup into the room.
	 */
	g_string_append(out, "\n\n");
	if (omitted > 0)
		g_string_append_printf(out,
			"[... %" G_GUINT64_FORMAT " earlier bytes omitted; "
			"`libreclaw subagent result %s` has the whole ...]\n",
			omitted, lc_subagent_job_get_id(job));
	g_string_append(out, output);
	if (out->str[out->len - 1] != '\n')
		g_string_append_c(out, '\n');
	return g_string_free(out, FALSE);
}
