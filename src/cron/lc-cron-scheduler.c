/*
 * lc-cron-scheduler.c - Periodic task scheduler
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "cron/lc-cron-scheduler-private.h"
#include "util/lc-source.h"

#include <time.h>

/* ------------------------------------------------------------------ */
/* Helper struct for timer callbacks                                   */
/* ------------------------------------------------------------------ */

/**
 * CronTimerData:
 * @scheduler: weak reference to the owning scheduler
 * @job_name: name of the job this timer is for (owned copy)
 *
 * Small helper struct passed as user_data to lc_timeout_add_seconds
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
 * job has a lc_timeout_add_seconds timer that emits "job-triggered"
 * on each tick.
 */
struct _LcCronScheduler {
    GObject     parent_instance;

    GPtrArray  *jobs;           /* element-type LcCronJob (owned copies) */
    GHashTable *timer_ids;      /* gchar* job_name -> GUINT_TO_POINTER(source_id) */
    GHashTable *running_counts; /* gchar* job_name -> GUINT_TO_POINTER(count) */
    gboolean    running;
    guint       cron_timer_id;  /* minute-tick timer for schedule-mode jobs; 0 if inactive */
    gint64      last_tick_minute; /* time()/60 of the last minute evaluated, -1 none */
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
 * job_can_run:
 *
 * Checks overlap prevention: returns %TRUE if the job is allowed to
 * run given its max_concurrent setting and current running count.
 */
static gboolean
job_can_run(LcCronScheduler *self, LcCronJob *job)
{
    guint max_concurrent;
    guint running;

    max_concurrent = lc_cron_job_get_max_concurrent(job);
    if (max_concurrent == 0)
        return TRUE;

    running = GPOINTER_TO_UINT(g_hash_table_lookup(
        self->running_counts, lc_cron_job_get_name(job)));

    if (running >= max_concurrent) {
        g_info("Cron: skipping '%s' — %u/%u instances already running",
               lc_cron_job_get_name(job), running, max_concurrent);
        return FALSE;
    }

    return TRUE;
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

    if (!job_can_run(scheduler, job))
        return G_SOURCE_CONTINUE;

    g_signal_emit(scheduler, signals[SIGNAL_JOB_TRIGGERED], 0, job);
    return G_SOURCE_CONTINUE;
}

/**
 * start_timer_for_job:
 * @self: an #LcCronScheduler
 * @job: the #LcCronJob to schedule
 *
 * Creates a lc_timeout_add_seconds timer for interval-mode jobs and
 * records the source ID in the timer_ids hash table.  Schedule-mode
 * jobs are handled by the shared minute-tick timer instead.
 */
static void
start_timer_for_job(
    LcCronScheduler *self,
    LcCronJob       *job
){
    CronTimerData *data;
    guint          source_id;
    const gchar   *name;

    /* Schedule-mode jobs are fired by the shared minute-tick timer */
    if (lc_cron_job_get_schedule(job) != NULL)
        return;

    name = lc_cron_job_get_name(job);

    data = cron_timer_data_new(self, name);
    source_id = lc_timeout_add_seconds_full(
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
        lc_source_remove(source_id);
        g_hash_table_remove(self->timer_ids, name);
    }
}

/* ------------------------------------------------------------------ */
/* Cron expression matching                                            */
/* ------------------------------------------------------------------ */

/* Forward declaration: on_cron_minute_tick calls schedule_cron_minute_timer */
static void schedule_cron_minute_timer(LcCronScheduler *self);

/**
 * cron_field_matches:
 * @field: a single cron field string
 * @value: current value to test
 * @vmin: minimum valid value for this field
 * @vmax: maximum valid value for this field
 *
 * Evaluates one field of a cron expression against @value.
 * Supports: * (any), N (exact), N-M (range), *\/N and N-M/S (step),
 * and N,M,... (comma list).
 */
/*
 * One term of a cron field: a number, or one of crontab(5)'s
 * three-letter names.
 *
 * Names used to fall through to g_ascii_strtoll(), which answers 0 for
 * anything it cannot read -- so MON matched *Sunday* and JAN matched
 * nothing, while the docs promised "standard 5-field cron".  A name that
 * fires on the wrong day is worse than one that never fires, because
 * only the second gets noticed.
 *
 * 7 is Sunday as well as 0, which every crontab(5) says and the 0..6
 * bound made impossible: `0 9 * * 7` never fired at all and `1-7`
 * silently excluded the day it was written to include.  Folded here
 * rather than by widening the bound, so the value compared is always the
 * one tm_wday carries.
 *
 * Returns: %TRUE if @term was understood, with the value in @out
 */
static gboolean
cron_term_value(const gchar *term, int vmin, int vmax, int *out)
{
    static const gchar * const months[] = {
        "jan", "feb", "mar", "apr", "may", "jun",
        "jul", "aug", "sep", "oct", "nov", "dec"
    };
    static const gchar * const days[] = {
        "sun", "mon", "tue", "wed", "thu", "fri", "sat"
    };
    const gchar * const *names;
    gsize n_names;
    gsize i;

    if (term == NULL || *term == '\0')
        return FALSE;

    if (g_ascii_isdigit(*term) || *term == '-' || *term == '+') {
        gchar *end = NULL;
        gint64 parsed = g_ascii_strtoll(term, &end, 10);

        /* Trailing rubbish is a typo, not a number with a suffix. */
        if (end == term || (end != NULL && *end != '\0'))
            return FALSE;

        /*
         * Sunday twice over.  Only for the day-of-week field, which is
         * the one whose range starts at 0 and ends at 6.
         */
        if (vmin == 0 && vmax == 6 && parsed == 7)
            parsed = 0;

        if (parsed < vmin || parsed > vmax)
            return FALSE;

        *out = (int)parsed;
        return TRUE;
    }

    /* A name, and which set of names depends on the field's range. */
    if (vmin == 1 && vmax == 12) {
        names = months;
        n_names = G_N_ELEMENTS(months);
    } else if (vmin == 0 && vmax == 6) {
        names = days;
        n_names = G_N_ELEMENTS(days);
    } else {
        return FALSE;
    }

    for (i = 0; i < n_names; i++) {
        if (g_ascii_strcasecmp(term, names[i]) == 0) {
            *out = (int)i + vmin;
            return TRUE;
        }
    }

    return FALSE;
}

/*
 * Whether a field restricts anything at all.
 *
 * The day-of-month and day-of-week fields are combined with OR when
 * *both* are restricted and with AND otherwise, which is cron's oldest
 * oddity and the reason "Friday the 13th" is a cron joke.  Deciding that
 * needs this question asked of the raw text, before any matching.
 */
static gboolean
cron_field_is_restricted(const gchar *field)
{
    return field != NULL && !g_str_equal(field, "*");
}

/*
 * Whether a field is one cron_field_matches() can read.
 *
 * It walks the same four shapes -- list, step, range, term -- because
 * a validator that walks a different set is a validator that accepts
 * what the matcher then silently refuses.
 */
static gboolean
cron_field_is_understood(const gchar *field, int vmin, int vmax)
{
    const gchar *slash;
    const gchar *dash;
    int scratch;

    if (field == NULL || *field == '\0')
        return FALSE;

    if (g_str_equal(field, "*"))
        return TRUE;

    if (strchr(field, ',') != NULL) {
        g_auto(GStrv) parts = g_strsplit(field, ",", -1);
        guint i;

        for (i = 0; parts[i] != NULL; i++) {
            if (!cron_field_is_understood(parts[i], vmin, vmax))
                return FALSE;
        }

        return TRUE;
    }

    slash = strchr(field, '/');

    if (slash != NULL) {
        g_autofree gchar *base = g_strndup(field,
                                           (gsize)(slash - field));
        gchar *end = NULL;

        if (g_ascii_strtoll(slash + 1, &end, 10) <= 0 ||
            end == slash + 1 || *end != '\0')
            return FALSE;

        return g_str_equal(base, "*") ||
               cron_field_is_understood(base, vmin, vmax);
    }

    dash = strchr(field, '-');

    if (dash != NULL && dash != field) {
        g_autofree gchar *lo = g_strndup(field, (gsize)(dash - field));

        return cron_term_value(lo, vmin, vmax, &scratch) &&
               cron_term_value(dash + 1, vmin, vmax, &scratch);
    }

    return cron_term_value(field, vmin, vmax, &scratch);
}

/*
 * cron_range_bounds:
 *
 * The two ends of a range, with @hi never below @lo: a range that wraps --
 * FRI-MON, 22-2 -- is allowed by crontab(5), and ends past @vmax by as much
 * as it goes round.  A weekday range that ends on 7 ends on the Sunday after
 * its start, not on the one before it: 0-7 is the whole week.
 *
 * The one reading of a range, with a step and without: they were two, and
 * only the one without a step could wrap, so "1-7/2" passed
 * lc_cron_expression_check() and never ran.
 */
static gboolean
cron_range_bounds(
    const gchar *lo_text,
    const gchar *hi_text,
    int          vmin,
    int          vmax,
    int         *lo,
    int         *hi
){
    if (!cron_term_value(lo_text, vmin, vmax, lo) ||
        !cron_term_value(hi_text, vmin, vmax, hi))
        return FALSE;

    if (*hi < *lo ||
        (vmin == 0 && vmax == 6 && *hi == 0 && g_ascii_isdigit(*hi_text) &&
         g_ascii_strtoll(hi_text, NULL, 10) == 7 &&
         g_ascii_strtoll(lo_text, NULL, 10) != 7))
        *hi += vmax - vmin + 1;
    return TRUE;
}

static gboolean
cron_field_matches(const gchar *field, int value, int vmin, int vmax)
{
    const gchar *slash;
    const gchar *dash;
    gchar      **parts;
    guint        i;
    gboolean     match;

    if (field == NULL || g_str_equal(field, "*"))
        return TRUE;

    /* Comma-separated list: "1,3,5" */
    if (strchr(field, ',') != NULL) {
        parts = g_strsplit(field, ",", -1);
        match = FALSE;
        for (i = 0; parts[i] != NULL && !match; i++)
            match = cron_field_matches(parts[i], value, vmin, vmax);
        g_strfreev(parts);
        return match;
    }

    /* Step: star/N or M-N/S or M/S */
    slash = strchr(field, '/');
    if (slash != NULL) {
        int    step  = (int)g_ascii_strtoll(slash + 1, NULL, 10);
        gchar *base  = g_strndup(field, (gsize)(slash - field));
        int    start, end, v;

        if (step <= 0) {
            g_free(base);
            return FALSE;
        }

        dash = strchr(base, '-');
        if (g_str_equal(base, "*")) {
            start = vmin;
            end   = vmax;
        } else if (dash != NULL) {
            g_autofree gchar *lo_text = g_strndup(base,
                                                  (gsize)(dash - base));

            if (!cron_range_bounds(lo_text, dash + 1, vmin, vmax,
                                   &start, &end)) {
                g_free(base);
                return FALSE;
            }
        } else {
            if (!cron_term_value(base, vmin, vmax, &start)) {
                g_free(base);
                return FALSE;
            }

            end = vmax;
        }
        g_free(base);

        match = FALSE;
        for (v = start; v <= end && !match; v += step)
            if (vmin + (v - vmin) % (vmax - vmin + 1) == value)
                match = TRUE;
        return match;
    }

    /* Range: "M-N", where M and N may be names */
    dash = strchr(field, '-');
    if (dash != NULL && dash != field) {
        g_autofree gchar *lo_text = g_strndup(field,
                                              (gsize)(dash - field));
        int lo;
        int hi;

        if (!cron_range_bounds(lo_text, dash + 1, vmin, vmax, &lo, &hi))
            return FALSE;

        /* A value below the start may still be past the wrap. */
        return (value >= lo && value <= hi) ||
               value + (vmax - vmin + 1) <= hi;
    }

    /* A plain term: a number, or a name */
    {
        int wanted;

        if (!cron_term_value(field, vmin, vmax, &wanted))
            return FALSE;

        return wanted == value;
    }
}

/*
 * lc_cron_expression_check:
 * @schedule: a 5-field cron expression
 * @error: (out) (optional): return location for a #GError
 *
 * Whether @schedule is one this scheduler can actually match.
 *
 * Separate from lc_cron_expression_matches() because that one runs once
 * a minute for the life of the process: a warning there is a log line a
 * minute for as long as the typo lives, so the matcher stays silent and
 * refuses, and this is what says so -- once, when the job is added.
 *
 * Refusing rather than falling through matters more than it sounds.  An
 * unreadable field used to become 0 via g_ascii_strtoll(), so `MON`
 * selected Sunday and `JAN` selected nothing: a typo chose a different
 * working behaviour that no message could describe.
 *
 * Returns: %TRUE if every field is understood
 */
gboolean
lc_cron_expression_check(const gchar *schedule, GError **error)
{
    static const struct {
        const gchar *name;
        int          vmin;
        int          vmax;
    } spec[] = {
        { "minute",       0, 59 },
        { "hour",         0, 23 },
        { "day-of-month", 1, 31 },
        { "month",        1, 12 },
        { "day-of-week",  0,  6 }
    };
    g_auto(GStrv) fields = NULL;
    gsize i;

    if (schedule == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CRON_SCHEDULE,
                            "no schedule");
        return FALSE;
    }

    fields = g_strsplit(schedule, " ", -1);

    if (g_strv_length(fields) != 5) {
        g_set_error(error, LC_ERROR, LC_ERROR_CRON_SCHEDULE,
                    "'%s' has %u fields; a cron expression has 5 "
                    "(MIN HOUR DOM MON DOW)",
                    schedule, g_strv_length(fields));
        return FALSE;
    }

    for (i = 0; i < G_N_ELEMENTS(spec); i++) {
        if (!cron_field_is_understood(fields[i], spec[i].vmin,
                                      spec[i].vmax)) {
            g_set_error(error, LC_ERROR, LC_ERROR_CRON_SCHEDULE,
                        "'%s' is not a %s field, in '%s'",
                        fields[i], spec[i].name, schedule);
            return FALSE;
        }
    }

    return TRUE;
}

/**
 * cron_expression_matches:
 * @schedule: 5-field cron string "MIN HOUR DOM MON DOW"
 * @tm: broken-down local time to test against
 *
 * Returns %TRUE if all five fields of @schedule match @tm.
 * DOW: 0 = Sunday … 6 = Saturday (matching system cron convention).
 */
static gboolean
cron_expression_matches(const gchar *schedule, const struct tm *tm)
{
    gchar    **fields;
    gboolean   match;

    fields = g_strsplit(schedule, " ", -1);
    if (g_strv_length(fields) != 5) {
        g_warning("Cron: invalid schedule expression '%s' (need 5 fields)",
                  schedule);
        g_strfreev(fields);
        return FALSE;
    }

    match = cron_field_matches(fields[0], tm->tm_min,     0, 59) &&
            cron_field_matches(fields[1], tm->tm_hour,    0, 23) &&
            cron_field_matches(fields[3], tm->tm_mon + 1, 1, 12);

    if (match) {
        gboolean dom_restricted = cron_field_is_restricted(fields[2]);
        gboolean dow_restricted = cron_field_is_restricted(fields[4]);
        gboolean dom = cron_field_matches(fields[2], tm->tm_mday, 1, 31);
        gboolean dow = cron_field_matches(fields[4], tm->tm_wday, 0, 6);

        /*
         * Cron's oldest oddity, and it is an OR only sometimes.
         *
         * When BOTH day fields are restricted the match is
         * day-of-month OR day-of-week -- so `0 0 13 * 5` is the
         * thirteenth *and* every Friday, which is where the Friday the
         * 13th joke comes from.  With one of them at `*` the other
         * decides, which is the AND every ordinary expression relies on:
         * reading it as an unconditional OR would make `0 0 1 * *` fire
         * every day.
         *
         * This was an unconditional AND, so a schedule naming both fired
         * on the intersection -- once or twice a year for the example
         * above instead of roughly sixty times, and never on the days it
         * was written for.
         */
        if (dom_restricted && dow_restricted)
            match = dom || dow;
        else
            match = dom && dow;
    }

    g_strfreev(fields);
    return match;
}

/*
 * lc_cron_expression_matches:
 *
 * Public wrapper around cron_expression_matches() for use outside the
 * scheduler (e.g. heartbeat timer in lc-app).
 */
gboolean
lc_cron_expression_matches(const gchar     *schedule,
                           const struct tm *when)
{
    return cron_expression_matches(schedule, when);
}

/**
 * has_schedule_jobs:
 *
 * Returns %TRUE if at least one enabled schedule-mode job is registered.
 */
static gboolean
has_schedule_jobs(LcCronScheduler *self)
{
    guint i;

    for (i = 0; i < self->jobs->len; i++) {
        LcCronJob *job = (LcCronJob *)g_ptr_array_index(self->jobs, i);
        if (lc_cron_job_get_schedule(job) != NULL &&
            lc_cron_job_get_enabled(job))
            return TRUE;
    }
    return FALSE;
}

/*
 * cron_tick_at:
 *
 * Evaluates every schedule-mode job for the minute @now falls in -- at
 * most once per minute (VENTURE #830).  The tick re-arms itself for the
 * next minute boundary with a whole-second timer, and a second-granular
 * timer may fire anywhere in its second: a tick that ran at 10:00:00.2
 * and re-armed for 60 s could fire again at 10:00:59.8, still 10:00, and
 * every job scheduled for 10:00 ran twice.
 */
static void
cron_tick_at(
    LcCronScheduler *self,
    time_t           now
){
    struct tm tm_now;
    gint64    minute = (gint64)now / 60;
    guint     i;

    if (minute == self->last_tick_minute) {
        g_debug("Cron minute tick again in the same minute; skipped");
        return;
    }
    self->last_tick_minute = minute;

    localtime_r(&now, &tm_now);

    for (i = 0; i < self->jobs->len; i++) {
        LcCronJob   *job      = (LcCronJob *)g_ptr_array_index(self->jobs, i);
        const gchar *schedule = lc_cron_job_get_schedule(job);

        if (schedule == NULL || !lc_cron_job_get_enabled(job))
            continue;

        if (cron_expression_matches(schedule, &tm_now)) {
            if (!job_can_run(self, job))
                continue;

            g_debug("Cron schedule '%s' matched at %02d:%02d — firing",
                    lc_cron_job_get_name(job),
                    tm_now.tm_hour, tm_now.tm_min);
            g_signal_emit(self, signals[SIGNAL_JOB_TRIGGERED], 0, job);
        }
    }
}

/**
 * on_cron_minute_tick:
 *
 * Fired once per minute (aligned to minute boundaries). Checks every
 * schedule-mode job against the current local time and emits
 * "job-triggered" for those that match.
 */
static gboolean
on_cron_minute_tick(gpointer user_data)
{
    LcCronScheduler *self = LC_CRON_SCHEDULER(user_data);

    self->cron_timer_id = 0; /* one-shot: we reschedule ourselves below */

    if (!self->running)
        return G_SOURCE_REMOVE;

    cron_tick_at(self, time(NULL));

    /* Reschedule for the next minute boundary */
    schedule_cron_minute_timer(self);
    return G_SOURCE_REMOVE;
}

/*
 * lc_cron_scheduler_test_tick_at:
 *
 * See lc-cron-scheduler-private.h.
 */
void
lc_cron_scheduler_test_tick_at(
    LcCronScheduler *self,
    gint64           unix_seconds
){
    g_return_if_fail(LC_IS_CRON_SCHEDULER(self));
    cron_tick_at(self, (time_t)unix_seconds);
}

/**
 * schedule_cron_minute_timer:
 *
 * Installs a one-shot timeout that fires at the top of the next
 * calendar minute, then calls on_cron_minute_tick which reschedules
 * itself. This keeps the tick aligned to minute boundaries regardless
 * of when the scheduler was started.
 */
static void
schedule_cron_minute_timer(LcCronScheduler *self)
{
    time_t    now;
    struct tm tm_now;
    guint     delay;

    now = time(NULL);
    localtime_r(&now, &tm_now);

    /* Seconds until the top of the next minute (at least 1) */
    delay = (guint)(60 - tm_now.tm_sec);
    if (delay == 0)
        delay = 60;

    self->cron_timer_id = lc_timeout_add_seconds(
        delay,
        on_cron_minute_tick,
        self
    );

    g_debug("Cron minute-tick timer armed (%us until next minute)", delay);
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
    g_clear_pointer(&self->running_counts, g_hash_table_unref);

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
    self->running_counts = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, NULL
    );
    self->running       = FALSE;
    self->cron_timer_id = 0;
    self->last_tick_minute = -1;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/*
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

/*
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

    /*
     * Checked once here rather than once a minute in the matcher.  A
     * schedule this cannot read never fires, and used to do so in
     * silence -- which for a nightly backup is a fact nobody learns for
     * a week.
     */
    if (lc_cron_job_get_schedule(copy) != NULL) {
        g_autoptr(GError) invalid = NULL;

        if (!lc_cron_expression_check(lc_cron_job_get_schedule(copy),
                                      &invalid))
            g_warning("Cron: job '%s' will never run: %s",
                      lc_cron_job_get_name(copy), invalid->message);
    }

    g_ptr_array_add(self->jobs, copy);

    if (lc_cron_job_get_schedule(copy) != NULL) {
        g_info("Cron job added: '%s' (schedule='%s', %s)%s",
               lc_cron_job_get_name(copy),
               lc_cron_job_get_schedule(copy),
               lc_cron_job_get_payload_kind(copy) == LC_CRON_PAYLOAD_AI_PROMPT
                   ? "ai_prompt" : "shell_command",
               lc_cron_job_get_enabled(copy) ? "" : " [disabled]");
    } else {
        g_info("Cron job added: '%s' (every %us, %s)%s",
               lc_cron_job_get_name(copy),
               lc_cron_job_get_interval_seconds(copy),
               lc_cron_job_get_payload_kind(copy) == LC_CRON_PAYLOAD_AI_PROMPT
                   ? "ai_prompt" : "shell_command",
               lc_cron_job_get_enabled(copy) ? "" : " [disabled]");
    }

    if (self->running && lc_cron_job_get_enabled(copy)) {
        start_timer_for_job(self, copy);
        /* If this is the first schedule-mode job, arm the minute-tick timer */
        if (lc_cron_job_get_schedule(copy) != NULL &&
            self->cron_timer_id == 0)
            schedule_cron_minute_timer(self);
    }
}

/*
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
            /* Before the job goes: @name may be the job's own string. */
            g_info("Cron job removed: '%s'", name);
            g_ptr_array_remove_index(self->jobs, i);
            break;
        }
    }
}

/*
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

    /* Arm the shared minute-tick timer if any schedule-mode jobs exist */
    if (has_schedule_jobs(self))
        schedule_cron_minute_timer(self);

    g_info("Cron scheduler started (%u job(s) registered)", self->jobs->len);
}

/*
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

    /* Cancel the shared minute-tick timer for schedule-mode jobs */
    if (self->cron_timer_id != 0) {
        lc_source_remove(self->cron_timer_id);
        self->cron_timer_id = 0;
    }

    /* Cancel every per-job interval timer */
    g_hash_table_iter_init(&iter, self->timer_ids);
    while (g_hash_table_iter_next(&iter, &key, &val)) {
        guint source_id = GPOINTER_TO_UINT(val);
        lc_source_remove(source_id);
    }
    g_hash_table_remove_all(self->timer_ids);

    g_info("Cron scheduler stopped");
}

/*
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

/*
 * lc_cron_scheduler_job_started:
 * @self: an #LcCronScheduler
 * @job_name: the name of the job that started executing
 *
 * Increments the running count for the named job. Call this when
 * a job-triggered handler begins execution so that the overlap
 * prevention logic can track concurrency.
 */
void
lc_cron_scheduler_job_started(LcCronScheduler *self,
                              const gchar     *job_name)
{
    guint count;

    g_return_if_fail(LC_IS_CRON_SCHEDULER(self));
    g_return_if_fail(job_name != NULL);

    count = GPOINTER_TO_UINT(g_hash_table_lookup(
        self->running_counts, job_name));
    g_hash_table_insert(self->running_counts,
                        g_strdup(job_name),
                        GUINT_TO_POINTER(count + 1));

    g_debug("Cron: '%s' started (running=%u)", job_name, count + 1);
}

/*
 * lc_cron_scheduler_job_finished:
 * @self: an #LcCronScheduler
 * @job_name: the name of the job that finished executing
 *
 * Decrements the running count for the named job. Call this when
 * a job-triggered handler completes so the overlap prevention
 * logic knows a slot has freed up.
 */
void
lc_cron_scheduler_job_finished(LcCronScheduler *self,
                               const gchar     *job_name)
{
    guint count;

    g_return_if_fail(LC_IS_CRON_SCHEDULER(self));
    g_return_if_fail(job_name != NULL);

    count = GPOINTER_TO_UINT(g_hash_table_lookup(
        self->running_counts, job_name));

    if (count <= 1) {
        g_hash_table_remove(self->running_counts, job_name);
        g_debug("Cron: '%s' finished (running=0)", job_name);
    } else {
        g_hash_table_insert(self->running_counts,
                            g_strdup(job_name),
                            GUINT_TO_POINTER(count - 1));
        g_debug("Cron: '%s' finished (running=%u)", job_name, count - 1);
    }
}

/*
 * lc_cron_scheduler_get_running_count:
 * @self: an #LcCronScheduler
 * @job_name: the name of the job
 *
 * Returns the number of currently running instances of the named job.
 *
 * Returns: the running count
 */
guint
lc_cron_scheduler_get_running_count(LcCronScheduler *self,
                                    const gchar     *job_name)
{
    g_return_val_if_fail(LC_IS_CRON_SCHEDULER(self), 0);
    g_return_val_if_fail(job_name != NULL, 0);

    return GPOINTER_TO_UINT(g_hash_table_lookup(
        self->running_counts, job_name));
}
