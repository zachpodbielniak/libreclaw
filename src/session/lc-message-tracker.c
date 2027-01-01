/*
 * lc-message-tracker.c - In-flight message tracking
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "session/lc-message-tracker-private.h"
#include "util/lc-guarded-file.h"
#include "db/lc-database-private.h"
#include <yaml-glib.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <limits.h>
#include <string.h>

#define MESSAGE_PERSIST_FILENAME "messages.yaml"
#define MESSAGES_YAML_MIGRATED_KEY "messages_yaml_migrated"
#define BODY_PREVIEW_LEN 50

/* ========================================================================= */
/* LcTrackedMessage                                                          */
/* ========================================================================= */

struct _LcTrackedMessage
{
    gchar  *id;
    gchar  *session_key;
    gchar  *ai_session_id;
    gchar  *channel;
    gchar  *room;
    gchar  *sender;
    gchar  *body_preview;
    gint64  received_at;
    gchar  *body;          /* full text, only when body_kept == 1 */
    gint    body_kept;     /* -1 unknown, 0 no, 1 yes */
    gint    turn_started;  /* -1 unknown, 0 no, 1 yes */
    gint    relayed;       /* -1 unknown, 0 no, 1 yes */
    gchar  *message_id;    /* NULL unknown, "" absent */
    gchar  *thread_id;
    gchar  *task_id;
    gchar  *task_cgroup;
    gchar  *session_dir;
    gint    turn_facts;    /* -1 unknown, 1 the texts are authoritative */
};

/* A fact that is not UTF-8 cannot be written.  Dropping it makes the
 * row ask again, which is the careful choice. */
static gchar *
dup_utf8_fact(const gchar *text)
{
    if (text == NULL || !g_utf8_validate(text, -1, NULL))
        return NULL;
    return g_strdup(text);
}

static gboolean
text_longer_than(const gchar *text, gsize max)
{
    return text != NULL && strlen(text) > max;
}

/* A stored row past a limit is unknown.  Nothing here keeps a prefix. */
static gboolean
tracked_row_over(const gchar *id,
                 const gchar *session_key,
                 const gchar *ai_session_id,
                 const gchar *channel,
                 const gchar *room,
                 const gchar *sender,
                 const gchar *body,
                 const gchar *message_id,
                 const gchar *thread_id,
                 const gchar *task_id,
                 const gchar *task_cgroup,
                 const gchar *session_dir)
{
    if (body != NULL && strlen(body) > LC_MESSAGE_TRACKER_BODY_MAX)
        return TRUE;
    if (task_cgroup != NULL && strlen(task_cgroup) >= PATH_MAX)
        return TRUE;
    if (session_dir != NULL && strlen(session_dir) >= PATH_MAX)
        return TRUE;
    if (text_longer_than(id, LC_MESSAGE_TRACKER_ID_MAX) ||
        text_longer_than(session_key, LC_MESSAGE_TRACKER_ID_MAX) ||
        text_longer_than(ai_session_id, LC_MESSAGE_TRACKER_ID_MAX) ||
        text_longer_than(channel, LC_MESSAGE_TRACKER_ID_MAX) ||
        text_longer_than(room, LC_MESSAGE_TRACKER_ID_MAX) ||
        text_longer_than(sender, LC_MESSAGE_TRACKER_ID_MAX) ||
        text_longer_than(message_id, LC_MESSAGE_TRACKER_ID_MAX) ||
        text_longer_than(thread_id, LC_MESSAGE_TRACKER_ID_MAX) ||
        text_longer_than(task_id, LC_MESSAGE_TRACKER_ID_MAX))
        return TRUE;
    return FALSE;
}

static LcTrackedMessage *
lc_tracked_message_new(
    const gchar *id,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *body_preview,
    gint64       received_at,
    const gchar *body,
    gint         body_kept,
    gint         turn_started,
    gint         turn_facts,
    gint         relayed,
    const gchar *message_id,
    const gchar *thread_id,
    const gchar *task_id,
    const gchar *task_cgroup,
    const gchar *session_dir
){
    LcTrackedMessage *msg;

    msg = g_slice_new0(LcTrackedMessage);
    msg->id             = g_strdup(id);
    msg->session_key    = g_strdup(session_key);
    msg->ai_session_id  = lc_stored_session_id(session_key, ai_session_id);
    msg->channel        = g_strdup(channel);
    msg->room           = g_strdup(room);
    msg->sender         = g_strdup(sender);
    msg->body_preview   = g_strdup(body_preview);
    msg->received_at    = received_at;
    msg->turn_started   = turn_started;
    msg->body_kept      = body_kept;
    /*
     * A preview that is not UTF-8 cannot be stored.  The short stand-in
     * is what a resume shows the room.
     */
    if (msg->body_preview != NULL &&
        (!g_utf8_validate(msg->body_preview, -1, NULL) ||
         strlen(msg->body_preview) > LC_MESSAGE_TRACKER_BODY_MAX)) {
        g_free(msg->body_preview);
        msg->body_preview = g_strdup("(invalid)");
    }
    /*
     * Past the limit the row is unknown, not a shorter copy of the
     * same message.  The id stays whole so the row can still be
     * removed.  An oversized path is not kept as a path.
     */
    if (tracked_row_over(id, session_key, ai_session_id, channel, room,
                         sender, body, message_id, thread_id, task_id,
                         task_cgroup, session_dir)) {
        msg->body_kept = -1;
        msg->turn_facts = -1;
        msg->relayed = -1;
        return msg;
    }
    /*
     * A kept flag with no text is not a message.  A body that is not
     * UTF-8 cannot be stored either: one bad body makes the whole file
     * unsavable, and every other session's turn is then refused.  Drop
     * it so a resume asks for it again.
     */
    if (msg->body_kept == 1 &&
        (body == NULL || !g_utf8_validate(body, -1, NULL)))
        msg->body_kept = 0;
    if (msg->body_kept == 1)
        msg->body = g_strdup(body);

    /*
     * 0 would mean "a person sent this".  Unknown stays -1, and a
     * resume treats that as relayed so a daemon turn is not announced
     * as a person's.
     */
    if (turn_facts == 1) {
        msg->turn_facts = 1;
        msg->relayed = (relayed == 0) ? 0 : 1;
        msg->message_id = dup_utf8_fact(message_id);
        msg->thread_id = dup_utf8_fact(thread_id);
        msg->task_id = dup_utf8_fact(task_id);
        msg->task_cgroup = dup_utf8_fact(task_cgroup);
        msg->session_dir = dup_utf8_fact(session_dir);
    } else {
        msg->turn_facts = -1;
        msg->relayed = -1;
    }

    return msg;
}

void
lc_tracked_message_free(LcTrackedMessage *msg)
{
    if (msg == NULL)
        return;

    g_free(msg->id);
    g_free(msg->session_key);
    g_free(msg->ai_session_id);
    g_free(msg->channel);
    g_free(msg->room);
    g_free(msg->sender);
    g_free(msg->body_preview);
    g_free(msg->body);
    g_free(msg->message_id);
    g_free(msg->thread_id);
    g_free(msg->task_id);
    g_free(msg->task_cgroup);
    g_free(msg->session_dir);
    g_slice_free(LcTrackedMessage, msg);
}

/* A faithful copy.  The constructor would turn an unknown relayed
 * flag into a known one, and a resume must see the stored value. */
static LcTrackedMessage *
lc_tracked_message_copy(const LcTrackedMessage *src)
{
    LcTrackedMessage *msg;

    if (src == NULL)
        return NULL;

    msg = g_slice_new0(LcTrackedMessage);
    msg->id            = g_strdup(src->id);
    msg->session_key   = g_strdup(src->session_key);
    msg->ai_session_id = g_strdup(src->ai_session_id);
    msg->channel       = g_strdup(src->channel);
    msg->room          = g_strdup(src->room);
    msg->sender        = g_strdup(src->sender);
    msg->body_preview  = g_strdup(src->body_preview);
    msg->body          = g_strdup(src->body);
    msg->received_at   = src->received_at;
    msg->turn_started  = src->turn_started;
    msg->body_kept     = src->body_kept;
    msg->turn_facts    = src->turn_facts;
    msg->relayed       = src->relayed;
    msg->message_id    = g_strdup(src->message_id);
    msg->thread_id     = g_strdup(src->thread_id);
    msg->task_id       = g_strdup(src->task_id);
    msg->task_cgroup   = g_strdup(src->task_cgroup);
    msg->session_dir   = g_strdup(src->session_dir);
    return msg;
}

const gchar *
lc_tracked_message_get_id(const LcTrackedMessage *msg)
{
    return msg ? msg->id : NULL;
}

const gchar *
lc_tracked_message_get_session_key(const LcTrackedMessage *msg)
{
    return msg ? msg->session_key : NULL;
}

const gchar *
lc_tracked_message_get_ai_session_id(const LcTrackedMessage *msg)
{
    return msg ? msg->ai_session_id : NULL;
}

const gchar *
lc_tracked_message_get_channel(const LcTrackedMessage *msg)
{
    return msg ? msg->channel : NULL;
}

const gchar *
lc_tracked_message_get_room(const LcTrackedMessage *msg)
{
    return msg ? msg->room : NULL;
}

const gchar *
lc_tracked_message_get_sender(const LcTrackedMessage *msg)
{
    return msg ? msg->sender : NULL;
}

const gchar *
lc_tracked_message_get_body_preview(const LcTrackedMessage *msg)
{
    return msg ? msg->body_preview : NULL;
}

gint64
lc_tracked_message_get_received_at(const LcTrackedMessage *msg)
{
    return msg ? msg->received_at : 0;
}

const gchar *
lc_tracked_message_get_body(const LcTrackedMessage *msg)
{
    return msg ? msg->body : NULL;
}

gint
lc_tracked_message_get_body_kept(const LcTrackedMessage *msg)
{
    return msg ? msg->body_kept : -1;
}

gint
lc_tracked_message_get_turn_started(const LcTrackedMessage *msg)
{
    return msg ? msg->turn_started : -1;
}

gint
lc_tracked_message_get_turn_facts(const LcTrackedMessage *msg)
{
    return msg ? msg->turn_facts : -1;
}

gint
lc_tracked_message_get_relayed(const LcTrackedMessage *msg)
{
    return msg ? msg->relayed : -1;
}

const gchar *
lc_tracked_message_get_message_id(const LcTrackedMessage *msg)
{
    return msg ? msg->message_id : NULL;
}

const gchar *
lc_tracked_message_get_thread_id(const LcTrackedMessage *msg)
{
    return msg ? msg->thread_id : NULL;
}

const gchar *
lc_tracked_message_get_task_id(const LcTrackedMessage *msg)
{
    return msg ? msg->task_id : NULL;
}

const gchar *
lc_tracked_message_get_task_cgroup(const LcTrackedMessage *msg)
{
    return msg ? msg->task_cgroup : NULL;
}

const gchar *
lc_tracked_message_get_session_dir(const LcTrackedMessage *msg)
{
    return msg ? msg->session_dir : NULL;
}

static gboolean
resume_row_runnable(const LcTrackedMessage *msg)
{
    const gchar *task;

    if (msg->turn_facts != 1)
        return FALSE;
    /* NULL is unknown.  "" is known to be absent, and that may run. */
    if (msg->message_id == NULL || msg->thread_id == NULL ||
        msg->task_id == NULL || msg->session_dir == NULL)
        return FALSE;

    task = msg->task_id;
    if (task[0] != '\0' && msg->task_cgroup == NULL)
        return FALSE;

    if (msg->turn_started < 0)
        return FALSE;
    if (msg->turn_started == 0 &&
        (msg->body_kept != 1 || msg->body == NULL))
        return FALSE;
    if (msg->turn_started == 1 &&
        (msg->ai_session_id == NULL || msg->ai_session_id[0] == '\0'))
        return FALSE;

    return TRUE;
}

LcResumeDisposition
lc_message_tracker_resume_disposition(
    const LcTrackedMessage *msg,
    gint64                  now,
    gboolean                channel_present,
    gboolean                sender_allowed
){
    gint64   received;
    gboolean old;

    if (msg == NULL || !sender_allowed)
        return LC_RESUME_DROP;

    received = msg->received_at;
    if (received <= 0)
        old = TRUE;
    else if (received > now + LC_MESSAGE_TRACKER_RESUME_FUTURE_SLACK)
        old = TRUE;
    else if (now < received)
        old = FALSE;
    else
        old = (now - received) > LC_MESSAGE_TRACKER_RESUME_MAX_AGE;

    if (!channel_present)
        return old ? LC_RESUME_DROP : LC_RESUME_WAIT;
    if (old || !resume_row_runnable(msg))
        return LC_RESUME_ASK;

    return LC_RESUME_RUN;
}

void
lc_message_tracker_resume_apply(
    const LcTrackedMessage *msg,
    LcInboundMessage       *resume
){
    gboolean relayed;

    if (msg == NULL || resume == NULL)
        return;

    /*
     * A restored message is not trusted and may not command.  Unknown
     * relayed is relayed: announcing it as a person's turn would lift
     * the hop and budget limits.  thread_id has no setter; the caller
     * passes lc_tracked_message_get_thread_id() to
     * lc_inbound_message_new().  The stored cgroup and session
     * directory are copied as they were written.  The turn's worker
     * checks them; this function does not open either path.
     */
    lc_inbound_message_set_restored(resume, TRUE);
    lc_inbound_message_set_sender_trusted(resume, FALSE);
    lc_inbound_message_set_overrides_allowed(resume, FALSE);
    relayed = (msg->turn_facts == 1 && msg->relayed == 0) ? FALSE : TRUE;
    lc_inbound_message_set_relayed(resume, relayed);

    if (msg->turn_facts != 1)
        return;

    if (msg->message_id != NULL && msg->message_id[0] != '\0')
        lc_inbound_message_set_message_id(resume, msg->message_id);
    if (msg->task_id != NULL && msg->task_id[0] != '\0')
        lc_inbound_message_set_task(resume, msg->task_id,
            (msg->task_cgroup != NULL && msg->task_cgroup[0] != '\0')
                ? msg->task_cgroup : NULL);
    if (msg->session_dir != NULL && msg->session_dir[0] != '\0')
        lc_inbound_message_set_session_dir(resume, msg->session_dir);
}

/* The numeric prefix of msg-<seq>-<unix>, or 0 when the id is not that. */
static guint
tracked_id_seq(const gchar *id)
{
    const gchar *p;
    guint n;

    if (id == NULL || strncmp(id, "msg-", 4) != 0)
        return 0;

    p = id + 4;
    if (*p < '0' || *p > '9')
        return 0;

    n = 0;
    while (*p >= '0' && *p <= '9') {
        n = (n * 10u) + (guint)(*p - '0');
        p++;
    }
    if (*p != '-')
        return 0;

    return n;
}

static gint
tracked_message_cmp(gconstpointer a, gconstpointer b)
{
    const LcTrackedMessage *ma;
    const LcTrackedMessage *mb;
    guint sa;
    guint sb;

    ma = *(LcTrackedMessage * const *)a;
    mb = *(LcTrackedMessage * const *)b;

    if (ma->received_at < mb->received_at)
        return -1;
    if (ma->received_at > mb->received_at)
        return 1;

    sa = tracked_id_seq(ma->id);
    sb = tracked_id_seq(mb->id);
    if (sa < sb)
        return -1;
    if (sa > sb)
        return 1;

    return g_strcmp0(ma->id, mb->id);
}

/* ========================================================================= */
/* LcMessageTracker                                                          */
/* ========================================================================= */

struct _LcMessageTracker
{
    GObject      parent_instance;

    GPtrArray   *messages;     /* array of LcTrackedMessage* */
    gchar       *persist_dir;
    LcDatabase  *database;     /* optional database backend */
    guint        next_seq;     /* monotonic sequence for ID generation */
    gsize        kept_bytes;   /* bodies currently stored */
    GMutex       lock;         /* memory only: never held across I/O or a wait */
    GMutex       write_mu;     /* the writer queue's ticket, not the rows */
    GCond        write_cond;
    GAsyncQueue *writes;       /* TrackJob*, one thread, queue order */
    GThread     *writer;       /* does not hold a ref: dispose joins it */
    gboolean     writer_closed;
    gboolean     drop_ref_on_exit; /* abandoned thread unrefs on the way out */
    guint        flush_queued;     /* full writes sitting in the queue */
    guint64      queued;
    guint64      written;
};

G_DEFINE_FINAL_TYPE(LcMessageTracker, lc_message_tracker, G_TYPE_OBJECT)

static gboolean tracker_writer_shutdown(LcMessageTracker *self,
                                        guint timeout_ms);

static void
lc_message_tracker_dispose(GObject *object)
{
    LcMessageTracker *self = LC_MESSAGE_TRACKER(object);

    /*
     * Drain the writer before the rows or the database go.  The thread
     * holds no reference, so joining it from here cannot re-enter dispose.
     * The app drops the tracker while the database is still open.
     */
    /* A tracker nobody shut down explicitly is joined, however long. */
    tracker_writer_shutdown(self, G_MAXUINT);

    if (self->messages != NULL) {
        g_ptr_array_unref(self->messages);
        self->messages = NULL;
    }
    g_clear_object(&self->database);

    G_OBJECT_CLASS(lc_message_tracker_parent_class)->dispose(object);
}

static void
lc_message_tracker_finalize(GObject *object)
{
    LcMessageTracker *self = LC_MESSAGE_TRACKER(object);

    g_free(self->persist_dir);
    if (self->writes != NULL)
        g_async_queue_unref(self->writes);
    g_mutex_clear(&self->lock);
    g_mutex_clear(&self->write_mu);
    g_cond_clear(&self->write_cond);

    G_OBJECT_CLASS(lc_message_tracker_parent_class)->finalize(object);
}

static void
lc_message_tracker_class_init(LcMessageTrackerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose  = lc_message_tracker_dispose;
    object_class->finalize = lc_message_tracker_finalize;
}

static void
lc_message_tracker_init(LcMessageTracker *self)
{
    self->messages   = NULL;
    self->next_seq   = 1;
    g_mutex_init(&self->lock);
    g_mutex_init(&self->write_mu);
    g_cond_init(&self->write_cond);
}

/**
 * make_body_preview:
 *
 * Truncates body to ~BODY_PREVIEW_LEN chars at word boundary.
 */
static gchar *
make_body_preview(const gchar *body)
{
    gsize len;
    gsize cut;

    if (body == NULL)
        return g_strdup("(empty)");

    len = strlen(body);
    if (len <= BODY_PREVIEW_LEN)
        return g_strdup(body);

    cut = BODY_PREVIEW_LEN;
    while (cut > 0 && body[cut] != ' ')
        cut--;
    /*
     * No space at all (unspaced CJK, a run of emoji): cut there, but at a
     * character boundary.  Half a character makes PostgreSQL refuse the
     * row, and with it the rest of the save.
     */
    if (cut == 0) {
        cut = BODY_PREVIEW_LEN;
        while (cut > 0 && ((guchar)body[cut] & 0xC0) == 0x80)
            cut--;
    }

    return g_strndup(body, cut);
}

static void
tracker_sort_unlocked(LcMessageTracker *self)
{
    if (self->messages == NULL)
        return;

    g_ptr_array_sort(self->messages, tracked_message_cmp);
}

LcMessageTracker *
lc_message_tracker_new(const gchar *persist_dir)
{
    LcMessageTracker *self;

    self = g_object_new(LC_TYPE_MESSAGE_TRACKER, NULL);

    self->messages = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_tracked_message_free);
    self->persist_dir = g_strdup(persist_dir);

    return self;
}

/* One queued write.  The thread that runs it does not touch the lock
 * across the disk or the database.  A waiter owns @result; the job does
 * not free it. */
typedef enum {
    TRACK_JOB_ROW = 1,
    TRACK_JOB_MARK,
    TRACK_JOB_REMOVE,
    TRACK_JOB_CLEAR,
    TRACK_JOB_FLUSH,
    TRACK_JOB_QUIT
} TrackJobKind;

typedef struct {
    gboolean  ok;
    gboolean  unsupported;
    gboolean  missing;
    gboolean  filled;
    GError   *error;
} TrackResult;

typedef struct {
    gchar  *id;
    gchar  *session_key;
    gchar  *ai_session_id;
    gchar  *channel;
    gchar  *room;
    gchar  *sender;
    gchar  *body_preview;
    gchar  *body;
    gchar  *message_id;
    gchar  *thread_id;
    gchar  *task_id;
    gchar  *task_cgroup;
    gchar  *session_dir;
    gint64  received_at;
    gint    body_kept;
    gint    turn_started;
    gint    relayed;
    gint    turn_facts;
} TrackSnap;

typedef struct {
    TrackJobKind  kind;
    TrackSnap    *row;          /* ROW: this row only */
    gchar        *id;           /* MARK, REMOVE */
    GPtrArray    *ids;          /* CLEAR: ids snapshotted at queue time */
    guint         next_seq;
    LcDatabase   *database;     /* ref, or NULL for the YAML file */
    gchar        *persist_dir;
    gboolean      strict;       /* a failure is the waiter's, not a warning */
    TrackResult  *result;
} TrackJob;

static void
snap_free(TrackSnap *snap)
{
    if (snap == NULL)
        return;

    g_free(snap->id);
    g_free(snap->session_key);
    g_free(snap->ai_session_id);
    g_free(snap->channel);
    g_free(snap->room);
    g_free(snap->sender);
    g_free(snap->body_preview);
    g_free(snap->body);
    g_free(snap->message_id);
    g_free(snap->thread_id);
    g_free(snap->task_id);
    g_free(snap->task_cgroup);
    g_free(snap->session_dir);
    g_free(snap);
}

static TrackSnap *
snap_from_msg(const LcTrackedMessage *msg)
{
    TrackSnap *snap;

    snap = g_new0(TrackSnap, 1);
    snap->id            = g_strdup(msg->id);
    snap->session_key   = g_strdup(msg->session_key);
    snap->ai_session_id = g_strdup(msg->ai_session_id);
    snap->channel       = g_strdup(msg->channel);
    snap->room          = g_strdup(msg->room);
    snap->sender        = g_strdup(msg->sender);
    snap->body_preview  = g_strdup(msg->body_preview);
    snap->body          = g_strdup(msg->body);
    snap->message_id    = g_strdup(msg->message_id);
    snap->thread_id     = g_strdup(msg->thread_id);
    snap->task_id       = g_strdup(msg->task_id);
    snap->task_cgroup   = g_strdup(msg->task_cgroup);
    snap->session_dir   = g_strdup(msg->session_dir);
    snap->received_at   = msg->received_at;
    snap->body_kept     = msg->body_kept;
    snap->turn_started  = msg->turn_started;
    snap->relayed       = msg->relayed;
    snap->turn_facts    = msg->turn_facts;
    return snap;
}

static void
track_job_free(TrackJob *job)
{
    if (job == NULL)
        return;

    snap_free(job->row);
    g_free(job->id);
    if (job->ids != NULL)
        g_ptr_array_unref(job->ids);
    g_clear_object(&job->database);
    g_free(job->persist_dir);
    g_free(job);
}

static TrackJob *
track_job_new(TrackJobKind kind)
{
    TrackJob *job;

    job = g_new0(TrackJob, 1);
    job->kind = kind;
    return job;
}

/* Under the memory lock.  A database row is one statement; the YAML
 * file is the whole document, so it has no per-row write. */
static void
track_job_take_backend(LcMessageTracker *self, TrackJob *job)
{
    if (self->database != NULL && lc_database_is_open(self->database))
        job->database = g_object_ref(self->database);
    else if (self->persist_dir != NULL)
        job->persist_dir = g_strdup(self->persist_dir);
}

static GPtrArray *
tracker_snapshot_unlocked(LcMessageTracker *self)
{
    GPtrArray *snaps;
    guint      i;

    snaps = g_ptr_array_new_with_free_func((GDestroyNotify)snap_free);
    if (self->messages == NULL)
        return snaps;

    for (i = 0; i < self->messages->len; i++)
        g_ptr_array_add(snaps,
            snap_from_msg(g_ptr_array_index(self->messages, i)));
    return snaps;
}

static LcTrackedMessage *
tracker_find_unlocked(LcMessageTracker *self, const gchar *id)
{
    guint i;

    if (self->messages == NULL || id == NULL)
        return NULL;

    for (i = 0; i < self->messages->len; i++) {
        LcTrackedMessage *msg;

        msg = g_ptr_array_index(self->messages, i);
        if (g_strcmp0(msg->id, id) == 0)
            return msg;
    }
    return NULL;
}

static gboolean
tracker_on_event_thread(void)
{
    GMainContext *def;
    GMainContext *thr;

    def = g_main_context_default();
    if (def != NULL && g_main_context_is_owner(def))
        return TRUE;

    thr = g_main_context_get_thread_default();
    if (thr != NULL && g_main_context_is_owner(thr))
        return TRUE;

    return FALSE;
}

static gboolean
error_is_missing_row(const GError *error)
{
    if (error == NULL)
        return FALSE;
    if (!g_error_matches(error, LC_ERROR, LC_ERROR_DATABASE))
        return FALSE;
    if (error->message == NULL)
        return FALSE;
    return strstr(error->message, "no message") != NULL;
}

static void
messages_yaml_chmod(const gchar *filepath)
{
    if (g_chmod(filepath, 0600) == 0)
        return;
    if (g_file_test(filepath, G_FILE_TEST_EXISTS))
        g_warning("messages.yaml could not be mode 0600 (%s): %s",
                  filepath, g_strerror(errno));
}

static gboolean
tracker_db_write_snap(
    LcDatabase *db,
    TrackSnap  *snap,
    GError    **error
){
    /*
     * An unknown row uses the older statement, which does not name
     * the fact columns, so it cannot clear a known row.  A known row
     * writes the facts, and a later unknown write of this statement
     * leaves a known fact in place.
     */
    if (snap->turn_facts == 1)
        return lc_database_save_message_turn(db,
            snap->id, snap->session_key, snap->ai_session_id,
            snap->channel, snap->room, snap->sender,
            snap->body_preview, snap->received_at,
            snap->body_kept == 1 ? snap->body : NULL,
            snap->body_kept, snap->turn_started,
            snap->relayed, snap->message_id, snap->thread_id,
            snap->task_id, snap->task_cgroup, snap->session_dir,
            snap->turn_facts, error);

    return lc_database_save_message_resume(db,
        snap->id, snap->session_key, snap->ai_session_id,
        snap->channel, snap->room, snap->sender,
        snap->body_preview, snap->received_at,
        snap->body_kept == 1 ? snap->body : NULL,
        snap->body_kept, snap->turn_started, error);
}

static gboolean
tracker_db_write_all(
    LcDatabase *db,
    GPtrArray  *snaps,
    guint       next_seq,
    GError    **error
){
    guint i;

    for (i = 0; i < snaps->len; i++) {
        if (!tracker_db_write_snap(db, g_ptr_array_index(snaps, i), error))
            return FALSE;
    }
    return lc_database_save_next_seq(db, next_seq, error);
}

static gint  yaml_write_count;
static guint yaml_stall_ms;
static void (*tracker_job_stall)(void);

void
lc_message_tracker_test_set_job_stall(void (*fn)(void))
{
    tracker_job_stall = fn;
}

void
lc_message_tracker_test_set_yaml_stall_ms(guint ms)
{
    yaml_stall_ms = ms;
}

void
lc_message_tracker_test_reset_yaml_writes(void)
{
    g_atomic_int_set(&yaml_write_count, 0);
}

guint
lc_message_tracker_test_yaml_writes(void)
{
    return (guint)g_atomic_int_get(&yaml_write_count);
}

static gboolean
tracker_yaml_write(
    const gchar *persist_dir,
    GPtrArray   *snaps,
    guint        next_seq,
    GError     **error
){
    YamlMapping      *root;
    YamlSequence     *messages_seq;
    YamlDocument     *doc;
    YamlGenerator    *gen;
    YamlNode         *root_node;
    g_autofree gchar *filepath = NULL;
    gboolean          ret;
    guint             i;

    if (persist_dir == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                            "No persist_dir configured");
        return FALSE;
    }

    /* A test holds the writer here so later full writes can queue. */
    g_atomic_int_add(&yaml_write_count, 1);
    if (yaml_stall_ms > 0)
        g_usleep((gulong)yaml_stall_ms * 1000);

    if (lc_guarded_mkdir(persist_dir, 0755) != 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "Failed to create persist directory: %s",
                    persist_dir);
        return FALSE;
    }

    root = yaml_mapping_new();
    messages_seq = yaml_sequence_new();

    for (i = 0; i < snaps->len; i++) {
        TrackSnap   *msg;
        YamlMapping *entry;
        YamlNode    *entry_node;

        msg = g_ptr_array_index(snaps, i);
        entry = yaml_mapping_new();

        yaml_mapping_set_string_member(entry, "id", msg->id);
        yaml_mapping_set_string_member(entry, "session_key",
                                        msg->session_key);
        if (msg->ai_session_id != NULL)
            yaml_mapping_set_string_member(entry, "ai_session_id",
                                            msg->ai_session_id);
        if (msg->channel != NULL)
            yaml_mapping_set_string_member(entry, "channel", msg->channel);
        if (msg->room != NULL)
            yaml_mapping_set_string_member(entry, "room", msg->room);
        if (msg->sender != NULL)
            yaml_mapping_set_string_member(entry, "sender", msg->sender);
        if (msg->body_preview != NULL)
            yaml_mapping_set_string_member(entry, "body_preview",
                                            msg->body_preview);
        if (msg->received_at > 0)
            yaml_mapping_set_int_member(entry, "received_at",
                                         msg->received_at);
        /*
         * Unknown (-1) is omitted, so a file an older version reads
         * still loads, and a key that is absent loads back as unknown.
         * The body is written only when it was kept.
         */
        if (msg->body_kept >= 0)
            yaml_mapping_set_int_member(entry, "body_kept",
                                         (gint64)msg->body_kept);
        if (msg->turn_started >= 0)
            yaml_mapping_set_int_member(entry, "turn_started",
                                         (gint64)msg->turn_started);
        if (msg->body_kept == 1 && msg->body != NULL &&
            g_utf8_validate(msg->body, -1, NULL))
            yaml_mapping_set_string_member(entry, "body", msg->body);
        else if (msg->body_kept == 1)
            yaml_mapping_set_int_member(entry, "body_kept", 0);
        /*
         * Unknown facts are omitted.  A missing key loads back as
         * unknown.  A known absent id is an empty string, which is
         * not the same as a key that was never stored.
         */
        if (msg->turn_facts == 1) {
            yaml_mapping_set_int_member(entry, "turn_facts", 1);
            yaml_mapping_set_int_member(entry, "relayed",
                msg->relayed == 0 ? (gint64)0 : (gint64)1);
            if (msg->message_id != NULL)
                yaml_mapping_set_string_member(entry, "message_id",
                                                msg->message_id);
            if (msg->thread_id != NULL)
                yaml_mapping_set_string_member(entry, "thread_id",
                                                msg->thread_id);
            if (msg->task_id != NULL)
                yaml_mapping_set_string_member(entry, "task_id",
                                                msg->task_id);
            if (msg->task_cgroup != NULL)
                yaml_mapping_set_string_member(entry, "task_cgroup",
                                                msg->task_cgroup);
            if (msg->session_dir != NULL)
                yaml_mapping_set_string_member(entry, "session_dir",
                                                msg->session_dir);
        }

        entry_node = yaml_node_new_mapping(entry);
        yaml_sequence_add_element(messages_seq, entry_node);
        yaml_node_unref(entry_node);
        yaml_mapping_unref(entry);
    }

    yaml_mapping_set_sequence_member(root, "messages", messages_seq);
    yaml_sequence_unref(messages_seq);
    yaml_mapping_set_int_member(root, "next_seq", (gint64)next_seq);

    root_node = yaml_node_new_mapping(root);
    doc = yaml_document_new_with_root(root_node);
    yaml_node_unref(root_node);
    yaml_mapping_unref(root);

    gen = yaml_generator_new();
    yaml_generator_set_document(gen, doc);

    filepath = g_build_filename(persist_dir, MESSAGE_PERSIST_FILENAME, NULL);
    {
        g_autofree gchar *text = NULL;
        gsize             length = 0;

        /*
         * Created 0600.  An unguarded path cannot use
         * lc_guarded_set_contents: that call refuses to create a file
         * it does not already cover.
         */
        text = yaml_generator_to_data(gen, &length, error);
        if (text == NULL)
            ret = FALSE;
        else if (lc_guarded_covers(filepath))
            ret = lc_guarded_set_contents(filepath, text, (gssize)length,
                                          0600, error);
        else
            ret = g_file_set_contents_full(
                filepath, text, (gssize)length,
                G_FILE_SET_CONTENTS_CONSISTENT, 0600, error);
    }
    /*
     * A file that is still wider than 0600.  One created at 0600 has
     * nothing to narrow.  The message text must not stay group-readable.
     */
    if (ret) {
        GStatBuf st;

        if (g_stat(filepath, &st) == 0 && (st.st_mode & 0177) != 0)
            messages_yaml_chmod(filepath);
    }

    g_object_unref(gen);
    g_object_unref(doc);
    return ret;
}

static gboolean
tracker_flush_job(LcMessageTracker *self, TrackJob *job, GError **error)
{
    GPtrArray *snaps;
    guint      seq;
    gboolean   ok;

    /* Read the rows at execution time, so a flag that moved to 1 after
     * this job was queued is what gets written.  The SQL is monotonic
     * as well: a stale 0 cannot put turn_started back to 0. */
    g_mutex_lock(&self->lock);
    snaps = tracker_snapshot_unlocked(self);
    seq = self->next_seq;
    g_mutex_unlock(&self->lock);

    if (job->database != NULL)
        ok = tracker_db_write_all(job->database, snaps, seq, error);
    else
        ok = tracker_yaml_write(job->persist_dir, snaps, seq, error);

    g_ptr_array_unref(snaps);
    return ok;
}

static void
tracker_mark_db(
    LcMessageTracker *self,
    TrackJob         *job,
    gboolean         *ok,
    gboolean         *unsupported,
    gboolean         *missing,
    GError          **error
){
    GError *local = NULL;

    if (!lc_database_mark_message_started(job->database, job->id, &local)) {
        if (g_error_matches(local, LC_ERROR, LC_ERROR_UNSUPPORTED)) {
            /* The flag stays unknown.  The turn runs, and a restart asks. */
            g_clear_error(&local);
            *unsupported = TRUE;
            *ok = TRUE;
            return;
        }
        if (error_is_missing_row(local)) {
            /* UPDATE only.  A late mark must not insert the row again. */
            g_clear_error(&local);
            *missing = TRUE;
            *ok = TRUE;
            return;
        }
        *ok = FALSE;
        *error = local;
        return;
    }

    g_mutex_lock(&self->lock);
    {
        LcTrackedMessage *found;

        found = tracker_find_unlocked(self, job->id);
        if (found != NULL)
            found->turn_started = 1;
    }
    g_mutex_unlock(&self->lock);
    *ok = TRUE;
}

static void
tracker_mark_yaml(
    LcMessageTracker *self,
    TrackJob         *job,
    gboolean         *ok,
    gboolean         *missing,
    GError          **error
){
    GPtrArray *snaps;
    guint      seq;
    gint       prev;

    g_mutex_lock(&self->lock);
    {
        LcTrackedMessage *found;

        found = tracker_find_unlocked(self, job->id);
        if (found == NULL) {
            g_mutex_unlock(&self->lock);
            *missing = TRUE;
            *ok = TRUE;
            return;
        }
        prev = found->turn_started;
        found->turn_started = 1;
        snaps = tracker_snapshot_unlocked(self);
        seq = self->next_seq;
    }
    g_mutex_unlock(&self->lock);

    if (!tracker_yaml_write(job->persist_dir, snaps, seq, error)) {
        g_ptr_array_unref(snaps);
        g_mutex_lock(&self->lock);
        {
            LcTrackedMessage *found;

            found = tracker_find_unlocked(self, job->id);
            if (found != NULL && found->turn_started == 1)
                found->turn_started = prev;
        }
        g_mutex_unlock(&self->lock);
        *ok = FALSE;
        return;
    }

    g_ptr_array_unref(snaps);
    *ok = TRUE;
}

static void
tracker_job_finish(
    LcMessageTracker *self,
    TrackJob         *job,
    gboolean          ok,
    gboolean          unsupported,
    gboolean          missing,
    GError           *error
){
    g_mutex_lock(&self->write_mu);
    if (job->result != NULL) {
        job->result->ok = ok;
        job->result->unsupported = unsupported;
        job->result->missing = missing;
        job->result->error = error;
        job->result->filled = TRUE;
        error = NULL;
    }
    if (error != NULL)
        g_error_free(error);
    self->written++;
    g_cond_broadcast(&self->write_cond);
    g_mutex_unlock(&self->write_mu);
    track_job_free(job);
}

static void
tracker_job_run(LcMessageTracker *self, TrackJob *job)
{
    GError  *error = NULL;
    gboolean ok = TRUE;
    gboolean unsupported = FALSE;
    gboolean missing = FALSE;

    /* A test holds the writer here, before this job touches the store. */
    if (tracker_job_stall != NULL)
        tracker_job_stall();

    switch (job->kind) {
    case TRACK_JOB_ROW:
        if (!tracker_db_write_snap(job->database, job->row, &error) ||
            !lc_database_save_next_seq(job->database, job->next_seq, &error))
        {
            g_warning("Failed to save tracked message '%s': %s",
                      job->row->id,
                      error != NULL ? error->message : "unknown");
            g_clear_error(&error);
        }
        ok = TRUE;
        break;

    case TRACK_JOB_REMOVE:
        if (job->database == NULL ||
            !lc_database_is_open(job->database)) {
            g_warning("Failed to remove message from DB: %s",
                      "database is closed");
        } else if (!lc_database_remove_message(job->database, job->id,
                                               &error)) {
            g_warning("Failed to remove message from DB: %s",
                      error != NULL ? error->message : "unknown");
            g_clear_error(&error);
        }
        ok = TRUE;
        break;

    case TRACK_JOB_CLEAR:
        {
            guint i;

            for (i = 0; i < job->ids->len; i++) {
                const gchar *id;

                id = g_ptr_array_index(job->ids, i);
                if (job->database == NULL ||
                    !lc_database_is_open(job->database)) {
                    g_warning("Failed to remove message '%s' from DB: %s",
                              id, "database is closed");
                    continue;
                }
                if (!lc_database_remove_message(job->database, id, &error)) {
                    g_warning("Failed to remove message '%s' from DB: %s",
                              id,
                              error != NULL ? error->message : "unknown");
                    g_clear_error(&error);
                }
            }
        }
        ok = TRUE;
        break;

    case TRACK_JOB_MARK:
        if (job->database != NULL)
            tracker_mark_db(self, job, &ok, &unsupported, &missing, &error);
        else
            tracker_mark_yaml(self, job, &ok, &missing, &error);
        break;

    case TRACK_JOB_FLUSH:
        {
            gboolean skip = FALSE;

            /*
             * A later full write is already queued, and nobody is
             * waiting on this one.  Its snapshot would be stale: the
             * later write reads memory when it runs.  A mark is not a
             * flush, and a flush something waits on is never skipped.
             */
            g_mutex_lock(&self->write_mu);
            if (self->flush_queued > 0)
                self->flush_queued--;
            if (self->flush_queued > 0 && job->result == NULL)
                skip = TRUE;
            g_mutex_unlock(&self->write_mu);
            if (!skip)
                ok = tracker_flush_job(self, job, &error);
        }
        if (!ok && !job->strict) {
            g_warning("Failed to save message tracker: %s",
                      error != NULL ? error->message : "unknown");
            g_clear_error(&error);
            ok = TRUE;
        }
        break;

    case TRACK_JOB_QUIT:
        break;

    default:
        break;
    }

    tracker_job_finish(self, job, ok, unsupported, missing, error);
}

static gpointer
tracker_writer(gpointer data)
{
    LcMessageTracker *self = data;
    gboolean drop;

    for (;;) {
        TrackJob *job;

        job = g_async_queue_pop(self->writes);
        if (job->kind == TRACK_JOB_QUIT) {
            tracker_job_finish(self, job, TRUE, FALSE, FALSE, NULL);
            break;
        }
        tracker_job_run(self, job);
    }

    g_mutex_lock(&self->write_mu);
    drop = self->drop_ref_on_exit;
    g_mutex_unlock(&self->write_mu);
    if (drop)
        g_object_unref(self);

    return NULL;
}

static gboolean
tracker_submit(
    LcMessageTracker *self,
    TrackJob         *job,
    gboolean          wait,
    GError          **error
){
    TrackResult result;

    memset(&result, 0, sizeof(result));
    result.ok = TRUE;
    if (wait)
        job->result = &result;

    g_mutex_lock(&self->write_mu);
    if (job->kind == TRACK_JOB_FLUSH)
        self->flush_queued++;
    if (self->writer_closed) {
        gboolean mark = (job->kind == TRACK_JOB_MARK);

        if (job->kind == TRACK_JOB_FLUSH && self->flush_queued > 0)
            self->flush_queued--;
        g_mutex_unlock(&self->write_mu);
        track_job_free(job);
        /* A mark has nothing left to write.  Refusing it drops the turn. */
        if (mark)
            return TRUE;
        if (wait) {
            g_set_error_literal(error, LC_ERROR, LC_ERROR_DATABASE,
                                "message tracker is shut down");
            return FALSE;
        }
        return TRUE;
    }

    if (self->writes == NULL)
        self->writes = g_async_queue_new();
    if (self->writer == NULL)
        self->writer = g_thread_new("lc-msg-tracker", tracker_writer, self);

    self->queued++;
    g_async_queue_push(self->writes, job);
    if (!wait) {
        g_mutex_unlock(&self->write_mu);
        return TRUE;
    }

    while (!result.filled)
        g_cond_wait(&self->write_cond, &self->write_mu);
    g_mutex_unlock(&self->write_mu);

    if (result.error != NULL)
        g_propagate_error(error, result.error);
    return result.ok;
}

static gboolean
tracker_writer_shutdown(LcMessageTracker *self, guint timeout_ms)
{
    TrackJob *job;
    GThread  *thread;
    gint64    deadline;
    gboolean  forever;
    gboolean  drained;

    forever = (timeout_ms == G_MAXUINT);

    g_mutex_lock(&self->write_mu);
    if (self->writer == NULL) {
        self->writer_closed = TRUE;
        g_mutex_unlock(&self->write_mu);
        return TRUE;
    }

    self->writer_closed = TRUE;
    job = track_job_new(TRACK_JOB_QUIT);
    self->queued++;
    g_async_queue_push(self->writes, job);

    if (forever) {
        while (self->written < self->queued)
            g_cond_wait(&self->write_cond, &self->write_mu);
        drained = TRUE;
    } else {
        deadline = g_get_monotonic_time() +
            (gint64)timeout_ms * G_TIME_SPAN_MILLISECOND;
        drained = TRUE;
        while (self->written < self->queued) {
            if (!g_cond_wait_until(&self->write_cond, &self->write_mu,
                                   deadline)) {
                drained = (self->written >= self->queued);
                break;
            }
        }
    }

    /*
     * It finished while the timeout was being noticed.  Join it.
     * Setting the flag after the thread has already left would unref
     * a tracker the thread is no longer holding.
     */
    if (!drained && self->written >= self->queued)
        drained = TRUE;

    if (!drained) {
        self->drop_ref_on_exit = TRUE;
        g_object_ref(self);
        thread = self->writer;
        self->writer = NULL;
        g_mutex_unlock(&self->write_mu);
        g_warning("Message tracker: writes still running after %u ms; "
                  "leaving them to the writer", timeout_ms);
        g_thread_unref(thread);
        return FALSE;
    }

    thread = self->writer;
    self->writer = NULL;
    g_mutex_unlock(&self->write_mu);
    g_thread_join(thread);
    return TRUE;
}

gboolean
lc_message_tracker_shutdown(LcMessageTracker *self, guint timeout_ms)
{
    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), FALSE);

    return tracker_writer_shutdown(self, timeout_ms);
}

/* A caller that owns a main context must not wait.  mark_started is the
 * exception: the turn's worker waits until the row is durable.  save()
 * also waits, including on the thread that migrates the file, because
 * its boolean is a finished write. */
static gboolean
tracker_caller_waits(void)
{
    return !tracker_on_event_thread();
}

gchar *
lc_message_tracker_add(
    LcMessageTracker *self,
    const gchar      *session_key,
    const gchar      *ai_session_id,
    const gchar      *channel,
    const gchar      *room,
    const gchar      *sender,
    const gchar      *body
){
    return lc_message_tracker_add_tracked(self, session_key, ai_session_id,
                                          channel, room, sender, body, TRUE);
}

static gchar *tracker_add(LcMessageTracker *self,
                               const gchar *session_key,
                               const gchar *ai_session_id,
                               const gchar *channel,
                               const gchar *room,
                               const gchar *sender,
                               const gchar *body,
                               gboolean keep_body,
                               gint turn_facts,
                               gint relayed,
                               const gchar *message_id,
                               const gchar *thread_id,
                               const gchar *task_id,
                               const gchar *task_cgroup,
                               const gchar *session_dir);

static const gchar *
fact_or_empty(const gchar *text)
{
    return text != NULL ? text : "";
}

gchar *
lc_message_tracker_add_tracked(
    LcMessageTracker *self,
    const gchar      *session_key,
    const gchar      *ai_session_id,
    const gchar      *channel,
    const gchar      *room,
    const gchar      *sender,
    const gchar      *body,
    gboolean          keep_body
){
    /* Facts stay unknown.  A resume of this row asks the room again. */
    return tracker_add(self, session_key, ai_session_id, channel, room,
                       sender, body, keep_body,
                       -1, -1, NULL, NULL, NULL, NULL, NULL);
}

gchar *
lc_message_tracker_add_turn(
    LcMessageTracker *self,
    const gchar      *session_key,
    const gchar      *ai_session_id,
    const gchar      *channel,
    const gchar      *room,
    const gchar      *sender,
    const gchar      *body,
    gboolean          keep_body,
    gboolean          relayed,
    const gchar      *message_id,
    const gchar      *thread_id,
    const gchar      *task_id,
    const gchar      *task_cgroup,
    const gchar      *session_dir
){
    return tracker_add(self, session_key, ai_session_id, channel, room,
                       sender, body, keep_body,
                       1, relayed ? 1 : 0,
                       fact_or_empty(message_id),
                       fact_or_empty(thread_id),
                       fact_or_empty(task_id),
                       fact_or_empty(task_cgroup),
                       fact_or_empty(session_dir));
}

static gchar *
tracker_add(
    LcMessageTracker *self,
    const gchar      *session_key,
    const gchar      *ai_session_id,
    const gchar      *channel,
    const gchar      *room,
    const gchar      *sender,
    const gchar      *body,
    gboolean          keep_body,
    gint              turn_facts,
    gint              relayed,
    const gchar      *message_id,
    const gchar      *thread_id,
    const gchar      *task_id,
    const gchar      *task_cgroup,
    const gchar      *session_dir
){
    LcTrackedMessage *msg;
    g_autofree gchar *id = NULL;
    g_autofree gchar *preview = NULL;
    g_autofree gchar *stored = NULL;
    TrackJob         *job;
    gint64            now;
    gint              body_kept;
    gchar            *ret;

    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), NULL);
    g_return_val_if_fail(session_key != NULL, NULL);

    now = g_get_real_time() / G_USEC_PER_SEC;
    preview = make_body_preview(body);
    /*
     * The bound is bytes of the body, not characters.  An empty body is
     * kept.  A NULL body, one past the bound, or one the caller cannot
     * keep (an attachment) stores the preview only.
     */
    body_kept = 0;
    if (keep_body && body != NULL &&
        strlen(body) <= LC_MESSAGE_TRACKER_BODY_MAX) {
        stored = g_strdup(body);
        body_kept = 1;
    }

    g_mutex_lock(&self->lock);

    id = g_strdup_printf("msg-%u-%" G_GINT64_FORMAT, self->next_seq++, now);
    msg = lc_tracked_message_new(
        id, session_key, ai_session_id,
        channel, room, sender, preview, now,
        stored, body_kept, 0,
        turn_facts, relayed, message_id, thread_id,
        task_id, task_cgroup, session_dir);
    /*
     * 256 messages at the per-message bound are the whole budget.
     * The next one keeps its preview, and the room is asked again.
     */
    if (msg->body_kept == 1 && msg->body != NULL) {
        gsize n;

        n = strlen(msg->body);
        if (self->kept_bytes > LC_MESSAGE_TRACKER_KEPT_MAX ||
            n > LC_MESSAGE_TRACKER_KEPT_MAX - self->kept_bytes) {
            g_free(msg->body);
            msg->body = NULL;
            msg->body_kept = 0;
        } else {
            self->kept_bytes += n;
        }
    }
    g_ptr_array_add(self->messages, msg);

    g_info("Message tracked: '%s' (session '%s', sender '%s')",
           msg->id, session_key, sender ? sender : "(unknown)");

    /*
     * A database add writes this row only.  YAML is one document, so
     * that path rewrites the file from memory when the job runs.
     */
    if (self->database != NULL && lc_database_is_open(self->database)) {
        job = track_job_new(TRACK_JOB_ROW);
        job->row = snap_from_msg(msg);
        job->next_seq = self->next_seq;
        job->database = g_object_ref(self->database);
    } else {
        job = track_job_new(TRACK_JOB_FLUSH);
        track_job_take_backend(self, job);
    }

    /* The caller's copy.  msg->id stays with the row. */
    ret = g_strdup(msg->id);
    g_mutex_unlock(&self->lock);

    if (job->database != NULL || job->persist_dir != NULL)
        tracker_submit(self, job, tracker_caller_waits(), NULL);
    else
        track_job_free(job);

    return ret;
}

gboolean
lc_message_tracker_mark_started(
    LcMessageTracker *self,
    const gchar      *message_id,
    GError          **error
){
    LcTrackedMessage *found;
    TrackJob         *job;

    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), FALSE);
    g_return_val_if_fail(message_id != NULL, FALSE);

    /*
     * The turn worker calls this and waits until the write is durable,
     * which is before the text is given to the CLI.  The memory lock is
     * not held across that wait: the writer sets the flag after the
     * UPDATE, or rolls the YAML flag back when the file write fails.
     * A missing id is not an error.  The turn runs, as it did before a
     * failed mark refused it.
     */
    g_mutex_lock(&self->lock);
    found = tracker_find_unlocked(self, message_id);
    if (found == NULL || found->turn_started == 1) {
        g_mutex_unlock(&self->lock);
        return TRUE;
    }

    job = track_job_new(TRACK_JOB_MARK);
    job->id = g_strdup(message_id);
    job->strict = TRUE;
    track_job_take_backend(self, job);
    g_mutex_unlock(&self->lock);

    if (job->database == NULL && job->persist_dir == NULL) {
        track_job_free(job);
        /* Nothing to write.  Refusing the mark would drop the turn. */
        return TRUE;
    }

    /* Always wait, including when this caller owns a main context. */
    return tracker_submit(self, job, TRUE, error);
}

gboolean
lc_message_tracker_remove(
    LcMessageTracker *self,
    const gchar      *message_id
){
    TrackJob *job;
    guint     i;

    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), FALSE);
    g_return_val_if_fail(message_id != NULL, FALSE);

    g_mutex_lock(&self->lock);

    for (i = 0; self->messages != NULL && i < self->messages->len; i++) {
        LcTrackedMessage *msg;

        msg = g_ptr_array_index(self->messages, i);
        if (g_strcmp0(msg->id, message_id) != 0)
            continue;

        g_info("Message completed: '%s'", message_id);
        if (msg->body_kept == 1 && msg->body != NULL) {
            gsize n;

            n = strlen(msg->body);
            if (n > self->kept_bytes)
                self->kept_bytes = 0;
            else
                self->kept_bytes -= n;
        }
        g_ptr_array_remove_index(self->messages, i);

        if (self->database != NULL && lc_database_is_open(self->database)) {
            job = track_job_new(TRACK_JOB_REMOVE);
            job->id = g_strdup(message_id);
            job->database = g_object_ref(self->database);
        } else {
            job = track_job_new(TRACK_JOB_FLUSH);
            track_job_take_backend(self, job);
        }
        g_mutex_unlock(&self->lock);

        if (job->database != NULL || job->persist_dir != NULL)
            tracker_submit(self, job, tracker_caller_waits(), NULL);
        else
            track_job_free(job);
        return TRUE;
    }

    g_mutex_unlock(&self->lock);
    return FALSE;
}

void
lc_message_tracker_clear(LcMessageTracker *self)
{
    TrackJob *job;
    guint     n;
    guint     i;

    g_return_if_fail(LC_IS_MESSAGE_TRACKER(self));

    g_mutex_lock(&self->lock);

    if (self->messages == NULL || self->messages->len == 0) {
        g_mutex_unlock(&self->lock);
        return;
    }

    n = self->messages->len;
    if (self->database != NULL && lc_database_is_open(self->database)) {
        /*
         * The ids at queue time.  A row added after this clear was
         * queued is not in the list, and the delete must not take it.
         */
        job = track_job_new(TRACK_JOB_CLEAR);
        job->ids = g_ptr_array_new_with_free_func(g_free);
        job->database = g_object_ref(self->database);
        for (i = 0; i < self->messages->len; i++) {
            LcTrackedMessage *msg;

            msg = g_ptr_array_index(self->messages, i);
            g_ptr_array_add(job->ids, g_strdup(msg->id));
        }
    } else {
        job = track_job_new(TRACK_JOB_FLUSH);
        track_job_take_backend(self, job);
    }

    g_info("Message tracker cleared (%u entr%s discarded before restart)",
           n, n == 1 ? "y" : "ies");
    g_ptr_array_set_size(self->messages, 0);
    self->kept_bytes = 0;
    g_mutex_unlock(&self->lock);

    if (job->database != NULL || job->persist_dir != NULL)
        tracker_submit(self, job, tracker_caller_waits(), NULL);
    else
        track_job_free(job);
}

guint
lc_message_tracker_get_count(LcMessageTracker *self)
{
    guint n;

    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), 0);

    g_mutex_lock(&self->lock);
    n = self->messages->len;
    g_mutex_unlock(&self->lock);
    return n;
}

GList *
lc_message_tracker_list(LcMessageTracker *self)
{
    GList *list = NULL;
    guint  i;

    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), NULL);

    /*
     * Copies, made while the lock is held, so a caller can free the
     * tracker or the row and still read what list() returned.
     */
    g_mutex_lock(&self->lock);
    for (i = 0; i < self->messages->len; i++)
        list = g_list_prepend(list,
            lc_tracked_message_copy(
                g_ptr_array_index(self->messages, i)));
    g_mutex_unlock(&self->lock);

    return g_list_reverse(list);
}

gchar *
lc_message_tracker_format(LcMessageTracker *self)
{
    GString *buf;
    guint    i;

    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), NULL);

    g_mutex_lock(&self->lock);

    buf = g_string_new(NULL);
    g_string_append_printf(buf, "In-flight messages (%u):\n",
                            self->messages->len);

    if (self->messages->len == 0) {
        g_string_append(buf, "  (none)\n");
        g_mutex_unlock(&self->lock);
        return g_string_free(buf, FALSE);
    }

    for (i = 0; i < self->messages->len; i++) {
        LcTrackedMessage *msg;

        msg = (LcTrackedMessage *)g_ptr_array_index(self->messages, i);

        g_string_append_printf(buf,
            "\n  %s\n"
            "    Session:  %s\n"
            "    AI:       %s\n"
            "    Sender:   %s\n"
            "    Channel:  %s\n"
            "    Room:     %s\n"
            "    Prompt:   %s\n",
            msg->id,
            msg->session_key  ? msg->session_key  : "(unknown)",
            msg->ai_session_id ? msg->ai_session_id : "(pending)",
            msg->sender        ? msg->sender        : "(unknown)",
            msg->channel       ? msg->channel       : "(unknown)",
            msg->room          ? msg->room          : "(none)",
            msg->body_preview  ? msg->body_preview  : "(empty)");

        if (msg->received_at > 0) {
            g_autoptr(GDateTime) dt = NULL;
            g_autofree gchar    *ts = NULL;

            dt = g_date_time_new_from_unix_utc(msg->received_at);
            if (dt != NULL) {
                ts = g_date_time_format_iso8601(dt);
                g_string_append_printf(buf,
                    "    Received: %s\n", ts);
            }
        }
    }

    g_mutex_unlock(&self->lock);
    return g_string_free(buf, FALSE);
}

/* ========================================================================= */
/* Database backend                                                          */
/* ========================================================================= */

void
lc_message_tracker_set_database(
    LcMessageTracker *self,
    LcDatabase       *db
){
    g_return_if_fail(LC_IS_MESSAGE_TRACKER(self));

    g_mutex_lock(&self->lock);
    g_clear_object(&self->database);
    if (db != NULL)
        self->database = g_object_ref(db);
    g_mutex_unlock(&self->lock);
}

static gboolean
load_messages_from_db(
    LcDatabase *db,
    GPtrArray  *messages,
    guint      *next_seq,
    GError    **error
){
    GPtrArray *rows;
    guint      i;
    guint      restored;

    rows = lc_database_load_messages(db, error);
    if (rows == NULL)
        return FALSE;

    for (i = 0; i < rows->len; i++) {
        LcDbMessage *row;

        row = (LcDbMessage *)g_ptr_array_index(rows, i);
        g_ptr_array_add(messages,
            lc_tracked_message_new(
                row->id, row->session_key, row->ai_session_id,
                row->channel, row->room, row->sender,
                row->body_preview, row->received_at,
                row->body, row->body_kept, row->turn_started,
                row->turn_facts, row->relayed,
                row->message_id, row->thread_id, row->task_id,
                row->task_cgroup, row->session_dir));
    }

    g_info("Loaded %u in-flight message(s) from database", rows->len);
    g_ptr_array_unref(rows);

    restored = lc_database_load_next_seq(db);
    if (restored > *next_seq)
        *next_seq = restored;

    return TRUE;
}

/* ========================================================================= */
/* Persistence                                                               */
/* ========================================================================= */

gboolean
lc_message_tracker_save(
    LcMessageTracker *self,
    GError          **error
){
    TrackJob *job;

    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), FALSE);

    /*
     * Always waits, including on the event thread.  Startup checks the
     * boolean and then renames messages.yaml; a queued write that had
     * not landed yet would rename over a row that is not there.
     * The snapshot is taken when the job runs, and the SQL keeps a
     * turn_started of 1.
     */
    g_mutex_lock(&self->lock);
    job = track_job_new(TRACK_JOB_FLUSH);
    job->strict = TRUE;
    track_job_take_backend(self, job);
    g_mutex_unlock(&self->lock);

    if (job->database == NULL && job->persist_dir == NULL) {
        track_job_free(job);
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                            "No persist_dir configured");
        return FALSE;
    }

    return tracker_submit(self, job, TRUE, error);
}

/* A flag is the plain scalar 0 or 1.  A quoted scalar, a boolean, or
 * any other text is unknown. */
static gint
yaml_flag_01(YamlMapping *entry, const gchar *key)
{
    YamlNode    *node;
    const gchar *text;

    node = yaml_mapping_get_member(entry, key);
    if (node == NULL)
        return -1;
    if (yaml_node_get_node_type(node) != YAML_NODE_SCALAR)
        return -1;
    if (yaml_node_get_scalar_style(node) != YAML_SCALAR_STYLE_PLAIN)
        return -1;
    text = yaml_node_get_scalar(node);
    if (g_strcmp0(text, "0") == 0)
        return 0;
    if (g_strcmp0(text, "1") == 0)
        return 1;
    return -1;
}

static gboolean
tracker_load_yaml(
    const gchar *persist_dir,
    GPtrArray   *messages,
    guint       *next_seq,
    GError     **error
){
    g_autofree gchar *filepath = NULL;
    YamlParser       *parser;
    YamlNode         *root_node;
    YamlMapping      *root;
    YamlNode         *messages_node;
    GError           *local_error = NULL;

    if (persist_dir == NULL)
        return TRUE;

    filepath = g_build_filename(persist_dir,
                                MESSAGE_PERSIST_FILENAME, NULL);

    if (!lc_guarded_exists(filepath))
        return TRUE;

    parser = yaml_parser_new();
    if (!lc_guarded_yaml_load(parser, filepath, &local_error)) {
        g_object_unref(parser);
        g_propagate_error(error, local_error);
        return FALSE;
    }

    root_node = yaml_parser_get_root(parser);
    if (root_node == NULL ||
        yaml_node_get_node_type(root_node) != YAML_NODE_MAPPING)
    {
        g_object_unref(parser);
        return TRUE;
    }

    root = yaml_node_get_mapping(root_node);
    messages_node = yaml_mapping_get_member(root, "messages");

    if (messages_node != NULL &&
        yaml_node_get_node_type(messages_node) == YAML_NODE_SEQUENCE)
    {
        YamlSequence *seq;
        guint         count;
        guint         i;

        seq   = yaml_node_get_sequence(messages_node);
        count = yaml_sequence_get_length(seq);

        for (i = 0; i < count; i++) {
            YamlNode    *elem;
            YamlMapping *entry;
            const gchar *id;
            const gchar *session_key;
            const gchar *body;
            const gchar *message_id;
            const gchar *thread_id;
            const gchar *task_id;
            const gchar *task_cgroup;
            const gchar *session_dir;
            gint         body_kept;
            gint         turn_started;
            gint         turn_facts;
            gint         relayed;

            elem = yaml_sequence_get_element(seq, i);
            if (elem == NULL ||
                yaml_node_get_node_type(elem) != YAML_NODE_MAPPING)
                continue;

            entry = yaml_node_get_mapping(elem);
            id = yaml_mapping_get_string_member(entry, "id");
            session_key = yaml_mapping_get_string_member(entry,
                                                          "session_key");

            if (id == NULL || session_key == NULL)
                continue;

            body = NULL;
            body_kept = -1;
            turn_started = -1;
            turn_facts = -1;
            relayed = -1;
            message_id = NULL;
            thread_id = NULL;
            task_id = NULL;
            task_cgroup = NULL;
            session_dir = NULL;
            body_kept = yaml_flag_01(entry, "body_kept");
            turn_started = yaml_flag_01(entry, "turn_started");
            if (yaml_mapping_has_member(entry, "body"))
                body = yaml_mapping_get_string_member(entry, "body");
            /*
             * A missing key is unknown, including on a row that says
             * its facts were stored.  An empty string is known absent.
             * A flag counts only as the plain integer 0 or 1.
             */
            if (yaml_flag_01(entry, "turn_facts") == 1) {
                turn_facts = 1;
                relayed = yaml_flag_01(entry, "relayed");
                if (yaml_mapping_has_member(entry, "message_id"))
                    message_id = yaml_mapping_get_string_member(entry,
                                                                 "message_id");
                if (yaml_mapping_has_member(entry, "thread_id"))
                    thread_id = yaml_mapping_get_string_member(entry,
                                                                "thread_id");
                if (yaml_mapping_has_member(entry, "task_id"))
                    task_id = yaml_mapping_get_string_member(entry,
                                                              "task_id");
                if (yaml_mapping_has_member(entry, "task_cgroup"))
                    task_cgroup = yaml_mapping_get_string_member(
                        entry, "task_cgroup");
                if (yaml_mapping_has_member(entry, "session_dir"))
                    session_dir = yaml_mapping_get_string_member(
                        entry, "session_dir");
            }

            g_ptr_array_add(messages,
                lc_tracked_message_new(
                    id, session_key,
                    yaml_mapping_get_string_member(entry, "ai_session_id"),
                    yaml_mapping_get_string_member(entry, "channel"),
                    yaml_mapping_get_string_member(entry, "room"),
                    yaml_mapping_get_string_member(entry, "sender"),
                    yaml_mapping_get_string_member(entry, "body_preview"),
                    yaml_mapping_has_member(entry, "received_at")
                        ? yaml_mapping_get_int_member(entry, "received_at")
                        : 0,
                    body, body_kept, turn_started,
                    turn_facts, relayed, message_id, thread_id,
                    task_id, task_cgroup, session_dir));
        }

        g_info("Loaded %u in-flight message(s) from %s",
               messages->len, filepath);
    }

    if (yaml_mapping_has_member(root, "next_seq")) {
        guint restored = (guint)yaml_mapping_get_int_member(root, "next_seq");
        if (restored > *next_seq)
            *next_seq = restored;
    }

    g_object_unref(parser);
    return TRUE;
}

gboolean
lc_message_tracker_load(
    LcMessageTracker *self,
    GError          **error
){
    LcDatabase *db = NULL;
    gchar      *dir = NULL;
    GPtrArray  *fresh;
    guint       seq;
    guint       i;
    gboolean    ok;

    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), FALSE);

    /*
     * The read is on this caller.  It is startup and the tests, not the
     * per-message path.  The lock covers only the swap at the end.
     */
    g_mutex_lock(&self->lock);
    if (self->database != NULL && lc_database_is_open(self->database))
        db = g_object_ref(self->database);
    else if (self->persist_dir != NULL)
        dir = g_strdup(self->persist_dir);
    seq = self->next_seq;
    g_mutex_unlock(&self->lock);

    fresh = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_tracked_message_free);
    if (db != NULL)
        ok = load_messages_from_db(db, fresh, &seq, error);
    else
        ok = tracker_load_yaml(dir, fresh, &seq, error);
    g_clear_object(&db);
    g_free(dir);

    if (!ok) {
        g_ptr_array_unref(fresh);
        return FALSE;
    }

    g_mutex_lock(&self->lock);
    if (self->messages != NULL)
        g_ptr_array_unref(self->messages);
    self->messages = fresh;
    if (seq > self->next_seq)
        self->next_seq = seq;
    /*
     * Count what was loaded.  A file already over the cap keeps those
     * bodies; only a message added after this is held to the preview.
     */
    self->kept_bytes = 0;
    for (i = 0; i < self->messages->len; i++) {
        LcTrackedMessage *loaded;
        gsize n;

        loaded = g_ptr_array_index(self->messages, i);
        if (loaded->body_kept != 1 || loaded->body == NULL)
            continue;
        n = strlen(loaded->body);
        if (self->kept_bytes > G_MAXSIZE - n)
            self->kept_bytes = G_MAXSIZE;
        else
            self->kept_bytes += n;
    }
    tracker_sort_unlocked(self);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

static gboolean
tracker_use_database(
    LcMessageTracker *self,
    LcDatabase       *db,
    GError          **error
){
    lc_message_tracker_set_database(self, db);
    return lc_message_tracker_load(self, error);
}

gboolean
lc_message_tracker_adopt_yaml(
    LcMessageTracker *self,
    LcDatabase       *db,
    gboolean          database_is_new,
    GError          **error
){
    g_autofree gchar *stamp = NULL;
    g_autofree gchar *yaml_path = NULL;
    g_autofree gchar *dir = NULL;
    GPtrArray        *existing = NULL;
    gboolean          import = FALSE;

    g_return_val_if_fail(LC_IS_MESSAGE_TRACKER(self), FALSE);
    g_return_val_if_fail(LC_IS_DATABASE(db), FALSE);

    /*
     * The read is startup, the same caller as lc_message_tracker_load().
     * The lock is not held across the database.
     */
    stamp = lc_database_meta_get(db, MESSAGES_YAML_MIGRATED_KEY, error);
    if (error != NULL && *error != NULL) {
        if ((*error)->code == LC_ERROR_UNSUPPORTED) {
            g_clear_error(error);
            return tracker_use_database(self, db, error);
        }
        return FALSE;
    }

    /* Already decided.  A later plant is not read, even on a new flag. */
    if (stamp != NULL)
        return tracker_use_database(self, db, error);

    /*
     * A database this open did not create is stamped before the file
     * is looked at.  An empty messages table is not "just created",
     * and a plant must not be imported into it.
     */
    if (!database_is_new) {
        if (!lc_database_meta_set(db, MESSAGES_YAML_MIGRATED_KEY, "1",
                                  error))
            return FALSE;
        return tracker_use_database(self, db, error);
    }

    existing = lc_database_load_messages(db, error);
    if (existing == NULL)
        return FALSE;
    if (existing->len > 0) {
        g_ptr_array_unref(existing);
        if (!lc_database_meta_set(db, MESSAGES_YAML_MIGRATED_KEY, "1",
                                  error))
            return FALSE;
        return tracker_use_database(self, db, error);
    }
    g_ptr_array_unref(existing);

    g_mutex_lock(&self->lock);
    if (self->persist_dir != NULL)
        dir = g_strdup(self->persist_dir);
    g_mutex_unlock(&self->lock);

    if (database_is_new && dir != NULL) {
        yaml_path = g_build_filename(dir, MESSAGE_PERSIST_FILENAME, NULL);
        import = lc_guarded_exists(yaml_path);
    }

    if (import) {
        if (!lc_message_tracker_load(self, error))
            return FALSE;
        lc_message_tracker_set_database(self, db);
        if (!lc_message_tracker_save(self, error))
            return FALSE;
        g_info("Migrated %u message(s) from YAML to the database",
               lc_message_tracker_get_count(self));
        if (lc_guarded_unlink(yaml_path) == 0)
            g_info("Removed %s after migrating it", yaml_path);
        else
            g_warning("Could not remove %s: %s",
                      yaml_path, g_strerror(errno));
    } else if (!tracker_use_database(self, db, error)) {
        return FALSE;
    }

    /*
     * Set even when there was no file.  An existing database with an
     * empty messages table does not import, and the key stops a plant
     * on the next start.  A crash before this line, on a database that
     * already existed, does not retry the import.
     */
    return lc_database_meta_set(db, MESSAGES_YAML_MIGRATED_KEY, "1", error);
}
