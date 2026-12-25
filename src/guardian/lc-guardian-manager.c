/*
 * lc-guardian-manager.c - Guardian evaluation orchestrator
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "guardian/lc-guardian-manager-private.h"

struct _LcGuardianManager {
	GObject               parent_instance;
	LcGuardianConfig     *config;
	LcConstraintGuardian *constraint_guardian; /* nullable */
	LcModelGuardian      *model_guardian;      /* nullable */
	GHashTable           *environment;         /* nullable */
};

G_DEFINE_FINAL_TYPE(LcGuardianManager, lc_guardian_manager, G_TYPE_OBJECT)

/* ---- Parallel evaluation context ---- */

typedef struct {
	LcGuardianManager *manager;  /* borrowed */
	GTask             *parent;   /* owns the overall async result */
	gint               pending;  /* atomic: guardians still running */
	LcGuardianResult  *constraint_result; /* owned, nullable */
	LcGuardianResult  *model_result;      /* owned, nullable */
	GMutex             result_lock;
} ParallelCtx;

static ParallelCtx *
parallel_ctx_new(LcGuardianManager *manager, GTask *parent, gint count)
{
	ParallelCtx *ctx;

	ctx = g_slice_new0(ParallelCtx);
	ctx->manager = manager;
	ctx->parent  = g_object_ref(parent);
	ctx->pending = count;
	g_mutex_init(&ctx->result_lock);

	return ctx;
}

static void
parallel_ctx_free(ParallelCtx *ctx)
{
	if (ctx == NULL)
		return;

	if (ctx->constraint_result != NULL)
		lc_guardian_result_free(ctx->constraint_result);
	if (ctx->model_result != NULL)
		lc_guardian_result_free(ctx->model_result);
	g_mutex_clear(&ctx->result_lock);
	g_object_unref(ctx->parent);
	g_slice_free(ParallelCtx, ctx);
}

static void
maybe_finish_parallel(ParallelCtx *ctx)
{
	gint remaining;

	remaining = g_atomic_int_add(&ctx->pending, -1) - 1;

	if (remaining > 0)
		return;

	/* All guardians done — merge results */
	{
		LcGuardianResult *merged;

		merged = lc_guardian_result_merge(ctx->constraint_result,
		                                  ctx->model_result);

		if (merged == NULL) {
			merged = lc_guardian_result_new(LC_GUARDIAN_VERDICT_ALLOW,
			                                "manager", 1.0);
		}

		g_task_return_pointer(ctx->parent, merged,
		                      (GDestroyNotify)lc_guardian_result_free);
	}

	parallel_ctx_free(ctx);
}

static void
on_constraint_done(GObject      *source,
                   GAsyncResult *result,
                   gpointer      user_data)
{
	ParallelCtx      *ctx = (ParallelCtx *)user_data;
	LcGuardianResult *res;
	GError           *error = NULL;

	res = lc_guardian_evaluate_finish(LC_GUARDIAN(source), result, &error);

	if (error != NULL) {
		g_warning("Constraint guardian error: %s", error->message);
		g_clear_error(&error);
	}

	g_mutex_lock(&ctx->result_lock);
	ctx->constraint_result = res;
	g_mutex_unlock(&ctx->result_lock);

	maybe_finish_parallel(ctx);
}

static void
on_model_done(GObject      *source,
              GAsyncResult *result,
              gpointer      user_data)
{
	ParallelCtx      *ctx = (ParallelCtx *)user_data;
	LcGuardianResult *res;
	GError           *error = NULL;

	res = lc_guardian_evaluate_finish(LC_GUARDIAN(source), result, &error);

	if (error != NULL) {
		g_warning("Model guardian error: %s", error->message);
		g_clear_error(&error);
	}

	g_mutex_lock(&ctx->result_lock);
	ctx->model_result = res;
	g_mutex_unlock(&ctx->result_lock);

	maybe_finish_parallel(ctx);
}

/* ---- GObject lifecycle ---- */

static void
lc_guardian_manager_finalize(GObject *object)
{
	LcGuardianManager *self = LC_GUARDIAN_MANAGER(object);

	lc_guardian_config_free(self->config);
	g_clear_object(&self->constraint_guardian);
	g_clear_object(&self->model_guardian);
	g_clear_pointer(&self->environment, g_hash_table_unref);

	G_OBJECT_CLASS(lc_guardian_manager_parent_class)->finalize(object);
}

static void
lc_guardian_manager_class_init(LcGuardianManagerClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lc_guardian_manager_finalize;
}

static void
lc_guardian_manager_init(LcGuardianManager *self)
{
	(void)self;
}

/* ---- Public API ---- */

LcGuardianManager *
lc_guardian_manager_new(const LcGuardianConfig *config)
{
	LcGuardianManager *self;
	GPtrArray         *constraints;

	g_return_val_if_fail(config != NULL, NULL);

	self = g_object_new(LC_TYPE_GUARDIAN_MANAGER, NULL);
	self->config = lc_guardian_config_copy(config);

	/* Create constraint guardian if we have constraints */
	constraints = lc_guardian_config_get_constraints(config);
	if (constraints != NULL && constraints->len > 0) {
		self->constraint_guardian =
		    lc_constraint_guardian_new(constraints);
		g_info("Guardian: loaded %u constraints", constraints->len);
	}

	/* Create model guardian if model evaluation is enabled */
	if (lc_guardian_config_get_model_enabled(config)) {
		self->model_guardian = lc_model_guardian_new(
		    lc_guardian_config_get_model_provider(config),
		    lc_guardian_config_get_model_name(config),
		    lc_guardian_config_get_system_prompt(config),
		    lc_guardian_config_get_timeout(config));
		g_info("Guardian: model evaluator enabled (provider=%d, model='%s')",
		       lc_guardian_config_get_model_provider(config),
		       lc_guardian_config_get_model_name(config));
	}

	return self;
}

void
lc_guardian_manager_evaluate_async(
    LcGuardianManager   *self,
    const gchar         *message,
    const gchar         *sender,
    const gchar         *room_id,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
	GTask       *task;
	gint         count;
	ParallelCtx *ctx;

	g_return_if_fail(LC_IS_GUARDIAN_MANAGER(self));
	g_return_if_fail(message != NULL);

	task = g_task_new(self, cancellable, callback, user_data);

	/* Count active guardians */
	count = 0;
	if (self->constraint_guardian != NULL)
		count++;
	if (self->model_guardian != NULL)
		count++;

	if (count == 0) {
		/* No guardians configured — immediate ALLOW */
		g_task_return_pointer(
		    task,
		    lc_guardian_result_new(LC_GUARDIAN_VERDICT_ALLOW, "none", 1.0),
		    (GDestroyNotify)lc_guardian_result_free);
		g_object_unref(task);
		return;
	}

	ctx = parallel_ctx_new(self, task, count);

	/* Fire all guardians in parallel */
	if (self->constraint_guardian != NULL) {
		lc_guardian_evaluate_async(
		    LC_GUARDIAN(self->constraint_guardian),
		    message, sender, room_id, cancellable,
		    on_constraint_done, ctx);
	}

	if (self->model_guardian != NULL) {
		lc_guardian_evaluate_async(
		    LC_GUARDIAN(self->model_guardian),
		    message, sender, room_id, cancellable,
		    on_model_done, ctx);
	}

	g_object_unref(task);
}

LcGuardianResult *
lc_guardian_manager_evaluate_finish(
    LcGuardianManager *self,
    GAsyncResult      *result,
    GError           **error
){
	(void)self;
	return g_task_propagate_pointer(G_TASK(result), error);
}

gboolean
lc_guardian_manager_is_enabled_for_room(
    LcGuardianManager *self,
    const gchar       *room_id
){
	g_return_val_if_fail(LC_IS_GUARDIAN_MANAGER(self), FALSE);
	return lc_guardian_config_is_room_enabled(self->config, room_id);
}

gboolean
lc_guardian_manager_is_user_whitelisted(
    LcGuardianManager *self,
    const gchar       *user_id
){
	g_return_val_if_fail(LC_IS_GUARDIAN_MANAGER(self), FALSE);
	return lc_guardian_config_is_user_whitelisted(self->config, user_id);
}

/*
 * Whether the model guardian built from @old would differ from one
 * built from @now in anything set at construction.  The prompt is not
 * one of them: it is set on the running guardian.
 */
static gboolean
model_settings_differ(
    const LcGuardianConfig *old,
    const LcGuardianConfig *now
){
	return lc_guardian_config_get_model_provider(old) !=
	           lc_guardian_config_get_model_provider(now) ||
	       g_strcmp0(lc_guardian_config_get_model_name(old),
	                 lc_guardian_config_get_model_name(now)) != 0 ||
	       lc_guardian_config_get_timeout(old) !=
	           lc_guardian_config_get_timeout(now);
}

/*
 * A reload makes the guardians what @config says, both ways (VENTURE
 * #909 item 1).  It used to create a model guardian when newly enabled
 * and never take one away, and to apply only a changed prompt: turning
 * guardian.model.enabled off -- to stop its cost or its false blocks --
 * kept every message going to the classifier until a restart, and a new
 * provider, model or timeout was ignored.  Constraints removed entirely
 * kept the old set the same way.  An evaluation already running holds
 * its own reference to the guardian it started on.
 */
void
lc_guardian_manager_reload(
    LcGuardianManager      *self,
    const LcGuardianConfig *config
){
	GPtrArray        *constraints;
	LcGuardianConfig *old;

	g_return_if_fail(LC_IS_GUARDIAN_MANAGER(self));
	g_return_if_fail(config != NULL);

	/* Update stored config, keeping the old one to compare against */
	old = self->config;
	self->config = lc_guardian_config_copy(config);

	/* Hot-reload constraint guardian */
	constraints = lc_guardian_config_get_constraints(config);
	if (constraints == NULL || constraints->len == 0) {
		if (self->constraint_guardian != NULL)
			g_info("Guardian: constraints removed on reload");
		g_clear_object(&self->constraint_guardian);
	} else if (self->constraint_guardian != NULL) {
		lc_constraint_guardian_reload(self->constraint_guardian,
		                              constraints);
	} else {
		self->constraint_guardian =
		    lc_constraint_guardian_new(constraints);
		g_info("Guardian: hot-loaded %u new constraints",
		       constraints->len);
	}

	/* Model guardian: gone when disabled, rebuilt when its settings moved */
	if (!lc_guardian_config_get_model_enabled(config)) {
		if (self->model_guardian != NULL)
			g_info("Guardian: model evaluator disabled on reload");
		g_clear_object(&self->model_guardian);
	} else if (self->model_guardian != NULL &&
	           !model_settings_differ(old, config))
	{
		/* Also when there is none now: the old one goes */
		lc_model_guardian_set_system_prompt(self->model_guardian,
			lc_guardian_config_get_system_prompt(config));
	} else {
		g_clear_object(&self->model_guardian);
		self->model_guardian = lc_model_guardian_new(
		    lc_guardian_config_get_model_provider(config),
		    lc_guardian_config_get_model_name(config),
		    lc_guardian_config_get_system_prompt(config),
		    lc_guardian_config_get_timeout(config));
		lc_model_guardian_set_environment(self->model_guardian,
		                                  self->environment);
		g_info("Guardian: model evaluator (re)built on reload "
		       "(provider=%d, model='%s')",
		       lc_guardian_config_get_model_provider(config),
		       lc_guardian_config_get_model_name(config));
	}

	lc_guardian_config_free(old);
	g_info("Guardian manager config reloaded");
}

void
lc_guardian_manager_set_environment(
    LcGuardianManager *self,
    GHashTable        *environment
){
	g_return_if_fail(LC_IS_GUARDIAN_MANAGER(self));

	if (environment != NULL)
		g_hash_table_ref(environment);
	g_clear_pointer(&self->environment, g_hash_table_unref);
	self->environment = environment;
	if (self->model_guardian != NULL)
		lc_model_guardian_set_environment(self->model_guardian,
		                                  environment);
}

/*
 * lc_guardian_manager_test_get_model_guardian:
 *
 * See lc-guardian-manager-private.h.
 */
gpointer
lc_guardian_manager_test_get_model_guardian(LcGuardianManager *self)
{
	g_return_val_if_fail(LC_IS_GUARDIAN_MANAGER(self), NULL);
	return self->model_guardian;
}

/*
 * lc_guardian_manager_test_get_constraint_guardian:
 *
 * See lc-guardian-manager-private.h.
 */
gpointer
lc_guardian_manager_test_get_constraint_guardian(LcGuardianManager *self)
{
	g_return_val_if_fail(LC_IS_GUARDIAN_MANAGER(self), NULL);
	return self->constraint_guardian;
}

const LcGuardianConfig *
lc_guardian_manager_get_config(LcGuardianManager *self)
{
	g_return_val_if_fail(LC_IS_GUARDIAN_MANAGER(self), NULL);
	return self->config;
}
