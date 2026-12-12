/*
 * lc-audit-log.c - Audit log for tracking all significant events
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "audit/lc-audit-log-private.h"

#include <string.h>
#include <time.h>

/* ------------------------------------------------------------------ */
/* The insert worker (VENTURE #397)                                    */
/* ------------------------------------------------------------------ */

/*
 * lc_audit_log_record() is called from about twenty places on the main
 * loop -- every message in and out, session create and drop, cron runs,
 * API requests -- and it used to do the database INSERT right there, so
 * every audited event was a blocking write (and, depending on the journal
 * mode, an fsync) on the loop.  Now the caller copies the event into an
 * entry and returns; one thread per log takes entries off a queue and
 * inserts them in the order they were recorded.
 *
 * The worker state is its own refcounted box, not the GObject: a dispose
 * that gives up waiting for a slow database detaches the thread, which
 * then still owns the queue, the database reference and the counters
 * while it drains.  The thread never touches the LcAuditLog.
 */
typedef struct {
    gchar    *action;
    gchar    *channel;
    gchar    *room;
    gchar    *sender;
    gchar    *session_key;
    gchar    *detail;
    gboolean  stop;     /* the last entry: the thread exits after it */
} AuditEntry;

typedef struct {
    GAsyncQueue *queue;     /* (element-type AuditEntry) */
    LcDatabase  *database;  /* owned: the thread may outlive the log */
    GThread     *thread;    /* (nullable) started at the first record */
    GMutex       mu;
    GCond        cond;
    guint64      queued;    /* entries pushed, under mu */
    guint64      written;   /* entries taken and finished, under mu */
} AuditWorker;

#define AUDIT_DISPOSE_BOUND_MS (10 * 1000)
#define AUDIT_QUERY_BOUND_MS   (10 * 1000)

/* Test seam: how long the worker sleeps before each insert. */
static gint audit_insert_delay_ms;

struct _LcAuditLog {
    GObject      parent_instance;
    LcDatabase  *database;      /* borrowed, not owned */
    GPtrArray   *hooks;         /* (element-type LcAuditHook) borrowed refs */
    AuditWorker *worker;        /* (nullable) owned rc box, made on first use */
};

G_DEFINE_FINAL_TYPE(LcAuditLog, lc_audit_log, G_TYPE_OBJECT)

static void
audit_entry_free(AuditEntry *entry)
{
    if (entry == NULL)
        return;

    g_free(entry->action);
    g_free(entry->channel);
    g_free(entry->room);
    g_free(entry->sender);
    g_free(entry->session_key);
    g_free(entry->detail);
    g_free(entry);
}

static void
audit_worker_clear(gpointer data)
{
    AuditWorker *worker = data;
    AuditEntry  *left;

    /* Only reached once the thread has exited: nothing else pops. */
    while ((left = g_async_queue_try_pop(worker->queue)) != NULL)
        audit_entry_free(left);

    g_async_queue_unref(worker->queue);
    g_clear_object(&worker->database);
    g_mutex_clear(&worker->mu);
    g_cond_clear(&worker->cond);
}

static void
audit_worker_release(AuditWorker *worker)
{
    g_atomic_rc_box_release_full(worker, audit_worker_clear);
}

/*
 * The worker thread.  Inserts each entry in queue order and counts it as
 * written whether or not the insert succeeded, so a flush waits for the
 * attempt, not for success.  A database closed under it (the app closes
 * its database at shutdown) drops what is left, as recording into a
 * closed database always did.
 */
static gpointer
audit_worker_main(gpointer data)
{
    AuditWorker *worker = data;

    for (;;) {
        AuditEntry *entry;
        gboolean    stop;

        entry = g_async_queue_pop(worker->queue);
        stop = entry->stop;

        if (!stop) {
            GError *error = NULL;
            gint    delay;

            delay = g_atomic_int_get(&audit_insert_delay_ms);
            if (delay > 0)
                g_usleep((gulong)delay * 1000);

            if (lc_database_is_open(worker->database) &&
                !lc_database_add_audit_entry(worker->database,
                                             entry->action, entry->channel,
                                             entry->room, entry->sender,
                                             entry->session_key,
                                             entry->detail, &error))
            {
                g_warning("Audit log record failed: %s",
                          error ? error->message : "unknown error");
                g_clear_error(&error);
            }
        }

        audit_entry_free(entry);

        g_mutex_lock(&worker->mu);
        worker->written++;
        g_cond_broadcast(&worker->cond);
        g_mutex_unlock(&worker->mu);

        if (stop)
            break;
    }

    /* The thread's own reference, taken when it was started. */
    audit_worker_release(worker);
    return NULL;
}

/* Queues @entry (transfer full), starting the thread on first use. */
static void
audit_worker_push(AuditWorker *worker, AuditEntry *entry)
{
    g_mutex_lock(&worker->mu);
    if (worker->thread == NULL)
        worker->thread = g_thread_new("lc-audit-log", audit_worker_main,
                                      g_atomic_rc_box_acquire(worker));
    worker->queued++;
    g_async_queue_push(worker->queue, entry);
    g_mutex_unlock(&worker->mu);
}

/*
 * Waits until every entry queued before the call has been taken and
 * finished, or @timeout_ms has passed.  @still (nullable) gets how many
 * were left on timeout.
 */
static gboolean
audit_worker_wait(AuditWorker *worker, guint timeout_ms, guint64 *still)
{
    gint64   end;
    guint64  target;
    gboolean done = TRUE;

    end = g_get_monotonic_time() + (gint64)timeout_ms * G_TIME_SPAN_MILLISECOND;

    g_mutex_lock(&worker->mu);
    target = worker->queued;
    while (worker->written < target) {
        if (!g_cond_wait_until(&worker->cond, &worker->mu, end)) {
            done = worker->written >= target;
            break;
        }
    }
    if (!done && still != NULL)
        *still = target - worker->written;
    g_mutex_unlock(&worker->mu);

    return done;
}

/* ------------------------------------------------------------------ */
/* GObject lifecycle                                                   */
/* ------------------------------------------------------------------ */

/*
 * Entries still queued are written before the log goes, bounded: a
 * database that never answers must not hang the process on its way
 * out.  Past the bound the thread is detached with a stop entry behind
 * the rest, keeps its own references, and finishes on its own.
 */
static void
lc_audit_log_dispose(GObject *object)
{
    LcAuditLog  *self = LC_AUDIT_LOG(object);
    AuditWorker *worker = g_steal_pointer(&self->worker);

    if (worker != NULL) {
        GThread *thread;
        guint64  left = 0;
        gboolean drained;

        drained = audit_worker_wait(worker, AUDIT_DISPOSE_BOUND_MS, &left);

        g_mutex_lock(&worker->mu);
        thread = g_steal_pointer(&worker->thread);
        if (thread != NULL) {
            AuditEntry *stop = g_new0(AuditEntry, 1);

            stop->stop = TRUE;
            worker->queued++;
            g_async_queue_push(worker->queue, stop);
        }
        g_mutex_unlock(&worker->mu);

        if (thread != NULL) {
            if (drained) {
                g_thread_join(thread);
            } else {
                g_warning("Audit log: %" G_GUINT64_FORMAT " entr%s still "
                          "being written after %d ms; leaving them to "
                          "the worker", left, left == 1 ? "y" : "ies",
                          AUDIT_DISPOSE_BOUND_MS);
                g_thread_unref(thread);
            }
        }

        audit_worker_release(worker);
    }

    /* database and hooks are borrowed -- do not unref */
    self->database = NULL;
    g_clear_pointer(&self->hooks, g_ptr_array_unref);

    G_OBJECT_CLASS(lc_audit_log_parent_class)->dispose(object);
}

static void
lc_audit_log_class_init(LcAuditLogClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->dispose = lc_audit_log_dispose;
}

static void
lc_audit_log_init(LcAuditLog *self)
{
    self->database = NULL;
    self->hooks    = g_ptr_array_new();
    self->worker   = NULL;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

LcAuditLog *
lc_audit_log_new(LcDatabase *db)
{
    LcAuditLog  *self;
    AuditWorker *worker;

    g_return_val_if_fail(LC_IS_DATABASE(db), NULL);

    self = g_object_new(LC_TYPE_AUDIT_LOG, NULL);
    self->database = db;

    worker = g_atomic_rc_box_new0(AuditWorker);
    worker->queue = g_async_queue_new();
    worker->database = g_object_ref(db);
    g_mutex_init(&worker->mu);
    g_cond_init(&worker->cond);
    self->worker = worker;

    return self;
}

void
lc_audit_log_add_hook(LcAuditLog *self, LcAuditHook *hook)
{
    g_return_if_fail(LC_IS_AUDIT_LOG(self));
    g_return_if_fail(LC_IS_AUDIT_HOOK(hook));

    g_ptr_array_add(self->hooks, hook);
}

void
lc_audit_log_record(
    LcAuditLog  *self,
    const gchar *action,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *session_key,
    const gchar *detail
)
{
    AuditEntry *entry;
    guint       i;

    g_return_if_fail(LC_IS_AUDIT_LOG(self));
    g_return_if_fail(action != NULL);

    /* Notify all registered hooks before persisting, on this thread */
    for (i = 0; i < self->hooks->len; i++) {
        lc_audit_hook_on_audit_event(
            LC_AUDIT_HOOK(g_ptr_array_index(self->hooks, i)),
            action, channel, room, sender, session_key, detail);
    }

    if (self->worker == NULL)
        return;

    /* Copied: the caller's strings are gone by the time it is written. */
    entry = g_new0(AuditEntry, 1);
    entry->action      = g_strdup(action);
    entry->channel     = g_strdup(channel);
    entry->room        = g_strdup(room);
    entry->sender      = g_strdup(sender);
    entry->session_key = g_strdup(session_key);
    entry->detail      = g_strdup(detail);
    audit_worker_push(self->worker, entry);
}

gboolean
lc_audit_log_flush(LcAuditLog *self, guint timeout_ms)
{
    g_return_val_if_fail(LC_IS_AUDIT_LOG(self), FALSE);

    if (self->worker == NULL)
        return TRUE;

    return audit_worker_wait(self->worker, timeout_ms, NULL);
}

void
lc_audit_log_test_set_insert_delay_ms(guint delay_ms)
{
    g_atomic_int_set(&audit_insert_delay_ms, (gint)delay_ms);
}

/**
 * format_timestamp:
 * @ts: Unix timestamp
 *
 * Formats a Unix timestamp as ISO 8601 (UTC).
 *
 * Returns: (transfer full): formatted string. Free with g_free().
 */
static gchar *
format_timestamp(gint64 ts)
{
    GDateTime *dt;
    gchar     *result;

    if (ts <= 0)
        return g_strdup("(unknown)");

    dt = g_date_time_new_from_unix_utc(ts);
    if (dt == NULL)
        return g_strdup("(invalid)");

    result = g_date_time_format(dt, "%Y-%m-%d %H:%M:%S UTC");
    g_date_time_unref(dt);

    return result;
}

gchar *
lc_audit_log_query_formatted(
    LcAuditLog  *self,
    const gchar *action,
    const gchar *channel,
    const gchar *sender,
    gint64       since,
    gint         limit,
    gboolean     show_messages,
    gboolean     show_responses
)
{
    GPtrArray *entries;
    GError    *error = NULL;
    GString   *out;
    guint      i;

    g_return_val_if_fail(LC_IS_AUDIT_LOG(self), g_strdup("(no audit log)\n"));

    if (self->database == NULL ||
        !lc_database_is_open(self->database))
    {
        return g_strdup("Audit log: no database available.\n");
    }

    if (limit <= 0)
        limit = 50;

    /*
     * Read what was recorded before the call: entries are written by the
     * worker, and a query that overtook them would leave out the newest.
     * This is already a blocking query, run from workers (the cron
     * report) or the CLI, never from a loop callback.
     */
    if (!lc_audit_log_flush(self, AUDIT_QUERY_BOUND_MS))
        g_warning("Audit log: entries still being written after %d ms; "
                  "the newest may be missing from this query",
                  AUDIT_QUERY_BOUND_MS);

    entries = lc_database_query_audit(self->database,
                                       action, channel, sender,
                                       since, limit, &error);
    if (entries == NULL) {
        g_autofree gchar *msg = NULL;

        msg = g_strdup_printf("Audit log query failed: %s\n",
                              error ? error->message : "unknown error");
        g_clear_error(&error);
        return g_steal_pointer(&msg);
    }

    out = g_string_new(NULL);

    if (entries->len == 0) {
        g_string_append(out, "Audit log: no entries found.\n");
    } else {
        g_string_append_printf(out, "Audit log (%u entries):\n\n",
                               entries->len);

        for (i = 0; i < entries->len; i++) {
            LcDbAuditEntry *entry;
            g_autofree gchar *ts_str = NULL;

            entry = (LcDbAuditEntry *)g_ptr_array_index(entries, i);
            ts_str = format_timestamp(entry->timestamp);

            g_string_append_printf(out, "  [%s] %s", ts_str, entry->action);

            if (entry->channel != NULL)
                g_string_append_printf(out, " ch=%s", entry->channel);
            if (entry->room != NULL)
                g_string_append_printf(out, " room=%s", entry->room);
            if (entry->sender != NULL)
                g_string_append_printf(out, " sender=%s", entry->sender);
            if (entry->session_key != NULL)
                g_string_append_printf(out, " session=%s", entry->session_key);

            /* Include detail body only if appropriate flags are set */
            if (entry->detail != NULL && entry->detail[0] != '\0') {
                gboolean show_detail = FALSE;

                if (g_strcmp0(entry->action, "message_received") == 0)
                    show_detail = show_messages;
                else if (g_strcmp0(entry->action, "ai_response_sent") == 0)
                    show_detail = show_responses;
                else
                    show_detail = TRUE;  /* Other actions always show detail */

                if (show_detail)
                    g_string_append_printf(out, " | %s", entry->detail);
            }

            g_string_append_c(out, '\n');
        }
    }

    g_ptr_array_unref(entries);

    return g_string_free(out, FALSE);
}

LcDatabase *
lc_audit_log_get_database(LcAuditLog *self)
{
    g_return_val_if_fail(LC_IS_AUDIT_LOG(self), NULL);
    return self->database;
}
