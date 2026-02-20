/*
 * lc-cron-scheduler.c - Periodic task scheduler
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/* ------------------------------------------------------------------ */
/* Helper struct for timer callbacks                                   */
/* ------------------------------------------------------------------ */

/**
 * CronTimerData:
 * @scheduler: weak reference to the owning scheduler
 * @job_name: name of the job this timer is for (owned copy)
 *
 * Small helper struct passed as user_data to g_timeout_add_seconds
 * callbacks. Uses a GWeakRef to avoid dangling pointers if the
 * scheduler is destroyed before the timer fires.
 */
typedef struct {
    GWeakRef  scheduler;
    gchar    *job_name;
} CronTimerData;

static CronTimerData *
cron_timer_data_new(
    LcCronScheduler *scheduler,
    const gchar     *job_name
){
    CronTimerData *data;

    data = g_slice_new0(CronTimerData);
    g_weak_ref_init(&data->scheduler, scheduler);
    data->job_name = g_strdup(job_name);

    return data;
}

static void
cron_timer_data_free(gpointer ptr)
{
    CronTimerData *data = (CronTimerData *)ptr;

    if (data == NULL)
        return;

    g_weak_ref_clear(&data->scheduler);
    g_free(data->job_name);
    g_slice_free(CronTimerData, data);
}

/* ------------------------------------------------------------------ */
/* Private instance structure                                          */
/* ------------------------------------------------------------------ */

/**
 * _LcCronScheduler:
 *
 * Maintains an array of registered jobs and a hash table mapping
 * job names to active GSource timer IDs. When running, each enabled
 * job has a g_timeout_add_seconds timer that emits "job-triggered"
 * on each tick.
 */
struct _LcCronScheduler {
    GObject     parent_instance;

    GPtrArray  *jobs;       /* element-type LcCronJob (owned copies) */
    GHashTable *timer_ids;  /* gchar* job_name -> GUINT_TO_POINTER(source_id) */
    gboolean    running;
};

/* Signal IDs */
enum {
    SIGNAL_JOB_TRIGGERED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(LcCronScheduler, lc_cron_scheduler, G_TYPE_OBJECT)

/* ------------------------------------------------------------------ */
/* Internal helpers                                                    */
/* ------------------------------------------------------------------ */

/**
 * find_job_by_name:
 * @self: an #LcCronScheduler
 * @name: the job name to search for
 *
 * Iterates the jobs array to locate a job by name.
 *
 * Returns: (transfer none) (nullable): the matching job, or %NULL
 */
static LcCronJob *
find_job_by_name(
    LcCronScheduler *self,
    const gchar     *name
){
    guint i;

    for (i = 0; i < self->jobs->len; i++) {
        LcCronJob *job = (LcCronJob *)g_ptr_array_index(self->jobs, i);
        if (g_str_equal(lc_cron_job_get_name(job), name))
            return job;
    }
    return NULL;
}

/**
 * on_job_timer:
 * @user_data: a #CronTimerData pointer
 *
 * Timer callback fired by GLib's main loop. Looks up the scheduler
 * via the weak ref, finds the job by name, and emits "job-triggered".
 *
 * Returns: %G_SOURCE_CONTINUE to keep the timer alive
 */
static gboolean
on_job_timer(gpointer user_data)
{
    CronTimerData   *data      = (CronTimerData *)user_data;
    g_autoptr(LcCronScheduler) scheduler = NULL;
    LcCronJob       *job;

    scheduler = (LcCronScheduler *)g_weak_ref_get(&data->scheduler);
    if (scheduler == NULL)
        return G_SOURCE_REMOVE;

    job = find_job_by_name(scheduler, data->job_name);
    if (job == NULL)
        return G_SOURCE_REMOVE;

    g_signal_emit(scheduler, signals[SIGNAL_JOB_TRIGGERED], 0, job);
    return G_SOURCE_CONTINUE;
}

/**
 * start_timer_for_job:
 * @self: an #LcCronScheduler
 * @job: the #LcCronJob to schedule
 *
 * Creates a g_timeout_add_seconds timer for @job and records the
 * source ID in the timer_ids hash table.
 */
static void
start_timer_for_job(
    LcCronScheduler *self,
    LcCronJob       *job
){
    CronTimerData *data;
    guint          source_id;
    const gchar   *name;

    name = lc_cron_job_get_name(job);

    data = cron_timer_data_new(self, name);
    source_id = g_timeout_add_seconds_full(
        G_PRIORITY_DEFAULT,
        lc_cron_job_get_interval_seconds(job),
        on_job_timer,
        data,
        cron_timer_data_free
    );

    g_hash_table_insert(self->timer_ids,
                        g_strdup(name),
                        GUINT_TO_POINTER(source_id));

    g_debug("Cron timer started for '%s' (every %us, source_id=%u)",
            name, lc_cron_job_get_interval_seconds(job), source_id);
}

/**
 * stop_timer_for_job:
 * @self: an #LcCronScheduler
 * @name: the job name whose timer should be cancelled
 *
 * Removes and cancels the timer for the named job if one exists.
 */
static void
stop_timer_for_job(
    LcCronScheduler *self,
    const gchar     *name
){
    gpointer val;

    if (g_hash_table_lookup_extended(self->timer_ids, name, NULL, &val)) {
        guint source_id = GPOINTER_TO_UINT(val);
        g_source_remove(source_id);
        g_hash_table_remove(self->timer_ids, name);
    }
}

/* ------------------------------------------------------------------ */
/* GObject lifecycle                                                   */
/* ------------------------------------------------------------------ */

static void
lc_cron_scheduler_dispose(GObject *object)
{
    LcCronScheduler *self = LC_CRON_SCHEDULER(object);

    /* stop all active timers before tearing down */
    lc_cron_scheduler_stop(self);

    g_clear_pointer(&self->jobs, g_ptr_array_unref);
    g_clear_pointer(&self->timer_ids, g_hash_table_unref);

    G_OBJECT_CLASS(lc_cron_scheduler_parent_class)->dispose(object);
}

static void
lc_cron_scheduler_class_init(LcCronSchedulerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = lc_cron_scheduler_dispose;

    /**
     * LcCronScheduler::job-triggered:
     * @scheduler: the scheduler that emitted the signal
     * @job: the #LcCronJob that fired
     *
     * Emitted each time a cron job's timer fires.
     */
    signals[SIGNAL_JOB_TRIGGERED] = g_signal_new(
        "job-triggered",
        G_TYPE_FROM_CLASS(klass),
        G_SIGNAL_RUN_LAST,
        0,                          /* class_offset */
        NULL, NULL,                 /* accumulator, accu_data */
        NULL,                       /* c_marshaller (use generic) */
        G_TYPE_NONE,                /* return type */
        1,                          /* n_params */
        LC_TYPE_CRON_JOB            /* param type: boxed LcCronJob */
    );
}

static void
lc_cron_scheduler_init(LcCronScheduler *self)
{
    self->jobs = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_cron_job_free
    );
    self->timer_ids = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, NULL
    );
    self->running = FALSE;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/**
 * lc_cron_scheduler_new:
 *
 * Creates a new cron scheduler in the stopped state.
 *
 * Returns: (transfer full): a new #LcCronScheduler
 */
LcCronScheduler *
lc_cron_scheduler_new(void)
{
    return (LcCronScheduler *)g_object_new(LC_TYPE_CRON_SCHEDULER, NULL);
}

/**
 * lc_cron_scheduler_add_job:
 * @self: an #LcCronScheduler
 * @job: (transfer none): the #LcCronJob to add
 *
 * Registers a cron job with the scheduler. A copy of @job is stored.
 * If the scheduler is already running and the job is enabled, a
 * timer is started immediately.
 */
void
lc_cron_scheduler_add_job(
    LcCronScheduler *self,
    LcCronJob       *job
){
    LcCronJob *copy;

    g_return_if_fail(LC_IS_CRON_SCHEDULER(self));
    g_return_if_fail(job != NULL);

    copy = lc_cron_job_copy(job);
    g_ptr_array_add(self->jobs, copy);

    g_info("Cron job added: '%s' (every %us, %s)%s",
           lc_cron_job_get_name(copy),
           lc_cron_job_get_interval_seconds(copy),
           lc_cron_job_get_payload_kind(copy) == LC_CRON_PAYLOAD_AI_PROMPT
               ? "ai_prompt" : "shell_command",
           lc_cron_job_get_enabled(copy) ? "" : " [disabled]");

    if (self->running && lc_cron_job_get_enabled(copy))
        start_timer_for_job(self, copy);
}

/**
 * lc_cron_scheduler_remove_job:
 * @self: an #LcCronScheduler
 * @name: the name of the job to remove
 *
 * Removes the named job. Cancels its timer if one is active.
 */
void
lc_cron_scheduler_remove_job(
    LcCronScheduler *self,
    const gchar     *name
){
    guint i;

    g_return_if_fail(LC_IS_CRON_SCHEDULER(self));
    g_return_if_fail(name != NULL);

    /* cancel timer first */
    stop_timer_for_job(self, name);

    /* remove from the jobs array */
    for (i = 0; i < self->jobs->len; i++) {
        LcCronJob *job = (LcCronJob *)g_ptr_array_index(self->jobs, i);
        if (g_str_equal(lc_cron_job_get_name(job), name)) {
            g_ptr_array_remove_index(self->jobs, i);
            g_info("Cron job removed: '%s'", name);
            break;
        }
    }
}

/**
 * lc_cron_scheduler_start:
 * @self: an #LcCronScheduler
 *
 * Starts the scheduler, creating timers for all registered enabled
 * jobs. Has no effect if already running.
 */
void
lc_cron_scheduler_start(LcCronScheduler *self)
{
    guint i;

    g_return_if_fail(LC_IS_CRON_SCHEDULER(self));

    if (self->running)
        return;

    self->running = TRUE;

    for (i = 0; i < self->jobs->len; i++) {
        LcCronJob *job = (LcCronJob *)g_ptr_array_index(self->jobs, i);
        if (lc_cron_job_get_enabled(job))
            start_timer_for_job(self, job);
    }

    g_info("Cron scheduler started (%u job(s) registered)", self->jobs->len);
}

/**
 * lc_cron_scheduler_stop:
 * @self: an #LcCronScheduler
 *
 * Stops the scheduler, cancelling all active timers. Registered
 * jobs are retained for a subsequent start().
 */
void
lc_cron_scheduler_stop(LcCronScheduler *self)
{
    GHashTableIter  iter;
    gpointer        key;
    gpointer        val;

    g_return_if_fail(LC_IS_CRON_SCHEDULER(self));

    if (!self->running)
        return;

    self->running = FALSE;

    /* cancel every active timer */
    g_hash_table_iter_init(&iter, self->timer_ids);
    while (g_hash_table_iter_next(&iter, &key, &val)) {
        guint source_id = GPOINTER_TO_UINT(val);
        g_source_remove(source_id);
    }
    g_hash_table_remove_all(self->timer_ids);

    g_info("Cron scheduler stopped");
}

/**
 * lc_cron_scheduler_list_jobs:
 * @self: an #LcCronScheduler
 *
 * Returns a list of all registered cron jobs.
 *
 * Returns: (transfer container) (element-type LcCronJob): a #GList
 *   of #LcCronJob. Free the list with g_list_free(); elements are
 *   owned by the scheduler.
 */
GList *
lc_cron_scheduler_list_jobs(LcCronScheduler *self)
{
    GList *list;
    guint  i;

    g_return_val_if_fail(LC_IS_CRON_SCHEDULER(self), NULL);

    list = NULL;
    for (i = 0; i < self->jobs->len; i++) {
        LcCronJob *job = (LcCronJob *)g_ptr_array_index(self->jobs, i);
        list = g_list_prepend(list, job);
    }

    return g_list_reverse(list);
}
