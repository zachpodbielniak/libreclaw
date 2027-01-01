/*
 * lc-session-manager.c - Session lifecycle manager
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "util/lc-guarded-file.h"
#include "util/lc-source.h"
#include "session/lc-session-manager-private.h"
#include "session/lc-session-private.h"
#include <yaml-glib.h>
#include <glib/gstdio.h>
#include <stdlib.h>

#define SESSION_PERSIST_FILENAME "sessions.yaml"

/*
 * Newest sessions.yaml rewrite.  mu is held across the check and the
 * write, and nowhere else.  It is not held across database I/O.
 */
typedef struct {
    GMutex mu;
    gint64 committed;
} LcFileGate;

/* ========================================================================= */
/* LcSessionManager private structure                                        */
/* ========================================================================= */

/**
 * LcArchivedSession:
 *
 * A closed session preserved in the archive so it can be resumed
 * via !switch_session.
 */
typedef struct {
    gchar  *key;
    gchar  *ai_session_id;
    gchar  *prompt_preview;
    gint64  created_at;
    gint64  closed_at;
    gchar   *ai_logins;       /* nullable, LcDbSession.ai_logins */
} LcArchivedSession;

static LcArchivedSession *
lc_archived_session_new(
    const gchar *key,
    const gchar *ai_session_id,
    const gchar *prompt_preview,
    gint64       created_at,
    gint64       closed_at,
    const gchar *ai_logins
){
    LcArchivedSession *a;

    a = g_slice_new0(LcArchivedSession);
    a->key            = g_strdup(key);
    a->ai_session_id  = g_strdup(ai_session_id);
    a->prompt_preview = g_strdup(prompt_preview);
    a->created_at     = created_at;
    a->closed_at      = closed_at;
    a->ai_logins      = g_strdup(ai_logins);

    return a;
}

static void
lc_archived_session_free(LcArchivedSession *a)
{
    if (a == NULL)
        return;

    g_free(a->key);
    g_free(a->ai_session_id);
    g_free(a->prompt_preview);
    g_free(a->ai_logins);
    g_slice_free(LcArchivedSession, a);
}

struct _LcSessionManager
{
    GObject      parent_instance;

    GHashTable  *sessions;         /* gchar* -> LcSession* */
    GPtrArray   *session_archive;  /* array of LcArchivedSession* */
    gint         max_sessions;
    gint         timeout_minutes;
    gchar       *model;
    gchar       *system_prompt;
    gchar       *workspace;
    gchar       *persist_dir;
    LcHooks     *hooks;
    GStrv        model_chain;      /* fallback model chain (deep copy) */
    LcFailover  *failover;         /* limit failover list, nullable */
    gchar       *prompt_suffix;    /* pushed to new sessions */
    gint         watchdog_timeout_s; /* pushed to new sessions; -1 = keep
                                      * the LcSession default */
    LcDatabase     *database;         /* optional SQLite backend */
    guint           reap_timer_id;
    gboolean        stopped;          /* lc_session_manager_stop_turns() */

    /*
     * The session limit (Since 0.30.13).  A full table used to refuse the
     * next session, and lc-app dropped the message that wanted it.  Now
     * the least recently used session nobody is using makes room: it is
     * parked -- its conversation kept, here and in every save -- and its
     * key resumes it the next time it is asked for, exactly as a restart
     * would.  Only when every session is in use does a caller wait, and
     * waiting is a queue (waiters), answered as turns finish.
     */
    GHashTable     *parked;           /* gchar* -> LcParked* (owned) */
    GHashTable     *used;             /* gchar* -> guint64* use stamp */
    guint64         use_clock;
    GQueue         *waiters;          /* LcSessionWaiter* (owned) */
    guint           retry_source_id;
    guint           retry_late_source_id;
    gboolean        startup_loading;  /* the parked rows are not read yet */
    const gchar    *answering_key;    /* the waiter being answered, or
                                       * NULL; borrowed from it */

    /*
     * Bounds on that queue (Since 0.30.14).  max_wait_queue_depth 0
     * refuses every new waiter.  max_queue_wait_seconds 0 is no age
     * limit.  max_parked 0 keeps every parked conversation.
     */
    guint           max_wait_queue_depth;
    guint           max_queue_wait_seconds;
    guint           max_parked;
    guint64         park_clock;       /* order parked rows were added */

    /*
     * A load expired a row or the parked cap forgot one.  The file is
     * rewritten after the archive is back in memory, not from inside
     * the cap: load calls the cap before every row is restored.
     */
    gboolean        storage_dropped;

    /*
     * Persist generation.  Allocated on this thread, in call order.
     * A deactivation taken after a snapshot has a greater generation
     * than that snapshot, and the write keeps the greater one.
     * The floor is read on the store worker during the load and
     * applied here, so a restart does not hand out a generation
     * the database has already passed.
     */
    gint64          persist_generation;

    /*
     * The account-wide hold (Since 0.30.16): the last ended turn was
     * refused for a reason that is the account's, not the turn's.
     */
    LcFailoverReason held_reason;
    gint64           held_reset;
    gchar           *held_message;
    gboolean        persist_generation_loaded;
    LcFileGate      file_gate;

    /*
     * Native forks (Since 0.31.0).  fork_history bounds the per-turn
     * records each session keeps in the database (session.fork_history).
     * pending_forks holds a fork seed for a key whose session is not in
     * memory -- forked while every slot was in use, or parked before
     * its first turn made the copy -- and session_create() hands it to
     * the session when the key comes back.  Memory only.
     */
    guint           fork_history;
    GHashTable     *pending_forks;    /* gchar* -> LcForkSeed* (owned) */
};

/*
 * LcForkSeed:
 *
 * A fork not yet made: the CLI session to copy and the login it
 * belongs to.
 */
typedef struct {
    gchar *login;
    gchar *cli_session_id;
} LcForkSeed;

static LcForkSeed *
lc_fork_seed_new(gchar *login, gchar *cli_session_id)
{
    LcForkSeed *seed = g_new0(LcForkSeed, 1);

    seed->login = login;                      /* takes ownership */
    seed->cli_session_id = cli_session_id;    /* takes ownership */
    return seed;
}

static void
lc_fork_seed_free(gpointer data)
{
    LcForkSeed *seed = (LcForkSeed *)data;

    if (seed == NULL)
        return;
    g_free(seed->login);
    g_free(seed->cli_session_id);
    g_free(seed);
}

/*
 * LcParked:
 *
 * A parked conversation, and when it was last active.  It expires
 * under session.timeout_minutes exactly as it would have live.
 */
typedef struct {
    LcDbSession *row;
    gint64       last_activity;   /* wall-clock seconds */
    guint64      park_seq;        /* order added; oldest is the lowest */
} LcParked;

static LcParked *
lc_parked_new(LcDbSession *row, gint64 last_activity, guint64 park_seq)
{
    LcParked *p = g_slice_new(LcParked);

    p->row           = row;
    p->last_activity = last_activity;
    p->park_seq      = park_seq;
    return p;
}

static void
lc_parked_free(LcParked *p)
{
    if (p == NULL)
        return;

    lc_db_session_free(p->row);
    g_slice_free(LcParked, p);
}

/* @table's parked row for @key, or %NULL */
static LcDbSession *
parked_row(GHashTable *table, const gchar *key)
{
    LcParked *p = (LcParked *)g_hash_table_lookup(table, key);

    return (p != NULL) ? p->row : NULL;
}

/*
 * LcSessionWaiter:
 *
 * A caller that found every session in use, waiting for one.
 */
typedef struct {
    gchar                *session_key;
    LcSessionReadyFunc    func;
    LcSessionRefusedFunc  refused;     /* nullable */
    gpointer              user_data;
    GDestroyNotify        destroy;
    gint64                enqueued_at;  /* monotonic microseconds */
} LcSessionWaiter;

/* The one notice a refused waiter is told.  Tests compare this. */
static const gchar LC_BUSY_NOTICE[] =
    "Busy -- every session is in use. Please try again in a moment.";

static void
lc_session_waiter_free(LcSessionWaiter *w)
{
    if (w == NULL)
        return;

    if (w->destroy != NULL)
        w->destroy(w->user_data);
    g_free(w->session_key);
    g_slice_free(LcSessionWaiter, w);
}

/*
 * Lifecycle signals (Since 0.25.0).
 *
 * Sessions are created from six call sites in lc-app.c and removed from
 * three more.  Anything that must track session lifetime -- MCP config
 * provisioning, for one -- hooks these rather than each call site, so
 * adding a seventh caller cannot silently skip it.
 */
enum {
    SIGNAL_SESSION_CREATED,
    SIGNAL_SESSION_REMOVED,
    SIGNAL_HOLD_CHANGED,
    N_SM_SIGNALS
};

static guint sm_signals[N_SM_SIGNALS];

G_DEFINE_FINAL_TYPE(LcSessionManager, lc_session_manager, G_TYPE_OBJECT)

static void store_barrier_wait_shutdown(void);
static void store_enqueue_deactivate(LcDatabase *database,
                                     const gchar *key,
                                     gint64 generation);

/* ========================================================================= */
/* Reap timer callback                                                       */
/* ========================================================================= */

/*
 * Periodic callback invoked every 60 seconds to remove sessions
 * that have exceeded the inactivity timeout.
 */
static gboolean
reap_timer_cb(gpointer user_data)
{
    LcSessionManager *self = LC_SESSION_MANAGER(user_data);

    lc_session_manager_reap_expired(self);
    return G_SOURCE_CONTINUE;
}

/* ========================================================================= */
/* Dispose / finalize                                                        */
/* ========================================================================= */

static void
lc_session_manager_dispose(GObject *object)
{
    LcSessionManager *self = LC_SESSION_MANAGER(object);

    /* Remove the reap timer if it is still active */
    if (self->reap_timer_id > 0) {
        lc_source_remove(self->reap_timer_id);
        self->reap_timer_id = 0;
    }

    if (self->retry_source_id > 0) {
        lc_source_remove(self->retry_source_id);
        self->retry_source_id = 0;
    }

    if (self->retry_late_source_id > 0) {
        lc_source_remove(self->retry_late_source_id);
        self->retry_late_source_id = 0;
    }

    /* Nobody is left to answer them: their destroy notifies only */
    if (self->waiters != NULL) {
        if (!g_queue_is_empty(self->waiters))
            g_warning("Session manager going away with %u message(s) "
                      "still waiting for a session",
                      g_queue_get_length(self->waiters));
        g_queue_free_full(self->waiters,
                          (GDestroyNotify)lc_session_waiter_free);
        self->waiters = NULL;
    }

    g_clear_pointer(&self->sessions, g_hash_table_destroy);
    g_clear_pointer(&self->parked, g_hash_table_destroy);
    g_clear_pointer(&self->used, g_hash_table_destroy);
    if (self->session_archive != NULL) {
        g_ptr_array_unref(self->session_archive);
        self->session_archive = NULL;
    }

    /*
     * A deactivate job holds its own database ref and does not hold
     * this object, so it can still be queued here.  A save job holds
     * a GTask ref, so this dispose does not run until that write has
     * returned.  Waiting is shutdown only: the worker does not need
     * this thread, and a request path must not call this.
     */
    store_barrier_wait_shutdown();
    g_clear_object(&self->database);

    G_OBJECT_CLASS(lc_session_manager_parent_class)->dispose(object);
}

static void
lc_session_manager_finalize(GObject *object)
{
    LcSessionManager *self = LC_SESSION_MANAGER(object);

    g_free(self->model);
    g_free(self->system_prompt);
    g_free(self->prompt_suffix);
    g_free(self->workspace);
    g_free(self->persist_dir);
    g_mutex_clear(&self->file_gate.mu);
    lc_hooks_free(self->hooks);
    g_strfreev(self->model_chain);
    g_clear_object(&self->failover);
    g_free(self->held_message);
    g_clear_pointer(&self->pending_forks, g_hash_table_unref);

    G_OBJECT_CLASS(lc_session_manager_parent_class)->finalize(object);
}

/* ========================================================================= */
/* Class / instance init                                                     */
/* ========================================================================= */

static void
lc_session_manager_class_init(LcSessionManagerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose  = lc_session_manager_dispose;
    object_class->finalize = lc_session_manager_finalize;

    /**
     * LcSessionManager::session-created:
     * @self: the manager
     * @session_key: the new session's key
     * @session: the new #LcSession
     *
     * Also emitted when a parked session resumes.
     *
     * Since: 0.25.0
     */
    sm_signals[SIGNAL_SESSION_CREATED] = g_signal_new(
        "session-created", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 2,
        G_TYPE_STRING, LC_TYPE_SESSION);

    /**
     * LcSessionManager::session-removed:
     * @self: the manager
     * @session_key: the removed session's key
     *
     * Emitted after the session is gone, so the #LcSession itself is not
     * passed -- it may already have been finalized.
     *
     * Also emitted when a full table parks the session.  Its
     * conversation is not over then: the key's next message resumes it,
     * and #LcSessionManager::session-created is emitted again.  A
     * listener must not treat this signal as the end of a conversation.
     *
     * Since: 0.25.0
     */
    sm_signals[SIGNAL_SESSION_REMOVED] = g_signal_new(
        "session-removed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 1,
        G_TYPE_STRING);

    /**
     * LcSessionManager::hold-changed:
     * @self: the manager
     *
     * The account-wide hold began, changed its reason or reset, or
     * ended -- see lc_session_manager_get_hold().  Emitted on the main
     * thread as a turn ends, so a refusal repeated by every session
     * behind the same dead login is one emission, not one per turn.
     *
     * Since: 0.30.16
     */
    sm_signals[SIGNAL_HOLD_CHANGED] = g_signal_new(
        "hold-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
lc_session_manager_init(LcSessionManager *self)
{
    self->sessions       = NULL;
    self->max_sessions   = 0;
    self->timeout_minutes = 0;
    self->reap_timer_id  = 0;
    self->watchdog_timeout_s = -1;

    /* Ticket 36.  Overridden from config once lc-app has one. */
    self->max_wait_queue_depth   = 32;
    self->max_queue_wait_seconds = 300;
    self->max_parked             = 0;
    g_mutex_init(&self->file_gate.mu);

    /* session.fork_history's default; lc-app sets the configured one */
    self->fork_history  = LC_SESSION_FORK_HISTORY_DEFAULT;
    self->pending_forks = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, lc_fork_seed_free);
}

/* ========================================================================= */
/* Constructor                                                               */
/* ========================================================================= */

/*
 * lc_session_manager_new:
 * @max_sessions: the maximum number of concurrent sessions allowed
 * @timeout_minutes: inactivity timeout in minutes before a session expires
 * @model: the AI model identifier to pass to new sessions
 * @system_prompt: the system prompt to prime new sessions with
 * @workspace: the filesystem path used as the working directory for sessions
 *
 * Creates a new #LcSessionManager. The manager maintains a hash table
 * of active sessions keyed by session key strings. It enforces the
 * maximum session limit and starts a periodic reap timer (every 60
 * seconds) to remove expired sessions.
 *
 * Returns: (transfer full): a new #LcSessionManager
 */
LcSessionManager *
lc_session_manager_new(
    gint         max_sessions,
    gint         timeout_minutes,
    const gchar *model,
    const gchar *system_prompt,
    const gchar *workspace
){
    LcSessionManager *self;

    g_return_val_if_fail(max_sessions > 0, NULL);
    g_return_val_if_fail(timeout_minutes > 0 || timeout_minutes == -1, NULL);
    g_return_val_if_fail(model != NULL, NULL);

    self = g_object_new(LC_TYPE_SESSION_MANAGER, NULL);

    self->sessions = g_hash_table_new_full(
        g_str_hash,
        g_str_equal,
        g_free,
        g_object_unref
    );

    self->max_sessions    = max_sessions;
    self->timeout_minutes = timeout_minutes;
    self->model           = g_strdup(model);
    self->system_prompt   = g_strdup(system_prompt);
    self->workspace       = g_strdup(workspace);

    self->session_archive = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_archived_session_free);

    self->parked = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                         (GDestroyNotify)lc_parked_free);
    self->used = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                       g_free);
    self->waiters = g_queue_new();

    /* Start the periodic reap timer (every 60 seconds) */
    self->reap_timer_id = lc_timeout_add_seconds(60, reap_timer_cb, self);

    return self;
}

/* ========================================================================= */
/* Public API                                                                */
/* ========================================================================= */

/* ========================================================================= */
/* The session limit                                                         */
/* ========================================================================= */

/*
 * Stamp @session_key as just used.  The stamp is the manager's own
 * clock, advanced on every get_or_create() -- that is, every message
 * routed to a session -- so "least recently used" means least recently
 * spoken to, and two uses in the same second still have an order.
 */
static void
session_touch(LcSessionManager *self, const gchar *session_key)
{
    guint64 *stamp;

    stamp = g_new(guint64, 1);
    *stamp = ++self->use_clock;
    g_hash_table_replace(self->used, g_strdup(session_key), stamp);
}

static guint64
session_used_at(LcSessionManager *self, const gchar *session_key)
{
    guint64 *stamp;

    stamp = (guint64 *)g_hash_table_lookup(self->used, session_key);
    return (stamp != NULL) ? *stamp : 0;
}

/*
 * A session may make room only if nothing is using it: no turn running
 * or queued, and nobody but this manager holding it.  The second half
 * is not decoration.  lc-app holds the session it routed a message to
 * while the guardian judges that message, and the turn is queued only
 * after the verdict; a session evicted in that window would run its
 * turn outside the table while its key resumed a second copy of the
 * same conversation from the parked one.
 */
static gboolean
session_is_evictable(LcSession *session)
{
    if (lc_session_is_busy(session))
        return FALSE;

    return g_atomic_int_get((gint *)&G_OBJECT(session)->ref_count) == 1;
}

/*
 * Forget the oldest parked rows until the set fits session.max_parked.
 * 0 keeps every row.  Oldest is the one parked first, not the one whose
 * conversation was quietest: two parks in the same second still have
 * an order, and a restore parks in file order.
 */
/*
 * @keep stays.  Evicting to resume a parked key must not forget that
 * key on the way in: it is still in the table until session_create()
 * copies it out, and it is the oldest row.
 */
static void session_deactivate_row(LcSessionManager *self,
                                    const gchar *key);
static void session_persist_memory(LcSessionManager *self);

static void
session_cap_parked(LcSessionManager *self, const gchar *keep)
{
    if (self->max_parked == 0 || self->parked == NULL)
        return;

    while (g_hash_table_size(self->parked) > self->max_parked) {
        GHashTableIter  iter;
        gpointer        key;
        gpointer        value;
        const gchar    *oldest = NULL;
        guint64         oldest_seq = G_MAXUINT64;

        g_hash_table_iter_init(&iter, self->parked);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            LcParked *p = (LcParked *)value;

            if (keep != NULL &&
                g_strcmp0((const gchar *)key, keep) == 0)
                continue;

            if (oldest == NULL || p->park_seq < oldest_seq) {
                oldest     = (const gchar *)key;
                oldest_seq = p->park_seq;
            }
        }

        if (oldest == NULL)
            break;

        {
            g_autofree gchar *doomed = g_strdup(oldest);

            g_message("Parked-session cap (%u) reached: forgetting oldest "
                      "parked session '%s'",
                      self->max_parked, doomed);
            g_hash_table_remove(self->parked, doomed);
            session_deactivate_row(self, doomed);
            self->storage_dropped = TRUE;
        }
    }
}

/*
 * Park the conversation @session holds, so @session_key resumes it.
 * A session that never reached its backend has nothing to resume.
 */
static void
session_park(
    LcSessionManager *self,
    const gchar      *session_key,
    LcSession        *session
){
    const gchar *sid;
    gchar       *fork_login = NULL;
    gchar       *fork_sid = NULL;

    /*
     * A fork not yet made goes with the key, not the session object: the
     * key's next incarnation makes it (Since 0.31.0).  It has no id of
     * its own to park yet, so nothing else is.
     */
    if (lc_session_take_fork_seed(session, &fork_login, &fork_sid)) {
        g_hash_table_replace(self->pending_forks, g_strdup(session_key),
                             lc_fork_seed_new(fork_login, fork_sid));
        return;
    }

    sid = lc_session_get_persistent_session_id(session);
    if (sid == NULL || sid[0] == '\0')
        return;

    {
        LcDbSession *row;
        gint64       activity;

        activity = lc_session_get_last_activity(session);
        row = lc_db_session_new(session_key, sid,
                                lc_session_get_sender(session),
                                lc_session_get_channel(session),
                                lc_session_get_room(session),
                                lc_session_get_prompt_preview(session),
                                lc_session_get_created_at(session));
        row->last_activity = activity;
        row->ai_logins = lc_session_dup_logins(session);
        g_hash_table_replace(self->parked, g_strdup(session_key),
            lc_parked_new(row, activity, ++self->park_clock));
    }
}

/* Give @session what @row holds -- a parked or a persisted conversation */
static void
session_apply_row(LcSession *session, const LcDbSession *row)
{
    if (row->ai_session_id != NULL && row->ai_session_id[0] != '\0')
        lc_session_restore_ai_session_id(session, row->ai_session_id,
                                         row->ai_logins);
    if (row->sender != NULL && row->sender[0] != '\0')
        lc_session_set_sender(session, row->sender);
    if (row->channel != NULL && row->channel[0] != '\0')
        lc_session_set_channel(session, row->channel);
    if (row->room != NULL && row->room[0] != '\0')
        lc_session_set_room(session, row->room);
    if (row->prompt_preview != NULL && row->prompt_preview[0] != '\0')
        lc_session_set_prompt_preview(session, row->prompt_preview);
    if (row->created_at > 0)
        lc_session_set_created_at(session, row->created_at);
    if (row->last_activity > 0)
        lc_session_set_last_activity(session, row->last_activity);
}

/*
 * Evict the least recently used session that nothing is using, to make
 * room for @wanted.  Returns %FALSE when every session is in use.
 */
static gboolean
session_evict_one(LcSessionManager *self, const gchar *wanted)
{
    GHashTableIter    iter;
    gpointer          key;
    gpointer          value;
    const gchar      *victim = NULL;
    guint64           victim_used = G_MAXUINT64;
    g_autofree gchar *victim_key = NULL;

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        guint64 used;

        if (!session_is_evictable(LC_SESSION(value)))
            continue;

        used = session_used_at(self, (const gchar *)key);
        if (victim == NULL || used < victim_used) {
            victim      = (const gchar *)key;
            victim_used = used;
        }
    }

    if (victim == NULL)
        return FALSE;

    victim_key = g_strdup(victim);
    {
        LcSession   *vs = LC_SESSION(g_hash_table_lookup(self->sessions,
                                                         victim_key));
        const gchar *sender = lc_session_get_sender(vs);
        const gchar *room = lc_session_get_room(vs);

        /*
         * Logged first: the session is gone once it is removed below.
         * Sender and room say whose conversation was put away, so the
         * journal answers "why did my session restart" without a
         * second lookup.  The parked row reaches storage through the
         * caller's lc_session_manager_save_sessions_async(), on a
         * worker.
         */
        g_message("Session limit (%d) reached: parking idle session '%s' "
                  "(sender '%s', room '%s'), the least recently used, to "
                  "make room for '%s'",
                  self->max_sessions, victim_key,
                  sender != NULL ? sender : "(unknown)",
                  room != NULL ? room : "(none)",
                  wanted);
        session_park(self, victim_key, vs);
    }
    /* @wanted may be the oldest parked row, about to be resumed. */
    session_cap_parked(self, wanted);
    g_hash_table_remove(self->sessions, victim_key);
    g_hash_table_remove(self->used, victim_key);

    g_signal_emit(self, sm_signals[SIGNAL_SESSION_REMOVED], 0, victim_key);

    return TRUE;
}

static gboolean session_retry_waiters(gpointer user_data);
static gboolean session_retry_waiters_late(gpointer user_data);

static void
session_schedule_retry(LcSessionManager *self)
{
    /* What a load ends is what its waiters wait for; see
     * startup_load_settled(). */
    if (self->retry_source_id != 0 || self->startup_loading ||
        g_queue_is_empty(self->waiters))
        return;

    /*
     * From an idle, never inline.  A turn ends inside its own completion
     * callback, while whoever started it still has the session in hand;
     * evicting it from under that frame is exactly what the reference
     * check refuses, and the idle is what lets that frame unwind first.
     */
    self->retry_source_id = lc_idle_add(session_retry_waiters, self);
}

/*
 * A turn ended: does it start, move or end the account-wide hold?  A
 * turn that failed for a reason of its own (a timeout, a cancel) says
 * nothing about the account either way, so only an answered turn ends
 * a hold.
 */
static void
session_update_hold(LcSessionManager *self, LcSession *session)
{
    const gchar *message = NULL;
    gint64 reset = 0;
    LcFailoverReason reason;

    reason = lc_session_get_last_refusal(session, &reset, &message);

    if (reason != LC_FAILOVER_REASON_NONE) {
        gboolean moved = reason != self->held_reason ||
                         reset != self->held_reset;

        g_free(self->held_message);
        self->held_message = g_strdup(message);
        self->held_reason = reason;
        self->held_reset = reset;

        if (moved) {
            g_message("Turns are held: %s%s%s",
                      lc_failover_reason_describe(reason),
                      message != NULL ? ": " : "",
                      message != NULL ? message : "");
            g_signal_emit(self, sm_signals[SIGNAL_HOLD_CHANGED], 0);
        }
        return;
    }

    if (self->held_reason == LC_FAILOVER_REASON_NONE ||
        !lc_session_get_last_turn_answered(session))
        return;

    self->held_reason = LC_FAILOVER_REASON_NONE;
    self->held_reset = 0;
    g_clear_pointer(&self->held_message, g_free);
    g_message("Turns are answered again; the hold is over");
    g_signal_emit(self, sm_signals[SIGNAL_HOLD_CHANGED], 0);
}

/*
 * One answered turn, recorded (Since 0.31.0): the CLI session id it left,
 * under the message it answered and the login that ran it, so a later
 * chat.session_fork can resume the conversation as it stood then.  Only
 * with a database: sessions.yaml keeps no history.  A failure is a
 * warning -- the turn itself was answered, and a missing record costs a
 * native fork at that message, nothing more.
 */
static void
on_session_turn_answered(LcSession        *session,
                         LcInboundMessage *message,
                         const gchar      *login,
                         const gchar      *cli_session_id,
                         gpointer          user_data)
{
    LcSessionManager *self = LC_SESSION_MANAGER(user_data);
    g_autoptr(GError) error = NULL;
    const gchar *key = lc_session_get_session_key(session);
    const gchar *message_id = lc_inbound_message_get_message_id(message);

    if (self->database == NULL || !lc_database_is_open(self->database) ||
        self->fork_history == 0 || message_id == NULL)
        return;

    if (!lc_database_add_turn_record(self->database, key, login, message_id,
                                     cli_session_id,
                                     g_get_real_time() / G_USEC_PER_SEC,
                                     self->fork_history, &error))
        g_warning("Session '%s': the turn answering '%s' was not recorded "
                  "(a fork at that message will not be native): %s",
                  key, message_id, error->message);
}

static void
on_session_turn_finished(LcSession *session, gpointer user_data)
{
    LcSessionManager *self = LC_SESSION_MANAGER(user_data);

    session_update_hold(self, session);
    session_schedule_retry(self);
}

/*
 * Create @session_key's session.  The caller has made room.
 */
static LcSession *
session_create(LcSessionManager *self, const gchar *session_key)
{
    LcSession   *session;
    LcDbSession *row;

    session = lc_session_new(
        session_key,
        self->model,
        self->system_prompt,
        self->workspace
    );

    /* Pass lifecycle hooks to the session */
    if (self->hooks != NULL)
        lc_session_set_hooks(session, self->hooks);

    /* Pass model fallback chain to the session */
    if (self->model_chain != NULL)
        lc_session_set_model_chain(session, self->model_chain);

    /* And the failover list, which every session shares */
    if (self->failover != NULL)
        lc_session_set_failover(session, self->failover);

    /* Pass the per-turn prompt suffix to the session */
    if (self->prompt_suffix != NULL)
        lc_session_set_prompt_suffix(session, self->prompt_suffix);

    /* Pass the turn-watchdog budget to the session */
    if (self->watchdog_timeout_s >= 0)
        lc_session_set_watchdog_timeout(session,
                                        (guint)self->watchdog_timeout_s);

    if (self->stopped)
        lc_session_stop_turns(session);

    /* The conversation this key was parked with, if it was */
    row = parked_row(self->parked, session_key);
    if (row != NULL) {
        session_apply_row(session, row);
        g_info("Session '%s': resumed parked AI session '%s'",
               session_key, row->ai_session_id);
        g_hash_table_remove(self->parked, session_key);
    }

    /* A fork made for this key while it was not in memory (0.31.0) */
    {
        LcForkSeed *seed = g_hash_table_lookup(self->pending_forks,
                                               session_key);

        if (seed != NULL) {
            lc_session_set_fork_seed(session, seed->login,
                                     seed->cli_session_id);
            g_info("Session '%s': a fork of CLI session '%s', made on its "
                   "first turn", session_key, seed->cli_session_id);
            g_hash_table_remove(self->pending_forks, session_key);
        }
    }

    g_signal_connect_object(session, "turn-finished",
                            G_CALLBACK(on_session_turn_finished), self, 0);
    g_signal_connect_object(session, "turn-answered",
                            G_CALLBACK(on_session_turn_answered), self, 0);

    g_hash_table_insert(self->sessions,
                        g_strdup(session_key),
                        session);
    session_touch(self, session_key);

    g_info("Session created: '%s' (%u/%d active)",
           session_key,
           g_hash_table_size(self->sessions),
           self->max_sessions);

    g_signal_emit(self, sm_signals[SIGNAL_SESSION_CREATED], 0,
                  session_key, session);

    return session;
}

/* ========================================================================= */
/* Public API                                                                */
/* ========================================================================= */

/*
 * lc_session_manager_get_or_create:
 * @self: an #LcSessionManager
 * @session_key: the unique session key to look up or create
 *
 * Retrieves an existing session for @session_key, or creates a new one
 * if none exists.  When the table is full, the least recently used
 * session that nothing is using is parked to make room (see
 * lc_session_manager_wait_for_session()); %NULL means every session is
 * in use.
 *
 * Returns: (transfer none) (nullable): the session, or %NULL if every
 *   session is in use
 */
LcSession *
lc_session_manager_get_or_create(
    LcSessionManager *self,
    const gchar      *session_key
){
    LcSession *session;
    gboolean   evicted = FALSE;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), NULL);
    g_return_val_if_fail(session_key != NULL, NULL);

    /* Try to find an existing session first */
    session = (LcSession *)g_hash_table_lookup(self->sessions, session_key);
    if (session != NULL) {
        session_touch(self, session_key);
        return session;
    }

    /* Make room: a lowered limit may need more than one */
    while ((gint)g_hash_table_size(self->sessions) >= self->max_sessions) {
        if (!session_evict_one(self, session_key)) {
            /* A lowered limit may have parked some before this one */
            if (evicted)
                lc_session_manager_save_sessions_async(self, NULL, NULL,
                                                       NULL);
            return NULL;
        }
        evicted = TRUE;
    }

    session = session_create(self, session_key);

    /* The parked conversation is saved, as a reaped one's removal is */
    if (evicted)
        lc_session_manager_save_sessions_async(self, NULL, NULL, NULL);

    return session;
}

/* Is there a session that is idle but for a reference somebody holds? */
static gboolean
session_any_held_idle(LcSessionManager *self)
{
    GHashTableIter iter;
    gpointer       value;

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        LcSession *session = LC_SESSION(value);

        if (!lc_session_is_busy(session) && !session_is_evictable(session))
            return TRUE;
    }

    return FALSE;
}

/*
 * Tell @w it will not be answered, then free it the same way an
 * answered waiter is freed: the refused callback, then the destroy
 * notify, once.  @w must already be off the queue.
 */
static void
session_refuse_waiter(
    LcSessionManager *self,
    LcSessionWaiter  *w,
    const gchar      *reason
){
    g_message("Refusing waiter for session '%s': %s",
              w->session_key, reason);

    if (w->refused != NULL)
        w->refused(self, w->session_key, LC_BUSY_NOTICE, w->user_data);

    lc_session_waiter_free(w);
}

/* TRUE when @w has sat longer than the age limit.  0 is no limit. */
static gboolean
waiter_past_age(LcSessionManager *self, const LcSessionWaiter *w)
{
    gint64 limit_us;

    if (self->max_queue_wait_seconds == 0)
        return FALSE;

    limit_us = (gint64)self->max_queue_wait_seconds * G_USEC_PER_SEC;
    return g_get_monotonic_time() - w->enqueued_at > limit_us;
}

/*
 * Answer the waiters, oldest first, for as long as there is room.
 * @late is the one follow-up pass session_retry_waiters_late() makes.
 * The same pass refuses a waiter that has sat too long, so the reap
 * timer and every retry both apply the age limit.
 */
static void
session_answer_waiters(LcSessionManager *self, gboolean late)
{
    GList    *link;
    GList    *last;
    gboolean  full = FALSE;
    gboolean  done = FALSE;

    /*
     * Oldest first.  Once one cannot be placed the table is full, and no
     * waiter behind it may take a new slot first -- but one whose
     * session is already live needs no slot, and is answered now rather
     * than held up by a room it has nothing to do with.  Waiters for one
     * key are answered in their order, since a later one is only
     * answered once an earlier one has brought its session live.
     */
    /*
     * Only the waiters there when the pass began.  One a callback queues
     * is retried by the pass that queueing schedules, so a callback that
     * always queues again cannot keep this loop going.
     */
    last = self->waiters->tail;
    link = self->waiters->head;
    while (link != NULL && !done) {
        LcSessionWaiter *w = (LcSessionWaiter *)link->data;
        LcSession       *session;
        GList           *next;
        gchar            reason[96];

        done = (link == last);

        /*
         * Too old to keep.  Before a session is created for it, so it
         * does not take a slot a younger waiter still fits.
         */
        if (waiter_past_age(self, w)) {
            next = link->next;
            g_queue_delete_link(self->waiters, link);
            g_snprintf(reason, sizeof(reason),
                       "waited past %u s",
                       self->max_queue_wait_seconds);
            session_refuse_waiter(self, w, reason);
            link = next;
            continue;
        }

        session = lc_session_manager_get(self, w->session_key);
        if (session != NULL)
            session_touch(self, w->session_key);
        else if (!full)
            session = lc_session_manager_get_or_create(self,
                                                       w->session_key);

        if (session == NULL) {
            full = TRUE;  /* the next slot to free retries */
            link = link->next;
            continue;
        }

        /* Off the queue before the call: it may queue another */
        next = link->next;
        g_queue_delete_link(self->waiters, link);
        g_info("Session '%s' is free for a waiting message (%u still "
               "waiting)", w->session_key,
               g_queue_get_length(self->waiters));

        /*
         * It is the head of its key's line now, so routing it again from
         * the callback -- as lc-app does -- hands it the session rather
         * than queueing it behind the next message for the same key.
         */
        self->answering_key = w->session_key;
        w->func(self, session, w->user_data);
        self->answering_key = NULL;
        lc_session_waiter_free(w);
        link = next;
    }

    /*
     * A turn's thread may still hold its task -- and through it the
     * session -- for a moment after the turn's callback has run: GLib
     * drops the worker's reference only after posting the result.  A
     * session that is idle but held may be that, so look once more
     * shortly.  Only once: a hold that outlasts it is the guardian
     * judging a message, and that ends in a turn or in
     * lc_session_manager_retry_waiters() when the reference is dropped.
     */
    if (full && !late && self->retry_late_source_id == 0 &&
        session_any_held_idle(self))
        self->retry_late_source_id =
            lc_timeout_add(100, session_retry_waiters_late, self);
}

static gboolean
session_retry_waiters(gpointer user_data)
{
    LcSessionManager *self = LC_SESSION_MANAGER(user_data);

    self->retry_source_id = 0;
    session_answer_waiters(self, FALSE);
    return G_SOURCE_REMOVE;
}

static gboolean
session_retry_waiters_late(gpointer user_data)
{
    LcSessionManager *self = LC_SESSION_MANAGER(user_data);

    self->retry_late_source_id = 0;
    session_answer_waiters(self, TRUE);
    return G_SOURCE_REMOVE;
}

/*
 * lc_session_manager_busy_notice:
 *
 * See the header.  One string so the room and the tests cannot drift.
 *
 * Since: 0.30.14
 */
const gchar *
lc_session_manager_busy_notice(void)
{
    return LC_BUSY_NOTICE;
}

void
lc_session_manager_wait_for_session_notified(
    LcSessionManager     *self,
    const gchar          *session_key,
    LcSessionReadyFunc    func,
    LcSessionRefusedFunc  refused,
    gpointer              user_data,
    GDestroyNotify        destroy
){
    LcSessionWaiter *w;
    guint            depth;
    gchar            reason[96];

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    g_return_if_fail(session_key != NULL);
    g_return_if_fail(func != NULL);

    w = g_slice_new0(LcSessionWaiter);
    w->session_key = g_strdup(session_key);
    w->func        = func;
    w->refused     = refused;
    w->user_data   = user_data;
    w->destroy     = destroy;
    w->enqueued_at = g_get_monotonic_time();

    /*
     * The newest arrival is the one that does not fit.  The oldest has
     * waited longest and keeps its place -- the opposite of dropping the
     * head of the queue.  Depth 0 is no waiting at all.
     */
    depth = g_queue_get_length(self->waiters);
    if (depth >= self->max_wait_queue_depth) {
        g_snprintf(reason, sizeof(reason),
                   "queue depth %u at limit %u",
                   depth, self->max_wait_queue_depth);
        session_refuse_waiter(self, w, reason);
        return;
    }

    g_queue_push_tail(self->waiters, w);
    session_schedule_retry(self);
}

void
lc_session_manager_wait_for_session(
    LcSessionManager   *self,
    const gchar        *session_key,
    LcSessionReadyFunc  func,
    gpointer            user_data,
    GDestroyNotify      destroy
){
    lc_session_manager_wait_for_session_notified(
        self, session_key, func, NULL, user_data, destroy);
}

/*
 * lc_session_manager_retry_waiters:
 * @self: an #LcSessionManager
 *
 * See the header.  The idle is what session_schedule_retry() queues,
 * so this never evicts from inside the caller's frame.
 *
 * Since: 0.30.13
 */
void
lc_session_manager_retry_waiters(LcSessionManager *self)
{
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    session_schedule_retry(self);
}

/*
 * lc_session_manager_get_for_message:
 * @self: an #LcSessionManager
 * @session_key: the session a channel message is routed to
 *
 * Returns: (transfer none) (nullable): the session, or %NULL when the
 *   caller must wait
 *
 * Since: 0.30.13
 */
LcSession *
lc_session_manager_get_for_message(
    LcSessionManager *self,
    const gchar      *session_key
){
    GList *link;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), NULL);
    g_return_val_if_fail(session_key != NULL, NULL);

    /*
     * Its conversation may be among the rows still being read.  A session
     * made now would be a new one under the same key, and the one it had
     * would stay parked behind it.
     */
    if (self->startup_loading)
        return NULL;

    /*
     * Behind a message of its own that is still waiting, live or not --
     * unless this is that message, being answered.
     */
    if (g_strcmp0(self->answering_key, session_key) != 0) {
        for (link = self->waiters->head; link != NULL; link = link->next) {
            LcSessionWaiter *w = (LcSessionWaiter *)link->data;

            if (g_strcmp0(w->session_key, session_key) == 0)
                return NULL;
        }
    }

    /* Live: get_or_create() stamps it as used, which get() does not */
    if (lc_session_manager_get(self, session_key) != NULL ||
        g_queue_is_empty(self->waiters))
        return lc_session_manager_get_or_create(self, session_key);

    return NULL;
}

/*
 * lc_session_manager_get_waiting:
 * @self: an #LcSessionManager
 *
 * Returns: how many callers are waiting for a session
 *
 * Since: 0.30.13
 */
guint
lc_session_manager_get_waiting(LcSessionManager *self)
{
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), 0);

    return g_queue_get_length(self->waiters);
}

/*
 * LcPendingTurn:
 *
 * A message nobody typed -- cron, webhook, heartbeat, resume -- waiting
 * in lc_session_manager_process_when_free() for a session.  @user_data
 * is NULL once @callback has been handed it.
 */
typedef struct {
    LcInboundMessage     *message;
    GCancellable         *cancellable;
    LcSessionPrepareFunc  prepare;
    LcSessionRefusedFunc  refused;
    GAsyncReadyCallback   callback;
    gpointer              user_data;
    GDestroyNotify        destroy;
    gboolean              was_refused;
} LcPendingTurn;

/* Sender and room of @message for a log line; never NULL */
static const gchar *
pending_sender(LcInboundMessage *message)
{
    const gchar *s = lc_inbound_message_get_sender_id(message);

    return (s != NULL && s[0] != '\0') ? s : "(unknown)";
}

static const gchar *
pending_room(LcInboundMessage *message)
{
    const gchar *r = lc_inbound_message_get_room_id(message);

    return (r != NULL && r[0] != '\0') ? r : "(none)";
}

/*
 * Hand @message to @session.  prepare() runs in drain_next_message,
 * when this message's own turn starts, and not here.  Calling it now
 * prepared a second resume of a session whose first turn was still
 * running, and lc_session_resume_ai_session_id asserts !turn_running.
 * From here on @callback owns @user_data.
 */
static void
pending_run(
    LcSession            *session,
    LcInboundMessage     *message,
    GCancellable         *cancellable,
    LcSessionPrepareFunc  prepare,
    GAsyncReadyCallback   callback,
    gpointer              user_data
){
    lc_session_process_message_prepared(session, message, cancellable,
                                        prepare, callback, user_data);
}

static void
on_pending_turn_ready(
    LcSessionManager *manager,
    LcSession        *session,
    gpointer          user_data
){
    LcPendingTurn *p = (LcPendingTurn *)user_data;
    gpointer       data;

    (void)manager;

    g_info("Session '%s' is free: running the waiting message from '%s'",
           lc_session_get_session_key(session),
           pending_sender(p->message));

    /* Ownership moves to the callback, so the destroy notify skips it */
    data = g_steal_pointer(&p->user_data);
    pending_run(session, p->message, p->cancellable, p->prepare,
                p->callback, data);
}

static void
on_pending_turn_refused(
    LcSessionManager *manager,
    const gchar      *session_key,
    const gchar      *notice,
    gpointer          user_data
){
    LcPendingTurn *p = (LcPendingTurn *)user_data;

    p->was_refused = TRUE;
    if (p->refused != NULL)
        p->refused(manager, session_key, notice, p->user_data);
}

/*
 * The waiter's destroy notify.  A message that never ran is logged
 * here, once, whichever way it ended: refused by the queue, or left
 * behind when the manager went away.
 */
static void
lc_pending_turn_free(LcPendingTurn *p)
{
    if (p == NULL)
        return;

    if (p->user_data != NULL) {
        g_message("Dropping message from '%s' in room '%s' for channel "
                  "'%s': %s",
                  pending_sender(p->message),
                  pending_room(p->message),
                  lc_inbound_message_get_channel_id(p->message),
                  p->was_refused
                      ? "every session stayed busy and the wait queue "
                        "refused it"
                      : "the session manager went away while it waited");
        if (p->destroy != NULL)
            p->destroy(p->user_data);
    }

    lc_inbound_message_free(p->message);
    g_clear_object(&p->cancellable);
    g_slice_free(LcPendingTurn, p);
}

/*
 * lc_session_manager_process_when_free:
 *
 * See the header.
 *
 * Since: 0.33.0
 */
void
lc_session_manager_process_when_free(
    LcSessionManager      *self,
    const gchar           *session_key,
    LcInboundMessage      *message,
    GCancellable          *cancellable,
    LcSessionPrepareFunc   prepare,
    LcSessionRefusedFunc   refused,
    GAsyncReadyCallback    callback,
    gpointer               user_data,
    GDestroyNotify         destroy
){
    LcSession     *session;
    LcPendingTurn *p;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    g_return_if_fail(session_key != NULL);
    g_return_if_fail(message != NULL);
    g_return_if_fail(callback != NULL);

    /* The same ordering rule a channel message follows */
    session = lc_session_manager_get_for_message(self, session_key);
    if (session != NULL) {
        pending_run(session, message, cancellable, prepare, callback,
                    user_data);
        return;
    }

    if (self->startup_loading)
        g_message("Message from '%s' in room '%s' for '%s' waits until the "
                  "stored sessions are read",
                  pending_sender(message), pending_room(message),
                  session_key);
    else
        g_message("Session limit (%d) reached and every session is busy; "
                  "message from '%s' in room '%s' for '%s' waits for a free "
                  "one (%u already waiting)",
                  self->max_sessions,
                  pending_sender(message), pending_room(message),
                  session_key, g_queue_get_length(self->waiters));

    p = g_slice_new0(LcPendingTurn);
    p->message   = lc_inbound_message_copy(message);
    p->cancellable = cancellable != NULL ? g_object_ref(cancellable) : NULL;
    p->prepare   = prepare;
    p->refused   = refused;
    p->callback  = callback;
    p->user_data = user_data;
    p->destroy   = destroy;

    lc_session_manager_wait_for_session_notified(
        self, session_key,
        on_pending_turn_ready,
        on_pending_turn_refused,
        p,
        (GDestroyNotify)lc_pending_turn_free);
}

/*
 * lc_session_manager_get:
 * @self: an #LcSessionManager
 * @session_key: the unique session key to look up
 *
 * Retrieves an existing session for @session_key without creating one.
 *
 * Returns: (transfer none) (nullable): the session, or %NULL if not found
 */
LcSession *
lc_session_manager_get(
    LcSessionManager *self,
    const gchar      *session_key
){
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), NULL);
    g_return_val_if_fail(session_key != NULL, NULL);

    return (LcSession *)g_hash_table_lookup(self->sessions, session_key);
}

/*
 * lc_session_manager_remove:
 * @self: an #LcSessionManager
 * @session_key: the unique session key to remove
 *
 * Removes and unrefs the session identified by @session_key. If no
 * session exists for the key, this function does nothing.
 */
void
lc_session_manager_remove(
    LcSessionManager *self,
    const gchar      *session_key
){
    gboolean   dropped = FALSE;
    LcSession *session;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    g_return_if_fail(session_key != NULL);

    /*
     * A session in use is not removed (VENTURE #909 item 2), as the drop
     * and the eviction refuse it: its turn would finish outside the
     * table while the next message made a second session under the
     * same key.  Podomation's session_reset reaches here mid-turn.
     */
    session = lc_session_manager_get(self, session_key);
    if (session != NULL && !session_is_evictable(session)) {
        g_message("Session '%s': remove refused, a turn is running or "
                  "about to", session_key);
        return;
    }

    if (g_hash_table_remove(self->sessions, session_key)) {
        g_info("Session removed: '%s' (%u remaining)",
               session_key, g_hash_table_size(self->sessions));
        dropped = TRUE;
    }

    /* Removed is removed: a parked conversation is not resumed either */
    if (g_hash_table_lookup(self->parked, session_key) != NULL)
        dropped = TRUE;
    g_hash_table_remove(self->parked, session_key);
    g_hash_table_remove(self->used, session_key);

    /*
     * The row stays in the database with active = 0.  Deleting it
     * would drop the history lc_database_remove_session() keeps.
     * File mode rewrites sessions.yaml from what is still in memory.
     */
    if (dropped) {
        session_deactivate_row(self, session_key);
        session_persist_memory(self);

        /*
         * Announced like a drop or an eviction, so what hangs off a
         * session goes with it -- the MCP provisioner revokes its API
         * key and endpoint file on this signal, and a removed session's
         * key otherwise stayed valid until its TTL (VENTURE #909).
         */
        g_signal_emit(self, sm_signals[SIGNAL_SESSION_REMOVED], 0,
                      session_key);
    }

    /* Its slot is free: a waiter may take it */
    session_schedule_retry(self);
}

static gint64 session_bump_generation(LcSessionManager *self);

/*
 * Remove every archived conversation filed under @session_key.
 * Returns how many there were.
 */
static guint
session_archive_drop_key(LcSessionManager *self, const gchar *session_key)
{
    guint i = 0;
    guint dropped = 0;

    while (i < self->session_archive->len) {
        LcArchivedSession *a;

        a = (LcArchivedSession *)g_ptr_array_index(self->session_archive, i);
        if (g_strcmp0(a->key, session_key) == 0) {
            g_ptr_array_remove_index(self->session_archive, i);
            dropped++;
            continue;
        }
        i++;
    }

    return dropped;
}

/*
 * The memory half of a drop, shared by lc_session_manager_drop() and
 * lc_session_manager_drop_async().  Runs on the thread that owns the
 * manager and touches nothing but the hash tables and the archive.
 *
 * The busy check comes before anything is touched, so a refusal changes
 * nothing.  It is the same test eviction uses: a turn running or queued,
 * or anybody but this manager holding the session -- lc-app holds it
 * while the guardian judges a message, and a session dropped in that
 * window would run its turn outside the table, resuming the very
 * conversation it was told to forget.
 *
 * The live session is freed here, and the CLI session ids of every login
 * it used (LcSession's session_ids) go with it; nothing else holds them.
 *
 * Returns FALSE when the session is busy (nothing changed).  Otherwise
 * TRUE, with *found saying whether memory held anything under the key
 * and *archived how many archived conversations went with it.
 */
static gboolean
session_drop_memory(LcSessionManager *self,
                    const gchar      *session_key,
                    gboolean         *found,
                    guint            *archived)
{
    LcSession *session;

    *found = FALSE;
    *archived = 0;

    /* ---- Refuse a session in use, before touching anything ---- */
    session = lc_session_manager_get(self, session_key);
    if (session != NULL && !session_is_evictable(session)) {
        g_message("Session '%s': drop refused, a turn is running or "
                  "about to", session_key);
        return FALSE;
    }

    /* ---- Memory: live, parked, the use stamp and the archive ---- */
    if (session != NULL) {
        g_hash_table_remove(self->sessions, session_key);
        *found = TRUE;
    }
    if (g_hash_table_remove(self->parked, session_key))
        *found = TRUE;
    if (g_hash_table_remove(self->pending_forks, session_key))
        *found = TRUE;
    g_hash_table_remove(self->used, session_key);

    *archived = session_archive_drop_key(self, session_key);
    if (*archived > 0)
        *found = TRUE;

    return TRUE;
}

/*
 * Announce a drop: the log line, ::session-removed, and a retry for the
 * waiters, since a slot may have come free.  On the owning thread.
 */
static void
session_drop_announce(LcSessionManager *self,
                      const gchar      *session_key,
                      guint             archived)
{
    g_info("Session dropped: '%s' (%u archived with it; %u remaining)",
           session_key, archived, g_hash_table_size(self->sessions));
    g_signal_emit(self, sm_signals[SIGNAL_SESSION_REMOVED], 0, session_key);
    /* Its slot is free: a waiter may take it */
    session_schedule_retry(self);
}

/*
 * lc_session_manager_drop:
 * @self: an #LcSessionManager
 * @session_key: the session to forget
 * @reason: (out) (optional) (transfer none): why nothing was dropped
 * @error: (nullable): return location for a storage #GError
 *
 * See the header.  The synchronous form: the storage half runs on the
 * calling thread, so this must never be called from a main loop.  The
 * daemon uses lc_session_manager_drop_async().
 *
 * Memory goes before storage.  The database is then scrubbed at a
 * generation newer than any save already snapshotted, so a save in
 * flight cannot write the conversation back.  In file mode sessions.yaml
 * is rewritten from what is left in memory.
 *
 * Returns: %TRUE if a session was dropped
 *
 * Since: 0.30.18
 */
gboolean
lc_session_manager_drop(
    LcSessionManager  *self,
    const gchar       *session_key,
    const gchar      **reason,
    GError           **error
){
    gboolean   found = FALSE;
    gboolean   stored = FALSE;
    gboolean   ok = TRUE;
    guint      archived = 0;

    if (reason != NULL)
        *reason = NULL;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);
    g_return_val_if_fail(session_key != NULL, FALSE);

    if (!session_drop_memory(self, session_key, &found, &archived)) {
        if (reason != NULL)
            *reason = LC_SESSION_DROP_BUSY;
        return FALSE;
    }

    /* ---- Storage: the database, or sessions.yaml ---- */
    if (self->database != NULL && lc_database_is_open(self->database)) {
        gint64 generation = session_bump_generation(self);

        ok = lc_database_drop_session_generation(self->database, session_key,
                                                 generation, &stored, error);
        if (stored)
            found = TRUE;
    } else if (found && self->persist_dir != NULL) {
        ok = lc_session_manager_save_sessions(self, error);
    }

    if (found)
        session_drop_announce(self, session_key, archived);

    if (!ok) {
        if (reason != NULL)
            *reason = LC_SESSION_DROP_FAILED;
        return FALSE;
    }

    if (!found) {
        if (reason != NULL)
            *reason = LC_SESSION_DROP_ABSENT;
        return FALSE;
    }

    return TRUE;
}

/* Is @key a session of any kind: live, parked, archived or a fork? */
static gboolean
session_key_exists(LcSessionManager *self, const gchar *key)
{
    guint i;

    if (g_hash_table_contains(self->sessions, key) ||
        g_hash_table_contains(self->parked, key) ||
        g_hash_table_contains(self->pending_forks, key))
        return TRUE;

    for (i = 0; i < self->session_archive->len; i++) {
        LcArchivedSession *a = g_ptr_array_index(self->session_archive, i);

        if (g_strcmp0(a->key, key) == 0)
            return TRUE;
    }

    return FALSE;
}

gboolean
lc_session_manager_fork(
    LcSessionManager       *self,
    const gchar            *from_key,
    const gchar            *at_message,
    const gchar            *new_key,
    LcSessionForkLoginFunc  login_func,
    gpointer                user_data,
    const gchar           **reason,
    GError                **error
){
    g_autofree gchar *login = NULL;
    g_autofree gchar *cli_session_id = NULL;
    LcSession        *source;
    gboolean          found = FALSE;
    GError           *local = NULL;

    if (reason != NULL)
        *reason = NULL;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);
    g_return_val_if_fail(from_key != NULL, FALSE);
    g_return_val_if_fail(at_message != NULL, FALSE);
    g_return_val_if_fail(new_key != NULL, FALSE);

    /* ---- The new key must be free: a fork never lands on a session ---- */
    if (g_strcmp0(from_key, new_key) == 0 ||
        session_key_exists(self, new_key))
    {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "session '%s' already exists", new_key);
        if (reason != NULL)
            *reason = LC_SESSION_FORK_INVALID;
        return FALSE;
    }

    /* ---- The source mid-turn: its newest record may be about to change */
    source = lc_session_manager_get(self, from_key);
    if (source != NULL && !session_is_evictable(source)) {
        if (reason != NULL)
            *reason = LC_SESSION_FORK_BUSY;
        return FALSE;
    }

    /* ---- The record of the turn that answered @at_message ---- */
    if (self->database == NULL || !lc_database_is_open(self->database)) {
        if (reason != NULL)
            *reason = LC_SESSION_FORK_NO_RECORD;
        return FALSE;
    }

    if (!lc_database_get_turn_record(self->database, from_key, at_message,
                                     &found, &login, &cli_session_id, NULL,
                                     &local))
    {
        g_propagate_error(error, local);
        if (reason != NULL)
            *reason = LC_SESSION_FORK_FAILED;
        return FALSE;
    }

    if (!found || !ai_cli_session_id_is_valid(cli_session_id)) {
        if (reason != NULL)
            *reason = LC_SESSION_FORK_NO_RECORD;
        return FALSE;
    }

    /* ---- The login that ran it: still this agent's, and able to fork ---- */
    if (login_func != NULL) {
        const gchar *why = login_func(self, login, user_data);

        if (why != NULL) {
            if (reason != NULL)
                *reason = why;
            return FALSE;
        }
    }

    /*
     * ---- The fork: a seed under the new key, made on its first turn ----
     * The session is created now when a slot is free, and the seed waits
     * in pending_forks otherwise -- session_create() hands it over either
     * way, so both paths are one.
     */
    g_hash_table_replace(self->pending_forks, g_strdup(new_key),
                         lc_fork_seed_new(g_steal_pointer(&login),
                                          g_steal_pointer(&cli_session_id)));
    (void)lc_session_manager_get_or_create(self, new_key);

    g_info("Session '%s': forked from '%s' at message '%s'",
           new_key, from_key, at_message);
    return TRUE;
}

void
lc_session_manager_set_fork_history(LcSessionManager *self, guint keep)
{
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    self->fork_history = keep;
}

guint
lc_session_manager_get_fork_history(LcSessionManager *self)
{
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), 0);

    return self->fork_history;
}

/*
 * lc_session_manager_reap_expired:
 * @self: an #LcSessionManager
 *
 * Iterates over all managed sessions and removes any that have
 * exceeded the inactivity timeout configured at construction time.
 * Uses g_hash_table_iter_remove() for safe in-place removal.
 */
void
lc_session_manager_reap_expired(LcSessionManager *self)
{
    GHashTableIter  iter;
    gpointer        key;
    gpointer        value;
    guint           reaped = 0;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        LcSession *session = LC_SESSION(value);

        if (lc_session_is_expired(session, self->timeout_minutes)) {
            g_autofree gchar *reaped_key = g_strdup((const gchar *)key);

            g_info("Reaping expired session: '%s'", reaped_key);
            g_hash_table_iter_remove(&iter);
            g_hash_table_remove(self->used, reaped_key);
            session_deactivate_row(self, reaped_key);
            reaped++;
            /* Emitted after removal, and on a copy of the key: the hash
             * table owns the original and has already freed it. */
            g_signal_emit(self, sm_signals[SIGNAL_SESSION_REMOVED], 0,
                          reaped_key);
        }
    }

    /*
     * A parked conversation expires on the same clock.  Live, it would
     * have been reaped by now; parked, it must not resume instead.
     */
    if (self->timeout_minutes != -1) {
        gint64 now = g_get_real_time() / G_USEC_PER_SEC;

        g_hash_table_iter_init(&iter, self->parked);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            LcParked *p = (LcParked *)value;

            if (now - p->last_activity >
                (gint64)self->timeout_minutes * 60)
            {
                g_autofree gchar *parked_key = NULL;

                parked_key = g_strdup((const gchar *)key);
                g_info("Reaping expired parked session: '%s'", parked_key);
                g_hash_table_iter_remove(&iter);
                session_deactivate_row(self, parked_key);
                reaped++;
            }
        }
    }

    /* Persist removal of reaped sessions (async) */
    if (reaped > 0) {
        lc_session_manager_save_sessions_async(self, NULL, NULL, NULL);
    }

    /*
     * And answer anyone waiting.  A guardian BLOCK calls
     * lc_session_manager_retry_waiters() when it drops the session.
     * This pass, every minute from the reap timer, is the backstop for
     * a release that nobody noticed.
     */
    session_schedule_retry(self);
}

/*
 * lc_session_manager_list_sessions:
 * @self: an #LcSessionManager
 *
 * Returns a list of all currently managed sessions. The returned
 * list contains borrowed references to each #LcSession; free the
 * list itself with g_list_free() when done.
 *
 * Returns: (transfer container) (element-type LcSession): a #GList of
 *   sessions. Free the list with g_list_free() when done.
 */
GList *
lc_session_manager_list_sessions(LcSessionManager *self)
{
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), NULL);

    return g_hash_table_get_values(self->sessions);
}

/*
 * lc_session_manager_get_count:
 * @self: an #LcSessionManager
 *
 * Returns the number of currently active sessions.
 *
 * Returns: the session count
 */
guint
lc_session_manager_get_count(LcSessionManager *self)
{
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), 0);

    return g_hash_table_size(self->sessions);
}

/* ========================================================================= */
/* Session persistence                                                       */
/* ========================================================================= */

/*
 * lc_session_manager_set_persist_dir:
 * @self: an #LcSessionManager
 * @persist_dir: (nullable): the directory for session state files
 *
 * Sets the directory used for saving and loading session state.
 */
void
lc_session_manager_set_persist_dir(
    LcSessionManager *self,
    const gchar      *persist_dir
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    g_free(self->persist_dir);
    self->persist_dir = g_strdup(persist_dir);
}

/*
 * lc_session_manager_set_hooks:
 * @self: an #LcSessionManager
 * @hooks: (nullable): an #LcHooks to deep-copy, or %NULL to clear
 *
 * Sets the lifecycle hooks of every session, the live ones included (a
 * turn that is running keeps the ones it started with).  The hooks object
 * is deep-copied.
 */
void
lc_session_manager_set_hooks(
    LcSessionManager *self,
    const LcHooks    *hooks
){
    GHashTableIter iter;
    gpointer       value;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    lc_hooks_free(self->hooks);
    self->hooks = (hooks != NULL) ? lc_hooks_copy(hooks) : NULL;

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        lc_session_set_hooks(LC_SESSION(value), self->hooks);
}

/*
 * lc_session_manager_set_max_sessions:
 * @self: an #LcSessionManager
 * @max_sessions: the new maximum session count; must be greater than zero
 *
 * The limit must be positive.  Zero or a negative value is not
 * unlimited: the make-room loop would park every idle session and
 * every message would wait forever.
 */
void
lc_session_manager_set_max_sessions(
    LcSessionManager *self,
    gint              max_sessions
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    g_return_if_fail(max_sessions > 0);
    self->max_sessions = max_sessions;

    /* A raised limit is room for the waiters */
    session_schedule_retry(self);
}

void
lc_session_manager_set_max_wait_queue_depth(
    LcSessionManager *self,
    guint             depth
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    self->max_wait_queue_depth = depth;
}

guint
lc_session_manager_get_max_wait_queue_depth(LcSessionManager *self)
{
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), 0);
    return self->max_wait_queue_depth;
}

void
lc_session_manager_set_max_queue_wait_seconds(
    LcSessionManager *self,
    guint             seconds
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    self->max_queue_wait_seconds = seconds;

    /* A tightened age limit applies on the next pass, not later. */
    session_schedule_retry(self);
}

guint
lc_session_manager_get_max_queue_wait_seconds(LcSessionManager *self)
{
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), 0);
    return self->max_queue_wait_seconds;
}

void
lc_session_manager_set_max_parked(
    LcSessionManager *self,
    guint             max_parked
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    self->max_parked = max_parked;
    session_cap_parked(self, NULL);
    /* Load calls cap too, before every row is back.  Only this setter
     * rewrites the file, and only once memory is the full set. */
    session_persist_memory(self);
}

guint
lc_session_manager_get_max_parked(LcSessionManager *self)
{
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), 0);
    return self->max_parked;
}

/*
 * lc_session_manager_set_timeout_minutes:
 */
void
lc_session_manager_set_timeout_minutes(
    LcSessionManager *self,
    gint              timeout_minutes
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    self->timeout_minutes = timeout_minutes;
}

/*
 * lc_session_manager_set_model_chain:
 * @self: an #LcSessionManager
 * @models: (nullable): fallback model chain, or %NULL
 *
 * Sets the model fallback chain of every session, the live ones included;
 * each keeps its own model at the head.  Deep-copied.
 */
void
lc_session_manager_set_model_chain(
    LcSessionManager *self,
    const GStrv       models
){
    GHashTableIter iter;
    gpointer       value;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    g_strfreev(self->model_chain);
    self->model_chain = (models != NULL) ? g_strdupv(models) : NULL;

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        lc_session_set_model_chain(LC_SESSION(value), self->model_chain);
}

void
lc_session_manager_set_failover(
    LcSessionManager *self,
    LcFailover       *failover
){
    GHashTableIter iter;
    gpointer       value;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    g_return_if_fail(failover == NULL || LC_IS_FAILOVER(failover));

    g_set_object(&self->failover, failover);

    /*
     * Live sessions too.  A reload that dropped the list and left the
     * running conversations on the old one would keep failing over to
     * a backend the operator had just removed.
     */
    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        lc_session_set_failover(LC_SESSION(value), failover);
}

/*
 * lc_session_manager_set_prompt_suffix:
 * @self: an #LcSessionManager
 * @suffix: (nullable): text appended to every turn, or %NULL to clear
 *
 * Sets the per-turn suffix pushed to every session this manager creates
 * (see lc_session_set_prompt_suffix()).  Sessions that already exist are
 * updated too: the suffix carries a policy that has to hold everywhere,
 * and leaving live sessions on the old one is exactly the drift it is
 * there to prevent.
 *
 * Since: 0.25.10
 */
void
lc_session_manager_set_prompt_suffix(
    LcSessionManager *self,
    const gchar      *suffix
){
    GHashTableIter iter;
    gpointer       value;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    g_free(self->prompt_suffix);
    self->prompt_suffix = (suffix != NULL && suffix[0] != '\0')
        ? g_strdup(suffix)
        : NULL;

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        lc_session_set_prompt_suffix(LC_SESSION(value), self->prompt_suffix);
}

/*
 * lc_session_manager_set_watchdog_timeout:
 * @self: an #LcSessionManager
 * @timeout_seconds: turn-watchdog budget in seconds (0 disables)
 *
 * Sets the turn-watchdog budget of every session (see
 * lc_session_set_watchdog_timeout()), the live ones included: their next
 * turn has it.
 *
 * Since: 0.23.3
 */
void
lc_session_manager_set_watchdog_timeout(
    LcSessionManager *self,
    guint             timeout_seconds
){
    GHashTableIter iter;
    gpointer       value;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    self->watchdog_timeout_s = (gint)timeout_seconds;

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        lc_session_set_watchdog_timeout(LC_SESSION(value), timeout_seconds);
}

/*
 * lc_session_manager_set_database:
 * @self: an #LcSessionManager
 * @db: (nullable): an #LcDatabase for persistence, or %NULL
 *
 * Sets the database backend. When set, save/load use the DB
 * instead of YAML.
 */
void
lc_session_manager_set_database(
    LcSessionManager *self,
    LcDatabase       *db
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    g_clear_object(&self->database);
    if (db != NULL)
        self->database = g_object_ref(db);

    /*
     * The in-memory counter is kept.  A later load applies the new
     * database's floor with max(), so a floor below this counter
     * does not hand out an older generation.  Bump does not read
     * the database.  Attaching a database must not forget a floor
     * the load already applied: the yaml startup path applies, then
     * attaches.
     */
}

/* ========================================================================= */
/* What a save writes, and what a load restores                              */
/* ========================================================================= */

/*
 * Every conversation worth saving: the live sessions that have reached
 * their backend, and the parked ones.  Which of them is live is not
 * saved -- that is a matter of the limit, and the limit is re-applied
 * on load.
 */
static GPtrArray *
session_rows(LcSessionManager *self)
{
    GPtrArray      *rows;
    GHashTableIter  iter;
    gpointer        key;
    gpointer        value;

    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_session_free);

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        LcSession   *session = LC_SESSION(value);
        const gchar *sid;

        sid = lc_session_get_persistent_session_id(session);
        if (sid == NULL || sid[0] == '\0')
            continue;

        {
            LcDbSession *row;

            row = lc_db_session_new(
                (const gchar *)key, sid,
                lc_session_get_sender(session),
                lc_session_get_channel(session),
                lc_session_get_room(session),
                lc_session_get_prompt_preview(session),
                lc_session_get_created_at(session));
            row->last_activity = lc_session_get_last_activity(session);
            row->ai_logins = lc_session_dup_logins(session);
            g_ptr_array_add(rows, row);
        }
    }

    g_hash_table_iter_init(&iter, self->parked);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        LcParked    *parked = (LcParked *)value;
        LcDbSession *row = lc_db_session_copy(parked->row);

        row->last_activity = parked->last_activity;
        g_ptr_array_add(rows, row);
    }

    return rows;
}

/*
 * Restore one saved conversation: live while there is room, parked once
 * the limit is reached.  Restoring every row as a live session is what
 * used to fill the table on start -- and then drop every message from a
 * room that was not already in it.
 */
static void
session_restore_row(LcSessionManager *self, const LcDbSession *row)
{
    LcSession *session;

    /*
     * A key already live in this process (a second load) takes the
     * stored conversation in place.  Every other row is parked: a
     * restored session is idle by definition, and holding a slot for
     * it would fill the session limit with conversations nobody is
     * having (Since 0.33.0).  The key's next message resumes it.
     */
    session = lc_session_manager_get(self, row->session_key);
    if (session != NULL) {
        session_apply_row(session, row);
        return;
    }

    /* No conversation, nothing to resume: nothing to park */
    if (row->ai_session_id == NULL || row->ai_session_id[0] == '\0')
        return;

    {
        gint64 activity;

        /*
         * No stored clock loads as now.  Epoch 0 would expire every
         * old row on the first restart that reads it.
         */
        activity = row->last_activity > 0
            ? row->last_activity
            : g_get_real_time() / G_USEC_PER_SEC;
        g_hash_table_replace(self->parked,
            g_strdup(row->session_key),
            lc_parked_new(lc_db_session_copy(row),
                          activity,
                          ++self->park_clock));
    }
    session_cap_parked(self, NULL);
}

typedef struct {
    LcDbSession *row;
    guint        index;
} LcRestoreItem;

/* Newer clocks first.  A missing clock sorts as now.  Ties keep the
 * order the store returned, which is what older files already did. */
static int
restore_item_cmp(const void *a, const void *b)
{
    const LcRestoreItem *ia = a;
    const LcRestoreItem *ib = b;
    gint64 aa;
    gint64 bb;

    aa = ia->row->last_activity > 0 ? ia->row->last_activity : G_MAXINT64;
    bb = ib->row->last_activity > 0 ? ib->row->last_activity : G_MAXINT64;

    if (aa > bb)
        return -1;
    if (aa < bb)
        return 1;
    if (ia->index < ib->index)
        return -1;
    if (ia->index > ib->index)
        return 1;
    return 0;
}

/*
 * -1 disables expiration.  0 is a zero-length timeout, the same rule
 * the reaper uses, not a second spelling of "disabled".  A row with
 * no stored clock is not epoch 0.
 */
static gboolean
row_past_timeout(LcSessionManager *self, const LcDbSession *row)
{
    gint64 now;

    if (self->timeout_minutes == -1 || row->last_activity <= 0)
        return FALSE;

    now = g_get_real_time() / G_USEC_PER_SEC;
    return now - row->last_activity > (gint64)self->timeout_minutes * 60;
}

/*
 * Next persist generation, in the order this thread called it.
 * The stored floor is applied when a load is applied, from a read
 * the worker already did.  This function does not touch the database.
 * Before that apply, the counter is the wall clock.  Delivery does
 * not run until the load has been applied, and the apply still takes
 * the max, so a future floor wins for the next bump.  Once the floor
 * has been applied, only increment: a clock step back must not go
 * below a generation already handed out.
 */
static gint64
session_bump_generation(LcSessionManager *self)
{
    gint64 base;
    gint64 now;

    base = self->persist_generation;
    if (!self->persist_generation_loaded) {
        now = g_get_real_time();
        if (now > base)
            base = now;
    }

    base++;
    self->persist_generation = base;
    return base;
}

/*
 * active = 0 at a new generation, not DELETE.  The row is the history
 * of that key.  A snapshot taken before this call has a smaller
 * generation, and its upsert does not set the row active again.
 * File mode has no row to mark: session_persist_memory rewrites the
 * file from what is still held, at its own later generation.
 */
static void
session_deactivate_row(LcSessionManager *self, const gchar *key)
{
    gint64 generation;

    if (key == NULL)
        return;
    if (self->database == NULL || !lc_database_is_open(self->database))
        return;

    /*
     * The generation is taken here, on the thread that owns the
     * manager, so a snapshot queued after this forgets a smaller one.
     * The worker writes that pair.  It does not read the hash tables.
     * The stored floor was applied when the load finished.  This bump
     * does not touch the database.  A bump before that apply uses the
     * wall clock, and the apply still takes the max.
     */
    generation = session_bump_generation(self);
    store_enqueue_deactivate(self->database, key, generation);
}

typedef struct {
    gchar *dir;
} PersistWarn;

static void
on_persist_memory_saved(GObject *source, GAsyncResult *result, gpointer data)
{
    PersistWarn *warn = (PersistWarn *)data;
    GError      *error = NULL;

    if (!lc_session_manager_save_sessions_finish(LC_SESSION_MANAGER(source),
                                                 result, &error)) {
        g_warning("Could not rewrite sessions in %s: %s",
                  warn->dir,
                  error != NULL ? error->message : "unknown error");
        g_clear_error(&error);
    }

    g_free(warn->dir);
    g_free(warn);
}

/* File mode only.  Database rows are deactivated in place. */
static void
session_persist_memory(LcSessionManager *self)
{
    PersistWarn *warn;

    if (self->database != NULL && lc_database_is_open(self->database))
        return;
    if (self->persist_dir == NULL)
        return;

    /*
     * Same snapshot path as save_sessions_async, queued behind any
     * park write this thread already handed to the worker.  The
     * warning is delivered on this thread's main context when the
     * write finishes, which is where it used to be logged.
     */
    warn = g_new0(PersistWarn, 1);
    warn->dir = g_strdup(self->persist_dir);
    lc_session_manager_save_sessions_async(self, NULL,
                                           on_persist_memory_saved, warn);
}

/*
 * Restore @rows.  None comes back live (Since 0.33.0): a row is a
 * conversation that was idle when the process stopped, so it is parked
 * and counts against nothing until its key gets a message again.  Rows
 * are parked oldest-first, so the newest is parked last.  park_seq
 * grows as rows are parked, and the cap forgets the lowest seq: that
 * has to be the quietest row, not the newest.  A clock already past
 * timeout_minutes is removed from storage instead of being reloaded,
 * in its own pass before any row is parked.  The file rewrite waits
 * until the archive is loaded; doing it here would save an empty
 * archive.
 */
static void
session_restore_saved(LcSessionManager *self, GPtrArray *rows)
{
    LcRestoreItem *items;
    gboolean      *done;
    guint          i;
    guint          n;

    n = rows->len;
    if (n == 0)
        return;

    items = g_new(LcRestoreItem, n);
    done = g_new0(gboolean, n);
    for (i = 0; i < n; i++) {
        items[i].row = (LcDbSession *)g_ptr_array_index(rows, i);
        items[i].index = i;
    }
    qsort(items, n, sizeof(LcRestoreItem), restore_item_cmp);

    /* Expired rows first.  Both loops below only see live-eligible rows. */
    for (i = 0; i < n; i++) {
        LcDbSession *row = items[i].row;

        if (!row_past_timeout(self, row))
            continue;
        g_info("Not restoring session '%s': idle past timeout",
               row->session_key);
        session_deactivate_row(self, row->session_key);
        self->storage_dropped = TRUE;
        done[i] = TRUE;
    }

    /*
     * Every row parked, oldest first, so the newest is parked last and
     * the parked cap forgets the quietest.  i-- on a guint stops after
     * index 0.
     */
    for (i = n; i-- > 0; ) {
        if (done[i])
            continue;
        session_restore_row(self, items[i].row);
    }

    g_free(done);
    g_free(items);
}

/* ========================================================================= */
/* Database-backed persistence                                               */
/* ========================================================================= */

static gboolean
save_one_session_row(LcDatabase *database, LcDbSession *row,
                     gint64 generation, GError **error)
{
    /*
     * last_activity rides in the same statement.  A second update
     * after a lost comparison would fail when the row is not there,
     * and would touch a row a newer deactivation already owns.
     */
    return lc_database_save_session_generation(database,
            row->session_key, row->ai_session_id,
            row->sender, row->channel, row->room,
            row->prompt_preview, row->created_at,
            row->last_activity, generation, error) &&
        lc_database_set_session_logins(database, row->session_key,
            row->ai_session_id, row->ai_logins, error);
}

static GPtrArray *
archive_rows_copy(LcSessionManager *self)
{
    GPtrArray *rows;
    guint      ai;

    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_archived_session_free);

    for (ai = 0; ai < self->session_archive->len; ai++) {
        LcArchivedSession   *a;
        LcDbArchivedSession *row;

        a = (LcArchivedSession *)g_ptr_array_index(
            self->session_archive, ai);
        row = lc_db_archived_session_new(a->key, a->ai_session_id,
                                         a->prompt_preview, a->created_at,
                                         a->closed_at);
        row->ai_logins = g_strdup(a->ai_logins);
        g_ptr_array_add(rows, row);
    }

    return rows;
}

static gboolean
save_sessions_to_db(LcSessionManager *self, gint64 generation, GError **error)
{
    g_autoptr(GPtrArray) rows = session_rows(self);
    g_autoptr(GPtrArray) archived = NULL;
    guint                i;

    for (i = 0; i < rows->len; i++) {
        LcDbSession *row = (LcDbSession *)g_ptr_array_index(rows, i);

        if (!save_one_session_row(self->database, row, generation, error))
            return FALSE;
    }

    /*
     * One generation for the rows and the archive.  An older snapshot
     * does not delete archive entries this generation stored.
     */
    archived = archive_rows_copy(self);
    return lc_database_replace_archived_generation(self->database,
                                                   archived, generation,
                                                   error);
}

/*
 * LoadResult:
 *
 * Rows the store worker read.  Allocated on the calling thread and
 * filled by the worker.  The worker does not apply them and does not
 * touch the manager's hash tables.  sessions and archived are owned.
 */
typedef struct {
    GPtrArray *sessions;        /* LcDbSession, owned */
    GPtrArray *archived;        /* LcDbArchivedSession, owned */
    gboolean   from_yaml;
    gboolean   from_database;
    gboolean   migrate_failed;
    gchar     *origin;
    gboolean   have_floor;
    gint64     floor;
} LoadResult;

static void
load_result_free(LoadResult *result)
{
    if (result == NULL)
        return;

    if (result->sessions != NULL)
        g_ptr_array_unref(result->sessions);
    if (result->archived != NULL)
        g_ptr_array_unref(result->archived);
    g_free(result->origin);
    g_free(result);
}

static void
store_steal_into(GPtrArray *dest, GPtrArray *src)
{
    guint i;

    g_ptr_array_set_free_func(src, NULL);
    for (i = 0; i < src->len; i++)
        g_ptr_array_add(dest, g_ptr_array_index(src, i));
    g_ptr_array_unref(src);
}

/*
 * Parse sessions.yaml into owned row copies.  A missing document or a
 * root that is not a mapping is success and leaves the arrays empty,
 * which is what a first-run file used to do.  A parser error is not.
 */
static gboolean
store_parse_yaml(const gchar *filepath,
                 GPtrArray   *sessions,
                 GPtrArray   *archived,
                 GError     **error)
{
    YamlParser  *parser;
    YamlNode    *root_node;
    YamlMapping *root;
    YamlNode    *sessions_node;
    GError      *local_error = NULL;
    guint        i;
    guint        count;

    parser = yaml_parser_new();
    if (!lc_guarded_yaml_load(parser, filepath, &local_error)) {
        g_object_unref(parser);
        g_propagate_error(error, local_error);
        return FALSE;
    }

    root_node = yaml_parser_get_root(parser);
    if (root_node == NULL ||
        yaml_node_get_node_type(root_node) != YAML_NODE_MAPPING) {
        g_object_unref(parser);
        return TRUE;
    }

    root = yaml_node_get_mapping(root_node);
    sessions_node = yaml_mapping_get_member(root, "sessions");
    if (sessions_node != NULL &&
        yaml_node_get_node_type(sessions_node) == YAML_NODE_MAPPING)
    {
        YamlMapping *sessions_map;

        sessions_map = yaml_node_get_mapping(sessions_node);
        count = yaml_mapping_get_size(sessions_map);
        for (i = 0; i < count; i++) {
            const gchar *session_key;
            YamlNode    *value_node;
            LcDbSession *row = NULL;

            session_key = yaml_mapping_get_key(sessions_map, i);
            value_node = yaml_mapping_get_member(sessions_map, session_key);
            if (session_key == NULL || value_node == NULL)
                continue;

            if (yaml_node_get_node_type(value_node) == YAML_NODE_SCALAR) {
                row = lc_db_session_new(session_key,
                                        yaml_node_get_string(value_node),
                                        NULL, NULL, NULL, NULL, 0);
            } else if (yaml_node_get_node_type(value_node) == YAML_NODE_MAPPING) {
                YamlMapping *entry;

                entry = yaml_node_get_mapping(value_node);
                row = lc_db_session_new(session_key,
                    yaml_mapping_get_string_member(entry, "ai_session_id"),
                    yaml_mapping_get_string_member(entry, "sender"),
                    yaml_mapping_get_string_member(entry, "channel"),
                    yaml_mapping_get_string_member(entry, "room"),
                    yaml_mapping_get_string_member(entry, "prompt_preview"),
                    yaml_mapping_has_member(entry, "created_at")
                        ? yaml_mapping_get_int_member(entry, "created_at")
                        : 0);
                if (yaml_mapping_has_member(entry, "last_activity"))
                    row->last_activity = yaml_mapping_get_int_member(
                        entry, "last_activity");
                row->ai_logins = g_strdup(
                    yaml_mapping_get_string_member(entry, "ai_logins"));
            }

            if (row != NULL)
                g_ptr_array_add(sessions, row);
        }
    }

    {
        YamlNode *archive_node;

        archive_node = yaml_mapping_get_member(root, "session_archive");
        if (archive_node != NULL &&
            yaml_node_get_node_type(archive_node) == YAML_NODE_SEQUENCE)
        {
            YamlSequence *archive_seq;
            guint         ac;
            guint         acount;

            archive_seq = yaml_node_get_sequence(archive_node);
            acount = yaml_sequence_get_length(archive_seq);
            for (ac = 0; ac < acount; ac++) {
                YamlNode    *elem;
                YamlMapping *ae;
                const gchar *akey;
                const gchar *asid;
                LcDbArchivedSession *arow;

                elem = yaml_sequence_get_element(archive_seq, ac);
                if (elem == NULL ||
                    yaml_node_get_node_type(elem) != YAML_NODE_MAPPING)
                    continue;

                ae = yaml_node_get_mapping(elem);
                akey = yaml_mapping_get_string_member(ae, "key");
                asid = yaml_mapping_get_string_member(ae, "ai_session_id");
                if (akey == NULL || asid == NULL)
                    continue;

                arow = lc_db_archived_session_new(
                    akey, asid,
                    yaml_mapping_get_string_member(ae, "prompt_preview"),
                    yaml_mapping_has_member(ae, "created_at")
                        ? yaml_mapping_get_int_member(ae, "created_at") : 0,
                    yaml_mapping_has_member(ae, "closed_at")
                        ? yaml_mapping_get_int_member(ae, "closed_at") : 0);
                arow->ai_logins = g_strdup(
                    yaml_mapping_get_string_member(ae, "ai_logins"));
                g_ptr_array_add(archived, arow);
            }
        }
    }

    g_object_unref(parser);
    return TRUE;
}

/*
 * Highest generation already stored.  A failed read warns and leaves
 * have_floor clear: the load still succeeds, and the apply falls
 * back to the wall clock.  No read when there is no open database.
 */
static void
store_read_floor(LoadResult *result, LcDatabase *database)
{
    gint64  floor = 0;
    GError *error = NULL;

    if (database == NULL || !lc_database_is_open(database))
        return;

    if (!lc_database_persist_generation_floor(database, &floor, &error)) {
        g_warning("Could not read the persist generation: %s",
                  error != NULL ? error->message : "unknown error");
        g_clear_error(&error);
        return;
    }

    result->have_floor = TRUE;
    result->floor = floor;
}

/*
 * Read the store into @result.  @database and @persist_dir are the
 * worker's copies.  An empty database plus sessions.yaml, when
 * migration is allowed, becomes a YAML read and from_yaml is set so
 * the caller can apply it before attaching the database.
 */
static gboolean
store_fill_load(LoadResult  *result,
                LcDatabase  *database,
                const gchar *persist_dir,
                gboolean     allow_yaml_migrate,
                GError     **error)
{
    g_autofree gchar *yaml_path = NULL;

    result->sessions = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_session_free);
    result->archived = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_archived_session_free);

    if (persist_dir != NULL)
        yaml_path = g_build_filename(persist_dir, SESSION_PERSIST_FILENAME,
                                     NULL);

    if (database != NULL && lc_database_is_open(database)) {
        GPtrArray *rows;
        GError    *local = NULL;

        rows = lc_database_load_sessions(database, &local);
        if (rows == NULL) {
            g_propagate_error(error, local);
            return FALSE;
        }

        if (allow_yaml_migrate && rows->len == 0 &&
            yaml_path != NULL &&
            lc_guarded_exists(yaml_path))
        {
            gboolean parsed;

            g_ptr_array_unref(rows);
            result->from_yaml = TRUE;
            result->migrate_failed = TRUE;
            result->origin = g_strdup(yaml_path);
            parsed = store_parse_yaml(yaml_path, result->sessions,
                                      result->archived, error);
            if (parsed) {
                result->migrate_failed = FALSE;
                store_read_floor(result, database);
            }
            return parsed;
        }

        store_steal_into(result->sessions, rows);

        {
            GPtrArray *archived;

            archived = lc_database_load_archived_sessions(database, &local);
            if (archived == NULL) {
                g_propagate_error(error, local);
                return FALSE;
            }
            store_steal_into(result->archived, archived);
        }

        result->from_database = TRUE;
        result->origin = g_strdup("database");
        store_read_floor(result, database);
        return TRUE;
    }

    if (yaml_path == NULL)
        return TRUE;
    if (!lc_guarded_exists(yaml_path))
        return TRUE;

    result->origin = g_strdup(yaml_path);
    return store_parse_yaml(yaml_path, result->sessions,
                            result->archived, error);
}

/*
 * The worker's floor, the counter already handed out, and the wall
 * clock.  The greatest of those is the base for the next bump.
 * have_floor clear (yaml only, or the read failed) still marks the
 * counter loaded, so a later bump does not query the database.
 * Runs before restore: a cap drop during restore bumps above this.
 */
static void
session_apply_persist_floor(LcSessionManager *self, LoadResult *result)
{
    gint64 base;
    gint64 now;

    base = self->persist_generation;
    if (result->have_floor && result->floor > base)
        base = result->floor;
    now = g_get_real_time();
    if (now > base)
        base = now;
    self->persist_generation = base;
    self->persist_generation_loaded = TRUE;
}

/*
 * Apply a worker's copies on the thread that owns @self.  Expired and
 * over-cap rows enqueue their own store jobs from here; they are not
 * written before this returns.
 */
static void
session_apply_load_result(LcSessionManager *self, LoadResult *result)
{
    guint n_sessions = 0;
    guint n_archived = 0;
    guint i;

    if (result == NULL)
        return;

    session_apply_persist_floor(self, result);
    self->storage_dropped = FALSE;
    if (result->sessions != NULL) {
        n_sessions = result->sessions->len;
        if (n_sessions > 0)
            session_restore_saved(self, result->sessions);
    }
    if (result->archived != NULL) {
        n_archived = result->archived->len;
        for (i = 0; i < n_archived; i++) {
            LcDbArchivedSession *a;

            a = (LcDbArchivedSession *)g_ptr_array_index(result->archived, i);
            /* An id that was refused leaves nothing to go back to. */
            if (a->ai_session_id == NULL)
                continue;
            g_ptr_array_add(self->session_archive,
                lc_archived_session_new(
                    a->key, a->ai_session_id, a->prompt_preview,
                    a->created_at, a->closed_at, a->ai_logins));
        }
    }

    if (result->from_database && !result->from_yaml) {
        g_info("Restored %u session(s) from database (%u parked)",
               n_sessions, g_hash_table_size(self->parked));
        g_info("Restored %u archived session(s) from database",
               n_archived);
    } else if (result->origin != NULL) {
        g_info("Restored %u session(s) from %s (%u parked)",
               n_sessions, result->origin,
               g_hash_table_size(self->parked));
        if (n_archived > 0)
            g_info("Restored %u archived session(s) from %s",
                   n_archived, result->origin);
    }

    /* After the archive is in memory, so a file rewrite keeps it. */
    if (self->storage_dropped)
        session_persist_memory(self);
    self->storage_dropped = FALSE;
}

/* ========================================================================= */
/* Async save snapshot                                                       */
/* ========================================================================= */

/*
 * Test seam.  One process, one worker pause.  The worker that finds
 * the pause armed waits before it writes, then clears the arm so the
 * next save in this process does not wait.  Static storage is enough:
 * the tests share a process, and nothing here is per manager.
 *
 * note_queued() runs on the calling thread before the worker is
 * started.  note_finished() runs on every worker exit.  Waiting for
 * idle before the worker is released deadlocks: the count stays up
 * until the worker leaves this pause.
 */
static GMutex   save_worker_mu;
static GCond    save_worker_cond;
static gboolean save_worker_armed;
static gboolean save_worker_reached;
static gboolean save_worker_release;
static guint    save_worker_inflight;
static gint     store_delay_ms;
static gint     store_shutdown_bound_ms;

static void
save_worker_note_queued(void)
{
    g_mutex_lock(&save_worker_mu);
    save_worker_inflight++;
    g_mutex_unlock(&save_worker_mu);
}

static void
save_worker_pause_if_armed(void)
{
    gint64 end;

    g_mutex_lock(&save_worker_mu);
    if (save_worker_armed) {
        save_worker_reached = TRUE;
        g_cond_broadcast(&save_worker_cond);
        end = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
        while (save_worker_armed && !save_worker_release) {
            if (!g_cond_wait_until(&save_worker_cond, &save_worker_mu, end)) {
                save_worker_armed = FALSE;
                save_worker_release = FALSE;
                save_worker_reached = FALSE;
                g_mutex_unlock(&save_worker_mu);
                g_error("session save worker pause timed out");
                return;
            }
        }
        save_worker_armed = FALSE;
        save_worker_release = FALSE;
        save_worker_reached = FALSE;
    }
    g_mutex_unlock(&save_worker_mu);
}

static void
save_worker_note_finished(void)
{
    g_mutex_lock(&save_worker_mu);
    if (save_worker_inflight > 0)
        save_worker_inflight--;
    g_cond_broadcast(&save_worker_cond);
    g_mutex_unlock(&save_worker_mu);
}

#ifndef __GI_SCANNER__

void
lc_session_manager_test_pause_save_worker(gboolean pause)
{
    g_mutex_lock(&save_worker_mu);
    save_worker_armed = pause;
    if (!pause) {
        save_worker_release = TRUE;
        g_cond_broadcast(&save_worker_cond);
    } else {
        save_worker_release = FALSE;
        save_worker_reached = FALSE;
    }
    g_mutex_unlock(&save_worker_mu);
}

void
lc_session_manager_test_wait_save_worker_paused(void)
{
    gint64 end;

    end = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
    g_mutex_lock(&save_worker_mu);
    while (save_worker_armed && !save_worker_reached) {
        if (!g_cond_wait_until(&save_worker_cond, &save_worker_mu, end)) {
            g_mutex_unlock(&save_worker_mu);
            g_error("timed out waiting for the session save worker");
            return;
        }
    }
    g_mutex_unlock(&save_worker_mu);
}

void
lc_session_manager_test_release_save_worker(void)
{
    g_mutex_lock(&save_worker_mu);
    save_worker_release = TRUE;
    g_cond_broadcast(&save_worker_cond);
    g_mutex_unlock(&save_worker_mu);
}

void
lc_session_manager_test_wait_save_worker_idle(void)
{
    gint64 end;

    end = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
    g_mutex_lock(&save_worker_mu);
    while (save_worker_inflight > 0) {
        if (!g_cond_wait_until(&save_worker_cond, &save_worker_mu, end)) {
            g_mutex_unlock(&save_worker_mu);
            g_error("timed out waiting for the session save worker to finish");
            return;
        }
    }
    g_mutex_unlock(&save_worker_mu);
}

gboolean
lc_session_manager_test_wait_save_worker_paused_for(guint timeout_ms)
{
    gint64   end;
    gboolean reached;

    end = g_get_monotonic_time()
        + (gint64)timeout_ms * G_TIME_SPAN_MILLISECOND;
    g_mutex_lock(&save_worker_mu);
    while (save_worker_armed && !save_worker_reached) {
        if (!g_cond_wait_until(&save_worker_cond, &save_worker_mu, end))
            break;
    }
    reached = save_worker_reached;
    g_mutex_unlock(&save_worker_mu);
    return reached;
}

void
lc_session_manager_test_set_store_delay_ms(guint delay_ms)
{
    g_atomic_int_set(&store_delay_ms, (gint)delay_ms);
}

/*
 * Shorten the shutdown barrier.  0 keeps the default.  The
 * synchronous load does not read this: its bound stays 10 seconds.
 */
void
lc_session_manager_test_set_shutdown_bound_ms(guint bound_ms)
{
    g_atomic_int_set(&store_shutdown_bound_ms, (gint)bound_ms);
}

guint
lc_session_manager_test_store_inflight(void)
{
    guint n;

    g_mutex_lock(&save_worker_mu);
    n = save_worker_inflight;
    g_mutex_unlock(&save_worker_mu);
    return n;
}

#endif /* __GI_SCANNER__ */

/*
 * LcSaveSnapshot:
 *
 * Deep copy of the session rows, taken on the calling thread before
 * the worker writes.  generation was allocated before the copy, so a
 * deactivation that runs after this snapshot has a greater one.
 * database is a ref.  file_gate is borrowed from the manager; the
 * GTask keeps that manager alive until the worker returns.
 */
typedef struct {
    LcDatabase  *database;
    GPtrArray   *sessions;      /* LcDbSession* (owned) */
    GPtrArray   *archived;      /* LcDbArchivedSession* (owned) */
    gint64       generation;
    gchar       *persist_dir;
    LcFileGate  *file_gate;
} LcSaveSnapshot;

static void
lc_save_snapshot_free(LcSaveSnapshot *snap)
{
    if (snap == NULL)
        return;

    g_clear_object(&snap->database);
    if (snap->sessions != NULL)
        g_ptr_array_unref(snap->sessions);
    if (snap->archived != NULL)
        g_ptr_array_unref(snap->archived);
    g_free(snap->persist_dir);
    g_slice_free(LcSaveSnapshot, snap);
}

static LcSaveSnapshot *
lc_save_snapshot_new(LcSessionManager *self)
{
    LcSaveSnapshot *snap;

    snap = g_slice_new0(LcSaveSnapshot);
    snap->generation = session_bump_generation(self);

    if (self->database != NULL && lc_database_is_open(self->database))
        snap->database = g_object_ref(self->database);
    else if (self->persist_dir != NULL) {
        snap->persist_dir = g_strdup(self->persist_dir);
        snap->file_gate = &self->file_gate;
    }

    snap->sessions = session_rows(self);
    snap->archived = archive_rows_copy(self);
    return snap;
}

/* sessions.yaml from copies already taken.  Does not touch the manager. */
static gboolean
write_sessions_yaml(const gchar *dir,
                    GPtrArray   *rows,
                    GPtrArray   *archived,
                    gint64       generation,
                    GError     **error)
{
    guint             ri;
    YamlMapping      *root;
    YamlMapping      *sessions_map;
    YamlDocument     *doc;
    YamlGenerator    *gen;
    YamlNode         *root_node;
    g_autofree gchar *filepath = NULL;
    gboolean          ret;

    if (lc_guarded_mkdir(dir, 0755) != 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Failed to create persist directory: %s", dir);
        return FALSE;
    }

    root = yaml_mapping_new();
    sessions_map = yaml_mapping_new();
    /*
     * Informational only.  Load does not read this key.  The file
     * gate remembers the generation it committed, in this process.
     * A database floor is read on the store worker during the load
     * and applied on the owning thread.  The key lets a dump show
     * which generation wrote the file.
     */
    yaml_mapping_set_int_member(root, "persist_generation", generation);

    for (ri = 0; ri < rows->len; ri++) {
        LcDbSession *row = (LcDbSession *)g_ptr_array_index(rows, ri);
        YamlMapping *entry;

        entry = yaml_mapping_new();
        yaml_mapping_set_string_member(entry, "ai_session_id",
                                       row->ai_session_id);

        if (row->sender != NULL)
            yaml_mapping_set_string_member(entry, "sender", row->sender);
        if (row->channel != NULL)
            yaml_mapping_set_string_member(entry, "channel", row->channel);
        if (row->room != NULL)
            yaml_mapping_set_string_member(entry, "room", row->room);
        if (row->prompt_preview != NULL)
            yaml_mapping_set_string_member(entry, "prompt_preview",
                                           row->prompt_preview);
        if (row->created_at > 0)
            yaml_mapping_set_int_member(entry, "created_at",
                                        row->created_at);
        if (row->last_activity > 0)
            yaml_mapping_set_int_member(entry, "last_activity",
                                        row->last_activity);
        if (row->ai_logins != NULL)
            yaml_mapping_set_string_member(entry, "ai_logins",
                                           row->ai_logins);

        yaml_mapping_set_mapping_member(sessions_map, row->session_key,
                                         entry);
        yaml_mapping_unref(entry);
    }

    yaml_mapping_set_mapping_member(root, "sessions", sessions_map);
    yaml_mapping_unref(sessions_map);

    if (archived->len > 0) {
        YamlSequence *archive_seq;
        guint         ai;

        archive_seq = yaml_sequence_new();
        for (ai = 0; ai < archived->len; ai++) {
            LcDbArchivedSession *a;
            YamlMapping         *ae;
            YamlNode            *ae_node;

            a = (LcDbArchivedSession *)g_ptr_array_index(archived, ai);

            ae = yaml_mapping_new();
            yaml_mapping_set_string_member(ae, "key", a->key);
            yaml_mapping_set_string_member(ae, "ai_session_id",
                                            a->ai_session_id);
            if (a->prompt_preview != NULL)
                yaml_mapping_set_string_member(ae, "prompt_preview",
                                                a->prompt_preview);
            if (a->created_at > 0)
                yaml_mapping_set_int_member(ae, "created_at",
                                             a->created_at);
            if (a->closed_at > 0)
                yaml_mapping_set_int_member(ae, "closed_at",
                                             a->closed_at);
            if (a->ai_logins != NULL)
                yaml_mapping_set_string_member(ae, "ai_logins",
                                               a->ai_logins);

            ae_node = yaml_node_new_mapping(ae);
            yaml_sequence_add_element(archive_seq, ae_node);
            yaml_node_unref(ae_node);
            yaml_mapping_unref(ae);
        }

        yaml_mapping_set_sequence_member(root, "session_archive",
                                          archive_seq);
        yaml_sequence_unref(archive_seq);
    }

    root_node = yaml_node_new_mapping(root);
    doc = yaml_document_new_with_root(root_node);
    yaml_node_unref(root_node);
    yaml_mapping_unref(root);

    gen = yaml_generator_new();
    yaml_generator_set_document(gen, doc);

    filepath = g_build_filename(dir, SESSION_PERSIST_FILENAME, NULL);
    ret = lc_guarded_yaml_save(gen, filepath, error);

    g_object_unref(gen);
    g_object_unref(doc);

    if (ret)
        g_info("Persisted %u session(s) + %u archived to %s",
               rows->len, archived->len, filepath);

    return ret;
}

/*
 * Check and write under the file mutex.  A generation already
 * committed is newer than this snapshot, and the file stays.
 */
static gboolean
file_commit(LcFileGate  *gate,
            const gchar *dir,
            GPtrArray   *rows,
            GPtrArray   *archived,
            gint64       generation,
            GError     **error)
{
    gboolean skip;
    gboolean ok;

    g_mutex_lock(&gate->mu);
    skip = gate->committed > generation;
    if (skip)
        ok = TRUE;
    else
        ok = write_sessions_yaml(dir, rows, archived, generation, error);
    if (!skip && ok)
        gate->committed = generation;
    g_mutex_unlock(&gate->mu);
    return ok;
}

static gboolean
apply_db_snapshot(LcSaveSnapshot *snap, GError **error)
{
    guint i;

    for (i = 0; i < snap->sessions->len; i++) {
        LcDbSession *row;

        row = (LcDbSession *)g_ptr_array_index(snap->sessions, i);
        if (!save_one_session_row(snap->database, row,
                                  snap->generation, error))
            return FALSE;
    }

    return lc_database_replace_archived_generation(snap->database,
                                                   snap->archived,
                                                   snap->generation,
                                                   error);
}

/* ========================================================================= */
/* One serial store worker                                                  */
/*                                                                          */
/* Every session-store read and write except the synchronous save and the  */
/* synchronous drop is a job on this queue, in the order the owning thread */
/* queued it -- lc_session_manager_drop_async()'s storage half included.   */
/* A pool would let a later save pass a park write.  The                   */
/* worker never touches the manager's hash tables: a save job carries the  */
/* snapshot already taken, a deactivate carries the key and generation, a  */
/* load job fills a LoadResult the caller allocated.                       */
/* ========================================================================= */

typedef enum {
    STORE_JOB_SAVE = 1,
    STORE_JOB_DEACTIVATE,
    STORE_JOB_LOAD,
    STORE_JOB_RENAME,
    STORE_JOB_BARRIER,
    STORE_JOB_DROP
} StoreJobKind;

/*
 * Heap wait shared by a barrier or a synchronous load and the worker.
 * A timeout sets abandoned and returns without freeing: the worker
 * still owns the mutex and, for a load, the LoadResult.  The worker
 * frees both when it sees abandoned.  The waiter frees them only
 * after done is set.
 */
typedef struct {
    GMutex   mu;
    GCond    cond;
    gboolean done;
    gboolean abandoned;
    GError  *error;
} StoreWait;

typedef struct {
    StoreJobKind  kind;
    GTask        *task;
    LcDatabase   *database;
    gchar        *key;
    gint64        generation;
    gchar        *persist_dir;
    gboolean      allow_yaml_migrate;
    LoadResult   *load;
    StoreWait    *wait;
    gchar        *rename_from;
    gchar        *rename_to;
} StoreJob;

static GAsyncQueue *store_queue;
static GMutex       store_init_mu;
static GThread     *store_thread;
static GThread     *store_thread_self;

static void save_snapshot_execute(GTask *task);
static void store_execute(StoreJob *job);
static void store_submit(StoreJob *job);

static void
store_job_free(StoreJob *job)
{
    if (job == NULL)
        return;

    g_clear_object(&job->task);
    g_clear_object(&job->database);
    g_free(job->key);
    g_free(job->persist_dir);
    g_free(job->rename_from);
    g_free(job->rename_to);
    /* wait and load belong to the waiter, or to the worker on abandon. */
    g_free(job);
}

static StoreWait *
store_wait_new(void)
{
    StoreWait *wait;

    wait = g_new0(StoreWait, 1);
    g_mutex_init(&wait->mu);
    g_cond_init(&wait->cond);
    return wait;
}

static void
store_wait_free(StoreWait *wait)
{
    if (wait == NULL)
        return;

    g_clear_error(&wait->error);
    g_mutex_clear(&wait->mu);
    g_cond_clear(&wait->cond);
    g_free(wait);
}

/*
 * TRUE when the worker finished.  FALSE when this side abandoned
 * @wait: the caller must not free it.
 * A signal that lands as the clock expires is not an abandon.
 */
static gboolean
store_wait_until_done(StoreWait *wait, gint64 bound_us)
{
    gint64   end;
    gboolean timed_out = FALSE;

    end = g_get_monotonic_time() + bound_us;
    g_mutex_lock(&wait->mu);
    while (!wait->done) {
        if (!g_cond_wait_until(&wait->cond, &wait->mu, end)) {
            if (wait->done)
                break;
            wait->abandoned = TRUE;
            timed_out = TRUE;
            break;
        }
    }
    g_mutex_unlock(&wait->mu);
    return !timed_out;
}

static void
store_delay_if_set(void)
{
    gint ms;

    ms = g_atomic_int_get(&store_delay_ms);
    if (ms > 0)
        g_usleep((gulong)ms * G_USEC_PER_SEC / 1000);
}

static void
store_do_deactivate(StoreJob *job)
{
    GError *error = NULL;

    if (!lc_database_deactivate_session_generation(job->database, job->key,
                                                   job->generation, &error)) {
        g_warning("Could not deactivate session '%s': %s",
                  job->key,
                  error != NULL ? error->message : "unknown error");
        g_clear_error(&error);
    }
}

static void
store_do_load(StoreJob *job)
{
    GError  *error = NULL;
    gboolean ok;

    if (job->task != NULL && g_task_return_error_if_cancelled(job->task))
        return;

    ok = store_fill_load(job->load, job->database, job->persist_dir,
                         job->allow_yaml_migrate, &error);
    if (job->task != NULL) {
        if (ok)
            g_task_return_boolean(job->task, TRUE);
        else {
            if (error == NULL)
                g_set_error_literal(&error, LC_ERROR, LC_ERROR_CONFIG_IO,
                                    "Session load failed");
            g_task_return_error(job->task, error);
        }
        return;
    }

    g_mutex_lock(&job->wait->mu);
    if (job->wait->abandoned) {
        g_mutex_unlock(&job->wait->mu);
        load_result_free(job->load);
        job->load = NULL;
        g_clear_error(&error);
        store_wait_free(job->wait);
        job->wait = NULL;
        return;
    }
    if (!ok) {
        if (error == NULL)
            g_set_error_literal(&error, LC_ERROR, LC_ERROR_CONFIG_IO,
                                "Session load failed");
        g_propagate_error(&job->wait->error, error);
    }
    job->wait->done = TRUE;
    g_cond_signal(&job->wait->cond);
    g_mutex_unlock(&job->wait->mu);
}

static void
store_do_rename(StoreJob *job)
{
    GError  *error = NULL;
    gboolean ok = FALSE;

    if (g_task_return_error_if_cancelled(job->task))
        return;

    if (lc_guarded_rename(job->rename_from, job->rename_to) == 0)
        ok = TRUE;
    else
        g_set_error(&error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Could not rename %s to %s",
                    job->rename_from, job->rename_to);

    if (ok)
        g_task_return_boolean(job->task, TRUE);
    else
        g_task_return_error(job->task, error);
}

/*
 * The storage half of lc_session_manager_drop_async() in database mode:
 * the tombstone at the generation the owning thread allocated.  The task
 * returns whether there was an active row to drop.
 */
static void
store_do_drop(StoreJob *job)
{
    GError  *error = NULL;
    gboolean existed = FALSE;

    if (!lc_database_drop_session_generation(job->database, job->key,
                                             job->generation, &existed,
                                             &error))
    {
        if (error == NULL)
            g_set_error(&error, LC_ERROR, LC_ERROR_DATABASE,
                        "Could not drop session '%s'", job->key);
        g_task_return_error(job->task, error);
        return;
    }

    g_task_return_boolean(job->task, existed);
}

/*
 * One job.  Barriers are instant: a drain must not take the one-shot
 * pause or the test delay, or a sync load behind a paused save deadlocks
 * and every idle wait sleeps.
 */
static void
store_execute(StoreJob *job)
{
    gboolean real;

    real = job->kind != STORE_JOB_BARRIER;
    if (real)
        save_worker_pause_if_armed();
    if (real)
        store_delay_if_set();

    switch (job->kind) {
    case STORE_JOB_SAVE:
        save_snapshot_execute(job->task);
        break;
    case STORE_JOB_DEACTIVATE:
        store_do_deactivate(job);
        break;
    case STORE_JOB_LOAD:
        store_do_load(job);
        break;
    case STORE_JOB_RENAME:
        store_do_rename(job);
        break;
    case STORE_JOB_DROP:
        store_do_drop(job);
        break;
    case STORE_JOB_BARRIER:
        g_mutex_lock(&job->wait->mu);
        if (job->wait->abandoned) {
            g_mutex_unlock(&job->wait->mu);
            store_wait_free(job->wait);
            job->wait = NULL;
            break;
        }
        job->wait->done = TRUE;
        g_cond_signal(&job->wait->cond);
        g_mutex_unlock(&job->wait->mu);
        break;
    default:
        break;
    }

    save_worker_note_finished();
}

static gpointer
store_thread_main(gpointer data)
{
    (void)data;

    store_thread_self = g_thread_self();
    for (;;) {
        StoreJob *job;

        job = (StoreJob *)g_async_queue_pop(store_queue);
        store_execute(job);
        store_job_free(job);
    }

    return NULL;
}

static void
store_ensure(void)
{
    g_mutex_lock(&store_init_mu);
    if (store_queue == NULL) {
        store_queue = g_async_queue_new();
        store_thread = g_thread_new("lc-session-store", store_thread_main,
                                    NULL);
    }
    g_mutex_unlock(&store_init_mu);
}

static void
store_submit(StoreJob *job)
{
    /* Counted before the job can finish, or idle-wait misses it. */
    save_worker_note_queued();
    store_ensure();
    g_async_queue_push(store_queue, job);
}

static void
store_enqueue_deactivate(LcDatabase *database,
                         const gchar *key,
                         gint64 generation)
{
    StoreJob *job;

    job = g_new0(StoreJob, 1);
    job->kind = STORE_JOB_DEACTIVATE;
    job->database = g_object_ref(database);
    job->key = g_strdup(key);
    job->generation = generation;
    store_submit(job);
}

#define STORE_SYNC_BOUND_US     ((gint64)10 * G_TIME_SPAN_SECOND)
#define STORE_SHUTDOWN_BOUND_US ((gint64)60 * G_TIME_SPAN_SECOND)

static gint64
store_shutdown_bound_us(void)
{
    gint ms;

    ms = g_atomic_int_get(&store_shutdown_bound_ms);
    if (ms > 0)
        return (gint64)ms * G_TIME_SPAN_MILLISECOND;
    return STORE_SHUTDOWN_BOUND_US;
}

/*
 * TRUE when every job queued so far has finished.  FALSE on timeout:
 * the barrier job is abandoned for the worker to free, and @still
 * (when non-NULL) is how many jobs were still in flight, including
 * this barrier.  The count is taken after the wait mutex is released.
 */
static gboolean
store_barrier_wait_bound(gint64 bound_us, guint *still)
{
    StoreJob  *job;
    StoreWait *wait;

    if (store_thread_self != NULL && g_thread_self() == store_thread_self) {
        g_warning("session store barrier called on the store thread");
        return TRUE;
    }

    /* Nothing has ever been queued. */
    if (store_queue == NULL)
        return TRUE;

    wait = store_wait_new();
    job = g_new0(StoreJob, 1);
    job->kind = STORE_JOB_BARRIER;
    job->wait = wait;
    store_submit(job);

    if (store_wait_until_done(wait, bound_us)) {
        store_wait_free(wait);
        return TRUE;
    }

    if (still != NULL) {
        g_mutex_lock(&save_worker_mu);
        *still = save_worker_inflight;
        g_mutex_unlock(&save_worker_mu);
    }
    return FALSE;
}

/*
 * Shutdown only.  A slow disk must not abort the process and drop
 * the writes this wait exists to keep.  Past the bound, name how
 * many jobs are still queued and continue.
 */
static void
store_barrier_wait_shutdown(void)
{
    guint left = 0;

    if (store_barrier_wait_bound(store_shutdown_bound_us(), &left))
        return;

    g_warning("%u session store job(s) still queued after the shutdown wait",
              left);
}

void
lc_session_manager_flush_store(LcSessionManager *self)
{
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    store_barrier_wait_shutdown();
}

static void
session_load_submit(LcSessionManager   *self,
                    LcDatabase         *database,
                    const gchar        *persist_dir,
                    gboolean            allow_yaml_migrate,
                    GCancellable       *cancellable,
                    GAsyncReadyCallback callback,
                    gpointer            user_data,
                    GTask             **task_out)
{
    GTask      *task;
    LoadResult *result;
    StoreJob   *job;
    gboolean    have_db;

    have_db = database != NULL && lc_database_is_open(database);
    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, lc_session_manager_load_sessions_async);

    if (!have_db && persist_dir == NULL) {
        g_task_return_boolean(task, TRUE);
        if (task_out != NULL)
            *task_out = task;
        else
            g_object_unref(task);
        return;
    }

    result = g_new0(LoadResult, 1);
    g_task_set_task_data(task, result, (GDestroyNotify)load_result_free);

    job = g_new0(StoreJob, 1);
    job->kind = STORE_JOB_LOAD;
    job->task = g_object_ref(task);
    job->load = result;
    job->persist_dir = g_strdup(persist_dir);
    job->allow_yaml_migrate = allow_yaml_migrate;
    if (have_db)
        job->database = g_object_ref(database);
    store_submit(job);

    if (task_out != NULL)
        *task_out = task;
    else
        g_object_unref(task);
}

static gboolean
session_load_task_ok(GAsyncResult *result,
                     gboolean     *from_yaml,
                     gboolean     *migrate_failed,
                     GError      **error)
{
    LoadResult *loaded;
    gboolean    ok;

    loaded = (LoadResult *)g_task_get_task_data(G_TASK(result));
    if (from_yaml != NULL)
        *from_yaml = loaded != NULL && loaded->from_yaml;
    if (migrate_failed != NULL)
        *migrate_failed = loaded != NULL && loaded->migrate_failed;

    ok = g_task_propagate_boolean(G_TASK(result), error);
    return ok;
}
static void
save_snapshot_execute(GTask *task)
{
    LcSaveSnapshot *snap;
    GError         *error = NULL;
    gboolean        ok = FALSE;

    snap = (LcSaveSnapshot *)g_task_get_task_data(task);

    if (snap->database != NULL)
        ok = apply_db_snapshot(snap, &error);
    else if (snap->persist_dir != NULL && snap->file_gate != NULL)
        ok = file_commit(snap->file_gate, snap->persist_dir,
                         snap->sessions, snap->archived,
                         snap->generation, &error);
    else
        g_set_error_literal(&error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                            "No persist_dir configured");

    if (ok)
        g_task_return_boolean(task, TRUE);
    else {
        if (error == NULL)
            g_set_error_literal(&error, LC_ERROR, LC_ERROR_CONFIG_IO,
                                "Session save failed");
        g_task_return_error(task, error);
    }
}

/*
 * lc_session_manager_save_sessions:
 * @self: an #LcSessionManager
 * @error: (nullable): return location for a #GError
 *
 * Saves active sessions and the session archive. When a database
 * is configured, uses it; otherwise falls back to YAML.  The write
 * carries a new persist generation.  A snapshot taken earlier does
 * not replace it, and does not mark a session active again after
 * this thread has deactivated it.
 *
 * Returns: %TRUE on success
 */
gboolean
lc_session_manager_save_sessions(
    LcSessionManager *self,
    GError          **error
){
    gint64 generation;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);

    if (self->database != NULL && lc_database_is_open(self->database)) {
        generation = session_bump_generation(self);
        return save_sessions_to_db(self, generation, error);
    }

    if (self->persist_dir == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                            "No persist_dir configured");
        return FALSE;
    }

    generation = session_bump_generation(self);
    {
        g_autoptr(GPtrArray) rows = session_rows(self);
        g_autoptr(GPtrArray) archived = archive_rows_copy(self);

        return file_commit(&self->file_gate, self->persist_dir,
                           rows, archived, generation, error);
    }
}

/*
 * lc_session_manager_save_sessions_async:
 * @self: an #LcSessionManager
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @callback: (scope async): callback to invoke when done
 * @user_data: (closure): user data for @callback
 *
 * Snapshots sessions on this thread, then writes them from a worker.
 * The database and the sessions.yaml file both take that path.  A
 * deactivation that runs after the snapshot has a newer generation,
 * and the worker's write does not put that session back.  With
 * neither a database nor a persist directory, the call reports the
 * configuration error through the callback.  GTask dispatches that
 * callback on the thread's main context, so it does not run before
 * this function returns.
 */
static void
store_save_quiet_cb(GObject *source, GAsyncResult *result, gpointer data)
{
    GError *error = NULL;

    (void)data;
    /*
     * A NULL callback used to drop the GTask on the worker, and the
     * manager's last ref with it, so dispose ran on that thread and
     * could not wait for the queue.  Finishing here keeps that ref
     * on the context the task was created on.
     */
    (void)lc_session_manager_save_sessions_finish(LC_SESSION_MANAGER(source),
                                                  result, &error);
    g_clear_error(&error);
}

void
lc_session_manager_save_sessions_async(
    LcSessionManager    *self,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    GTask               *task;
    GAsyncReadyCallback  cb;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    cb = callback != NULL ? callback : store_save_quiet_cb;
    task = g_task_new(self, cancellable, cb, user_data);
    g_task_set_source_tag(task, lc_session_manager_save_sessions_async);

    if ((self->database != NULL && lc_database_is_open(self->database)) ||
        self->persist_dir != NULL)
    {
        LcSaveSnapshot *snap;
        StoreJob       *job;

        snap = lc_save_snapshot_new(self);
        g_task_set_task_data(task, snap,
                             (GDestroyNotify)lc_save_snapshot_free);
        job = g_new0(StoreJob, 1);
        job->kind = STORE_JOB_SAVE;
        job->task = g_object_ref(task);
        store_submit(job);
        g_object_unref(task);
        return;
    }

    {
        GError   *error = NULL;
        gboolean  ok;

        ok = lc_session_manager_save_sessions(self, &error);
        if (ok)
            g_task_return_boolean(task, TRUE);
        else
            g_task_return_error(task, error);
    }

    g_object_unref(task);
}

/*
 * lc_session_manager_save_sessions_finish:
 * @self: an #LcSessionManager
 * @result: the #GAsyncResult from the callback
 * @error: (nullable): return location for a #GError
 *
 * Finishes an asynchronous save started with
 * lc_session_manager_save_sessions_async().
 *
 * Returns: %TRUE on success
 */
gboolean
lc_session_manager_save_sessions_finish(
    LcSessionManager *self,
    GAsyncResult     *result,
    GError          **error
){
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

    return g_task_propagate_boolean(G_TASK(result), error);
}

/*
 * lc_session_manager_load_sessions:
 * @self: an #LcSessionManager
 * @error: (nullable): return location for a #GError
 *
 * Blocks the caller while the store worker reads, then applies the
 * copies here and waits again so a follow-up park write has landed.
 * The CLI and the tests use this.  The daemon uses the async pair.
 * Each wait is 10 seconds.  Past that this returns %FALSE with
 * %LC_ERROR_CONFIG_IO and does not abort.  The worker may still
 * finish the job.
 *
 * Returns: %TRUE on success (including when nothing is configured)
 */
gboolean
lc_session_manager_load_sessions(
    LcSessionManager *self,
    GError          **error
){
    LoadResult *result;
    StoreJob   *job;
    StoreWait  *wait;
    GError     *local = NULL;
    gboolean    ok;
    gboolean    have_db;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);

    /* A cap at runtime may have set this.  This load starts clean. */
    self->storage_dropped = FALSE;

    have_db = self->database != NULL && lc_database_is_open(self->database);
    if (!have_db && self->persist_dir == NULL)
        return TRUE;

    /* Writes queued before this load, so a remove is visible. */
    if (!store_barrier_wait_bound(STORE_SYNC_BOUND_US, NULL)) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                            "timed out waiting for the session store");
        return FALSE;
    }

    result = g_new0(LoadResult, 1);
    wait = store_wait_new();

    job = g_new0(StoreJob, 1);
    job->kind = STORE_JOB_LOAD;
    job->load = result;
    job->persist_dir = g_strdup(self->persist_dir);
    job->allow_yaml_migrate = FALSE;
    job->wait = wait;
    if (have_db)
        job->database = g_object_ref(self->database);
    store_submit(job);

    if (!store_wait_until_done(wait, STORE_SYNC_BOUND_US)) {
        /* The worker frees @result and @wait. */
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                            "timed out waiting for the session store to load");
        return FALSE;
    }

    local = g_steal_pointer(&wait->error);
    store_wait_free(wait);

    ok = local == NULL;
    if (!ok)
        g_propagate_error(error, local);
    else
        session_apply_load_result(self, result);
    load_result_free(result);

    /* Deactivate and file rewrite queued by the apply. */
    if (ok && !store_barrier_wait_bound(STORE_SYNC_BOUND_US, NULL)) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                            "timed out waiting for the session store");
        return FALSE;
    }
    return ok;
}

static LoadResult *
session_load_result_from_task(GAsyncResult *result)
{
    return (LoadResult *)g_task_get_task_data(G_TASK(result));
}

void
lc_session_manager_load_sessions_async(
    LcSessionManager    *self,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    session_load_submit(self, self->database, self->persist_dir,
                        FALSE, cancellable, callback, user_data, NULL);
}

gboolean
lc_session_manager_load_sessions_finish(
    LcSessionManager *self,
    GAsyncResult     *result,
    GError          **error
){
    LoadResult *loaded;
    gboolean    ok;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

    ok = session_load_task_ok(result, NULL, NULL, error);
    if (!ok)
        return FALSE;

    loaded = session_load_result_from_task(result);
    if (loaded != NULL)
        session_apply_load_result(self, loaded);
    return TRUE;
}

/* The stored sessions are in the table, or will not be: go on. */
static void
startup_load_settled(LcSessionManager *self)
{
    self->startup_loading = FALSE;
    session_schedule_retry(self);
}

gboolean
lc_session_manager_is_loading(LcSessionManager *self)
{
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);

    return self->startup_loading;
}

void
lc_session_manager_startup_load_async(
    LcSessionManager    *self,
    LcDatabase          *database,
    const gchar         *persist_dir,
    gboolean             allow_yaml_migrate,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    self->startup_loading = TRUE;
    session_load_submit(self, database, persist_dir, allow_yaml_migrate,
                        cancellable, callback, user_data, NULL);
}

gboolean
lc_session_manager_startup_load_finish(
    LcSessionManager *self,
    GAsyncResult     *result,
    gboolean         *from_yaml,
    gboolean         *migrate_failed,
    GError          **error
){
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

    if (session_load_task_ok(result, from_yaml, migrate_failed, error))
        return TRUE;

    /* Nothing will be applied, so nothing is worth waiting for */
    startup_load_settled(self);
    return FALSE;
}

void
lc_session_manager_startup_load_apply(
    LcSessionManager *self,
    GAsyncResult     *result
){
    LoadResult *loaded;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    g_return_if_fail(g_task_is_valid(result, self));

    loaded = session_load_result_from_task(result);
    if (loaded != NULL)
        session_apply_load_result(self, loaded);
    startup_load_settled(self);
}

void
lc_session_manager_rename_file_async(
    LcSessionManager    *self,
    const gchar         *from_path,
    const gchar         *to_path,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    GTask    *task;
    StoreJob *job;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    g_return_if_fail(from_path != NULL);
    g_return_if_fail(to_path != NULL);

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, lc_session_manager_rename_file_async);

    job = g_new0(StoreJob, 1);
    job->kind = STORE_JOB_RENAME;
    job->task = g_object_ref(task);
    job->rename_from = g_strdup(from_path);
    job->rename_to = g_strdup(to_path);
    store_submit(job);
    g_object_unref(task);
}

gboolean
lc_session_manager_rename_file_finish(
    LcSessionManager *self,
    GAsyncResult     *result,
    GError          **error
){
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

    return g_task_propagate_boolean(G_TASK(result), error);
}

/* ========================================================================= */
/* Dropping one session without blocking                                     */
/* ========================================================================= */

/*
 * What a drop knows between its two halves.  Task data of the outer
 * task (the caller's), owned by it.  Written on the owning thread only:
 * the worker answers through the inner task instead.
 */
typedef struct {
    gchar       *key;
    gboolean     found;     /* memory held something under the key */
    guint        archived;  /* archived conversations that went with it */
    gboolean     database;  /* the storage half was a database drop */
    const gchar *reason;    /* LC_SESSION_DROP_* when nothing was dropped */
} DropState;

static void
drop_state_free(DropState *state)
{
    if (state == NULL)
        return;

    g_free(state->key);
    g_free(state);
}

/*
 * The storage half has finished on the worker; this runs on the context
 * lc_session_manager_drop_async() was called from.  @data is the outer
 * task (a reference, released here).
 *
 * A database drop answers whether the store held an active row; a key
 * known only to storage is announced now, as the synchronous drop does.
 * A failure answers the outer task with the error and leaves memory as
 * it is: see lc_session_manager_drop_async() in the header for why.
 */
static void
drop_store_done(GObject *source, GAsyncResult *result, gpointer data)
{
    LcSessionManager *self = LC_SESSION_MANAGER(source);
    g_autoptr(GTask)  outer = (GTask *)data;
    DropState        *state;
    GError           *error = NULL;
    gboolean          stored;

    state = (DropState *)g_task_get_task_data(outer);
    stored = g_task_propagate_boolean(G_TASK(result), &error);

    if (error != NULL) {
        g_warning("Session '%s': dropped from memory, but storage failed: "
                  "%s", state->key, error->message);
        state->reason = LC_SESSION_DROP_FAILED;
        g_task_return_error(outer, error);
        return;
    }

    /* A save in file mode answers TRUE for "written", not "was there" */
    if (state->database && stored && !state->found) {
        state->found = TRUE;
        session_drop_announce(self, state->key, state->archived);
    }

    if (!state->found) {
        state->reason = LC_SESSION_DROP_ABSENT;
        g_task_return_boolean(outer, FALSE);
        return;
    }

    g_task_return_boolean(outer, TRUE);
}

void
lc_session_manager_drop_async(
    LcSessionManager    *self,
    const gchar         *session_key,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    g_autoptr(GTask) task = NULL;
    GTask           *inner;
    DropState       *state;
    StoreJob        *job;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    g_return_if_fail(session_key != NULL);

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, lc_session_manager_drop_async);

    state = g_new0(DropState, 1);
    state->key = g_strdup(session_key);
    g_task_set_task_data(task, state, (GDestroyNotify)drop_state_free);

    /* ---- Cancelled before anything is touched: nothing changes ---- */
    if (g_task_return_error_if_cancelled(task)) {
        state->reason = LC_SESSION_DROP_FAILED;
        return;
    }
    /*
     * From here the drop goes to the end: once memory has changed, a
     * cancel must not turn a finished storage write into an error.
     */
    g_task_set_check_cancellable(task, FALSE);

    /* ---- Busy: refused, nothing changes ---- */
    if (!session_drop_memory(self, session_key, &state->found,
                             &state->archived))
    {
        state->reason = LC_SESSION_DROP_BUSY;
        g_task_return_boolean(task, FALSE);
        return;
    }

    /* ---- Memory is done: announce it now, not after the write ---- */
    if (state->found)
        session_drop_announce(self, session_key, state->archived);

    /* ---- Storage: queued on the serial store worker ---- */
    if (self->database != NULL && lc_database_is_open(self->database)) {
        /*
         * The generation is taken here, on the owning thread, after
         * every snapshot already queued and before any queued later:
         * the tombstone beats the first and loses to the second, and
         * the serial queue writes them in that order.
         */
        state->database = TRUE;
        inner = g_task_new(self, NULL, drop_store_done,
                           g_object_ref(task));
        g_task_set_source_tag(inner, drop_store_done);

        job = g_new0(StoreJob, 1);
        job->kind = STORE_JOB_DROP;
        job->task = inner;
        job->database = g_object_ref(self->database);
        job->key = g_strdup(session_key);
        job->generation = session_bump_generation(self);
        store_submit(job);
        return;
    }

    if (state->found && self->persist_dir != NULL) {
        /*
         * File mode: sessions.yaml rewritten from what memory now
         * holds, the same snapshot-and-queue a save takes.
         */
        LcSaveSnapshot *snap;

        snap = lc_save_snapshot_new(self);
        inner = g_task_new(self, NULL, drop_store_done,
                           g_object_ref(task));
        g_task_set_source_tag(inner, drop_store_done);
        g_task_set_task_data(inner, snap,
                             (GDestroyNotify)lc_save_snapshot_free);

        job = g_new0(StoreJob, 1);
        job->kind = STORE_JOB_SAVE;
        job->task = inner;
        store_submit(job);
        return;
    }

    /* ---- No storage to touch: memory decided it ---- */
    if (!state->found) {
        state->reason = LC_SESSION_DROP_ABSENT;
        g_task_return_boolean(task, FALSE);
        return;
    }
    g_task_return_boolean(task, TRUE);
}

gboolean
lc_session_manager_drop_finish(
    LcSessionManager  *self,
    GAsyncResult      *result,
    const gchar      **reason,
    GError           **error
){
    DropState *state;
    GError    *local = NULL;
    gboolean   dropped;

    if (reason != NULL)
        *reason = NULL;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
    g_return_val_if_fail(g_task_get_source_tag(G_TASK(result)) ==
                         lc_session_manager_drop_async, FALSE);

    state = (DropState *)g_task_get_task_data(G_TASK(result));
    dropped = g_task_propagate_boolean(G_TASK(result), &local);

    if (local != NULL) {
        if (reason != NULL)
            *reason = LC_SESSION_DROP_FAILED;
        g_propagate_error(error, local);
        return FALSE;
    }

    if (!dropped && reason != NULL)
        *reason = state->reason;
    return dropped;
}

/* ========================================================================= */
/* Session archive & listing                                                 */
/* ========================================================================= */

/*
 * lc_session_manager_archive_session:
 *
 * Moves the current session's AI ID to the archive, clears it
 * from the active session. Next message will start fresh.
 */
void
lc_session_manager_archive_session(
    LcSessionManager *self,
    const gchar      *session_key
){
    LcSession   *session;
    const gchar *sid;
    g_autofree gchar *logins = NULL;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));
    g_return_if_fail(session_key != NULL);

    session = lc_session_manager_get(self, session_key);
    if (session == NULL) {
        LcDbSession *row;

        /*
         * A parked session is closed too.  Left parked, the room's next
         * message would resume the conversation it was told to close.
         */
        row = parked_row(self->parked, session_key);
        if (row == NULL)
            return;

        g_ptr_array_add(self->session_archive,
            lc_archived_session_new(
                session_key, row->ai_session_id, row->prompt_preview,
                row->created_at, g_get_real_time() / G_USEC_PER_SEC,
                row->ai_logins));
        g_info("Session '%s': archived parked AI session '%s'",
               session_key, row->ai_session_id);
        g_hash_table_remove(self->parked, session_key);
        session_deactivate_row(self, session_key);
        session_persist_memory(self);
        return;
    }

    /* The agent's own conversation, whichever CLI took the last turn. */
    sid = lc_session_get_persistent_session_id(session);
    if (sid == NULL || sid[0] == '\0')
        return;

    logins = lc_session_dup_logins(session);
    g_ptr_array_add(self->session_archive,
        lc_archived_session_new(
            session_key, sid,
            lc_session_get_prompt_preview(session),
            lc_session_get_created_at(session),
            g_get_real_time() / G_USEC_PER_SEC, logins));

    /*
     * Log before the clear.  set_ai_session_id() frees the string
     * @sid points at.
     */
    g_info("Session '%s': archived AI session '%s'", session_key, sid);
    lc_session_set_ai_session_id(session, NULL);
    session_deactivate_row(self, session_key);
    session_persist_memory(self);
}

/*
 * lc_session_manager_restore_archived:
 *
 * Swaps the active session's AI ID with one from the archive.
 * The previously active ID goes to archive (if non-NULL).
 */
gboolean
lc_session_manager_restore_archived(
    LcSessionManager *self,
    const gchar      *session_key,
    const gchar      *ai_session_id
){
    LcSession *session;
    guint      i;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);
    g_return_val_if_fail(session_key != NULL, FALSE);
    g_return_val_if_fail(ai_session_id != NULL, FALSE);

    /* Find the archived entry */
    for (i = 0; i < self->session_archive->len; i++) {
        LcArchivedSession *a;

        a = (LcArchivedSession *)g_ptr_array_index(
            self->session_archive, i);

        if (g_strcmp0(a->ai_session_id, ai_session_id) == 0) {
            /* Archive the current active session first */
            session = lc_session_manager_get(self, session_key);
            if (session == NULL)
                session = lc_session_manager_get_or_create(self,
                                                            session_key);
            if (session == NULL)
                return FALSE;

            {
                const gchar *current_sid;

                current_sid = lc_session_get_persistent_session_id(session);
                if (current_sid != NULL && current_sid[0] != '\0') {
                    g_autofree gchar *logins = lc_session_dup_logins(session);

                    g_ptr_array_add(self->session_archive,
                        lc_archived_session_new(
                            session_key, current_sid,
                            lc_session_get_prompt_preview(session),
                            lc_session_get_created_at(session),
                            g_get_real_time() / G_USEC_PER_SEC, logins));
                }
            }

            /* Restore archived into active */
            lc_session_restore_ai_session_id(session, a->ai_session_id,
                                             a->ai_logins);
            lc_session_set_prompt_preview(session, a->prompt_preview);
            lc_session_set_created_at(session, a->created_at);

            /* Remove from archive */
            g_ptr_array_remove_index(self->session_archive, i);

            g_info("Session '%s': restored archived AI session '%s'",
                   session_key, ai_session_id);
            return TRUE;
        }
    }

    return FALSE;
}

/*
 * lc_session_manager_remove_archived:
 *
 * Removes an archived session by UUID. If the UUID belongs to an
 * active session, clears it (same as archive + remove).
 */
gboolean
lc_session_manager_remove_archived(
    LcSessionManager *self,
    const gchar      *ai_session_id
){
    guint i;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);
    g_return_val_if_fail(ai_session_id != NULL, FALSE);

    /* Check active sessions */
    {
        GHashTableIter  iter;
        gpointer        key;
        gpointer        value;

        g_hash_table_iter_init(&iter, self->sessions);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            LcSession   *session = LC_SESSION(value);
            const gchar *sid;

            sid = lc_session_get_ai_session_id(session);
            if (g_strcmp0(sid, ai_session_id) == 0) {
                lc_session_set_ai_session_id(session, NULL);
                g_info("Cleared active session '%s' (UUID '%s')",
                       (const gchar *)key, ai_session_id);
                session_deactivate_row(self, (const gchar *)key);
                session_persist_memory(self);
                return TRUE;
            }
        }
    }

    /* Check parked sessions */
    {
        GHashTableIter  iter;
        gpointer        key;
        gpointer        value;

        g_hash_table_iter_init(&iter, self->parked);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            LcDbSession *row = ((LcParked *)value)->row;

            if (g_strcmp0(row->ai_session_id, ai_session_id) == 0) {
                g_autofree gchar *parked_key = NULL;

                parked_key = g_strdup((const gchar *)key);
                g_info("Removed parked session '%s' (UUID '%s')",
                       parked_key, ai_session_id);
                g_hash_table_iter_remove(&iter);
                session_deactivate_row(self, parked_key);
                session_persist_memory(self);
                return TRUE;
            }
        }
    }

    /* Check archive */
    for (i = 0; i < self->session_archive->len; i++) {
        LcArchivedSession *a;

        a = (LcArchivedSession *)g_ptr_array_index(
            self->session_archive, i);

        if (g_strcmp0(a->ai_session_id, ai_session_id) == 0) {
            g_info("Removed archived session '%s' (UUID '%s')",
                   a->key, ai_session_id);
            g_ptr_array_remove_index(self->session_archive, i);
            return TRUE;
        }
    }

    return FALSE;
}

/*
 * lc_session_manager_format_sessions:
 *
 * Builds a human-readable listing of all active and archived sessions.
 */
gchar *
lc_session_manager_format_sessions(LcSessionManager *self)
{
    GHashTableIter  iter;
    gpointer        key;
    gpointer        value;
    GString        *buf;
    guint           i;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), NULL);

    buf = g_string_new(NULL);
    g_string_append_printf(buf, "Active sessions (%u):\n",
                            g_hash_table_size(self->sessions));

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        LcSession   *session = LC_SESSION(value);
        const gchar *sid;
        const gchar *sender;
        const gchar *channel;
        const gchar *preview;
        gint64       created;

        sid     = lc_session_get_ai_session_id(session);
        sender  = lc_session_get_sender(session);
        channel = lc_session_get_channel(session);
        preview = lc_session_get_prompt_preview(session);
        created = lc_session_get_created_at(session);

        g_string_append_printf(buf,
            "\n  %s\n"
            "    Session:  %s\n"
            "    Sender:   %s\n"
            "    Channel:  %s\n"
            "    Prompt:   %s\n",
            (const gchar *)key,
            sid     ? sid     : "(pending)",
            sender  ? sender  : "(unknown)",
            channel ? channel : "(unknown)",
            preview ? preview : "(no prompt yet)");

        if (created > 0) {
            g_autoptr(GDateTime) dt = NULL;
            g_autofree gchar    *ts = NULL;

            dt = g_date_time_new_from_unix_utc(created);
            if (dt != NULL) {
                ts = g_date_time_format_iso8601(dt);
                g_string_append_printf(buf,
                    "    Created:  %s\n", ts);
            }
        }

        g_string_append_printf(buf,
            "    State:    %s\n",
            lc_session_get_state(session) == LC_SESSION_STATE_PROCESSING
                ? "processing"
                : lc_session_get_state(session) == LC_SESSION_STATE_ERROR
                    ? "error" : "idle");
    }

    if (g_hash_table_size(self->parked) > 0) {
        g_string_append_printf(buf,
            "\nParked sessions (%u) -- resumed on their next message:\n",
            g_hash_table_size(self->parked));

        g_hash_table_iter_init(&iter, self->parked);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            LcDbSession *row = ((LcParked *)value)->row;

            g_string_append_printf(buf,
                "\n  %s\n"
                "    Session:  %s\n"
                "    Prompt:   %s\n",
                (const gchar *)key,
                row->ai_session_id,
                row->prompt_preview ? row->prompt_preview
                                    : "(no prompt yet)");
        }
    }

    if (self->session_archive->len > 0) {
        g_string_append_printf(buf, "\nArchived sessions (%u):\n",
                                self->session_archive->len);

        for (i = 0; i < self->session_archive->len; i++) {
            LcArchivedSession *a;

            a = (LcArchivedSession *)g_ptr_array_index(
                self->session_archive, i);

            g_string_append_printf(buf,
                "\n  %s\n"
                "    Session:  %s\n"
                "    Prompt:   %s\n",
                a->key,
                a->ai_session_id,
                a->prompt_preview ? a->prompt_preview : "(unknown)");

            if (a->created_at > 0) {
                g_autoptr(GDateTime) dt = NULL;
                g_autofree gchar    *ts = NULL;

                dt = g_date_time_new_from_unix_utc(a->created_at);
                if (dt != NULL) {
                    ts = g_date_time_format_iso8601(dt);
                    g_string_append_printf(buf,
                        "    Created:  %s\n", ts);
                }
            }

            if (a->closed_at > 0) {
                g_autoptr(GDateTime) dt = NULL;
                g_autofree gchar    *ts = NULL;

                dt = g_date_time_new_from_unix_utc(a->closed_at);
                if (dt != NULL) {
                    ts = g_date_time_format_iso8601(dt);
                    g_string_append_printf(buf,
                        "    Closed:   %s\n", ts);
                }
            }
        }
    }

    return g_string_free(buf, FALSE);
}

LcFailoverReason
lc_session_manager_get_hold(LcSessionManager *self,
                            gint64           *reset_out,
                            const gchar     **message_out)
{
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self),
                         LC_FAILOVER_REASON_NONE);

    if (reset_out != NULL)
        *reset_out = self->held_reset;
    if (message_out != NULL)
        *message_out = self->held_message;

    return self->held_reason;
}

JsonObject *
lc_session_manager_hold_to_json(LcSessionManager *self)
{
    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), NULL);

    return lc_failover_held_to_json(self->held_reason, self->held_reset,
                                    self->held_message);
}

GPtrArray *
lc_session_manager_dup_sessions(LcSessionManager *self)
{
    GPtrArray *sessions = g_ptr_array_new_with_free_func(g_object_unref);
    GHashTableIter iter;
    gpointer value;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), sessions);

    g_hash_table_iter_init(&iter, self->sessions);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        g_ptr_array_add(sessions, g_object_ref(value));
    return sessions;
}

void
lc_session_manager_close(LcSessionManager *self)
{
    g_autoptr(GPtrArray) sessions = NULL;
    guint i;

    g_return_if_fail(LC_IS_SESSION_MANAGER(self));

    /* A copy: an answer given here may add or remove a session. */
    self->stopped = TRUE;
    sessions = lc_session_manager_dup_sessions(self);
    for (i = 0; i < sessions->len; i++)
        lc_session_close(g_ptr_array_index(sessions, i));
}

gboolean
lc_session_manager_wait_turns(GPtrArray *sessions, gint64 end_time)
{
    gboolean ended = TRUE;
    guint i;

    for (i = 0; i < sessions->len; i++)
        ended = lc_session_wait_worker(g_ptr_array_index(sessions, i),
                                       end_time) && ended;
    return ended;
}

gboolean
lc_session_manager_stop_turns(LcSessionManager *self, guint timeout_ms)
{
    g_autoptr(GPtrArray) sessions = NULL;
    guint i;

    g_return_val_if_fail(LC_IS_SESSION_MANAGER(self), FALSE);

    /* All of them first, so they end side by side and not in a row. */
    self->stopped = TRUE;
    sessions = lc_session_manager_dup_sessions(self);
    for (i = 0; i < sessions->len; i++)
        lc_session_stop_turns(g_ptr_array_index(sessions, i));

    return lc_session_manager_wait_turns(sessions,
        g_get_monotonic_time() +
        (gint64)timeout_ms * G_TIME_SPAN_MILLISECOND);
}
