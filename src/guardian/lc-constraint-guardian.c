/*
 * lc-constraint-guardian.c - Local regex-based guardian
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

static void lc_constraint_guardian_iface_init(LcGuardianInterface *iface);

struct _LcConstraintGuardian {
	GObject    parent_instance;
	GPtrArray *constraints;   /* (element-type LcGuardianConstraint) owned */
	GMutex     lock;          /* protects hot-reload swap */
};

G_DEFINE_FINAL_TYPE_WITH_CODE(
    LcConstraintGuardian, lc_constraint_guardian, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_GUARDIAN,
                          lc_constraint_guardian_iface_init))

/* ---- Sort helper: higher priority first ---- */
static gint
compare_constraints_by_priority(gconstpointer a, gconstpointer b)
{
	const LcGuardianConstraint *ca = *(const LcGuardianConstraint **)a;
	const LcGuardianConstraint *cb = *(const LcGuardianConstraint **)b;
	gint pa, pb;

	pa = lc_guardian_constraint_get_priority(ca);
	pb = lc_guardian_constraint_get_priority(cb);

	/* descending: higher priority first */
	if (pb > pa) return 1;
	if (pb < pa) return -1;
	return 0;
}

static GPtrArray *
copy_constraints(GPtrArray *src)
{
	GPtrArray *dst;
	guint      i;

	dst = g_ptr_array_new_with_free_func(
	    (GDestroyNotify)lc_guardian_constraint_free);

	if (src != NULL) {
		for (i = 0; i < src->len; i++) {
			g_ptr_array_add(dst,
			    lc_guardian_constraint_copy(
			        g_ptr_array_index(src, i)));
		}
	}

	g_ptr_array_sort(dst, compare_constraints_by_priority);
	return dst;
}

/* ---- LcGuardian interface ---- */

static LcGuardianResult *
constraint_evaluate(
    LcGuardian   *guardian,
    const gchar  *message,
    const gchar  *sender,
    const gchar  *room_id,
    GError      **error
){
	LcConstraintGuardian *self = LC_CONSTRAINT_GUARDIAN(guardian);
	LcGuardianResult     *result;
	LcGuardianVerdict     worst;
	GPtrArray            *snapshot;
	guint                 i;

	(void)sender;
	(void)room_id;
	(void)error;

	worst  = LC_GUARDIAN_VERDICT_ALLOW;
	result = lc_guardian_result_new(LC_GUARDIAN_VERDICT_ALLOW,
	                                "constraint", 1.0);

	/* Take a snapshot under lock for thread safety */
	g_mutex_lock(&self->lock);
	snapshot = g_ptr_array_ref(self->constraints);
	g_mutex_unlock(&self->lock);

	for (i = 0; i < snapshot->len; i++) {
		const LcGuardianConstraint *c;

		c = g_ptr_array_index(snapshot, i);
		if (lc_guardian_constraint_matches(c, message)) {
			LcGuardianVerdict sev;
			g_autofree gchar *desc = NULL;

			sev = lc_guardian_constraint_get_severity(c);
			desc = g_strdup_printf("%s (constraint: %s)",
			    lc_guardian_constraint_get_description(c),
			    lc_guardian_constraint_get_name(c));

			lc_guardian_result_add_violation(result, desc);
			g_info("Guardian constraint '%s' matched (severity=%d)",
			       lc_guardian_constraint_get_name(c), sev);

			if (sev > worst)
				worst = sev;
		}
	}

	g_ptr_array_unref(snapshot);

	/* Update the verdict to the worst seen */
	if (worst != LC_GUARDIAN_VERDICT_ALLOW) {
		LcGuardianResult *updated;
		GPtrArray        *violations;

		violations = lc_guardian_result_get_violations(result);
		updated = lc_guardian_result_new(worst, "constraint", 1.0);
		for (i = 0; i < violations->len; i++) {
			lc_guardian_result_add_violation(
			    updated,
			    g_ptr_array_index(violations, i));
		}
		lc_guardian_result_free(result);
		result = updated;
	}

	return result;
}

static void
constraint_evaluate_thread(GTask        *task,
                           gpointer      source_obj,
                           gpointer      task_data,
                           GCancellable *cancellable)
{
	LcGuardian       *guardian = LC_GUARDIAN(source_obj);
	const gchar     **args    = (const gchar **)task_data;
	LcGuardianResult *result;
	GError           *error = NULL;

	(void)cancellable;

	result = constraint_evaluate(guardian, args[0], args[1], args[2], &error);

	if (error != NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, result,
		                      (GDestroyNotify)lc_guardian_result_free);
}

static void
constraint_evaluate_async(
    LcGuardian          *self,
    const gchar         *message,
    const gchar         *sender,
    const gchar         *room_id,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
	GTask       *task;
	const gchar **args;

	task = g_task_new(self, cancellable, callback, user_data);

	/* Pack string pointers for the thread func.
	 * We copy the strings so the task data is self-contained. */
	args = g_new0(const gchar *, 4);
	args[0] = g_strdup(message);
	args[1] = g_strdup(sender);
	args[2] = g_strdup(room_id);
	g_task_set_task_data(task, args, NULL);

	g_task_run_in_thread(task, constraint_evaluate_thread);
	g_object_unref(task);
}

static LcGuardianResult *
constraint_evaluate_finish(
    LcGuardian    *self,
    GAsyncResult  *result,
    GError       **error
){
	GTask       *task;
	const gchar **args;

	(void)self;

	task = G_TASK(result);

	/* Free the args we allocated */
	args = g_task_get_task_data(task);
	if (args != NULL) {
		g_free((gchar *)args[0]);
		g_free((gchar *)args[1]);
		g_free((gchar *)args[2]);
		g_free(args);
		g_task_set_task_data(task, NULL, NULL);
	}

	return g_task_propagate_pointer(task, error);
}

static void
lc_constraint_guardian_iface_init(LcGuardianInterface *iface)
{
	iface->evaluate        = constraint_evaluate;
	iface->evaluate_async  = constraint_evaluate_async;
	iface->evaluate_finish = constraint_evaluate_finish;
}

/* ---- GObject lifecycle ---- */

static void
lc_constraint_guardian_finalize(GObject *object)
{
	LcConstraintGuardian *self = LC_CONSTRAINT_GUARDIAN(object);

	g_ptr_array_unref(self->constraints);
	g_mutex_clear(&self->lock);

	G_OBJECT_CLASS(lc_constraint_guardian_parent_class)->finalize(object);
}

static void
lc_constraint_guardian_class_init(LcConstraintGuardianClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lc_constraint_guardian_finalize;
}

static void
lc_constraint_guardian_init(LcConstraintGuardian *self)
{
	self->constraints = g_ptr_array_new_with_free_func(
	    (GDestroyNotify)lc_guardian_constraint_free);
	g_mutex_init(&self->lock);
}

/* ---- Public API ---- */

LcConstraintGuardian *
lc_constraint_guardian_new(GPtrArray *constraints)
{
	LcConstraintGuardian *self;

	self = g_object_new(LC_TYPE_CONSTRAINT_GUARDIAN, NULL);

	if (constraints != NULL) {
		g_ptr_array_unref(self->constraints);
		self->constraints = copy_constraints(constraints);
	}

	return self;
}

void
lc_constraint_guardian_reload(
    LcConstraintGuardian *self,
    GPtrArray            *constraints
){
	GPtrArray *new_set;
	GPtrArray *old_set;

	g_return_if_fail(LC_IS_CONSTRAINT_GUARDIAN(self));

	new_set = copy_constraints(constraints);

	g_mutex_lock(&self->lock);
	old_set = self->constraints;
	self->constraints = new_set;
	g_mutex_unlock(&self->lock);

	g_ptr_array_unref(old_set);
	g_info("Guardian constraints hot-reloaded (%u rules)", new_set->len);
}
