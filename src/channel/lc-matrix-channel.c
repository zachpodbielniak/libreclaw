/*
 * lc-matrix-channel.c - Matrix messaging channel via libsoup
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "util/lc-guarded-file.h"
#include "channel/lc-matrix-channel-private.h"
#include "channel/lc-mention-pill-private.h"
#include "util/lc-source.h"
#include "util/lc-http.h"
#include "util/lc-text-split.h"
#include "util/lc-text-transform.h"

#include <fcntl.h>
#include <gio/gunixoutputstream.h>
#include <libsoup/soup.h>
#include <json-glib/json-glib.h>
#include <yaml-glib.h>
#include <cmark.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <glib/gstdio.h>

#define INITIAL_RECONNECT_DELAY_MS (1000)
#define MAX_RECONNECT_DELAY_MS     (60000)
#define SYNC_TIMEOUT_MS            (30000)
#define TYPING_TIMEOUT_MS          (30000)

/*
 * Watchdog slack added on top of SYNC_TIMEOUT_MS.  If a sync request
 * neither completes nor errors within SYNC_TIMEOUT_MS + SYNC_WATCHDOG_SLACK_MS
 * we treat the connection as silently broken (orphaned libsoup3 HTTP/2
 * callback after "Connection reset by peer") and force a reconnect.
 */
#define SYNC_WATCHDOG_SLACK_MS     (15000)

/*
 * Bounds on the deferred-m.text queue (see PendingText).  A send whose
 * attachments finished uploading while the channel was mid-reconnect
 * waits here for the sync loop to come back rather than being dropped.
 *
 * Both bounds exist so a channel that never reconnects cannot grow the
 * queue without limit or hold a caller's GTask for ever.  Neither is
 * expected to be reached in practice: the reconnect backoff starts at
 * INITIAL_RECONNECT_DELAY_MS, so the normal wait is about a second.
 */
#define PENDING_TEXT_MAX           (32)
#define PENDING_TEXT_MAX_AGE_US    (G_USEC_PER_SEC * 300)

/*
 * A text event (VENTURE #1034).  The spec's limit is 64 KiB for the whole
 * event as the server stores it: ids, hashes and signatures come on top
 * of our content, so that gets 60 KiB.  A server with a lower limit of
 * its own is met by halving, this often, and never below the minimum.
 */
#define TEXT_CONTENT_MAX           (60 * 1024)
#define TEXT_MAX_SHRINKS           (3)
#define TEXT_MIN_CONTENT           (4096)

/* No answer, a 429 or a 5xx is tried again: 1, 2, 4 and 8 seconds. */
#define TEXT_MAX_RETRIES           (4)
#define TEXT_RETRY_MS              (1000)
#define TEXT_RETRY_AFTER_MAX_MS    (60000)
static guint text_retry_ms = TEXT_RETRY_MS;
/* What those waits add up to.  A reply that waited behind one that failed
 * this way has used up as much of it as it waited, and gets a single try
 * when nothing is left.  After ten times that it is not tried at all, if
 * the one before it had a single try too and failed the same way: a
 * room's replies fail soon after they were written, not one after the
 * other, and none for what was in another. */
#define TEXT_BUDGET_MS             (((gint64)text_retry_ms << TEXT_MAX_RETRIES) - text_retry_ms)
#define TEXT_WAIT_MAX_MS           (TEXT_BUDGET_MS * 10)
/* Replies waiting for their turn, per room; the oldest goes first. */
#define TEXT_WAITING_MAX           (50)

/* The reaction maps forget everything past this many entries: losing an
 * old entry only means an old reaction's removal goes unreported. */
#define REACTION_MAP_MAX           (4096)
#define OWN_EXCERPT_CHARS          (120)

static void lc_matrix_channel_iface_init(LcChannelInterface *iface);
static void lc_matrix_channel_backend_init(LcMatrixBackendInterface *iface);

/* One /sync batch whose messages are not all delivered yet (see below). */
typedef struct _MatrixInboundBatch MatrixInboundBatch;

/* The asynchronous, coalescing sync-token writer (see save_sync_token). */
typedef struct _MatrixTokenWriter MatrixTokenWriter;

struct _LcMatrixChannel
{
    GObject         parent_instance;

    /* Configuration */
    gchar          *homeserver;
    gchar          *user_id;
    gchar          *access_token;
    gchar          *access_token_file;
    gboolean        require_mention;
    GStrv           rooms;
    GStrv           allowed_without_mention;

    /*
     * Other bots, and how many of their messages in a row each room has
     * been answered (room_id -> GUINT).  See admit_sender().
     */
    GStrv           bot_users;
    guint           max_bot_replies;
    GHashTable     *bot_runs;
    gsize           reply_context_limit;
    guint           upload_deadline_s; /* wall-clock bound on one
                                        * outbound media upload */
    guint           http_timeout_s;   /* io-inactivity timeout on the
                                       * soup session; must exceed the
                                       * 30 s /sync long-poll hold.
                                       * 0 disables (default 60) */

    /* Sync token persistence */
    gchar          *sync_token_file;

    /* Runtime state */
    SoupSession    *soup;
    gchar          *since_token;
    LcChannelState  state;
    guint           reconnect_timer_id;
    gint            reconnect_delay_ms;
    guint           gap_failures;     /* of one sync, see on_gap_page() */

    /*
     * Display names are per room. One user is "ben" in thirty rooms
     * and something else in one, so a single user_id -> name map
     * cannot resolve a mention. Outer key is the room id, inner key
     * is the user id, inner value is the display name (possibly "").
     * members_fetched is the set of room ids whose /members list has
     * been requested this process. A restarted channel already has a
     * since token, so the first sync is incremental and will not
     * repeat membership that did not change.
     */
    GHashTable     *display_name_cache;
    GHashTable     *members_fetched;

    /* Cancellable for the sync loop so we can stop it on disconnect */
    GCancellable   *sync_cancellable;

    /*
     * Watchdog timer id: fires if start_sync() was called but no response
     * (success or failure) arrived within SYNC_TIMEOUT_MS + SYNC_WATCHDOG_SLACK_MS.
     * This covers the case where libsoup3 silently orphans an async send
     * after an HTTP/2 connection reset so the on_sync_response callback
     * never fires.  Zero when unarmed.
     */
    guint           sync_watchdog_id;

    /*
     * Optional attachments configuration.  When set and enabled, media
     * events (m.image / m.file / m.audio / m.video / m.sticker) have
     * their content resolved from mxc:// URIs, downloaded to the
     * configured tmpdir, and attached to the LcInboundMessage so the
     * session pipeline can hand the local file path to claude-code.
     * NULL means "don't download" -- the previous behaviour.
     */
    LcAttachmentsConfig *attachments_config;

    /*
     * m.text events deferred because the channel was not CONNECTED at
     * the moment they were ready to go out.  Only sends carrying an
     * attachment can realistically land here: the upload runs on a
     * worker thread, so a reconnect has a window of seconds to minutes
     * to open underneath one.  Flushed in order on the next transition
     * to CONNECTED; failed loudly on disconnect and on dispose, so a
     * queued GTask is always completed exactly once.
     */
    GQueue         *pending_text;

    /* Every reply text not finished yet, in order: TextJob. */
    GList          *text_jobs;
    gboolean        failing_text;     /* fail_pending_text() runs */

    /*
     * Reactions (Since 0.32.0).
     *
     * own_messages: event id of every message this channel sent ->
     *   the start of its body, so a reaction on one of them is known to
     *   be on the agent's own words.  Bounded by REACTION_MAP_MAX.
     * own_reactions: "room\x1ftarget\x1fkey" -> the event id of a
     *   reaction this channel put on, which removing it redacts.
     * seen_reactions: event id of someone else's m.reaction ->
     *   LcInboundReaction, so its redaction is reported as a removal.
     */
    GHashTable     *own_messages;
    GHashTable     *own_reactions;
    GHashTable     *seen_reactions;

    /*
     * Ordered inbound delivery (VENTURE #298).  See "Inbound delivery
     * queue" below for the whole design.
     *
     * inbound_rooms: room id -> GQueue of MatrixInboundItem, oldest
     *   first.  A room is present only while something in it waits.
     * inbound_batches: MatrixInboundBatch, oldest /sync first; the
     *   persisted sync token only moves past a batch once every item
     *   from it (and from every older batch) has been delivered.
     * inbound_batch: the batch process_sync_response() is filling, or
     *   NULL outside it.
     * inbound_cancellable: cancels every receive-path fetch; replaced
     *   after each drop so a later connect starts clean.
     * inbound_epoch: bumped by every drop, so a drain that emitted a
     *   signal can tell its queue went away underneath it.
     * delivered_token: next_batch of the newest batch fully delivered.
     * delivered_events: event ids already handed on, so the batches a
     *   disconnect rewinds to are not delivered twice.
     */
    GHashTable          *inbound_rooms;
    GQueue              *inbound_batches;
    MatrixInboundBatch  *inbound_batch;
    GCancellable        *inbound_cancellable;
    guint                inbound_epoch;
    gchar               *delivered_token;
    GHashTable          *delivered_events;

    /* Persists the delivery watermark off the main loop; NULL until
     * the first save.  Refcounted: an in-flight write holds its own. */
    MatrixTokenWriter   *token_writer;

    /*
     * Bumped before a session reset (sync_gen) and at the start of
     * disconnect and dispose (both).  A parse or a credential read
     * that finishes afterwards must not deliver, start /sync, or
     * schedule a reconnect: the path that bumped the generation
     * owns what happens next.
     */
    guint                sync_gen;
    guint                connect_gen;

    /*
     * A connect's credential read is in flight (VENTURE #407).  With
     * self->soup set, the session is running; either way a second
     * connect_async is refused rather than allowed to overwrite the
     * live session and cancellable, which leaked both and left two
     * /sync loops sharing the new session.  Cleared by the read's own
     * completion and by disconnect.
     */
    gboolean             connect_reading;

    /*
     * First dispose takes one extra ref and drops it from an idle.
     * A soup callback that cancel runs synchronously can then weak-get
     * and unref without finalize re-entering dispose.  The idle's unref
     * runs dispose again; the flag stops a second idle.
     */
    gboolean             dispose_guard;
    guint                dispose_idle_id;
};

G_DEFINE_FINAL_TYPE_WITH_CODE(
    LcMatrixChannel, lc_matrix_channel, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, lc_matrix_channel_iface_init)
    G_IMPLEMENT_INTERFACE(LC_TYPE_MATRIX_BACKEND,
                          lc_matrix_channel_backend_init))

/* ========================================================================= */
/* Forward declarations                                                      */
/* ========================================================================= */

static SoupSession *create_http_session(LcMatrixChannel *self);
static void     start_sync(LcMatrixChannel *self);
static void     schedule_reconnect(LcMatrixChannel *self);
static void     arm_sync_watchdog(LcMatrixChannel *self);
static void     clear_sync_watchdog(LcMatrixChannel *self);
static void     reset_http_session(LcMatrixChannel *self);
static void     send_presence_online(LcMatrixChannel *self);
static gboolean on_sync_watchdog_timeout(gpointer user_data);
static void     matrix_send_text_async(LcMatrixChannel   *self,
                                       LcOutboundMessage *msg,
                                       GTask             *task);
typedef struct _TextJob TextJob;
static void     flush_pending_text(LcMatrixChannel *self);
static void     fail_pending_text(LcMatrixChannel *self,
                                  const gchar     *reason);
static void     inbound_drop_all(LcMatrixChannel *self);

/* ========================================================================= */
/* Deferred m.text sends                                                     */
/*                                                                           */
/* A reply carrying an attachment is sent in two stages: the media uploads   */
/* on a worker thread, and the m.text event follows only once every          */
/* attachment is up, so clients render the media beside the words.  That     */
/* second stage can therefore arrive an arbitrary amount of time after the   */
/* send was requested -- as long as the upload took.                         */
/*                                                                           */
/* On 2026-08-19 a sync watchdog fired inside exactly that window.  It calls */
/* schedule_reconnect(), which moves the channel to RECONNECTING at once,    */
/* and the m.text send was refused because the channel was "not connected".  */
/* The voice note had already been posted, so the reply arrived as audio     */
/* with no words -- and silently, because every send in lc-app.c passes a    */
/* NULL callback, so the error went into a GTask nobody reads.               */
/*                                                                           */
/* Refusing was too blunt. RECONNECTING is a recoverable state, seconds long */
/* in the normal case, and the message is still perfectly good -- so it      */
/* waits here and goes out when the sync loop comes back, instead of being   */
/* thrown away.                                                              */
/* ========================================================================= */

/*
 * A reply's text on its way out, in as many events as it needs (VENTURE
 * #1034).  One event is PUT when the one before it was accepted; one that
 * fails for good ends the job, so the room never gets the end of a reply
 * without its middle.
 */
struct _TextJob {
    LcMatrixChannel   *self;       /* borrowed: the task holds it */
    LcOutboundMessage *msg;        /* owned copy */
    GTask             *task;       /* owned: completed exactly once */
    gchar             *body;       /* without speech tags */
    gchar             *html;       /* of the whole body, or NULL */
    LcTextSplitter    *splitter;
    gchar             *part;       /* the part being sent, or NULL */
    gchar             *json;       /* its event's content */
    gchar             *txn_id;     /* the same for every try of it, so the
                                    * server posts it once */
    guint              parts_sent;
    gboolean           more_parts;
    gsize              size_max;   /* the largest content to send */
    guint              shrinks;
    guint              tries;      /* failed ones of this part */
    guint              retry_id;   /* lc_source token */
    gboolean           in_flight;
    gboolean           dropped;    /* the channel went away meanwhile */
    gboolean           started;
    gboolean           waiting;    /* for the ones before it in the room */
    gint64             ready_us;   /* monotonic: when it took its place */
    gint64             waited_ms;  /* behind texts the server did not take */
    gchar             *unreachable; /* why the server did not take it: no
                                     * answer or a 5xx; else NULL */
};

static void text_job_run(TextJob *job);
static void text_job_drop(TextJob *job, const gchar *reason);

typedef struct {
    TextJob           *job;       /* the channel's text_jobs has it too */
    gint64             queued_at; /* monotonic, for the staleness bound */
} PendingText;

/*
 * pending_text_fail:
 *
 * Fails @pending's job and frees it.  Every exit
 * from the queue that is not a send goes through here, so a queued
 * task can never be dropped on the floor -- that would strand the
 * caller's callback, which is the failure this whole path exists to
 * avoid.
 */
static void
pending_text_fail(PendingText *pending, const gchar *reason)
{
    text_job_drop(pending->job, reason);
    g_free(pending);
}

/*
 * queue_pending_text:
 *
 * Defers @job's next m.text event until the channel is CONNECTED again.
 */
static void
queue_pending_text(
    LcMatrixChannel *self,
    TextJob         *job
){
    PendingText *pending;

    /*
     * Bound the queue.  Shedding the OLDEST is deliberate: it has
     * waited longest, so it is the most likely to be stale, and the
     * newest reply is the one the user is still waiting on.
     */
    while (g_queue_get_length(self->pending_text) >= PENDING_TEXT_MAX) {
        PendingText *oldest = g_queue_pop_head(self->pending_text);

        pending_text_fail(oldest, "reply queue is full");
    }

    pending            = g_new0(PendingText, 1);
    pending->job       = job;
    pending->queued_at = g_get_monotonic_time();

    g_queue_push_tail(self->pending_text, pending);

    g_debug("matrix-channel: channel not connected, holding reply to %s "
            "until reconnect (%u queued)",
            lc_outbound_message_get_target_room(job->msg),
            g_queue_get_length(self->pending_text));
}

/*
 * flush_pending_text:
 *
 * Sends everything the queue is holding, oldest first, so replies keep
 * the order they were produced in.
 *
 * Called on the transition to CONNECTED.  The queue is detached before
 * anything is dispatched: text_job_run() re-queues when the
 * channel is not connected, and draining in place would let it push
 * onto the very queue being drained.
 */
static void
flush_pending_text(LcMatrixChannel *self)
{
    GQueue      *draining;
    PendingText *pending;
    gint64       now;

    if (g_queue_is_empty(self->pending_text))
        return;

    now      = g_get_monotonic_time();
    draining = self->pending_text;
    self->pending_text = g_queue_new();

    g_debug("matrix-channel: reconnected, flushing %u held repl%s",
            g_queue_get_length(draining),
            g_queue_get_length(draining) == 1 ? "y" : "ies");

    while ((pending = g_queue_pop_head(draining)) != NULL) {
        /*
         * A reply that sat through a long outage is no longer worth
         * sending -- it would surface with no conversational context
         * around it.  Fail it rather than confuse the room.
         */
        if (now - pending->queued_at > PENDING_TEXT_MAX_AGE_US) {
            pending_text_fail(pending, "channel did not reconnect in time");
            continue;
        }

        text_job_run(pending->job);
        g_free(pending);
    }

    g_queue_free(draining);
}

/*
 * fail_pending_text:
 *
 * Empties the queue, failing every entry with @reason, and fails the
 * replies that wait for a retry or for their turn.  Used where the
 * channel is going away for good (disconnect, dispose) and no flush is
 * ever coming.  One whose request is out ends with its answer, and sends
 * nothing more.
 */
static void
fail_pending_text(LcMatrixChannel *self, const gchar *reason)
{
    PendingText *pending;
    GList *l;

    if (self->pending_text == NULL)
        return;

    /* None of them starts another that waited behind it. */
    self->failing_text = TRUE;
    while ((pending = g_queue_pop_head(self->pending_text)) != NULL)
        pending_text_fail(pending, reason);

    l = self->text_jobs;
    while (l != NULL) {
        TextJob *job = l->data;

        l = l->next;
        if (job->in_flight)
            job->dropped = TRUE;
        else
            text_job_drop(job, reason);
    }
    self->failing_text = FALSE;
}

/* ========================================================================= */
/* Helpers                                                                   */
/* ========================================================================= */

/**
 * add_auth_headers:
 * @self: the matrix channel
 * @msg: the soup message to add headers to
 *
 * Adds the Authorization and User-Agent headers required by the
 * Matrix client-server API.
 */
static void
add_auth_headers(
    LcMatrixChannel *self,
    SoupMessage     *msg
){
    SoupMessageHeaders *headers;
    g_autofree gchar *auth_value = NULL;

    headers = soup_message_get_request_headers(msg);
    auth_value = g_strdup_printf("Bearer %s", self->access_token);
    soup_message_headers_replace(headers, "Authorization", auth_value);
    soup_message_headers_replace(headers, "User-Agent", "LibreClaw/1.0");
}

/* ========================================================================= */
/* Sync-token persistence (VENTURE #298)                                     */
/*                                                                           */
/* The delivery watermark moves whenever a batch finishes delivering, which  */
/* since #298 is on every reply-fetch completion as well as every /sync.     */
/* Writing it with g_file_set_contents() there would be synchronous file     */
/* I/O on the main context, so it is written asynchronously instead:         */
/*                                                                           */
/*   - lc_guarded_set_contents() does the write on a worker thread, to a     */
/*     temporary file renamed over the old one, as g_file_set_contents()     */
/*     did;                                                                  */
/*   - at most one write is in flight; a newer token arriving meanwhile only */
/*     replaces the one remembered as pending, and that one is written when  */
/*     the current write completes -- so a burst of settles is at most two   */
/*     writes, and the last write is always the newest token;                */
/*   - tokens are written in the order they were produced, one at a time,    */
/*     so an older token can never land after a newer one;                   */
/*   - the writer is a refcounted struct owning copies of the path and the   */
/*     tokens, with no pointer back to the channel.  A write in flight       */
/*     holds its own reference, so it completes (and writes any pending      */
/*     token) safely after the channel is gone.                              */
/* ========================================================================= */

struct _MatrixTokenWriter {
    gint      ref_count;   /* main thread only */
    gchar    *path;
    gboolean  in_flight;
    gchar    *pending;     /* newest token not yet started, or NULL */
    guint     writes;      /* writes started, for the test seam */
};

static MatrixTokenWriter *
token_writer_new(const gchar *path)
{
    MatrixTokenWriter *writer;

    writer = g_new0(MatrixTokenWriter, 1);
    writer->ref_count = 1;
    writer->path      = g_strdup(path);
    return writer;
}

static MatrixTokenWriter *
token_writer_ref(MatrixTokenWriter *writer)
{
    writer->ref_count++;
    return writer;
}

static void
token_writer_unref(MatrixTokenWriter *writer)
{
    if (writer == NULL || --writer->ref_count > 0)
        return;

    g_free(writer->path);
    g_free(writer->pending);
    g_free(writer);
}

static void token_writer_start(MatrixTokenWriter *writer, gchar *token);

/*
 * Test seam only (lc_matrix_channel_test_set_token_write_delay): holds
 * each write this long before it is handed to GIO, so a test can stop
 * and drop the channel with a write certainly in flight.  0 in
 * production.  Main thread only.
 */
static guint token_write_delay_ms = 0;

/* Test seam: milliseconds the credential-file worker sleeps before
 * it reads.  0 in production.  The worker reads it with g_atomic_int.
 * A sleep on the main context would already be over before a test
 * could count ticks. */
static gint credential_read_delay_ms = 0;

/* Entries into on_sync_response().  Process wide, so a test can see
 * the callback after the channel it belonged to is gone. */
static gint sync_response_hits = 0;

/* A write held by token_write_delay_ms: its bytes and its writer ref. */
typedef struct {
    MatrixTokenWriter *writer;
    GBytes            *bytes;
} MatrixTokenDelayed;

/*
 * on_token_written:
 *
 * One write finished.  Logs a failure the way the synchronous save
 * did, then starts the pending token, if a newer one came in.  Touches
 * only the writer, which this write holds a reference on.
 */
static void
on_token_written(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    MatrixTokenWriter *writer = user_data;
    g_autoptr(GError)  error = NULL;

    (void)source;

    if (!g_task_propagate_boolean(G_TASK(res), &error))
        g_warning("matrix-channel: failed to persist sync token to '%s': %s",
                  writer->path, error->message);

    writer->in_flight = FALSE;
    if (writer->pending != NULL)
        token_writer_start(writer, g_steal_pointer(&writer->pending));

    token_writer_unref(writer);
}

/* The write itself, on a worker.  The path is the writer's, which is
 * never changed and which on_token_written() releases. */
static void
token_write_thread(
    GTask        *task,
    gpointer      source,
    gpointer      task_data,
    GCancellable *cancellable
){
    GBytes *bytes = task_data;
    const gchar *path = g_object_get_data(G_OBJECT(task), "path");
    GError *error = NULL;
    gconstpointer data;
    gsize length = 0;

    (void)source;
    (void)cancellable;

    data = g_bytes_get_data(bytes, &length);
    if (lc_guarded_set_contents(path, data, (gssize)length, 0666, &error))
        g_task_return_boolean(task, TRUE);
    else
        g_task_return_error(task, error);
}

/*
 * token_writer_start:
 *
 * Starts writing @token (taking ownership).  Not cancellable: the
 * write is a few bytes, and abandoning it half way could only leave
 * an older token on disk than the one being written.
 */
static void
token_writer_begin(
    MatrixTokenWriter *writer,
    GBytes            *bytes
){
    /* Takes over a writer reference, released in on_token_written(). */
    g_autoptr(GTask) task = g_task_new(NULL, NULL, on_token_written, writer);

    g_object_set_data(G_OBJECT(task), "path", writer->path);
    g_task_set_task_data(task, g_bytes_ref(bytes),
                         (GDestroyNotify)g_bytes_unref);
    g_task_run_in_thread(task, token_write_thread);
}

static gboolean
on_token_write_delayed(gpointer data)
{
    MatrixTokenDelayed *delayed = data;

    token_writer_begin(delayed->writer, delayed->bytes);
    g_bytes_unref(delayed->bytes);
    g_free(delayed);
    return G_SOURCE_REMOVE;
}

static void
token_writer_start(
    MatrixTokenWriter *writer,
    gchar             *token
){
    g_autoptr(GBytes) bytes = NULL;

    bytes = g_bytes_new_take(token, strlen(token));
    writer->in_flight = TRUE;
    writer->writes++;

    if (token_write_delay_ms > 0) {
        MatrixTokenDelayed *delayed = g_new0(MatrixTokenDelayed, 1);

        delayed->writer = token_writer_ref(writer);
        delayed->bytes  = g_bytes_ref(bytes);
        lc_timeout_add(token_write_delay_ms, on_token_write_delayed, delayed);
        return;
    }

    token_writer_begin(token_writer_ref(writer), bytes);
}

/**
 * save_sync_token:
 * @self: the matrix channel
 * @token: the next_batch token every message before which has been
 *   delivered
 *
 * Persists @token to disk so that after a restart the sync resumes
 * from where it left off instead of replaying the entire room history.
 * The caller passes the delivery watermark, not the newest token: a
 * batch whose messages are still waiting for a reply context must be
 * fetched again after a restart, not skipped.  Asynchronous and
 * coalesced; see "Sync-token persistence" above.
 */
static void
save_sync_token(
    LcMatrixChannel *self,
    const gchar     *token
){
    MatrixTokenWriter *writer;

    if (self->sync_token_file == NULL || token == NULL)
        return;

    /* A different file is a different writer; the old one finishes. */
    writer = self->token_writer;
    if (writer != NULL && g_strcmp0(writer->path, self->sync_token_file) != 0) {
        g_clear_pointer(&self->token_writer, token_writer_unref);
        writer = NULL;
    }
    if (writer == NULL)
        writer = self->token_writer = token_writer_new(self->sync_token_file);

    if (writer->in_flight) {
        g_free(writer->pending);
        writer->pending = g_strdup(token);
        return;
    }

    token_writer_start(writer, g_strdup(token));
}

/**
 * is_room_monitored:
 * @self: the matrix channel
 * @room_id: the room ID to check
 *
 * Returns %TRUE if the room is in the configured rooms list, or if
 * no rooms list is configured (meaning all rooms are monitored).
 *
 * Returns: %TRUE if messages from this room should be processed
 */
static gboolean
is_room_monitored(
    LcMatrixChannel *self,
    const gchar     *room_id
){
    guint i;

    /* No filter set -- monitor all rooms */
    if (self->rooms == NULL || self->rooms[0] == NULL)
        return TRUE;

    for (i = 0; self->rooms[i] != NULL; i++) {
        if (g_strcmp0(self->rooms[i], room_id) == 0)
            return TRUE;
    }

    return FALSE;
}

/**
 * is_mention_exempt:
 * @self: the matrix channel
 * @room_id: the room ID to check
 *
 * Returns %TRUE if the room is in the allowed_without_mention list,
 * meaning messages from this room bypass the require_mention filter.
 * Useful for DM rooms where every message is implicitly directed
 * at the bot.
 *
 * Returns: %TRUE if the room is exempt from mention requirements
 */
static gboolean
is_mention_exempt(
    LcMatrixChannel *self,
    const gchar     *room_id
){
    guint i;

    if (self->allowed_without_mention == NULL ||
        self->allowed_without_mention[0] == NULL)
        return FALSE;

    for (i = 0; self->allowed_without_mention[i] != NULL; i++) {
        if (g_strcmp0(self->allowed_without_mention[i], room_id) == 0)
            return TRUE;
    }

    return FALSE;
}

/**
 * body_contains_mention:
 * @self: the matrix channel
 * @body: the message body text
 *
 * Checks whether the message body contains a mention of the bot.
 * Looks for the full user_id (e.g. "@clawdbot:matrix.notsuspicious.net")
 * or an @-prefixed local part (e.g. "@clawdbot").
 *
 * Returns: %TRUE if the body mentions the bot
 */
static gboolean
body_contains_mention(
    LcMatrixChannel *self,
    const gchar     *body
){
    const gchar *local_part;

    if (body == NULL)
        return FALSE;

    /* Check for full user_id */
    if (strstr(body, self->user_id) != NULL)
        return TRUE;

    /* Check for the local part (strip leading '@' up to ':') */
    local_part = self->user_id;
    if (local_part != NULL && local_part[0] == '@')
        local_part++;

    /* Find the colon separator and check for @localpart mention */
    {
        const gchar *colon = strchr(local_part, ':');
        if (colon != NULL) {
            g_autofree gchar *at_name = g_strdup_printf("@%.*s",
                                            (int)(colon - local_part),
                                            local_part);
            if (strstr(body, at_name) != NULL)
                return TRUE;
        }
    }

    return FALSE;
}

/**
 * strip_reply_fallback:
 * @body: the message body text
 *
 * Strips the legacy Matrix reply fallback (lines starting with ">",
 * followed by an optional blank separator line) from the beginning
 * of a message body.  Returns a pointer into the original string
 * past the fallback, or @body itself if no fallback is present or
 * stripping would leave an empty string.
 *
 * Returns: a pointer into @body past the fallback (not newly allocated)
 */
static const gchar *
strip_reply_fallback(const gchar *body)
{
    const gchar *p;

    if (body == NULL || body[0] != '>')
        return body;

    p = body;
    while (*p == '>') {
        const gchar *nl = strchr(p, '\n');
        if (nl != NULL)
            p = nl + 1;
        else
            return body;  /* malformed, keep original */
    }

    /* skip the blank separator line */
    if (*p == '\n')
        p++;

    /* If stripping left nothing, keep original body */
    if (*p == '\0')
        return body;

    return p;
}

/**
 * read_access_token_from_file:
 * @path: the file path to read (.yaml/.yml or .json)
 * @error: return location for a #GError
 *
 * Reads a credentials file at @path and extracts the access token.
 * Supports both YAML (.yaml/.yml) and JSON formats.
 *
 * YAML format:
 *   access_token: syt_your_token_here
 *
 * Returns: (transfer full) (nullable): the access token string, or
 *   %NULL on error
 */
static gchar *
read_access_token_from_file(
    const gchar  *path,
    GError      **error
){
    /* YAML branch — detected by file extension */
    if (g_str_has_suffix(path, ".yaml") || g_str_has_suffix(path, ".yml")) {
        g_autoptr(YamlParser)   parser   = NULL;
        g_autoptr(YamlDocument) document = NULL;
        YamlNode    *root_node;
        YamlMapping *mapping;
        const gchar *token;

        parser = yaml_parser_new();
        if (!lc_guarded_yaml_load(parser, path, error))
            return NULL;

        document = yaml_parser_dup_document(parser, 0);
        if (document == NULL) {
            g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_AUTH,
                        "Credentials YAML file is empty or invalid");
            return NULL;
        }

        root_node = yaml_document_get_root(document);
        if (root_node == NULL ||
            yaml_node_get_node_type(root_node) != YAML_NODE_MAPPING) {
            g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_AUTH,
                        "Credentials YAML must be a mapping at the root");
            return NULL;
        }

        mapping = yaml_node_get_mapping(root_node);
        token = yaml_mapping_get_string_member(mapping, "access_token");

        if (token == NULL) {
            g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_AUTH,
                        "Credentials YAML missing 'access_token' field");
            return NULL;
        }

        return g_strdup(token);
    }

    /* JSON branch (legacy / default) */
    {
        g_autofree gchar     *contents = NULL;
        gsize                 length;
        g_autoptr(JsonParser) parser   = NULL;
        JsonNode   *root;
        JsonObject *obj;
        const gchar *token;

        if (!lc_guarded_get_contents(path, LC_GUARDED_TEXT_MAX, &contents,
                                     &length, error))
            return NULL;

        parser = json_parser_new();
        if (!json_parser_load_from_data(parser, contents, (gssize)length, error))
            return NULL;

        root = json_parser_get_root(parser);
        if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
            g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_AUTH,
                        "Access token file does not contain a JSON object");
            return NULL;
        }

        obj = json_node_get_object(root);

        /*
         * Prefer "access_token" (snake_case) but also accept "accessToken"
         * (camelCase) for compatibility with older credential files.
         */
        if (json_object_has_member(obj, "access_token"))
            token = json_object_get_string_member(obj, "access_token");
        else if (json_object_has_member(obj, "accessToken"))
            token = json_object_get_string_member(obj, "accessToken");
        else {
            g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_AUTH,
                        "Access token file missing 'access_token' field");
            return NULL;
        }

        return g_strdup(token);
    }
}

/* ========================================================================= */
/* Sync response processing                                                  */
/* ========================================================================= */

/*
 * room_display_names:
 *
 * The user_id -> display name table for one room. Created on demand
 * so a /members reply and a later state event land in the same map.
 * Returns %NULL when @create is %FALSE and the room has not been seen.
 */
static GHashTable *
room_display_names(
    LcMatrixChannel *self,
    const gchar     *room_id,
    gboolean         create
){
    GHashTable *names;

    if (self->display_name_cache == NULL || room_id == NULL)
        return NULL;

    names = g_hash_table_lookup(self->display_name_cache, room_id);
    if (names == NULL && create) {
        names = g_hash_table_new_full(
            g_str_hash, g_str_equal, g_free, g_free);
        g_hash_table_insert(
            self->display_name_cache, g_strdup(room_id), names);
    }
    return names;
}

/*
 * lookup_display_name:
 *
 * The display name of @user_id in @room_id, or %NULL when this room
 * has no non-empty name for them.
 */
static const gchar *
lookup_display_name(
    LcMatrixChannel *self,
    const gchar     *room_id,
    const gchar     *user_id
){
    GHashTable *names;
    const gchar *display_name;

    names = room_display_names(self, room_id, FALSE);
    if (names == NULL || user_id == NULL)
        return NULL;

    display_name = g_hash_table_lookup(names, user_id);
    if (display_name == NULL || display_name[0] == '\0')
        return NULL;
    return display_name;
}

/**
 * extract_member_display_names:
 * @events: a JSON array of state or timeline events
 * @table: (transfer none): a #GHashTable to populate with user_id -> display_name
 *
 * Scans a JSON array of Matrix events for m.room.member events and
 * extracts the displayname from their content. Populates @table with
 * user_id (state_key) as key and display name as value. If a user
 * appears multiple times, the last occurrence wins. A member with no
 * display name is stored as "" so their localpart and MXID can still
 * be resolved as mentions.
 */
static void
extract_member_display_names(
    JsonArray  *events,
    GHashTable *table
){
    guint i;
    guint len;

    if (events == NULL || table == NULL)
        return;

    len = json_array_get_length(events);

    for (i = 0; i < len; i++) {
        JsonObject *event;
        const gchar *type;
        const gchar *state_key;
        JsonObject *content;
        const gchar *displayname;

        event = json_array_get_object_element(events, i);
        if (event == NULL)
            continue;

        type = json_object_get_string_member(event, "type");
        if (g_strcmp0(type, "m.room.member") != 0)
            continue;

        state_key = json_object_get_string_member(event, "state_key");
        if (state_key == NULL)
            continue;

        content = json_object_get_object_member(event, "content");
        if (content == NULL)
            continue;

        if (!json_object_has_member(content, "displayname"))
            displayname = NULL;
        else
            displayname = json_object_get_string_member(content, "displayname");
        if (displayname == NULL)
            displayname = "";

        g_hash_table_replace(table,
                             g_strdup(state_key),
                             g_strdup(displayname));
    }
}

/* ========================================================================= */
/* Room member pre-fetch                                                     */
/* ========================================================================= */

/*
 * One in-flight GET /rooms/{id}/members.  The channel is a weak ref:
 * a strong one would pin the object, and with it the /sync long-poll,
 * past the last external unref (VENTURE #356).  The callback writes
 * the name table only when the weak ref still resolves.  room_id says
 * which inner table the chunk belongs to.
 */
typedef struct {
    GWeakRef channel;
    gchar   *room_id;
} MembersFetch;

static void
members_fetch_free(MembersFetch *fetch)
{
    if (fetch == NULL)
        return;

    g_free(fetch->room_id);
    g_weak_ref_clear(&fetch->channel);
    g_free(fetch);
}

/*
 * One buffer handed to a parse worker.  sync_gen is the channel
 * generation captured when a /sync body was queued; member parses
 * leave it 0 and do not read it.  The worker never touches the channel.
 */
typedef struct {
    gchar *data;
    gsize  len;
    guint  sync_gen;
} JsonBytes;

static void
json_bytes_free(gpointer data)
{
    JsonBytes *bytes = data;

    if (bytes == NULL)
        return;
    g_free(bytes->data);
    g_free(bytes);
}

/*
 * json_object_parse_worker:
 *
 * Parses one JSON object off the main context.  The node is reffed out
 * of the parser so the parser can be freed on this thread; the callback
 * on the main context owns the reference.
 */
static void
json_object_parse_worker(
    GTask        *task,
    gpointer      source,
    gpointer      task_data,
    GCancellable *cancellable
){
    JsonBytes *bytes = task_data;
    JsonParser *parser;
    JsonNode *root;
    GError *error = NULL;

    (void)source;
    (void)cancellable;

    parser = json_parser_new();
    if (!json_parser_load_from_data(parser, bytes->data,
                                   (gssize)bytes->len, &error)) {
        g_object_unref(parser);
        g_task_return_error(task, error);
        return;
    }

    root = json_parser_get_root(parser);
    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
        g_object_unref(parser);
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                                "JSON body is not an object");
        return;
    }

    json_node_ref(root);
    g_object_unref(parser);
    g_task_return_pointer(task, root, (GDestroyNotify)json_node_unref);
}

/*
 * json_parse_async:
 *
 * Takes ownership of @data and parses it on a worker.  @source is
 * reffed for the life of the task when it is not NULL (the channel,
 * for /sync).  A member parse passes NULL.  Its callback holds only
 * the weak ref in MembersFetch, so a channel that is already gone is
 * not written.
 */
static void
json_parse_async(
    GObject            *source,
    gchar              *data,
    gsize               len,
    guint               sync_gen,
    GAsyncReadyCallback callback,
    gpointer            user_data
){
    JsonBytes *bytes;
    GTask *task;

    bytes = g_new0(JsonBytes, 1);
    bytes->data = data;
    bytes->len = len;
    bytes->sync_gen = sync_gen;

    task = g_task_new(source, NULL, callback, user_data);
    g_task_set_task_data(task, bytes, json_bytes_free);
    g_task_run_in_thread(task, json_object_parse_worker);
    g_object_unref(task);
}

/*
 * steal_memory_stream:
 *
 * Closes @mem_stream and takes its bytes.  The size is read first:
 * steal_data does not promise a trailing NUL, and the length is what
 * the parser is given.  Caller frees the returned buffer.
 */
static gchar *
steal_memory_stream(
    GOutputStream *mem_stream,
    gsize         *len
){
    gsize n;
    gpointer data;

    g_output_stream_close(mem_stream, NULL, NULL);
    n = g_memory_output_stream_get_data_size(
        G_MEMORY_OUTPUT_STREAM(mem_stream));
    data = g_memory_output_stream_steal_data(
        G_MEMORY_OUTPUT_STREAM(mem_stream));
    if (len != NULL)
        *len = n;
    return (gchar *)data;
}

static void
on_members_parsed(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
);

static void
on_members_parsed(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    MembersFetch *fetch = user_data;
    LcMatrixChannel *self = NULL;
    JsonNode *root;
    JsonObject *root_obj;
    GHashTable *names;
    GError *error = NULL;
    guint cache_size = 0;

    (void)source;

    root = g_task_propagate_pointer(G_TASK(res), &error);
    if (error != NULL) {
        g_debug("matrix-channel: failed to parse members JSON: %s",
                error->message);
        g_error_free(error);
        goto out;
    }

    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
        goto out;

    root_obj = json_node_get_object(root);
    if (!json_object_has_member(root_obj, "chunk"))
        goto out;

    /*
     * Disconnect leaves the object alive, so a parse that was already
     * queued still fills the cache.  Finalize is what frees it, and a
     * weak ref that does not resolve means that already happened.
     */
    self = g_weak_ref_get(&fetch->channel);
    if (self == NULL)
        goto out;

    names = room_display_names(self, fetch->room_id, TRUE);
    extract_member_display_names(
        json_object_get_array_member(root_obj, "chunk"),
        names);

    if (names != NULL)
        cache_size = g_hash_table_size(names);
    g_debug("matrix-channel: members pre-fetch complete for %s, "
            "display name cache now has %u entries\n",
            fetch->room_id, cache_size);

out:
    if (root != NULL)
        json_node_unref(root);
    g_clear_object(&self);
    members_fetch_free(fetch);
}

/**
 * on_members_body_spliced:
 * @source: the #GOutputStream (memory stream)
 * @res: the async result
 * @user_data: the #MembersFetch for this room
 *
 * Callback after the /members response body has been fully spliced
 * into memory.  The bytes are stolen and parsed on a worker; the name
 * table is updated on this context when that returns.  A room
 * membership list is unbounded.
 */
static void
on_members_body_spliced(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    MembersFetch *fetch = user_data;
    GError *error = NULL;
    GOutputStream *mem_stream = G_OUTPUT_STREAM(source);
    g_autofree gchar *data = NULL;
    gsize data_len = 0;

    g_output_stream_splice_finish(mem_stream, res, &error);

    if (error != NULL) {
        g_debug("matrix-channel: failed to read members response: %s",
                error->message);
        g_error_free(error);
        g_object_unref(mem_stream);
        members_fetch_free(fetch);
        return;
    }

    data = steal_memory_stream(mem_stream, &data_len);
    g_object_unref(mem_stream);

    if (data == NULL || data_len == 0) {
        g_debug("matrix-channel: empty members response");
        members_fetch_free(fetch);
        return;
    }

    json_parse_async(NULL, g_steal_pointer(&data), data_len, 0,
                     on_members_parsed, fetch);
}

/**
 * on_members_response:
 * @source: the #SoupSession
 * @res: the async result
 * @user_data: the #MembersFetch for this room
 *
 * Callback for the /members GET request. Splices the response body
 * into a memory buffer for JSON parsing.
 */
static void
on_members_response(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    MembersFetch *fetch = user_data;
    GError *error = NULL;
    g_autoptr(GInputStream) stream = NULL;
    GOutputStream *mem_stream;

    stream = lc_http_send_finish(SOUP_SESSION(source), res, &error);

    if (error != NULL) {
        if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
            g_debug("matrix-channel: members request failed: %s",
                    error->message);
        g_error_free(error);
        members_fetch_free(fetch);
        return;
    }

    mem_stream = g_memory_output_stream_new_resizable();

    g_output_stream_splice_async(
        mem_stream,
        stream,
        G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE,
        G_PRIORITY_DEFAULT,
        NULL,
        on_members_body_spliced,
        fetch);
}

/**
 * fetch_room_members:
 * @self: the matrix channel
 * @room_id: the Matrix room ID to fetch members for
 *
 * Queues a GET of the joined /members list. The body is parsed on the
 * splice callback and stored in this room's display-name table.
 *
 * Returns: %TRUE only when the request was actually queued. A %FALSE
 * return leaves the room unmarked so a later sync can try again.
 */
static gboolean
fetch_room_members(
    LcMatrixChannel *self,
    const gchar     *room_id
){
    g_autofree gchar *encoded_room = NULL;
    g_autofree gchar *url = NULL;
    g_autoptr(SoupMessage) msg = NULL;
    MembersFetch *fetch;

    if (self->soup == NULL || room_id == NULL)
        return FALSE;

    encoded_room = g_uri_escape_string(room_id, NULL, FALSE);

    url = g_strdup_printf(
        "%s/_matrix/client/v3/rooms/%s/members?membership=join",
        self->homeserver, encoded_room);

    msg = lc_http_message_new("GET", url, LC_HTTP_CARRIES_CREDENTIALS);
    if (msg == NULL) {
        g_debug("matrix-channel: failed to create members request for: %s",
                url);
        return FALSE;
    }

    add_auth_headers(self, msg);

    fetch = g_new0(MembersFetch, 1);
    g_weak_ref_init(&fetch->channel, self);
    fetch->room_id = g_strdup(room_id);

    g_debug("matrix-channel: fetching room members for %s\n", room_id);

    soup_session_send_async(
        self->soup, msg,
        G_PRIORITY_DEFAULT,
        self->sync_cancellable,
        on_members_response,
        fetch);
    return TRUE;
}

/* ========================================================================= */
/* Reply context                                                             */
/* ========================================================================= */

typedef struct {
    gchar *sender;
    gchar *body;
} ReplyParts;

static void
reply_parts_free(gpointer data)
{
    ReplyParts *parts = data;

    if (parts == NULL)
        return;
    g_free(parts->sender);
    g_free(parts->body);
    g_free(parts);
}

/*
 * reply_parts_from_data:
 *
 * The sender and content.body of one event, or NULL.  No channel:
 * this is the part a worker may run.  Display-name lookup and the
 * truncation limit stay on the main context (reply_context_format).
 */
static ReplyParts *
reply_parts_from_data(
    const gchar *data,
    gsize        len
){
    JsonParser *parser;
    JsonNode *root;
    JsonObject *root_obj;
    JsonObject *content;
    const gchar *sender;
    const gchar *body;
    ReplyParts *parts;

    if (data == NULL || len == 0)
        return NULL;

    parser = json_parser_new();
    if (!json_parser_load_from_data(parser, data, (gssize)len, NULL)) {
        g_object_unref(parser);
        return NULL;
    }

    root = json_parser_get_root(parser);
    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
        g_object_unref(parser);
        return NULL;
    }

    root_obj = json_node_get_object(root);
    sender = json_object_get_string_member_with_default(
        root_obj, "sender", NULL);
    content = json_object_has_member(root_obj, "content")
        ? json_object_get_object_member(root_obj, "content")
        : NULL;
    if (content == NULL) {
        g_object_unref(parser);
        return NULL;
    }

    body = json_object_has_member(content, "body")
        ? json_object_get_string_member(content, "body")
        : NULL;
    if (body == NULL) {
        g_object_unref(parser);
        return NULL;
    }

    parts = g_new0(ReplyParts, 1);
    parts->sender = g_strdup(sender);
    parts->body = g_strdup(body);
    g_object_unref(parser);
    return parts;
}

/*
 * reply_context_format:
 *
 * The "[reply to NAME: BODY]" prefix.  NAME comes from this room's
 * display-name table, which only the main context may read.
 */
static gchar *
reply_context_format(
    LcMatrixChannel *self,
    const gchar     *room_id,
    const gchar     *sender,
    const gchar     *body
){
    const gchar *display_name;
    gchar *result;
    gsize body_len;
    gsize limit;

    if (body == NULL)
        return NULL;

    display_name = lookup_display_name(self, room_id, sender);
    if (display_name == NULL)
        display_name = sender;

    body_len = strlen(body);
    limit = self->reply_context_limit;

    /*
     * The quoted text is the replied-to sender's, not the replier's:
     * lc_reply_context_format() replaces what could close the quote, and
     * the message states the prefix's length (inbound_deliver()), so
     * LcApp never looks for the end in it (VENTURE #707).
     */
    if (limit > 0 && body_len > limit) {
        g_autofree gchar *truncated = NULL;
        const gchar *end;

        /* Cut on a character boundary at or before the limit. */
        g_utf8_validate(body, (gssize)limit, &end);
        truncated = g_strndup(body, (gsize)(end - body));
        result = lc_reply_context_format(display_name, truncated, TRUE);
    } else {
        result = lc_reply_context_format(display_name, body, FALSE);
    }

    return result;
}

/* ========================================================================= */
/* Attachment download (mxc:// -> local tmpfile)                             */
/* ========================================================================= */

/**
 * msgtype_to_attachment_kind:
 * @msgtype: Matrix message type string from content.msgtype
 *
 * Maps a Matrix msgtype onto our LcAttachmentKind enum.  Returns
 * -1 for non-media message types so callers can short-circuit.
 */
static gint
msgtype_to_attachment_kind(const gchar *msgtype)
{
    if (msgtype == NULL)
        return -1;
    if (g_strcmp0(msgtype, "m.image") == 0)
        return LC_ATTACHMENT_KIND_IMAGE;
    if (g_strcmp0(msgtype, "m.audio") == 0)
        return LC_ATTACHMENT_KIND_AUDIO;
    if (g_strcmp0(msgtype, "m.video") == 0)
        return LC_ATTACHMENT_KIND_VIDEO;
    if (g_strcmp0(msgtype, "m.file") == 0)
        return LC_ATTACHMENT_KIND_FILE;
    /* m.sticker events carry a Matrix image but type="m.sticker" at the
     * event level (not the content level); we still treat sticker
     * content as an image attachment. */
    if (g_strcmp0(msgtype, "m.sticker") == 0)
        return LC_ATTACHMENT_KIND_IMAGE;
    return -1;
}

/**
 * parse_mxc_uri:
 * @mxc: an mxc:// URI, e.g. mxc://matrix.example.com/abc123def
 * @server_name_out: (out) (transfer full): the server part, free with g_free()
 * @media_id_out:    (out) (transfer full): the media id,  free with g_free()
 *
 * Parses a Matrix media content URI into its server name and media ID
 * components.  Returns %TRUE on a well-formed URI, %FALSE otherwise.
 * Out parameters are set to %NULL on failure.
 */
static gboolean
parse_mxc_uri(
    const gchar  *mxc,
    gchar       **server_name_out,
    gchar       **media_id_out
){
    const gchar *rest;
    const gchar *slash;

    *server_name_out = NULL;
    *media_id_out    = NULL;

    if (mxc == NULL)
        return FALSE;

    if (!g_str_has_prefix(mxc, "mxc://"))
        return FALSE;

    rest  = mxc + 6;                    /* skip "mxc://" */
    slash = strchr(rest, '/');
    if (slash == NULL || slash == rest || *(slash + 1) == '\0')
        return FALSE;

    *server_name_out = g_strndup(rest, (gsize)(slash - rest));
    *media_id_out    = g_strdup(slash + 1);

    return TRUE;
}

/**
 * sanitize_filename:
 * @raw: (nullable): the requested filename, possibly %NULL
 * @fallback: fallback stem (e.g. "attachment") used when @raw is empty
 * @fallback_ext: (nullable): optional extension (including the dot) to
 *   append when @raw has none -- e.g. ".png" for image/png responses
 *
 * Returns a freshly allocated filename with path-traversal hazards
 * removed: any '/' or backslash or '..' sequences are rewritten with
 * underscores, and NUL / control characters are stripped.  Never
 * returns %NULL.
 */
static gchar *
sanitize_filename(
    const gchar *raw,
    const gchar *fallback,
    const gchar *fallback_ext
){
    GString     *sb;
    const gchar *p;
    const gchar *basename;
    g_autofree gchar *owned_basename = NULL;

    if (raw == NULL || raw[0] == '\0')
        raw = fallback;

    /*
     * Strip any directory component the sender included -- we only
     * keep the basename.  g_path_get_basename handles both '/' and
     * platform separators consistently.
     */
    owned_basename = g_path_get_basename(raw);
    basename = owned_basename;

    sb = g_string_new(NULL);
    for (p = basename; *p != '\0'; p++) {
        guchar c = (guchar)*p;

        /*
         * Reject path traversal, control chars, and characters that
         * are awkward on common filesystems.  Any rejected byte is
         * replaced with an underscore so the filename stays legible.
         */
        if (c < 0x20 || c == 0x7f ||
            c == '/' || c == '\\' ||
            c == ':' || c == '*'  ||
            c == '?' || c == '"'  ||
            c == '<' || c == '>'  ||
            c == '|')
        {
            g_string_append_c(sb, '_');
        } else {
            g_string_append_c(sb, (gchar)c);
        }
    }

    /*
     * Collapse any ".." sequences: after sanitisation they could only
     * appear as literal pairs of dots which are fine on disk, but we
     * still treat them defensively.
     */
    if (g_strstr_len(sb->str, -1, "..") != NULL) {
        gchar *tmp = g_strdup(sb->str);
        gsize i;
        for (i = 0; tmp[i] != '\0'; i++) {
            if (i > 0 && tmp[i - 1] == '.' && tmp[i] == '.')
                tmp[i] = '_';
        }
        g_string_assign(sb, tmp);
        g_free(tmp);
    }

    if (sb->len == 0)
        g_string_assign(sb, fallback);

    if (fallback_ext != NULL && strchr(sb->str, '.') == NULL)
        g_string_append(sb, fallback_ext);

    return g_string_free(sb, FALSE);
}

/**
 * extension_for_mime:
 * @mime: (nullable): a MIME type string like "image/png"
 *
 * Returns a conservative filename extension (including the dot) for a
 * handful of common MIME types.  Callers can pass this to
 * sanitize_filename() as a last-resort extension when the sender did
 * not provide one.  Returns %NULL for unknown types.
 */
static const gchar *
extension_for_mime(const gchar *mime)
{
    if (mime == NULL)
        return NULL;
    if (g_strcmp0(mime, "image/png")  == 0) return ".png";
    if (g_strcmp0(mime, "image/jpeg") == 0) return ".jpg";
    if (g_strcmp0(mime, "image/gif")  == 0) return ".gif";
    if (g_strcmp0(mime, "image/webp") == 0) return ".webp";
    if (g_strcmp0(mime, "audio/mpeg") == 0) return ".mp3";
    if (g_strcmp0(mime, "audio/ogg")  == 0) return ".ogg";
    if (g_strcmp0(mime, "audio/wav")  == 0) return ".wav";
    if (g_strcmp0(mime, "video/mp4")  == 0) return ".mp4";
    if (g_strcmp0(mime, "video/webm") == 0) return ".webm";
    if (g_strcmp0(mime, "application/pdf") == 0) return ".pdf";
    if (g_strcmp0(mime, "text/plain") == 0) return ".txt";
    return NULL;
}

/* ========================================================================= */
/* Bots answering bots                                                       */
/* ========================================================================= */

/* How many of a bot's messages in a row are answered, unless configured. */
#define DEFAULT_MAX_BOT_REPLIES    (3)

/*
 * sender_is_bot:
 *
 * Whether @sender is one of the accounts named in `bot_users`.
 */
static gboolean
sender_is_bot(
    LcMatrixChannel *self,
    const gchar     *sender
){
    guint i;

    if (self->bot_users == NULL || sender == NULL)
        return FALSE;

    for (i = 0; self->bot_users[i] != NULL; i++) {
        if (g_strcmp0(self->bot_users[i], sender) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * admit_sender:
 *
 * Whether a message from @sender in @room_id may start a turn, as far
 * as "two bots answering each other" goes.
 *
 * Two agents in one room each answer what the other wrote, and nothing
 * in Matrix ends that: every reply is a new message, and a message is
 * what wakes the other one.  `require_mention` does not help once the
 * two name each other, and a room in `allowed_without_mention` has not
 * even that.  The only thing that tells a loop from a conversation is
 * who is in it, so the accounts that are bots are named (`bot_users`),
 * and a room answers at most `max_bot_replies` of their messages in a
 * row.  Anybody else writing in the room -- a person -- starts the
 * count again, whether or not that message was for this bot.
 *
 * Counted when @count is %TRUE, which the caller passes only for a
 * message that got past every other filter: a bot's remark that never
 * mentioned us was not answered and must not use up the allowance.
 */
static gboolean
admit_sender(
    LcMatrixChannel *self,
    const gchar     *room_id,
    const gchar     *sender,
    gboolean         count
){
    guint run;

    if (room_id == NULL)
        return TRUE;

    if (!sender_is_bot(self, sender)) {
        g_hash_table_remove(self->bot_runs, room_id);
        return TRUE;
    }

    if (self->max_bot_replies == 0)
        return TRUE;

    run = GPOINTER_TO_UINT(g_hash_table_lookup(self->bot_runs, room_id));

    if (run >= self->max_bot_replies) {
        /* Said once, at the message that would have been one too many. */
        if (count && run == self->max_bot_replies) {
            g_message("matrix-channel: not answering %s in %s: %u of its "
                      "messages in a row have been answered and nobody "
                      "else has spoken (max_bot_replies); a person "
                      "writing in the room starts it again",
                      sender, room_id, run);
            g_hash_table_replace(self->bot_runs, g_strdup(room_id),
                                 GUINT_TO_POINTER(run + 1));
        }

        return FALSE;
    }

    if (count)
        g_hash_table_replace(self->bot_runs, g_strdup(room_id),
                             GUINT_TO_POINTER(run + 1));

    return TRUE;
}

/* ========================================================================= */
/* Inbound delivery queue (VENTURE #298)                                     */
/*                                                                           */
/* A message that replies to another event is handed on with the replied-to  */
/* text in front of it ("[reply to NAME: BODY]"), which takes a GET of that  */
/* event.  That GET used to be synchronous, on the channel's main context,   */
/* in the middle of reading a /sync: a slow homeserver stalled every         */
/* channel, the bridge and every timer for as long as it took.               */
/*                                                                           */
/* The GET is now asynchronous, and what it delays is only what has to wait  */
/* for it: the rest of the same room.  Each room has a FIFO of items; an     */
/* item is "ready" when its pending count is zero, and a room hands on items */
/* from its head while the head is ready.  So                                */
/*                                                                           */
/*   - a reply and the plain message after it in room A arrive in order,     */
/*     the second waiting for the first's context;                           */
/*   - room B has its own queue and never waits for room A;                  */
/*   - a room with nothing waiting delivers at once, without a queue, which  */
/*     is the old behaviour for every message that is not a reply.           */
/*                                                                           */
/* pending is a count, not a flag.  A reply-context fetch and an inbound     */
/* media download each take one, and flights counts the callbacks that      */
/* still hold the item.  On completion the callback stores the result,      */
/* drops the count and calls inbound_room_drain().  The download is that    */
/* step: the bytes are fetched on a worker, and only this room waits.       */
/*                                                                           */
/* Reactions and their removal ride the same queue when their room has       */
/* something waiting, so they are not handed on ahead of an earlier message. */
/*                                                                           */
/* The sync token.  since_token (what the next /sync asks from) still moves  */
/* the moment a /sync is read, so the long-poll never waits for a reply      */
/* fetch, and a /sync that returns while an earlier batch is still fetching  */
/* just queues its messages behind it.  What is *persisted* is the delivery  */
/* watermark: every /sync is a MatrixInboundBatch counting the items it      */
/* queued, and the token file is written with the next_batch of the newest   */
/* batch that, with every batch before it, has nothing left outstanding.  A  */
/* restart therefore fetches again whatever had not been handed on.          */
/*                                                                           */
/* Stop.  Disconnect and dispose cancel inbound_cancellable and drop every    */
/* queued item without delivering it.  An item with a reply GET, a reply    */
/* parse or a media download still in flight is marked dropped and          */
/* detached; its callback (which always runs, cancelled or not)             */
/* frees it and touches nothing else, so it is safe after finalize too.  If  */
/* anything undelivered was dropped, since_token is rewound to the           */
/* watermark, so the next connect fetches those messages again;              */
/* delivered_events keeps what had already been handed on from that rewound */
/* window from being handed on twice.                                        */
/* ========================================================================= */

struct _MatrixInboundBatch {
    gchar *token;        /* next_batch of this /sync, or NULL */
    guint  outstanding;  /* items from it not yet delivered */
};

typedef enum {
    MATRIX_INBOUND_MESSAGE,
    MATRIX_INBOUND_REACTION
} MatrixInboundKind;

/*
 * One thing waiting its turn in its room.  A message keeps the pieces
 * it is built from, and is built only when it is handed on, because
 * its body is not known until the reply context arrives.
 */
typedef struct {
    LcMatrixChannel    *self;           /* borrowed; NULL once dropped */
    MatrixInboundBatch *batch;          /* borrowed; NULL if none */
    MatrixInboundKind   kind;
    guint               pending;        /* async steps still running */
    guint               flights;        /* callbacks that still hold it */
    gboolean            dropped;        /* stopped: free, never deliver */

    gchar              *room_id;
    gchar              *event_id;

    /* MATRIX_INBOUND_MESSAGE */
    gchar              *sender;
    gchar              *sender_name;
    gchar              *body;           /* as sent, or with the reply
                                         * fallback already stripped */
    gboolean            use_reply_to;
    gint64              origin_ts;
    JsonObject         *content;        /* ref: read by media_prepare */
    gchar              *reply_context;  /* filled in by the GET, or NULL */

    /* Filled by media_prepare and the download callback.  media_attach
     * stays clear until that callback, except a known-oversize file,
     * which is URL-only and never starts a download. */
    gboolean            media_attach;
    gboolean            media_have_file;
    gint                media_kind;
    gchar              *media_filename;
    gchar              *media_mime;
    gchar              *media_mxc;
    gchar              *media_path;
    gint64              media_size;

    /* MATRIX_INBOUND_REACTION */
    LcInboundReaction  *reaction;
} MatrixInboundItem;

static void media_apply(MatrixInboundItem *item, LcInboundMessage *msg);

static void
inbound_batch_free(MatrixInboundBatch *batch)
{
    if (batch == NULL)
        return;
    g_free(batch->token);
    g_free(batch);
}

static void
inbound_item_free(MatrixInboundItem *item)
{
    if (item == NULL)
        return;

    g_free(item->room_id);
    g_free(item->event_id);
    g_free(item->sender);
    g_free(item->sender_name);
    g_free(item->body);
    g_clear_pointer(&item->content, json_object_unref);
    g_free(item->media_filename);
    g_free(item->media_mime);
    g_free(item->media_mxc);
    g_free(item->media_path);
    g_free(item->reply_context);
    g_clear_pointer(&item->reaction, lc_inbound_reaction_free);
    g_free(item);
}

/*
 * inbound_item_new:
 *
 * An item counted against the batch being read, if there is one.
 */
static MatrixInboundItem *
inbound_item_new(
    LcMatrixChannel   *self,
    MatrixInboundKind  kind,
    const gchar       *room_id,
    const gchar       *event_id
){
    MatrixInboundItem *item;

    item = g_new0(MatrixInboundItem, 1);
    item->self     = self;
    item->kind     = kind;
    item->room_id  = g_strdup(room_id);
    item->event_id = g_strdup(event_id);
    item->batch    = self->inbound_batch;
    if (item->batch != NULL)
        item->batch->outstanding++;

    return item;
}

/*
 * inbound_remember_delivered:
 *
 * Records @event_id as handed on.  Bounded like the reaction maps:
 * forgetting an old id only matters if a rewind reaches back that far.
 */
static void
inbound_remember_delivered(
    LcMatrixChannel *self,
    const gchar     *event_id
){
    if (event_id == NULL || *event_id == '\0')
        return;

    if (g_hash_table_size(self->delivered_events) >= REACTION_MAP_MAX)
        g_hash_table_remove_all(self->delivered_events);
    g_hash_table_add(self->delivered_events, g_strdup(event_id));
}

/*
 * inbound_settle_batches:
 *
 * Moves the delivery watermark past every leading batch with nothing
 * outstanding, and persists the newest token it passed.  A batch still
 * being read (inbound_batch) is never settled: its items are not all
 * counted yet.
 */
static void
inbound_settle_batches(LcMatrixChannel *self)
{
    const gchar *passed = NULL;
    g_autofree gchar *last = NULL;

    while (!g_queue_is_empty(self->inbound_batches)) {
        MatrixInboundBatch *head = g_queue_peek_head(self->inbound_batches);

        if (head == self->inbound_batch || head->outstanding > 0)
            break;

        g_queue_pop_head(self->inbound_batches);
        if (head->token != NULL) {
            g_free(last);
            last = g_steal_pointer(&head->token);
            passed = last;
        }
        inbound_batch_free(head);
    }

    if (passed == NULL)
        return;

    g_free(self->delivered_token);
    self->delivered_token = g_strdup(passed);
    save_sync_token(self, passed);
}

/*
 * inbound_item_done:
 *
 * The item has been handed on: release its count on its batch.
 */
static void
inbound_item_done(
    LcMatrixChannel   *self,
    MatrixInboundItem *item
){
    if (item->batch != NULL) {
        item->batch->outstanding--;
        item->batch = NULL;
        inbound_settle_batches(self);
    }
}

/*
 * inbound_deliver:
 *
 * Hands one ready item on.  A message is built here, from the stripped
 * body and the reply context if the GET found one -- with none (failed,
 * timed out, not found) it is the stripped body alone, as it always
 * was.  Media were prepared before the item was submitted; this only
 * attaches that result.  The download itself is a flight, not work
 * done here.
 */
static void
inbound_deliver(
    LcMatrixChannel   *self,
    MatrixInboundItem *item
){
    inbound_remember_delivered(self, item->event_id);

    if (item->kind == MATRIX_INBOUND_REACTION) {
        lc_channel_emit_reaction(LC_CHANNEL(self), item->reaction);
        return;
    }

    {
        g_autofree gchar *augmented = NULL;
        const gchar      *effective = item->body;
        LcInboundMessage *msg;

        if (item->reply_context != NULL) {
            augmented = g_strconcat(item->reply_context, item->body, NULL);
            effective = augmented;
        }

        g_debug("matrix-channel: message from %s in %s: %s\n",
                item->sender, item->room_id, effective);

        msg = lc_inbound_message_new(
            "matrix",                                   /* channel_id  */
            item->sender,                               /* sender_id   */
            item->sender_name,                          /* sender_name */
            item->room_id,                              /* room_id     */
            item->use_reply_to ? item->event_id : NULL, /* thread_id   */
            effective,                                  /* body        */
            item->origin_ts                             /* timestamp   */
        );

        /* Where the quote ends, stated, never searched for (#707). */
        lc_inbound_message_set_reply_context_length(
            msg, item->reply_context != NULL ? strlen(item->reply_context)
                                             : 0);

        /* Path and metadata were decided before submit.  No I/O. */
        media_apply(item, msg);

        /* The event id is the message's own id: a reaction points at it. */
        lc_inbound_message_set_message_id(msg, item->event_id);

        g_signal_emit_by_name(LC_CHANNEL(self), "message-received", msg);
        lc_inbound_message_free(msg);
    }
}

/*
 * inbound_room_drain:
 *
 * Hands on items from the head of @room_id's queue while the head is
 * ready, and forgets the room once its queue is empty.  A signal
 * handler may disconnect the channel underneath the loop; the epoch
 * says when that happened, and the loop stops without touching the
 * queue it no longer owns.
 */
static void
inbound_room_drain(
    LcMatrixChannel *self,
    const gchar     *room_id
){
    g_autoptr(LcMatrixChannel) hold = g_object_ref(self);
    g_autofree gchar *room = g_strdup(room_id);
    guint epoch = self->inbound_epoch;

    for (;;) {
        GQueue            *queue;
        MatrixInboundItem *head;

        queue = g_hash_table_lookup(self->inbound_rooms, room);
        if (queue == NULL)
            return;

        head = g_queue_peek_head(queue);
        if (head == NULL) {
            g_hash_table_remove(self->inbound_rooms, room);
            g_queue_free(queue);
            return;
        }

        if (head->pending > 0)
            return;

        g_queue_pop_head(queue);
        inbound_deliver(self, head);
        if (self->inbound_epoch != epoch) {
            /* Dropped while emitting: the item is ours alone now. */
            inbound_item_free(head);
            return;
        }
        inbound_item_done(self, head);
        inbound_item_free(head);
    }
}

/*
 * inbound_submit:
 *
 * Takes ownership of @item.  With nothing waiting in its room and
 * nothing pending on it, it is handed on now; otherwise it joins the
 * back of the room's queue.  The caller starts any asynchronous step
 * (and takes its pending count) before submitting.
 */
static void
inbound_submit(
    LcMatrixChannel   *self,
    MatrixInboundItem *item
){
    GQueue *queue;

    queue = g_hash_table_lookup(self->inbound_rooms, item->room_id);
    if (queue == NULL && item->pending == 0) {
        guint epoch = self->inbound_epoch;

        inbound_deliver(self, item);
        if (self->inbound_epoch == epoch)
            inbound_item_done(self, item);
        inbound_item_free(item);
        return;
    }

    if (queue == NULL) {
        queue = g_queue_new();
        g_hash_table_insert(self->inbound_rooms,
                            g_strdup(item->room_id), queue);
    }
    g_queue_push_tail(queue, item);
}

/*
 * inbound_drop_all:
 * @self: the matrix channel
 *
 * Stop: nothing queued is delivered.  Cancels every receive-path fetch,
 * frees every queued item (an item whose GET is in flight is only
 * marked dropped; its callback frees it), forgets the open batches,
 * and -- when something undelivered was dropped -- rewinds since_token
 * to the delivery watermark so the next connect fetches it again.
 */
static void
inbound_drop_all(LcMatrixChannel *self)
{
    GHashTableIter iter;
    gpointer       value;
    gboolean       undelivered = FALSE;

    if (self->inbound_rooms == NULL)
        return;

    self->inbound_epoch++;

    if (self->inbound_cancellable != NULL) {
        g_cancellable_cancel(self->inbound_cancellable);
        g_clear_object(&self->inbound_cancellable);
    }
    self->inbound_cancellable = g_cancellable_new();

    g_hash_table_iter_init(&iter, self->inbound_rooms);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        GQueue            *queue = value;
        MatrixInboundItem *item;

        while ((item = g_queue_pop_head(queue)) != NULL) {
            undelivered = TRUE;
            item->batch = NULL;
            if (item->flights > 0) {
                item->dropped = TRUE;
                item->self    = NULL;
            } else {
                inbound_item_free(item);
            }
        }
        g_queue_free(queue);
        g_hash_table_iter_remove(&iter);
    }

    g_queue_free_full(self->inbound_batches,
                      (GDestroyNotify)inbound_batch_free);
    self->inbound_batches = g_queue_new();
    self->inbound_batch   = NULL;

    if (undelivered && self->delivered_token != NULL &&
        g_strcmp0(self->since_token, self->delivered_token) != 0)
    {
        g_info("matrix-channel: undelivered messages dropped at stop; "
               "the next sync resumes from the last delivered batch");
        g_free(self->since_token);
        self->since_token = g_strdup(self->delivered_token);
    }
}

static void inbound_flight_done(MatrixInboundItem *item);

/* The reply body is held by reference, never copied (VENTURE #407). */
typedef struct {
    GBytes *body;
} ReplyParseJob;

static void
reply_parse_job_free(gpointer data)
{
    ReplyParseJob *job = data;

    if (job == NULL)
        return;
    g_bytes_unref(job->body);
    g_free(job);
}

static void
reply_parse_worker(
    GTask        *task,
    gpointer      source,
    gpointer      task_data,
    GCancellable *cancellable
){
    ReplyParseJob *job = task_data;
    const gchar *data;
    gsize len = 0;

    (void)source;
    (void)cancellable;

    data = g_bytes_get_data(job->body, &len);
    g_task_return_pointer(
        task,
        reply_parts_from_data(data, len),
        reply_parts_free);
}

static void
on_reply_parsed(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    MatrixInboundItem *item = user_data;
    ReplyParts *parts;
    GError *error = NULL;

    (void)source;

    parts = g_task_propagate_pointer(G_TASK(res), &error);
    g_clear_error(&error);

    if (item->dropped) {
        reply_parts_free(parts);
        inbound_flight_done(item);
        return;
    }

    if (parts != NULL) {
        item->reply_context = reply_context_format(
            item->self, item->room_id, parts->sender, parts->body);
        reply_parts_free(parts);
        if (item->reply_context != NULL)
            g_debug("matrix-channel: fetched reply context for %s",
                    item->event_id != NULL ? item->event_id : "(no-id)");
    }

    inbound_flight_done(item);
}

/*
 * on_reply_context_read:
 *
 * The GET of the replied-to event finished.  A dropped item ends its
 * flight and, if it was the last one, is freed -- @self may be gone.
 * A body is handed by reference to a worker and parsed there; the
 * flight stays taken
 * until that parse comes back, so the room does not deliver early.
 * Any failure leaves the context NULL, which delivers the stripped
 * body exactly as a failed synchronous fetch did.
 */
static void
on_reply_context_read(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    MatrixInboundItem *item = user_data;
    g_autoptr(GBytes) body = NULL;
    g_autoptr(GError) error = NULL;
    ReplyParseJob *job;
    GTask *task;
    gsize len = 0;
    const gchar *data;

    body = lc_http_send_and_read_finish(SOUP_SESSION(source), res, &error);

    if (item->dropped) {
        inbound_flight_done(item);
        return;
    }

    if (body == NULL) {
        g_debug("matrix-channel: reply context fetch failed: %s",
                error != NULL ? error->message : "unknown");
        inbound_flight_done(item);
        return;
    }

    data = g_bytes_get_data(body, &len);
    if (data == NULL || len == 0) {
        inbound_flight_done(item);
        return;
    }

    job = g_new0(ReplyParseJob, 1);
    job->body = g_steal_pointer(&body);

    task = g_task_new(NULL, NULL, on_reply_parsed, item);
    g_task_set_task_data(task, job, reply_parse_job_free);
    g_task_run_in_thread(task, reply_parse_worker);
    g_object_unref(task);
}

/*
 * reply_fetch_start:
 *
 * Starts the asynchronous GET of @reply_event_id for @item and takes a
 * pending count on it.  Without a session (the channel is not
 * connected, or the request cannot be built) nothing is started and
 * the item goes on without a context, as before.
 */
static void
reply_fetch_start(
    LcMatrixChannel   *self,
    MatrixInboundItem *item,
    const gchar       *reply_event_id
){
    g_autofree gchar       *encoded_room  = NULL;
    g_autofree gchar       *encoded_event = NULL;
    g_autofree gchar       *url           = NULL;
    g_autoptr(SoupMessage)  msg           = NULL;

    if (self->soup == NULL || item->room_id == NULL || reply_event_id == NULL)
        return;

    encoded_room  = g_uri_escape_string(item->room_id, NULL, FALSE);
    encoded_event = g_uri_escape_string(reply_event_id, NULL, FALSE);

    url = g_strdup_printf(
        "%s/_matrix/client/v3/rooms/%s/event/%s",
        self->homeserver, encoded_room, encoded_event);

    msg = lc_http_message_new("GET", url, LC_HTTP_CARRIES_CREDENTIALS);
    if (msg == NULL)
        return;

    add_auth_headers(self, msg);

    item->pending++;
    item->flights++;
    soup_session_send_and_read_async(
        self->soup, msg,
        G_PRIORITY_DEFAULT,
        self->inbound_cancellable,
        on_reply_context_read,
        item);
}

/*
 * inbound_emit_reaction:
 *
 * Hands @reaction on in its place in @room_id: now, unless the room
 * has something waiting, in which case it waits behind it.  Takes
 * ownership of @reaction.
 */
static void
inbound_emit_reaction(
    LcMatrixChannel   *self,
    const gchar       *room_id,
    const gchar       *event_id,
    LcInboundReaction *reaction
){
    MatrixInboundItem *item;

    item = inbound_item_new(self, MATRIX_INBOUND_REACTION,
                            room_id != NULL ? room_id : "", event_id);
    item->reaction = reaction;
    inbound_submit(self, item);
}

/*
 * inbound_flight_done:
 *
 * One receive-path callback (reply GET, reply-body parse, or media
 * download) has finished with this item.  pending and flights were
 * both taken when that step started.  A stop marks the item dropped
 * and detaches it; the last such callback frees it and must not touch
 * the channel.  Otherwise the room is drained, which delivers the item
 * once nothing is still pending.
 */
static void
inbound_flight_done(MatrixInboundItem *item)
{
    LcMatrixChannel *self;
    g_autofree gchar *room = NULL;

    if (item->flights > 0)
        item->flights--;

    if (item->dropped) {
        if (item->flights == 0)
            inbound_item_free(item);
        return;
    }

    self = item->self;
    room = g_strdup(item->room_id);
    if (item->pending > 0)
        item->pending--;
    inbound_room_drain(self, room);
}

/*
 * media_apply:
 *
 * Attaches what media_prepare stored.  No I/O: the download, the
 * directory and the file write already finished on a worker, or the
 * item is URL-only (oversize, or the download failed).  A mkdir
 * failure leaves media_attach clear, so the message goes out with no
 * attachment at all, as try_attach_media used to.
 */
static void
media_apply(
    MatrixInboundItem *item,
    LcInboundMessage  *msg
){
    LcAttachment *att;

    if (!item->media_attach)
        return;

    att = lc_attachment_new(
        (LcAttachmentKind)item->media_kind,
        item->media_filename,
        item->media_mime,
        item->media_mxc,
        item->media_have_file ? item->media_path : NULL,
        item->media_size);
    lc_inbound_message_add_attachment(msg, att);
    lc_attachment_free(att);
}

/* Result of one media download.  The worker allocates it; the main
 * callback logs it and frees it.  The worker does not log: it has no
 * channel, and a dropped channel must not be touched. */
typedef enum {
    MEDIA_DL_MKDIR = 1,
    MEDIA_DL_FAIL  = 2,
    MEDIA_DL_OK    = 3
} MediaDlKind;

typedef struct {
    MediaDlKind kind;
    gchar      *message;
} MediaDlResult;

typedef struct {
    gchar        *download_url;
    gchar        *dest_path;
    gchar        *event_dir;
    gchar        *access_token;
    gint64        max_bytes;
    guint         timeout_s;
} MediaDownloadJob;

static void
media_dl_result_free(gpointer data)
{
    MediaDlResult *result = data;

    if (result == NULL)
        return;
    g_free(result->message);
    g_free(result);
}

static void
media_download_job_free(gpointer data)
{
    MediaDownloadJob *job = data;

    if (job == NULL)
        return;
    g_free(job->download_url);
    g_free(job->dest_path);
    g_free(job->event_dir);
    g_free(job->access_token);
    g_free(job);
}

/*
 * add_bearer:
 *
 * Authorization and User-Agent, copied from add_auth_headers without
 * reading the channel.  The worker must not touch channel fields.
 */
static void
add_bearer(
    SoupMessage *msg,
    const gchar *access_token
){
    SoupMessageHeaders *headers;
    g_autofree gchar *auth_value = NULL;

    headers = soup_message_get_request_headers(msg);
    auth_value = g_strdup_printf("Bearer %s",
                                 access_token != NULL ? access_token : "");
    soup_message_headers_replace(headers, "Authorization", auth_value);
    soup_message_headers_replace(headers, "User-Agent", "LibreClaw/1.0");
}

/*
 * Redirects followed, without credentials, after the media download's
 * own (VENTURE #407).  A CDN may chain a signed URL once or twice; past
 * this the download fails.
 */
#define MEDIA_MAX_REDIRECT_HOPS 3

/*
 * media_session_send:
 *
 * One GET on a session that belongs to this worker.  @authed adds the
 * bearer token; a redirect follow-up passes FALSE and sends no
 * Authorization, matching download_attachment_sync.
 */
static gboolean
media_session_send(
    SoupSession   *session,
    const gchar   *url,
    gboolean       authed,
    const gchar   *access_token,
    GCancellable  *cancellable,
    SoupMessage  **msg_out,
    GInputStream **stream_out,
    GError       **error
){
    SoupMessage *msg;
    GInputStream *stream;

    msg = lc_http_message_new(
        "GET", url,
        authed ? LC_HTTP_CARRIES_CREDENTIALS : LC_HTTP_NO_CREDENTIALS);
    if (msg == NULL) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                    "failed to build download request for %s", url);
        return FALSE;
    }

    /* The follow-up too: media_download_worker() takes every hop. */
    soup_message_add_flags(msg, SOUP_MESSAGE_NO_REDIRECT);

    if (authed)
        add_bearer(msg, access_token);
    else
        soup_message_headers_replace(
            soup_message_get_request_headers(msg),
            "User-Agent", "LibreClaw/1.0");

    stream = soup_session_send(session, msg, cancellable, error);
    if (stream == NULL) {
        g_object_unref(msg);
        return FALSE;
    }

    *msg_out = msg;
    *stream_out = stream;
    return TRUE;
}

/*
 * media_write_body:
 *
 * Streams @stream into @dest_path, refusing a body over @max_bytes
 * whether or not Content-Length told the truth.  A partial file is
 * removed so a failed download is not attached later.
 */
static gboolean
media_write_body(
    SoupMessage   *msg,
    GInputStream  *stream,
    const gchar   *dest_path,
    gint64         max_bytes,
    GCancellable  *cancellable,
    GError       **error
){
    g_autoptr(GOutputStream) out_stream = NULL;
    gint fd;
    goffset total_written = 0;
    guint8 buf[8192];
    gssize n;
    goffset content_length;

    content_length = soup_message_headers_get_content_length(
        soup_message_get_response_headers(msg));
    if (content_length > 0 && content_length > max_bytes) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                    "attachment too large: Content-Length %"
                    G_GOFFSET_FORMAT " exceeds cap %" G_GINT64_FORMAT,
                    content_length, max_bytes);
        return FALSE;
    }

    fd = lc_guarded_open(dest_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        gint saved = errno;

        g_set_error(error, G_IO_ERROR, (gint)g_io_error_from_errno(saved),
                    "cannot create '%s': %s", dest_path, g_strerror(saved));
        return FALSE;
    }
    out_stream = g_unix_output_stream_new(fd, TRUE);

    while ((n = g_input_stream_read(stream, buf, sizeof(buf),
                                    cancellable, error)) > 0) {
        gsize written;

        if ((goffset)total_written + (goffset)n > (goffset)max_bytes) {
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                        "attachment exceeded cap %" G_GINT64_FORMAT
                        " bytes during download", max_bytes);
            lc_guarded_unlink(dest_path);
            return FALSE;
        }

        if (!g_output_stream_write_all(out_stream,
                                       buf, (gsize)n,
                                       &written, cancellable, error)) {
            lc_guarded_unlink(dest_path);
            return FALSE;
        }
        total_written += (goffset)written;
    }

    if (n < 0) {
        lc_guarded_unlink(dest_path);
        return FALSE;
    }

    if (!g_output_stream_close(out_stream,
                               cancellable, error)) {
        lc_guarded_unlink(dest_path);
        return FALSE;
    }

    return TRUE;
}

/*
 * media_download_worker:
 *
 * The whole download, on a GTask thread.  A private main context is
 * pushed before the SoupSession exists: a session created with no
 * thread-default binds the process default context, and
 * soup_session_send would then iterate the channel's loop from this
 * thread.  Nothing in the job aliases the channel.
 */
static void
media_download_worker(
    GTask        *task,
    gpointer      source,
    gpointer      task_data,
    GCancellable *cancellable
){
    MediaDownloadJob *job = task_data;
    MediaDlResult *result;
    GMainContext *context;
    SoupSession *session = NULL;
    SoupMessage *msg = NULL;
    GInputStream *stream = NULL;
    GError *error = NULL;
    g_autofree gchar *target = NULL;
    gboolean ok;
    gint hops = 0;

    (void)source;

    result = g_new0(MediaDlResult, 1);

    if (lc_guarded_mkdir(job->event_dir, 0700) != 0) {
        int saved = errno;

        result->kind = MEDIA_DL_MKDIR;
        result->message = g_strdup_printf(
            "cannot create attachment dir '%s': %s",
            job->event_dir, g_strerror(saved));
        g_task_return_pointer(task, result, media_dl_result_free);
        return;
    }

    context = g_main_context_new();
    g_main_context_push_thread_default(context);

    if (job->timeout_s == 0)
        session = soup_session_new();
    else
        session = soup_session_new_with_options(
            "timeout", job->timeout_s,
            NULL);

    ok = media_session_send(session, job->download_url, TRUE,
                            job->access_token, cancellable,
                            &msg, &stream, &error);

    /*
     * The credentialed request never follows a redirect.  Where it
     * pointed is fetched again with no Authorization -- the spec lets a
     * homeserver send /download to a CDN's signed URL.  Each follow-up
     * also refuses libsoup's own following (VENTURE #407: it used to
     * follow up to libsoup's limit of 20, anywhere), so every hop is
     * this loop's: http or https only (lc_http_redirect_target()), and
     * at most MEDIA_MAX_REDIRECT_HOPS of them.
     */
    while (ok && (target = lc_http_redirect_target(msg)) != NULL) {
        g_object_unref(stream);
        g_object_unref(msg);
        stream = NULL;
        msg = NULL;

        if (hops == MEDIA_MAX_REDIRECT_HOPS) {
            g_set_error(&error, G_IO_ERROR, G_IO_ERROR_TOO_MANY_LINKS,
                        "more than %d redirects after the media download",
                        MEDIA_MAX_REDIRECT_HOPS);
            ok = FALSE;
            break;
        }
        hops++;

        ok = media_session_send(session, target, FALSE, NULL,
                                cancellable, &msg, &stream, &error);
        g_clear_pointer(&target, g_free);
    }

    /*
     * Only a success is the file.  An error page -- or a redirect that
     * named nowhere usable -- was written out as the attachment before.
     */
    if (ok && !SOUP_STATUS_IS_SUCCESSFUL(soup_message_get_status(msg))) {
        g_set_error(&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                    "media download answered HTTP %u",
                    soup_message_get_status(msg));
        ok = FALSE;
    }

    if (ok)
        ok = media_write_body(msg, stream, job->dest_path, job->max_bytes,
                              cancellable, &error);

    if (stream != NULL)
        g_object_unref(stream);
    if (msg != NULL)
        g_object_unref(msg);
    if (session != NULL)
        g_object_unref(session);
    g_main_context_pop_thread_default(context);
    g_main_context_unref(context);

    if (!ok) {
        result->kind = MEDIA_DL_FAIL;
        result->message = g_strdup(error != NULL ? error->message
                                                 : "unknown error");
        g_clear_error(&error);
    } else {
        result->kind = MEDIA_DL_OK;
    }

    g_task_return_pointer(task, result, media_dl_result_free);
}

static void
on_media_downloaded(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    MatrixInboundItem *item = user_data;
    MediaDlResult *result;
    GError *error = NULL;

    (void)source;

    result = g_task_propagate_pointer(G_TASK(res), &error);
    g_clear_error(&error);

    if (item->dropped) {
        media_dl_result_free(result);
        inbound_flight_done(item);
        return;
    }

    if (result == NULL) {
        item->media_attach = TRUE;
        item->media_have_file = FALSE;
        inbound_flight_done(item);
        return;
    }

    if (result->kind == MEDIA_DL_MKDIR) {
        g_warning("matrix-channel: %s",
                  result->message != NULL ? result->message : "mkdir failed");
    } else if (result->kind == MEDIA_DL_FAIL) {
        g_warning("matrix-channel: attachment download failed for '%s' "
                  "in event %s: %s",
                  item->media_filename != NULL ? item->media_filename
                                               : "(no-name)",
                  item->event_id != NULL ? item->event_id : "(no-id)",
                  result->message != NULL ? result->message
                                         : "unknown error");
        item->media_attach = TRUE;
        item->media_have_file = FALSE;
    } else {
        item->media_attach = TRUE;
        item->media_have_file = TRUE;
        g_info("matrix-channel: attached '%s' (%s) at %s for event %s",
               item->media_filename != NULL ? item->media_filename
                                            : "(no-name)",
               item->media_mime != NULL ? item->media_mime
                                       : "application/octet-stream",
               item->media_path != NULL ? item->media_path : "(no-path)",
               item->event_id != NULL ? item->event_id : "(no-id)");
    }

    media_dl_result_free(result);
    inbound_flight_done(item);
}

/*
 * media_prepare:
 *
 * The main-thread half of try_attach_media: JSON and string work only.
 * A download (directory, HTTP, file write) is a flight on @item, taken
 * before inbound_submit so a later message in this room waits behind
 * it.  Oversize files attach URL-only metadata and do not start a
 * download.  Encrypted media and a malformed mxc are skipped.
 */
static void
media_prepare(
    LcMatrixChannel   *self,
    MatrixInboundItem *item
){
    JsonObject *content;
    const gchar *msgtype;
    const gchar *mxc_url;
    const gchar *filename_raw;
    const gchar *mime_type = NULL;
    JsonObject *info;
    gint64 size = -1;
    gint kind;
    g_autofree gchar *server_name = NULL;
    g_autofree gchar *media_id = NULL;
    g_autofree gchar *enc_server = NULL;
    g_autofree gchar *enc_media = NULL;
    g_autofree gchar *download_url = NULL;
    g_autofree gchar *sanitized = NULL;
    g_autofree gchar *dest_path = NULL;
    g_autofree gchar *event_dir = NULL;
    gint64 max_bytes;
    const gchar *tmpdir;
    MediaDownloadJob *job;
    GTask *task;

    if (item == NULL || item->content == NULL)
        return;
    if (self->attachments_config == NULL ||
        !lc_attachments_config_get_enabled(self->attachments_config))
        return;

    content = item->content;
    msgtype = json_object_get_string_member(content, "msgtype");
    kind = msgtype_to_attachment_kind(msgtype);
    if (kind < 0)
        return;

    if (!json_object_has_member(content, "url") &&
        json_object_has_member(content, "file")) {
        g_debug("matrix-channel: skipping encrypted media attachment "
                "(msgtype=%s, event=%s) -- e2ee media not supported",
                msgtype, item->event_id != NULL ? item->event_id : "(no-id)");
        return;
    }

    mxc_url = json_object_get_string_member(content, "url");
    if (mxc_url == NULL)
        return;

    if (!parse_mxc_uri(mxc_url, &server_name, &media_id)) {
        g_warning("matrix-channel: malformed mxc URI '%s' in event %s",
                  mxc_url,
                  item->event_id != NULL ? item->event_id : "(no-id)");
        return;
    }

    if (json_object_has_member(content, "info")) {
        info = json_object_get_object_member(content, "info");
        if (info != NULL) {
            mime_type = json_object_get_string_member(info, "mimetype");
            if (json_object_has_member(info, "size"))
                size = json_object_get_int_member(info, "size");
        }
    }

    filename_raw = json_object_get_string_member(content, "body");
    sanitized = sanitize_filename(filename_raw, "attachment",
                                  extension_for_mime(mime_type));

    max_bytes = lc_attachments_config_get_max_size_bytes(
        self->attachments_config);

    item->media_kind = kind;
    item->media_filename = g_steal_pointer(&sanitized);
    item->media_mime = g_strdup(mime_type);
    item->media_mxc = g_strdup(mxc_url);
    item->media_size = size;

    if (size > 0 && size > max_bytes) {
        g_warning("matrix-channel: attachment '%s' in event %s is %"
                  G_GINT64_FORMAT " bytes, exceeds cap %"
                  G_GINT64_FORMAT " -- attaching URL only",
                  item->media_filename,
                  item->event_id != NULL ? item->event_id : "(no-id)",
                  size, max_bytes);
        item->media_attach = TRUE;
        return;
    }

    tmpdir = lc_attachments_config_get_tmpdir(self->attachments_config);
    {
        g_autofree gchar *safe_event =
            sanitize_filename(item->event_id, "event", NULL);

        event_dir = g_build_filename(tmpdir, safe_event, NULL);
    }
    dest_path = g_build_filename(event_dir, item->media_filename, NULL);
    item->media_path = g_strdup(dest_path);

    enc_server = g_uri_escape_string(server_name, NULL, FALSE);
    enc_media = g_uri_escape_string(media_id, NULL, FALSE);
    download_url = g_strdup_printf(
        "%s/_matrix/client/v1/media/download/%s/%s",
        self->homeserver, enc_server, enc_media);

    g_debug("matrix-channel: downloading attachment '%s' (%"
            G_GINT64_FORMAT " bytes declared) from %s to %s",
            item->media_filename, size, mxc_url, dest_path);

    if (self->inbound_cancellable == NULL)
        return;

    job = g_new0(MediaDownloadJob, 1);
    job->download_url = g_steal_pointer(&download_url);
    job->dest_path = g_steal_pointer(&dest_path);
    job->event_dir = g_steal_pointer(&event_dir);
    job->access_token = g_strdup(self->access_token);
    job->max_bytes = max_bytes;
    job->timeout_s = self->http_timeout_s;

    item->pending++;
    item->flights++;

    task = g_task_new(NULL, self->inbound_cancellable,
                      on_media_downloaded, item);
    g_task_set_return_on_cancel(task, FALSE);
    g_task_set_task_data(task, job, media_download_job_free);
    g_task_run_in_thread(task, media_download_worker);
    g_object_unref(task);
}

/* ========================================================================= */
/* Timeline event processing                                                 */
/* ========================================================================= */

/**
 * process_timeline_events:
 * @self: the matrix channel
 * @room_id: the room from which the events originated
 * @events: a JSON array of timeline events
 * @display_names: (nullable): a #GHashTable mapping user_id to display name
 *
 * Iterates over Matrix timeline events, filters for m.room.message
 * events not sent by the bot itself, and emits "message-received"
 * for each qualifying message. Uses @display_names to resolve
 * human-readable sender names when available.
 */
/* ========================================================================= */
/* Reactions (Since 0.32.0)                                                  */
/* ========================================================================= */

/* Bound a reaction map: past the limit it starts again empty. */
static void
reaction_map_bound(GHashTable *map)
{
    if (g_hash_table_size(map) >= REACTION_MAP_MAX)
        g_hash_table_remove_all(map);
}

static gchar *
own_reaction_key(
    const gchar *room_id,
    const gchar *target,
    const gchar *key
){
    return g_strdup_printf("%s\x1f%s\x1f%s", room_id ? room_id : "",
                           target, key);
}

/*
 * remember_own_message:
 *
 * Records that EVENT_ID is a message this channel sent, with the start
 * of its body, so a reaction to it can say what was reacted to.
 */
static void
remember_own_message(
    LcMatrixChannel *self,
    const gchar     *event_id,
    const gchar     *body
){
    g_autofree gchar *excerpt = NULL;

    if (event_id == NULL || *event_id == '\0')
        return;

    if (body != NULL && g_utf8_strlen(body, -1) > OWN_EXCERPT_CHARS) {
        g_autofree gchar *head = g_utf8_substring(body, 0, OWN_EXCERPT_CHARS);

        excerpt = g_strconcat(head, "...", NULL);
    } else
        excerpt = g_strdup(body != NULL ? body : "");

    reaction_map_bound(self->own_messages);
    g_hash_table_replace(self->own_messages, g_strdup(event_id),
                         g_steal_pointer(&excerpt));
}

/*
 * process_reaction_event:
 *
 * An m.reaction is an m.annotation relation: content["m.relates_to"]
 * holds the reacted-to event id and the key (the emoji).  Our own are
 * skipped; another sender's is reported with "reaction-received" and
 * remembered so its redaction can be reported as a removal.
 */
static void
process_reaction_event(
    LcMatrixChannel *self,
    const gchar     *room_id,
    JsonObject      *event,
    GHashTable      *display_names
){
    const gchar *sender;
    const gchar *event_id;
    const gchar *target;
    const gchar *key;
    const gchar *rel_type;
    const gchar *excerpt;
    const gchar *sender_name = NULL;
    JsonObject  *content;
    JsonObject  *relates;
    g_autoptr(LcInboundReaction) reaction = NULL;

    sender   = json_object_get_string_member_with_default(event, "sender", NULL);
    event_id = json_object_get_string_member_with_default(event, "event_id", NULL);
    if (sender == NULL || g_strcmp0(sender, self->user_id) == 0)
        return;

    content = json_object_get_object_member(event, "content");
    if (content == NULL || !json_object_has_member(content, "m.relates_to"))
        return;
    relates = json_object_get_object_member(content, "m.relates_to");
    if (relates == NULL)
        return;

    rel_type = json_object_get_string_member_with_default(relates, "rel_type", NULL);
    target   = json_object_get_string_member_with_default(relates, "event_id", NULL);
    key      = json_object_get_string_member_with_default(relates, "key", NULL);
    if (g_strcmp0(rel_type, "m.annotation") != 0 || target == NULL ||
        key == NULL || *key == '\0')
        return;

    if (display_names != NULL)
        sender_name = g_hash_table_lookup(display_names, sender);
    if (sender_name == NULL || sender_name[0] == '\0')
        sender_name = lookup_display_name(self, room_id, sender);

    reaction = lc_inbound_reaction_new("matrix", sender, room_id, target,
                                       key, TRUE);
    lc_inbound_reaction_set_sender_name(reaction, sender_name);
    if (json_object_has_member(event, "origin_server_ts"))
        lc_inbound_reaction_set_timestamp(
            reaction, json_object_get_int_member(event, "origin_server_ts") / 1000);

    excerpt = g_hash_table_lookup(self->own_messages, target);
    lc_inbound_reaction_set_target(reaction, excerpt != NULL, excerpt);

    if (event_id != NULL) {
        reaction_map_bound(self->seen_reactions);
        g_hash_table_replace(self->seen_reactions, g_strdup(event_id),
                             lc_inbound_reaction_copy(reaction));
    }

    g_debug("matrix-channel: reaction %s from %s on %s in %s",
            key, sender, target, room_id);
    inbound_emit_reaction(self, room_id, event_id,
                          (LcInboundReaction *)g_steal_pointer(&reaction));
}

/*
 * process_redaction_event:
 *
 * A redaction of a reaction we saw is that reaction taken back.  The
 * redacted event id is top-level "redacts" before room version 11 and
 * content["redacts"] from 11 on; both are read.  Any other redaction is
 * not ours to report.
 */
static void
process_redaction_event(
    LcMatrixChannel *self,
    JsonObject      *event
){
    const gchar *redacts;
    JsonObject  *content;
    LcInboundReaction *seen;
    g_autoptr(LcInboundReaction) removed = NULL;
    g_autofree gchar *room_id = NULL;

    redacts = json_object_get_string_member_with_default(event, "redacts", NULL);
    content = json_object_has_member(event, "content")
        ? json_object_get_object_member(event, "content") : NULL;
    if (redacts == NULL && content != NULL)
        redacts = json_object_get_string_member_with_default(content, "redacts", NULL);
    if (redacts == NULL)
        return;

    seen = g_hash_table_lookup(self->seen_reactions, redacts);
    if (seen == NULL)
        return;

    removed = lc_inbound_reaction_new(
        "matrix",
        lc_inbound_reaction_get_sender_id(seen),
        lc_inbound_reaction_get_room_id(seen),
        lc_inbound_reaction_get_message_id(seen),
        lc_inbound_reaction_get_key(seen),
        FALSE);
    lc_inbound_reaction_set_sender_name(removed,
        lc_inbound_reaction_get_sender_name(seen));
    lc_inbound_reaction_set_target(removed,
        lc_inbound_reaction_get_target_is_own(seen),
        lc_inbound_reaction_get_target_excerpt(seen));
    g_hash_table_remove(self->seen_reactions, redacts);

    /* The room is copied first: @removed is handed over below. */
    room_id = g_strdup(lc_inbound_reaction_get_room_id(removed));
    inbound_emit_reaction(
        self, room_id,
        json_object_get_string_member_with_default(event, "event_id", NULL),
        (LcInboundReaction *)g_steal_pointer(&removed));
}

/* @object's member @name when it is an object, else NULL. */
static JsonObject *
json_child_object(
    JsonObject  *object,
    const gchar *name
){
    JsonNode *node;

    node = object != NULL ? json_object_get_member(object, name) : NULL;
    return node != NULL && JSON_NODE_HOLDS_OBJECT(node)
        ? json_node_get_object(node) : NULL;
}

/* @object's member @name when it is an array, else NULL. */
static JsonArray *
json_child_array(
    JsonObject  *object,
    const gchar *name
){
    JsonNode *node;

    node = object != NULL ? json_object_get_member(object, name) : NULL;
    return node != NULL && JSON_NODE_HOLDS_ARRAY(node)
        ? json_node_get_array(node) : NULL;
}

static void
process_timeline_events(
    LcMatrixChannel *self,
    const gchar     *room_id,
    JsonArray       *events,
    GHashTable      *display_names
){
    guint i;
    guint len;

    len = json_array_get_length(events);

    for (i = 0; i < len; i++) {
        JsonObject *event;
        const gchar *type;
        const gchar *sender;
        const gchar *event_id;
        JsonObject *content;
        const gchar *body;
        const gchar *mention_body;
        const gchar *sender_name;
        gboolean     use_reply_to;
        MatrixInboundItem *item;

        event = json_array_get_object_element(events, i);
        if (event == NULL)
            continue;

        event_id     = json_object_get_string_member(event, "event_id");
        use_reply_to = FALSE;
        type = json_object_get_string_member(event, "type");
        g_debug("matrix-channel: event type=%s in room=%s\n",
                type ? type : "(null)", room_id);

        /*
         * Already handed on: only possible after a stop rewound
         * since_token to the delivery watermark (inbound_drop_all), and
         * then only for what was delivered from the rewound window.
         */
        if (event_id != NULL &&
            g_hash_table_contains(self->delivered_events, event_id))
        {
            g_debug("matrix-channel: %s already delivered\n", event_id);
            continue;
        }
        /* Reactions and their removal (Since 0.32.0). */
        if (g_strcmp0(type, "m.reaction") == 0) {
            process_reaction_event(self, room_id, event, display_names);
            continue;
        }
        if (g_strcmp0(type, "m.room.redaction") == 0) {
            process_redaction_event(self, event);
            continue;
        }

        if (g_strcmp0(type, "m.room.message") != 0)
            continue;

        sender = json_object_get_string_member(event, "sender");
        if (sender == NULL)
            continue;

        /* Skip our own messages */
        if (g_strcmp0(sender, self->user_id) == 0) {
            g_debug("matrix-channel: skipping own message from %s\n", sender);
            continue;
        }

        content = json_object_get_object_member(event, "content");
        if (content == NULL)
            continue;

        /*
         * A notice is never answered.  m.notice is what the Matrix
         * specification gives automated senders for exactly this: "bots
         * should not respond to m.notice", so that two of them cannot
         * set each other off.  It is also what a report *about* a
         * conversation is sent as -- clawtilla posts its cross-talk
         * summaries this way -- and answering one starts the
         * conversation it was reporting on again.
         */
        if (g_strcmp0(json_object_get_string_member_with_default(
                          content, "msgtype", NULL), "m.notice") == 0) {
            g_debug("matrix-channel: skipping m.notice from %s\n", sender);
            continue;
        }

        /*
         * An edit of a message, not a message (VENTURE #1001): its body
         * is a "* corrected text" fallback, and handing it on ran the
         * same request a second time.  The agent has answered, or is
         * answering, what was edited; the matrix-glib backend leaves
         * edits out too.
         */
        if (g_strcmp0(json_object_get_string_member_with_default(
                          json_child_object(content, "m.relates_to") != NULL
                              ? json_child_object(content, "m.relates_to")
                              : content,
                          "rel_type", NULL), "m.replace") == 0) {
            g_debug("matrix-channel: skipping an edit by %s\n", sender);
            continue;
        }

        body = json_object_get_string_member(content, "body");
        if (body == NULL)
            continue;

        /* Skip messages whose body is empty or contains only
         * whitespace / zero-width characters (U+200B..U+200F,
         * U+FEFF, U+2060, etc.).  This prevents infinite loops
         * when two bots echo empty replies with m.mentions. */
        {
            const gchar *p = body;
            gboolean     has_visible = FALSE;

            while (*p != '\0') {
                gunichar ch = g_utf8_get_char(p);

                if (!g_unichar_isspace(ch) &&
                    ch != 0x200B &&  /* zero-width space */
                    ch != 0x200C &&  /* zero-width non-joiner */
                    ch != 0x200D &&  /* zero-width joiner */
                    ch != 0x200E &&  /* left-to-right mark */
                    ch != 0x200F &&  /* right-to-left mark */
                    ch != 0x2060 &&  /* word joiner */
                    ch != 0xFEFF)    /* BOM / zero-width no-break space */
                {
                    has_visible = TRUE;
                    break;
                }
                p = g_utf8_next_char(p);
            }

            if (!has_visible) {
                g_debug("matrix-channel: dropped empty/invisible msg from %s\n",
                        sender);
                continue;
            }
        }

        g_debug("matrix-channel: candidate msg from %s: \"%s\"\n", sender, body);

        /*
         * A person speaking starts the room's bot count again, and a
         * bot past its allowance is dropped here, before anything is
         * spent on it.  Asked without counting: see admit_sender().
         */
        if (!admit_sender(self, room_id, sender, FALSE))
            continue;

        /*
         * When the message is a Matrix reply, the body starts with a
         * legacy fallback ("> <@sender:server> ...") that often echoes
         * the bot's own user-id.  Strip those lines before checking
         * for mentions so we only match genuine @-mentions in the
         * actual message text — not artefacts of the quoting format.
         */
        mention_body = body;
        if (json_object_has_member(content, "m.relates_to"))
            mention_body = strip_reply_fallback(body);

        /*
         * If require_mention is set, skip messages that don't mention us.
         * Rooms in the allowed_without_mention list bypass this check
         * (e.g. DM rooms where all messages are directed at the bot).
         * Also checks the m.mentions.user_ids array for @-mentions.
         */
        if (self->require_mention && !is_mention_exempt(self, room_id)) {
            gboolean mentioned = body_contains_mention(self, mention_body);

            /* Also check m.mentions.user_ids array */
            if (!mentioned && json_object_has_member(content, "m.mentions")) {
                JsonObject *mentions_obj;

                mentions_obj = json_object_get_object_member(content, "m.mentions");
                if (mentions_obj != NULL &&
                    json_object_has_member(mentions_obj, "user_ids"))
                {
                    JsonArray *user_ids;
                    guint j;
                    guint uid_len;

                    user_ids = json_object_get_array_member(mentions_obj, "user_ids");
                    uid_len = json_array_get_length(user_ids);
                    for (j = 0; j < uid_len; j++) {
                        const gchar *uid = json_array_get_string_element(user_ids, j);
                        if (g_strcmp0(uid, self->user_id) == 0) {
                            mentioned = TRUE;
                            break;
                        }
                    }
                }
            }

            if (!mentioned) {
                g_debug("matrix-channel: dropped (no mention)\n");
                continue;
            }

            /* Bot was directly @-mentioned in a group room: anchor the
             * response back to this specific message so it's clear which
             * message the bot is replying to (smart reply). */
            use_reply_to = (event_id != NULL);
        }

        /*
         * Resolve the sender's display name. First check the display_names
         * table (populated from m.room.member state events), then fall back
         * to the raw Matrix user ID.
         */
        sender_name = NULL;
        if (display_names != NULL)
            sender_name = (const gchar *)g_hash_table_lookup(display_names, sender);
        if (sender_name == NULL || sender_name[0] == '\0')
            sender_name = sender;

        /*
         * Reply context: if this message is a reply to another event,
         * the original message is fetched and prepended as context so
         * the AI knows what is being replied to.  The fetch is
         * asynchronous and the message waits for it in its room's
         * queue (see "Inbound delivery queue"); the rest of this /sync,
         * and every other room, goes on meanwhile.
         */
        {
            const gchar *reply_event_id = NULL;

            if (json_object_has_member(content, "m.relates_to")) {
                JsonObject *relates_to;

                relates_to = json_object_get_object_member(
                    content, "m.relates_to");

                if (relates_to != NULL &&
                    json_object_has_member(relates_to, "m.in_reply_to"))
                {
                    JsonObject *in_reply_to;

                    in_reply_to = json_object_get_object_member(
                        relates_to, "m.in_reply_to");

                    if (in_reply_to != NULL &&
                        json_object_has_member(in_reply_to, "event_id"))
                    {
                        reply_event_id = json_object_get_string_member(
                            in_reply_to, "event_id");
                    }
                }
            }

            item = inbound_item_new(self, MATRIX_INBOUND_MESSAGE,
                                    room_id, event_id);
            item->sender       = g_strdup(sender);
            item->sender_name  = g_strdup(sender_name);
            item->use_reply_to = use_reply_to;
            item->content      = json_object_ref(content);
            item->body         = g_strdup(reply_event_id != NULL
                                          ? strip_reply_fallback(body)
                                          : body);
            if (json_object_has_member(event, "origin_server_ts"))
                item->origin_ts = json_object_get_int_member(
                    event, "origin_server_ts") / 1000;

            if (reply_event_id != NULL)
                reply_fetch_start(self, item, reply_event_id);
        }

        /*
         * Past every filter, so this one is being answered: counted
         * now, in the room's order, even if it is handed on later.
         */
        admit_sender(self, room_id, sender, TRUE);

        /* A download takes its flight before the item is queued, so
         * a later message in this room waits behind the file. */
        media_prepare(self, item);

        inbound_submit(self, item);
    }
}

/**
 * process_sync_response:
 * @self: the matrix channel
 * @root: the root JSON object of the /sync response
 *
 * Parses the /sync response, extracts the next_batch token and
 * processes timeline events from all joined rooms.
 */
static void process_sync_rooms(LcMatrixChannel *self,
                               JsonObject      *root,
                               gboolean         is_initial_sync);

static void
process_sync_response(
    LcMatrixChannel *self,
    JsonObject      *root
){
    const gchar *next_batch;
    gboolean is_initial_sync;

    /*
     * Track whether this is the initial sync (no prior since_token).
     * The initial sync returns historical messages that we should NOT
     * process -- we only want new messages arriving after startup.
     */
    is_initial_sync = (self->since_token == NULL);

    /*
     * The next /sync asks from next_batch at once: it never waits for
     * a reply fetch.  The token is persisted only when every message
     * of this batch and the ones before it is delivered -- see
     * inbound_settle_batches() -- which, with nothing to fetch, is
     * at the end of this function as before.
     */
    next_batch = json_object_get_string_member_with_default(
        root, "next_batch", NULL);
    if (next_batch != NULL) {
        g_free(self->since_token);
        self->since_token = g_strdup(next_batch);
    }

    self->inbound_batch = g_new0(MatrixInboundBatch, 1);
    self->inbound_batch->token = g_strdup(next_batch);
    g_queue_push_tail(self->inbound_batches, self->inbound_batch);

    /* Transition from CONNECTING to CONNECTED on first successful sync */
    if (self->state == LC_CHANNEL_STATE_CONNECTING ||
        self->state == LC_CHANNEL_STATE_RECONNECTING) {
        self->state = LC_CHANNEL_STATE_CONNECTED;
        g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", TRUE);

        /*
         * Release any reply that was held while we were away.  Done
         * before the presence push so the user's answer is not queued
         * behind housekeeping.
         */
        flush_pending_text(self);

        /*
         * Push an m.presence "online" update so other Matrix users see
         * the bot as online.  Without this, a bot that was marked
         * offline during a long disconnect can stay offline in the
         * presence view even after its sync loop has recovered.
         */
        send_presence_online(self);
    }

    if (is_initial_sync)
        g_debug("matrix-channel: initial sync -- caching display names, skipping historical events\n");

    process_sync_rooms(self, root, is_initial_sync);

    /*
     * Every item of this batch is counted now; let it settle (and the
     * token be persisted) as soon as nothing of it is outstanding.
     */
    self->inbound_batch = NULL;
    inbound_settle_batches(self);
}

/*
 * process_sync_rooms:
 *
 * The rooms.join part of a /sync, split out of process_sync_response()
 * so the batch bookkeeping around it has one exit.
 */
static void
process_sync_rooms(
    LcMatrixChannel *self,
    JsonObject      *root,
    gboolean         is_initial_sync
){
    JsonObject *rooms_obj;
    JsonObject *join_obj;
    GList *room_ids;
    GList *iter;

    /* Parse rooms.join */
    if (!json_object_has_member(root, "rooms"))
        return;

    rooms_obj = json_object_get_object_member(root, "rooms");
    if (rooms_obj == NULL || !json_object_has_member(rooms_obj, "join"))
        return;

    join_obj = json_object_get_object_member(rooms_obj, "join");
    if (join_obj == NULL)
        return;

    room_ids = json_object_get_members(join_obj);

    for (iter = room_ids; iter != NULL; iter = iter->next) {
        const gchar *room_id = (const gchar *)iter->data;
        JsonObject *room_data;
        JsonObject *timeline;
        JsonArray *events = NULL;
        GHashTable *names;

        /* Skip rooms we're not monitoring */
        if (!is_room_monitored(self, room_id)) {
            g_debug("matrix-channel: skipping unmonitored room %s\n", room_id);
            continue;
        }

        /*
         * Names live in this room's table, not a process-wide map.
         * A room with no timeline still needs /members: a restarted
         * channel already has a since token, and an incremental sync
         * does not repeat membership that did not change.
         */
        names = room_display_names(self, room_id, TRUE);

        room_data = json_object_get_object_member(join_obj, room_id);
        if (room_data != NULL &&
            json_object_has_member(room_data, "state")) {
            JsonObject *state_obj;

            state_obj = json_object_get_object_member(room_data, "state");
            if (state_obj != NULL &&
                json_object_has_member(state_obj, "events"))
            {
                extract_member_display_names(
                    json_object_get_array_member(state_obj, "events"),
                    names);
            }
        }

        if (room_data != NULL &&
            json_object_has_member(room_data, "timeline")) {
            timeline = json_object_get_object_member(room_data, "timeline");
            if (timeline != NULL &&
                json_object_has_member(timeline, "events"))
                events = json_object_get_array_member(timeline, "events");
        }

        if (events != NULL)
            extract_member_display_names(events, names);

        /*
         * One /members request per room per process. Mark the room
         * only after the request is queued, so a missing session can
         * try again on the next sync.
         */
        if (self->members_fetched != NULL &&
            !g_hash_table_contains(self->members_fetched, room_id) &&
            fetch_room_members(self, room_id))
        {
            g_hash_table_insert(
                self->members_fetched,
                g_strdup(room_id),
                GINT_TO_POINTER(1));
        }

        /*
         * Skip processing messages from the initial sync -- these are
         * old messages. Display names were still recorded above.
         */
        if (is_initial_sync || events == NULL)
            continue;

        process_timeline_events(self, room_id, events, names);
    }

    g_list_free(room_ids);
}

/* ========================================================================= */
/* Sync loop                                                                 */
/* ========================================================================= */

/**
 * clear_sync_watchdog:
 * @self: the matrix channel
 *
 * Removes the sync watchdog timer if it is currently armed.  Safe to call
 * repeatedly -- it is a no-op when sync_watchdog_id is already 0.
 */
static void
clear_sync_watchdog(LcMatrixChannel *self)
{
    if (self->sync_watchdog_id != 0) {
        lc_source_remove(self->sync_watchdog_id);
        self->sync_watchdog_id = 0;
    }
}

/**
 * on_sync_watchdog_timeout:
 * @user_data: the matrix channel
 *
 * Fires when no sync response (or error) arrives within the watchdog
 * window.  This is the defensive path for libsoup3 silently orphaning
 * an HTTP/2 send after a TCP reset: the completion callback never
 * fires, so without this watchdog the sync loop would stall forever.
 *
 * We drop the watchdog id, log a warning, and force a reconnect.  The
 * reconnect path recreates the SoupSession to invalidate any cached
 * HTTP/2 connection state and schedules a fresh start_sync() on the
 * backoff timer.
 *
 * Returns: %G_SOURCE_REMOVE always.
 */
static gboolean
on_sync_watchdog_timeout(gpointer user_data)
{
    LcMatrixChannel *self = LC_MATRIX_CHANNEL(user_data);

    self->sync_watchdog_id = 0;
    g_warning("matrix-channel: sync watchdog expired -- forcing reconnect "
              "(libsoup3 async callback likely orphaned)");
    schedule_reconnect(self);

    return G_SOURCE_REMOVE;
}

/**
 * arm_sync_watchdog:
 * @self: the matrix channel
 *
 * Arms (or re-arms) the sync watchdog.  Any existing watchdog is
 * cleared first so we never leak multiple timers.  The window is
 * SYNC_TIMEOUT_MS + SYNC_WATCHDOG_SLACK_MS so we only fire after
 * the server's long-poll timeout has clearly been exceeded.
 */
static void
arm_sync_watchdog(LcMatrixChannel *self)
{
    clear_sync_watchdog(self);
    self->sync_watchdog_id = lc_timeout_add(
        SYNC_TIMEOUT_MS + SYNC_WATCHDOG_SLACK_MS,
        on_sync_watchdog_timeout, self);
}

/**
 * create_http_session:
 * @self: the matrix channel
 *
 * Builds the channel's SoupSession with the configured io-inactivity
 * timeout.  Without one (the libsoup3 default), a stalled request
 * would sit open.  The timeout must exceed the /sync long-poll hold
 * (SYNC_TIMEOUT_MS, 30 s), which legitimately moves no bytes while
 * the server waits for events.  Inbound media download and the
 * reply-context fetch run on a worker; this timeout bounds how long
 * that room waits, not the main loop.
 */
static SoupSession *
create_http_session(LcMatrixChannel *self)
{
    if (self->http_timeout_s == 0)
        return soup_session_new();

    return soup_session_new_with_options(
        "timeout", self->http_timeout_s,
        NULL);
}

/**
 * reset_http_session:
 * @self: the matrix channel
 *
 * Tears down the existing SoupSession and sync GCancellable and creates
 * fresh replacements.  Cancelling the old cancellable releases any
 * in-flight async send that may still hold references after a broken
 * HTTP/2 connection; dropping the old SoupSession flushes its internal
 * connection pool so a subsequent start_sync() cannot reuse a poisoned
 * HTTP/2 connection.
 */
static void
reset_http_session(LcMatrixChannel *self)
{
    /* An in-flight /sync parse must not process into the new session
     * or start a second sync.  The callback sees the new generation
     * and returns. */
    self->sync_gen++;

    /*
     * Cancel the old cancellable first so any pending async callbacks
     * know to short-circuit.  Orphaned callbacks that do still fire
     * will see G_IO_ERROR_CANCELLED and return without re-entering the
     * reconnect path.
     */
    if (self->sync_cancellable != NULL) {
        g_cancellable_cancel(self->sync_cancellable);
        g_clear_object(&self->sync_cancellable);
    }

    g_clear_object(&self->soup);

    self->soup             = create_http_session(self);
    self->sync_cancellable = g_cancellable_new();
}

/**
 * on_presence_response:
 *
 * Callback for the best-effort presence update.  We only log on
 * failure -- if the homeserver rejects the presence push we still
 * want the sync loop to keep running.
 */
static void
on_presence_response(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    GError *error = NULL;
    g_autoptr(GInputStream) stream = NULL;

    (void)user_data;

    stream = lc_http_send_finish(SOUP_SESSION(source), res, &error);

    if (error != NULL) {
        if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
            g_debug("matrix-channel: presence update failed: %s",
                    error->message);
        g_error_free(error);
        return;
    }

    g_debug("matrix-channel: presence marked online\n");
}

/**
 * send_presence_online:
 * @self: the matrix channel
 *
 * Pushes an m.presence "online" update to the homeserver.  This is a
 * best-effort fire-and-forget PUT; the response is consumed but not
 * inspected beyond logging.  Called on successful (re)connection so
 * the bot's Matrix presence view reflects reality -- without it the
 * bot can appear "Offline" to other users even when sync is healthy.
 */
static void
send_presence_online(LcMatrixChannel *self)
{
    g_autofree gchar *url = NULL;
    g_autofree gchar *encoded_user = NULL;
    g_autoptr(SoupMessage) msg = NULL;
    g_autoptr(GBytes) body = NULL;
    const gchar *json = "{\"presence\":\"online\"}";

    if (self->soup == NULL ||
        self->user_id == NULL ||
        self->access_token == NULL)
        return;

    encoded_user = g_uri_escape_string(self->user_id, NULL, FALSE);
    url = g_strdup_printf("%s/_matrix/client/v3/presence/%s/status",
                          self->homeserver, encoded_user);

    msg = lc_http_message_new("PUT", url, LC_HTTP_CARRIES_CREDENTIALS);
    if (msg == NULL) {
        g_debug("matrix-channel: failed to build presence URL: %s", url);
        return;
    }

    add_auth_headers(self, msg);

    body = g_bytes_new_static(json, strlen(json));
    soup_message_set_request_body_from_bytes(msg, "application/json", body);

    soup_session_send_async(
        self->soup, msg,
        G_PRIORITY_DEFAULT,
        self->sync_cancellable,
        on_presence_response,
        NULL);
}

/**
 * on_reconnect_timer:
 * @user_data: the matrix channel
 *
 * Fires when the exponential-backoff delay has elapsed.  Recreates
 * the HTTP session (flushing any poisoned HTTP/2 connection pool)
 * before kicking off a fresh sync.
 *
 * Returns: %G_SOURCE_REMOVE always.
 */
static gboolean
on_reconnect_timer(gpointer user_data)
{
    LcMatrixChannel *self = LC_MATRIX_CHANNEL(user_data);

    self->reconnect_timer_id = 0;

    /*
     * Recreate the SoupSession + cancellable before each reconnect.
     * This is what prevents the "offline forever" failure mode after
     * a "Connection reset by peer" event: libsoup3 may have cached a
     * broken HTTP/2 connection in its pool, and reusing the old
     * session silently fails on the next send_async.
     */
    reset_http_session(self);
    start_sync(self);

    return G_SOURCE_REMOVE;
}

/**
 * schedule_reconnect:
 * @self: the matrix channel
 *
 * Transitions the channel to RECONNECTING (emitting connection-changed
 * FALSE once per transition) and arms a one-shot timer that will recreate
 * the HTTP session and call start_sync() after the current exponential
 * backoff delay.  The sync watchdog is cleared since we are giving up
 * on any in-flight sync and will start a fresh one on the reconnect.
 *
 * If a reconnect is already scheduled, this is a no-op (except for
 * clearing the watchdog and emitting the state transition) -- we must
 * not accumulate multiple timers or the backoff math becomes wrong.
 */
static void
schedule_reconnect(LcMatrixChannel *self)
{
    clear_sync_watchdog(self);

    if (self->state != LC_CHANNEL_STATE_RECONNECTING) {
        self->state = LC_CHANNEL_STATE_RECONNECTING;
        g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", FALSE);
    }

    /* A reconnect is already scheduled -- don't stack timers. */
    if (self->reconnect_timer_id != 0)
        return;

    g_debug("matrix-channel: reconnecting in %d ms", self->reconnect_delay_ms);

    self->reconnect_timer_id = lc_timeout_add(
        (guint)self->reconnect_delay_ms, on_reconnect_timer, self);

    /* Exponential backoff, capped at MAX_RECONNECT_DELAY_MS */
    self->reconnect_delay_ms *= 2;
    if (self->reconnect_delay_ms > MAX_RECONNECT_DELAY_MS)
        self->reconnect_delay_ms = MAX_RECONNECT_DELAY_MS;
}

/* ========================================================================= */
/* Limited timelines (VENTURE #1001)                                         */
/* ========================================================================= */

/*
 * A /sync after an outage carries at most the server's timeline limit
 * per room (ten on Synapse) and says `limited: true` for one that had
 * more.  Everything before it was skipped without a word.  Now the gap
 * -- from the room's prev_batch back to the token the sync was asked
 * from -- is read with /messages first and put in front of the room's
 * events, and only then is the response processed: the room's order
 * and the delivery watermark stay what they were.
 */
#define GAP_PAGE_EVENTS   (100)
#define GAP_MAX_PAGES     (2)
#define GAP_MAX_FAILURES  (3)

typedef struct {
    GWeakRef   channel;   /* weak: see MatrixSyncCb */
    guint      sync_gen;
    JsonNode  *root;      /* the /sync response, owned */
    GPtrArray *rooms;     /* ids of the limited rooms */
    guint      index;     /* the room being filled */
    guint      pages;     /* pages asked for it */
    gchar     *from;      /* the next page's token */
    GPtrArray *events;    /* its JsonNode events, newest first */
} GapFill;

static void sync_finish(LcMatrixChannel *self, JsonNode *root);
static void gap_fill_step(LcMatrixChannel *self, GapFill *fill);

static void
gap_fill_free(GapFill *fill)
{
    g_weak_ref_clear(&fill->channel);
    json_node_unref(fill->root);
    g_ptr_array_unref(fill->rooms);
    g_ptr_array_unref(fill->events);
    g_free(fill->from);
    g_free(fill);
}

/* The channel, while this fill is still its sync's; else NULL. */
static LcMatrixChannel *
gap_fill_channel(GapFill *fill)
{
    LcMatrixChannel *self = g_weak_ref_get(&fill->channel);

    if (self != NULL &&
        (self->sync_gen != fill->sync_gen || self->soup == NULL ||
         self->state == LC_CHANNEL_STATE_DISCONNECTED))
        g_clear_object(&self);
    return self;
}

/* rooms.join of a /sync response. */
static JsonObject *
sync_joined_rooms(JsonNode *root)
{
    return json_child_object(
        json_child_object(json_node_get_object(root), "rooms"), "join");
}

/*
 * events_have_own_join:
 *
 * Whether @events hold this account joining the room (a membership
 * that was not already "join": a display-name change is one too).
 */
static gboolean
events_have_own_join(
    LcMatrixChannel *self,
    JsonArray       *events
){
    guint i;

    for (i = 0; events != NULL && i < json_array_get_length(events); i++) {
        JsonNode *node = json_array_get_element(events, i);
        JsonObject *event;
        JsonObject *before;

        if (!JSON_NODE_HOLDS_OBJECT(node))
            continue;
        event = json_node_get_object(node);
        if (g_strcmp0(json_object_get_string_member_with_default(
                          event, "type", NULL), "m.room.member") != 0 ||
            g_strcmp0(json_object_get_string_member_with_default(
                          event, "state_key", NULL), self->user_id) != 0 ||
            g_strcmp0(json_object_get_string_member_with_default(
                          json_child_object(event, "content") != NULL
                              ? json_child_object(event, "content") : event,
                          "membership", NULL), "join") != 0)
            continue;
        before = json_child_object(json_child_object(event, "unsigned"),
                                   "prev_content");
        if (before == NULL ||
            g_strcmp0(json_object_get_string_member_with_default(
                          before, "membership", NULL), "join") != 0)
            return TRUE;
    }
    return FALSE;
}

/*
 * gap_fill_begin:
 *
 * Starts filling the gaps of the /sync response @root (taken when it
 * does) and returns %TRUE, or returns %FALSE when there are none.  The
 * first sync is history and is not filled; neither is a room just
 * joined, whose gap is what was said before the agent came.
 */
static gboolean
gap_fill_begin(
    LcMatrixChannel *self,
    JsonNode        *root
){
    g_autoptr(GPtrArray) rooms = NULL;
    JsonObject *join;
    JsonObjectIter iter;
    const gchar *room_id;
    JsonNode *node;
    GapFill *fill;

    join = self->since_token != NULL ? sync_joined_rooms(root) : NULL;
    if (join == NULL)
        return FALSE;

    rooms = g_ptr_array_new_with_free_func(g_free);
    json_object_iter_init(&iter, join);
    while (json_object_iter_next(&iter, &room_id, &node)) {
        JsonObject *room = JSON_NODE_HOLDS_OBJECT(node)
            ? json_node_get_object(node) : NULL;
        JsonObject *timeline = json_child_object(room, "timeline");

        if (timeline == NULL || !is_room_monitored(self, room_id) ||
            !json_object_get_boolean_member_with_default(timeline, "limited",
                                                         FALSE) ||
            json_object_get_string_member_with_default(timeline, "prev_batch",
                                                       NULL) == NULL ||
            events_have_own_join(self, json_child_array(timeline, "events")) ||
            events_have_own_join(self, json_child_array(
                json_child_object(room, "state"), "events")))
            continue;
        g_ptr_array_add(rooms, g_strdup(room_id));
    }
    if (rooms->len == 0)
        return FALSE;

    fill = g_new0(GapFill, 1);
    g_weak_ref_init(&fill->channel, self);
    fill->sync_gen = self->sync_gen;
    fill->root = root;
    fill->rooms = g_steal_pointer(&rooms);
    fill->events = g_ptr_array_new_with_free_func(
        (GDestroyNotify)json_node_unref);
    gap_fill_step(self, fill);
    return TRUE;
}

/*
 * gap_fill_room_done:
 *
 * Puts what was read of the room's gap before its events, oldest first,
 * and moves on to the next room.
 */
static void
gap_fill_room_done(
    GapFill *fill,
    gboolean whole
){
    const gchar *room_id = g_ptr_array_index(fill->rooms, fill->index);
    JsonObject *timeline;
    JsonArray *had;
    JsonArray *merged;
    guint i;

    if (!whole)
        g_warning("matrix-channel: more was said in %s while the channel "
                  "was away than could be read back; its older messages "
                  "are skipped", room_id);

    if (fill->events->len > 0) {
        timeline = json_child_object(
            json_child_object(sync_joined_rooms(fill->root), room_id),
            "timeline");
        had = json_child_array(timeline, "events");
        merged = json_array_new();
        for (i = fill->events->len; i > 0; i--)
            json_array_add_element(merged, json_node_ref(
                g_ptr_array_index(fill->events, i - 1)));
        for (i = 0; had != NULL && i < json_array_get_length(had); i++)
            json_array_add_element(merged, json_node_ref(
                json_array_get_element(had, i)));
        json_object_set_array_member(timeline, "events", merged);
        g_info("matrix-channel: read back %u event(s) missed in %s",
               fill->events->len, room_id);
    }

    g_ptr_array_set_size(fill->events, 0);
    g_clear_pointer(&fill->from, g_free);
    fill->pages = 0;
    fill->index++;
}

static void
on_gap_page_parsed(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    GapFill *fill = user_data;
    g_autoptr(LcMatrixChannel) self = NULL;
    g_autoptr(GError) error = NULL;
    JsonNode *page;
    JsonArray *chunk;
    const gchar *end;
    guint n;
    guint i;

    (void)source;

    page = g_task_propagate_pointer(G_TASK(res), &error);
    self = gap_fill_channel(fill);
    if (self == NULL) {
        g_clear_pointer(&page, json_node_unref);
        gap_fill_free(fill);
        return;
    }
    if (page == NULL) {
        g_debug("matrix-channel: a page of missed messages is not JSON: %s",
                error->message);
        gap_fill_room_done(fill, FALSE);
        gap_fill_step(self, fill);
        return;
    }

    chunk = json_child_array(json_node_get_object(page), "chunk");
    n = chunk != NULL ? json_array_get_length(chunk) : 0;
    for (i = 0; i < n; i++) {
        JsonNode *event = json_array_get_element(chunk, i);

        if (JSON_NODE_HOLDS_OBJECT(event))
            g_ptr_array_add(fill->events, json_node_ref(event));
    }

    end = json_object_get_string_member_with_default(
        json_node_get_object(page), "end", NULL);
    if (n == 0 || end == NULL || g_strcmp0(end, fill->from) == 0 ||
        g_strcmp0(end, self->since_token) == 0) {
        gap_fill_room_done(fill, TRUE);
    } else if (fill->pages >= GAP_MAX_PAGES) {
        gap_fill_room_done(fill, FALSE);
    } else {
        g_free(fill->from);
        fill->from = g_strdup(end);
    }
    json_node_unref(page);
    gap_fill_step(self, fill);
}

static void
on_gap_page(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    GapFill *fill = user_data;
    g_autoptr(LcMatrixChannel) self = NULL;
    g_autoptr(GBytes) body = NULL;
    g_autoptr(GError) error = NULL;
    SoupMessage *msg;
    guint status;
    gsize len = 0;
    gpointer data;

    msg = soup_session_get_async_result_message(SOUP_SESSION(source), res);
    status = msg != NULL ? soup_message_get_status(msg) : 0;
    body = lc_http_send_and_read_finish(SOUP_SESSION(source), res, &error);

    /* As in the sync callbacks: a cancelled request looks nothing up. */
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        gap_fill_free(fill);
        return;
    }
    self = gap_fill_channel(fill);
    if (self == NULL) {
        gap_fill_free(fill);
        return;
    }
    clear_sync_watchdog(self);

    /*
     * A server still coming back: nothing of this sync was processed,
     * so the reconnect asks for it again from the same token.  Not for
     * ever -- a /messages that always fails must not stop the channel.
     * gap_fill_step() counted this request as a failure already.  The
     * count belongs to the sync and only sync_finish() clears it: a page
     * that worked, or a room given up, cleared it once, and with two
     * limited rooms the one that kept failing sent the channel back to
     * the same sync for ever.
     */
    if (body == NULL || status == 429 || status >= 500) {
        g_debug("matrix-channel: missed messages not read (HTTP %u): %s",
                status, error != NULL ? error->message : "server error");
        if (self->gap_failures <= GAP_MAX_FAILURES) {
            gap_fill_free(fill);
            schedule_reconnect(self);
            return;
        }
    }
    self->gap_failures--;

    if (body == NULL || status != 200) {
        gap_fill_room_done(fill, FALSE);
        gap_fill_step(self, fill);
        return;
    }

    data = g_bytes_unref_to_data(g_steal_pointer(&body), &len);
    json_parse_async(NULL, data, len, 0, on_gap_page_parsed, fill);
}

/*
 * gap_fill_step:
 *
 * Asks for the next page, or -- when every room is done -- hands the
 * completed response on.
 */
static void
gap_fill_step(
    LcMatrixChannel *self,
    GapFill         *fill
){
    while (fill->index < fill->rooms->len) {
        const gchar *room_id = g_ptr_array_index(fill->rooms, fill->index);
        g_autofree gchar *room = g_uri_escape_string(room_id, NULL, FALSE);
        g_autofree gchar *from = NULL;
        g_autofree gchar *to = g_uri_escape_string(self->since_token, NULL,
                                                   FALSE);
        g_autofree gchar *url = NULL;
        g_autoptr(SoupMessage) msg = NULL;

        /* More than the failures on_gap_page() allows: the last requests
         * were never answered at all, and the watchdog ended them. */
        if (self->gap_failures > GAP_MAX_FAILURES) {
            gap_fill_room_done(fill, FALSE);
            continue;
        }

        if (fill->from == NULL)
            fill->from = g_strdup(json_object_get_string_member_with_default(
                json_child_object(
                    json_child_object(sync_joined_rooms(fill->root), room_id),
                    "timeline"),
                "prev_batch", ""));
        from = g_uri_escape_string(fill->from, NULL, FALSE);
        url = g_strdup_printf("%s/_matrix/client/v3/rooms/%s/messages?dir=b"
                              "&from=%s&to=%s&limit=%d",
                              self->homeserver, room, from, to,
                              GAP_PAGE_EVENTS);
        msg = lc_http_message_new("GET", url, LC_HTTP_CARRIES_CREDENTIALS);
        if (msg == NULL) {
            gap_fill_room_done(fill, FALSE);
            continue;
        }
        add_auth_headers(self, msg);
        fill->pages++;
        self->gap_failures++;   /* until on_gap_page() has an answer */
        soup_session_send_and_read_async(self->soup, msg, G_PRIORITY_DEFAULT,
                                    self->sync_cancellable, on_gap_page,
                                    fill);
        /* An orphaned send must not end the sync loop here either. */
        arm_sync_watchdog(self);
        return;
    }

    sync_finish(self, fill->root);
    gap_fill_free(fill);
}

/*
 * sync_finish:
 *
 * Processes a /sync response, whole now, and asks for the next one.
 */
static void
sync_finish(
    LcMatrixChannel *self,
    JsonNode        *root
){
    g_debug("matrix-channel: sync parsed OK, processing events...\n");
    process_sync_response(self, json_node_get_object(root));

    self->gap_failures = 0;
    self->reconnect_delay_ms = INITIAL_RECONNECT_DELAY_MS;
    start_sync(self);
}

static void
on_sync_parsed(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    LcMatrixChannel *self = LC_MATRIX_CHANNEL(source);
    JsonBytes *job;
    JsonNode *root;
    JsonObject *root_obj;
    GError *error = NULL;

    (void)user_data;

    job = g_task_get_task_data(G_TASK(res));
    root = g_task_propagate_pointer(G_TASK(res), &error);

    /*
     * Disconnect, dispose and a session reset bump sync_gen.  This
     * completion must not deliver, and must not schedule a reconnect:
     * the path that bumped the generation owns what happens next.
     * Parse time is not a network stall; the watchdog was cleared
     * when the body finished splicing.
     */
    if (job == NULL ||
        self->sync_gen != job->sync_gen ||
        self->state == LC_CHANNEL_STATE_DISCONNECTED ||
        self->soup == NULL) {
        g_clear_error(&error);
        if (root != NULL)
            json_node_unref(root);
        return;
    }

    if (error != NULL || root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
        g_warning("matrix-channel: failed to parse sync JSON: %s",
                  error != NULL ? error->message : "not a JSON object");
        g_clear_error(&error);
        if (root != NULL)
            json_node_unref(root);
        schedule_reconnect(self);
        return;
    }

    root_obj = json_node_get_object(root);

    if (json_object_has_member(root_obj, "errcode")) {
        const gchar *errcode;
        const gchar *errmsg;

        errcode = json_object_get_string_member(root_obj, "errcode");
        errmsg = json_object_get_string_member(root_obj, "error");
        g_warning("matrix-channel: server error: %s: %s",
                  errcode != NULL ? errcode : "unknown",
                  errmsg != NULL ? errmsg : "no message");
        json_node_unref(root);
        schedule_reconnect(self);
        return;
    }

    /* Messages the server left out are read back first; it takes @root. */
    if (gap_fill_begin(self, root))
        return;

    sync_finish(self, root);
    json_node_unref(root);
}

/*
 * One /sync send or body splice.  Those libsoup and GIO calls take no
 * GDestroyNotify, so the callback frees the holder.  channel is weak
 * on purpose (VENTURE #356): a strong ref would pin the channel for
 * the whole long-poll, dispose would not run, and the last unref
 * would neither cancel the request nor free the object.  sync_gen is
 * the generation at the call.  Disconnect and dispose bump it, and a
 * stale callback must not deliver or reconnect.
 */
typedef struct {
    GWeakRef channel;
    guint    sync_gen;
} MatrixSyncCb;

static MatrixSyncCb *
matrix_sync_cb_new(LcMatrixChannel *self)
{
    MatrixSyncCb *cb;

    cb = g_new0(MatrixSyncCb, 1);
    g_weak_ref_init(&cb->channel, self);
    cb->sync_gen = self->sync_gen;
    return cb;
}

static void
matrix_sync_cb_free(MatrixSyncCb *cb)
{
    if (cb == NULL)
        return;

    g_weak_ref_clear(&cb->channel);
    g_free(cb);
}

/*
 * matrix_sync_cb_get:
 *
 * A strong ref to the channel, or NULL when it has been finalized,
 * the generation has moved, or the HTTP session is already gone.
 * The caller unrefs a non-NULL return.  Do not call this on
 * G_IO_ERROR_CANCELLED: that is how the last unref ends a /sync, and
 * a get would resurrect an object dispose is tearing down.
 */
static LcMatrixChannel *
matrix_sync_cb_get(MatrixSyncCb *cb)
{
    LcMatrixChannel *self;

    if (cb == NULL)
        return NULL;

    self = g_weak_ref_get(&cb->channel);
    if (self == NULL)
        return NULL;

    if (self->sync_gen != cb->sync_gen || self->soup == NULL) {
        g_object_unref(self);
        return NULL;
    }

    return self;
}

/**
 * on_sync_body_spliced:
 *
 * Callback after the entire sync response body has been spliced into
 * a GMemoryOutputStream.  The bytes are stolen and parsed on a worker.
 * process_sync_response() runs on this context only after that parse
 * returns, and the next /sync is not started until then, so per-room
 * order and the delivery watermark stay what #298 defined.  A token
 * is still persisted only once its batch has settled.
 *
 * @user_data is a #MatrixSyncCb.  Cancellation is finished without
 * looking the channel up.  Any other result looks it up only after
 * the splice has been finished, so a freed channel is never touched.
 */
static void
on_sync_body_spliced(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    MatrixSyncCb *cb = user_data;
    LcMatrixChannel *self;
    GError *error = NULL;
    GOutputStream *mem_stream = G_OUTPUT_STREAM(source);
    g_autofree gchar *data = NULL;
    gsize data_len = 0;
    guint sync_gen;

    g_output_stream_splice_finish(mem_stream, res, &error);

    if (error != NULL &&
        g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        g_error_free(error);
        g_object_unref(mem_stream);
        matrix_sync_cb_free(cb);
        return;
    }

    self = matrix_sync_cb_get(cb);
    if (self == NULL) {
        g_clear_error(&error);
        g_object_unref(mem_stream);
        matrix_sync_cb_free(cb);
        return;
    }

    /*
     * Body read completed one way or another -- disarm the watchdog
     * we armed in on_sync_response.  Parsing is not a network stall,
     * so it stays disarmed across the worker.
     */
    clear_sync_watchdog(self);

    if (error != NULL) {
        g_warning("matrix-channel: failed to read sync response: %s",
                  error->message);
        g_signal_emit_by_name(LC_CHANNEL(self), "error", error);
        g_error_free(error);
        g_object_unref(mem_stream);
        schedule_reconnect(self);
        g_object_unref(self);
        matrix_sync_cb_free(cb);
        return;
    }

    data = steal_memory_stream(mem_stream, &data_len);
    g_object_unref(mem_stream);

    if (data == NULL || data_len == 0) {
        g_warning("matrix-channel: empty sync response");
        schedule_reconnect(self);
        g_object_unref(self);
        matrix_sync_cb_free(cb);
        return;
    }

    g_debug("matrix-channel: sync body received (%zu bytes)\n", data_len);

    sync_gen = self->sync_gen;
    json_parse_async(G_OBJECT(self), g_steal_pointer(&data), data_len,
                     sync_gen, on_sync_parsed, NULL);
    g_object_unref(self);
    matrix_sync_cb_free(cb);
}

/**
 * on_sync_response:
 *
 * Callback for soup_session_send_async(). Receives the response input
 * stream and splices it entirely into a memory buffer before parsing.
 * This ensures the full JSON body is collected even if it arrives in
 * multiple chunks.
 *
 * @user_data is a #MatrixSyncCb, not the channel.  The hit counter is
 * bumped before any use of the channel so a test can see this entry
 * after the last unref.  G_IO_ERROR_CANCELLED returns without a
 * weak-get: disconnect and dispose already own the next step, and the
 * object may already have been finalized.
 */
static void
on_sync_response(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    MatrixSyncCb *cb = user_data;
    LcMatrixChannel *self;
    GError *error = NULL;
    g_autoptr(GInputStream) stream = NULL;
    GOutputStream *mem_stream;

    g_atomic_int_inc(&sync_response_hits);

    stream = lc_http_send_finish(SOUP_SESSION(source), res, &error);

    if (error != NULL &&
        g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        /*
         * Intentional cancellation -- either disconnect() was
         * called or reset_http_session() invalidated the old
         * cancellable as part of a reconnect.  In either case the
         * reconnect path (if needed) is already scheduled, so do
         * NOT call schedule_reconnect() here or the exponential
         * backoff will double-tick.  No weak-get: the last unref
         * reaches this line with the channel already finalized.
         */
        g_error_free(error);
        matrix_sync_cb_free(cb);
        return;
    }

    self = matrix_sync_cb_get(cb);
    if (self == NULL) {
        g_clear_error(&error);
        matrix_sync_cb_free(cb);
        return;
    }

    /*
     * The send completed one way or another -- disarm the watchdog
     * that was guarding against libsoup3 dropping this callback.  The
     * body-splice path (below) re-arms a fresh watchdog so we still
     * have coverage while reading the response body.
     */
    clear_sync_watchdog(self);

    if (error != NULL) {
        g_warning("matrix-channel: sync request failed: %s", error->message);
        g_signal_emit_by_name(LC_CHANNEL(self), "error", error);
        g_error_free(error);
        schedule_reconnect(self);
        g_object_unref(self);
        matrix_sync_cb_free(cb);
        return;
    }

    g_debug("matrix-channel: sync response received, splicing body...\n");

    /*
     * Splice the entire response body into a resizable memory buffer.
     * g_input_stream_read_bytes_async only returns one chunk which may
     * be incomplete for large /sync responses.  The splice callback
     * owns a new holder.  Do NOT unref mem_stream here.
     */
    mem_stream = g_memory_output_stream_new_resizable();

    g_output_stream_splice_async(
        mem_stream,
        stream,
        G_OUTPUT_STREAM_SPLICE_CLOSE_SOURCE,
        G_PRIORITY_DEFAULT,
        self->sync_cancellable,
        on_sync_body_spliced,
        matrix_sync_cb_new(self));

    /*
     * Re-arm the watchdog to cover the body read.  The connection can
     * still die after the headers arrive but before the body is fully
     * delivered, in which case on_sync_body_spliced might also be
     * orphaned.
     */
    arm_sync_watchdog(self);

    g_object_unref(self);
    matrix_sync_cb_free(cb);
}

/**
 * start_sync:
 * @self: the matrix channel
 *
 * Builds the /sync URL with the current pagination token and sends
 * a long-poll GET request. The response is handled in on_sync_response().
 */
static void
start_sync(LcMatrixChannel *self)
{
    g_autofree gchar *url = NULL;
    g_autoptr(SoupMessage) msg = NULL;

    /* Don't sync if we've been cancelled / disconnected */
    if (self->sync_cancellable != NULL &&
        g_cancellable_is_cancelled(self->sync_cancellable))
        return;

    /* Build sync URL */
    if (self->since_token != NULL) {
        url = g_strdup_printf(
            "%s/_matrix/client/v3/sync?timeout=%d&since=%s",
            self->homeserver, SYNC_TIMEOUT_MS, self->since_token);
    } else {
        url = g_strdup_printf(
            "%s/_matrix/client/v3/sync?timeout=%d",
            self->homeserver, SYNC_TIMEOUT_MS);
    }

    msg = lc_http_message_new("GET", url, LC_HTTP_CARRIES_CREDENTIALS);
    if (msg == NULL) {
        g_warning("matrix-channel: failed to create sync request for URL: %s", url);
        schedule_reconnect(self);
        return;
    }

    add_auth_headers(self, msg);

    soup_session_send_async(
        self->soup, msg,
        G_PRIORITY_DEFAULT,
        self->sync_cancellable,
        on_sync_response,
        matrix_sync_cb_new(self));

    /*
     * Arm the sync watchdog.  If libsoup3 silently orphans this send
     * (as happens after certain HTTP/2 "Connection reset by peer"
     * events) the watchdog will fire after the long-poll window plus
     * slack and force a reconnect.  Without this, on_sync_response
     * never fires and the channel stalls forever.
     */
    arm_sync_watchdog(self);
}

/* ========================================================================= */
/* LcChannel interface: connect                                              */
/* ========================================================================= */

/*
 * read_sync_token_contents:
 *
 * The bytes of a sync-token file, or NULL when there is no file.
 * A read error is returned as @warning and is not fatal: the channel
 * syncs from the beginning, which is what load_sync_token did.  No
 * channel, so a worker may call it.
 */
static gchar *
read_sync_token_contents(
    const gchar  *path,
    gchar       **warning
){
    gchar *contents = NULL;
    GError *error = NULL;

    if (warning != NULL)
        *warning = NULL;

    if (path == NULL)
        return NULL;

    if (!lc_guarded_exists(path))
        return NULL;

    if (!lc_guarded_get_contents(path, LC_GUARDED_TEXT_MAX, &contents, NULL,
                                 &error)) {
        if (warning != NULL)
            *warning = g_strdup(error->message);
        g_clear_error(&error);
        return NULL;
    }

    return contents;
}

/*
 * apply_sync_token_text:
 *
 * Installs a token read off the main context.  Empty text is ignored.
 */
static void
apply_sync_token_text(
    LcMatrixChannel *self,
    const gchar     *contents
){
    g_autofree gchar *copy = NULL;

    if (contents == NULL)
        return;

    copy = g_strdup(contents);
    g_strstrip(copy);
    if (copy[0] == '\0')
        return;

    g_free(self->since_token);
    g_free(self->delivered_token);
    self->delivered_token = g_strdup(copy);
    self->since_token = g_steal_pointer(&copy);
    g_info("matrix-channel: restored sync token from '%s'",
           self->sync_token_file);
}

typedef struct {
    gchar *access_path;
    gchar *sync_path;
    guint  connect_gen;
} CredentialJob;

typedef struct {
    gchar  *access_token;
    GError *access_error;
    gchar  *since;
    gchar  *sync_warning;
} CredentialResult;

static void
credential_job_free(gpointer data)
{
    CredentialJob *job = data;

    if (job == NULL)
        return;
    g_free(job->access_path);
    g_free(job->sync_path);
    g_free(job);
}

static void
credential_result_free(gpointer data)
{
    CredentialResult *result = data;

    if (result == NULL)
        return;
    g_free(result->access_token);
    g_clear_error(&result->access_error);
    g_free(result->since);
    g_free(result->sync_warning);
    g_free(result);
}

/*
 * credential_read_worker:
 *
 * Reads the access-token file and the sync-token file.  The delay is
 * a test seam and runs only here, never on the main context: a sleep
 * inside connect_async would already be over by the time the caller
 * could count ticks.
 */
static void
credential_read_worker(
    GTask        *task,
    gpointer      source,
    gpointer      task_data,
    GCancellable *cancellable
){
    CredentialJob *job = task_data;
    CredentialResult *result;
    gint delay;

    (void)source;
    (void)cancellable;

    delay = g_atomic_int_get(&credential_read_delay_ms);
    if (delay > 0)
        g_usleep((gulong)delay * 1000);

    result = g_new0(CredentialResult, 1);

    if (job->access_path != NULL) {
        result->access_token = read_access_token_from_file(
            job->access_path, &result->access_error);
    }

    if (job->sync_path != NULL) {
        result->since = read_sync_token_contents(
            job->sync_path, &result->sync_warning);
    }

    g_task_return_pointer(task, result, credential_result_free);
}

/*
 * connect_begin_sync:
 *
 * The half of connect that used to run inline, after the token files
 * have been applied.  CONNECTING is set here, not before the read, so
 * a failed read does not emit a false transition.
 */
static void
connect_begin_sync(LcMatrixChannel *self)
{
    self->soup = create_http_session(self);
    self->sync_cancellable = g_cancellable_new();
    self->state = LC_CHANNEL_STATE_CONNECTING;
    self->reconnect_delay_ms = INITIAL_RECONNECT_DELAY_MS;

    g_debug("matrix-channel: connecting to %s as %s\n",
            self->homeserver, self->user_id);

    start_sync(self);
}

static void
on_credentials_read(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    LcMatrixChannel *self = LC_MATRIX_CHANNEL(source);
    GTask *connect_task = user_data;
    CredentialJob *job;
    CredentialResult *result;
    GError *error = NULL;

    job = g_task_get_task_data(G_TASK(res));
    result = g_task_propagate_pointer(G_TASK(res), &error);
    g_clear_error(&error);

    /* A stale read's flag was already cleared by the disconnect. */
    if (job != NULL && self->connect_gen == job->connect_gen)
        self->connect_reading = FALSE;

    if (job == NULL || self->connect_gen != job->connect_gen) {
        credential_result_free(result);
        g_task_return_new_error(
            connect_task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
            "Matrix connect cancelled");
        g_object_unref(connect_task);
        return;
    }

    if (job->access_path != NULL &&
        (result == NULL || result->access_token == NULL)) {
        if (result != NULL && result->access_error != NULL)
            g_task_return_error(
                connect_task, g_steal_pointer(&result->access_error));
        else
            g_task_return_new_error(
                connect_task, LC_ERROR, LC_ERROR_CHANNEL_AUTH,
                "No access token configured for Matrix channel");
        credential_result_free(result);
        g_object_unref(connect_task);
        return;
    }

    if (result != NULL && result->access_token != NULL) {
        g_free(self->access_token);
        self->access_token = g_steal_pointer(&result->access_token);
    }

    if (self->access_token == NULL || self->access_token[0] == '\0') {
        credential_result_free(result);
        g_task_return_new_error(
            connect_task, LC_ERROR, LC_ERROR_CHANNEL_AUTH,
            "No access token configured for Matrix channel");
        g_object_unref(connect_task);
        return;
    }

    if (result != NULL && result->sync_warning != NULL)
        g_warning("matrix-channel: failed to read sync token from '%s': %s",
                  job->sync_path, result->sync_warning);
    else if (result != NULL && result->since != NULL)
        apply_sync_token_text(self, result->since);

    credential_result_free(result);
    connect_begin_sync(self);
    g_task_return_boolean(connect_task, TRUE);
    g_object_unref(connect_task);
}

static void
lc_matrix_channel_connect_async(
    LcChannel           *channel,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    LcMatrixChannel *self = LC_MATRIX_CHANNEL(channel);
    g_autoptr(GTask) task = NULL;

    (void)cancellable;

    task = g_task_new(self, NULL, callback, user_data);
    g_task_set_source_tag(task, lc_matrix_channel_connect_async);

    /*
     * Never a second session beside a live one (VENTURE #407): the
     * caller disconnects first.  Reconnects after a failure are the
     * channel's own and reuse this connect's session.
     */
    if (self->soup != NULL || self->connect_reading) {
        g_task_return_new_error(
            task, G_IO_ERROR, G_IO_ERROR_PENDING,
            "Matrix channel is already %s; disconnect it first",
            self->connect_reading ? "connecting" : "connected");
        return;
    }

    /*
     * No file to read: the old inline path.  A configured file is
     * read on a worker, and this task completes only after that, so
     * the first /sync sees the restored since token.
     */
    if (self->access_token_file == NULL && self->sync_token_file == NULL) {
        if (self->access_token == NULL || self->access_token[0] == '\0') {
            g_task_return_new_error(
                task, LC_ERROR, LC_ERROR_CHANNEL_AUTH,
                "No access token configured for Matrix channel");
            return;
        }
        connect_begin_sync(self);
        g_task_return_boolean(task, TRUE);
        return;
    }

    {
        CredentialJob *job;
        GTask *read_task;

        job = g_new0(CredentialJob, 1);
        job->access_path = g_strdup(self->access_token_file);
        job->sync_path = g_strdup(self->sync_token_file);
        job->connect_gen = self->connect_gen;
        self->connect_reading = TRUE;

        read_task = g_task_new(self, NULL, on_credentials_read,
                               g_steal_pointer(&task));
        g_task_set_task_data(read_task, job, credential_job_free);
        g_task_run_in_thread(read_task, credential_read_worker);
        g_object_unref(read_task);
    }
}

static gboolean
lc_matrix_channel_connect_finish(
    LcChannel    *channel,
    GAsyncResult *res,
    GError      **err
){
    (void)channel;
    return g_task_propagate_boolean(G_TASK(res), err);
}

/* ========================================================================= */
/* LcChannel interface: disconnect                                           */
/* ========================================================================= */

static void
lc_matrix_channel_disconnect_async(
    LcChannel          *channel,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    LcMatrixChannel *self = LC_MATRIX_CHANNEL(channel);
    g_autoptr(GTask) task = NULL;

    (void)cancellable;

    /* Before cancel, so a parse or a credential read already queued
     * sees the new generation and does not start another /sync. */
    self->connect_gen++;
    self->sync_gen++;
    self->connect_reading = FALSE;

    task = g_task_new(self, NULL, cb, data);
    g_task_set_source_tag(task, lc_matrix_channel_disconnect_async);

    /* Cancel any pending sync */
    if (self->sync_cancellable != NULL) {
        g_cancellable_cancel(self->sync_cancellable);
        g_clear_object(&self->sync_cancellable);
    }

    /* Remove reconnect timer */
    if (self->reconnect_timer_id != 0) {
        lc_source_remove(self->reconnect_timer_id);
        self->reconnect_timer_id = 0;
    }

    /* Remove sync watchdog -- we are intentionally going offline */
    clear_sync_watchdog(self);

    /* Tear down the soup session */
    g_clear_object(&self->soup);

    /*
     * Nothing will flush the queue now, so complete every held task
     * with an error rather than leaving the callers hanging.
     */
    fail_pending_text(self, "channel disconnected");

    /*
     * Nothing is delivered after stop: cancel every reply-context
     * fetch and drop what was waiting.  inbound_drop_all() also
     * rewinds since_token to the delivery watermark, so a later
     * connect fetches the dropped messages again.
     */
    inbound_drop_all(self);

    self->state = LC_CHANNEL_STATE_DISCONNECTED;
    g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", FALSE);

    g_task_return_boolean(task, TRUE);
}

static gboolean
lc_matrix_channel_disconnect_finish(
    LcChannel    *channel,
    GAsyncResult *res,
    GError      **err
){
    (void)channel;
    return g_task_propagate_boolean(G_TASK(res), err);
}

/* ========================================================================= */
/* LcChannel interface: send_message                                         */
/* ========================================================================= */

/*
 * event_id_of_reply:
 *
 * The "event_id" of a send or redact reply, or NULL.
 */
static gchar *
event_id_of_reply(GBytes *body)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonNode *root;
    gsize len = 0;
    const gchar *data;

    if (body == NULL)
        return NULL;
    data = g_bytes_get_data(body, &len);
    if (data == NULL || len == 0)
        return NULL;

    parser = json_parser_new();
    if (!json_parser_load_from_data(parser, data, (gssize)len, NULL))
        return NULL;
    root = json_parser_get_root(parser);
    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
        return NULL;
    return g_strdup(json_object_get_string_member_with_default(
        json_node_get_object(root), "event_id", NULL));
}

/*
 * mxid_localpart:
 *
 * The slice of a Matrix user id between '@' and the first ':'.
 * "@ben:example.com" yields "ben". Returns %NULL when @user_id is
 * not an MXID.
 *
 * Returns: (transfer full) (nullable): the localpart
 */
static gchar *
mxid_localpart(const gchar *user_id)
{
    const gchar *start;
    const gchar *colon;

    if (user_id == NULL || user_id[0] != '@')
        return NULL;

    start = user_id + 1;
    colon = strchr(start, ':');
    if (colon == NULL || colon == start)
        return NULL;

    return g_strndup(start, (gsize)(colon - start));
}

/*
 * mention_token_in_body:
 * @lower_body: the message, already lowercased
 * @token: a display name, a localpart, or a full MXID
 *
 * A token that does not already start with '@' is matched as @token.
 * The character after the match must be the end of the string or not
 * alphanumeric, so "@zachary" does not match the localpart "zach".
 * ':' is a boundary, so "@zach:example.com" does match "zach".
 *
 * @space_is_end is %FALSE for a localpart. A space there continues a
 * display name ("@Zach Podbielniak"), and that name belongs to one
 * room. Treating the space as the end of "zach" would mention the
 * wrong person. Display names and full MXIDs pass %TRUE.
 *
 * Returns: %TRUE when a bounded match was found.
 */
static gboolean
mention_token_in_body(
    const gchar *lower_body,
    const gchar *token,
    gboolean     space_is_end
){
    g_autofree gchar *pattern = NULL;
    g_autofree gchar *lower_pat = NULL;
    const gchar *pat;
    const gchar *pos;
    gsize len;

    if (lower_body == NULL || token == NULL || token[0] == '\0')
        return FALSE;

    if (token[0] == '@')
        pat = token;
    else {
        pattern = g_strdup_printf("@%s", token);
        pat = pattern;
    }

    lower_pat = g_utf8_strdown(pat, -1);
    len = strlen(lower_pat);
    pos = lower_body;

    while ((pos = strstr(pos, lower_pat)) != NULL) {
        gchar next_ch = pos[len];

        if (!space_is_end && g_ascii_isspace(next_ch)) {
            pos++;
            continue;
        }

        if (next_ch == '\0' || !g_ascii_isalnum(next_ch)) {
            return TRUE;
        }
        pos++;
    }

    return FALSE;
}

/*
 * mentions_contains:
 *
 * %TRUE when @user_id is already in the outbound mention list, so the
 * send path and lc-app do not add the same id twice.
 */
static gboolean
mentions_contains(
    GPtrArray   *mentions,
    const gchar *user_id
){
    guint i;

    if (mentions == NULL || user_id == NULL)
        return FALSE;

    for (i = 0; i < mentions->len; i++) {
        if (g_strcmp0((const gchar *)g_ptr_array_index(mentions, i),
                      user_id) == 0)
            return TRUE;
    }

    return FALSE;
}

/* ========================================================================= */
/* Outbound attachments: upload to Matrix media repo + send media events     */
/* ========================================================================= */

/**
 * attachment_kind_to_msgtype:
 *
 * Map an LcAttachmentKind to the Matrix m.room.message msgtype that
 * clients use to render the media inline.
 */
static const gchar *
attachment_kind_to_msgtype(LcAttachmentKind kind)
{
    switch (kind) {
        case LC_ATTACHMENT_KIND_AUDIO: return "m.audio";
        case LC_ATTACHMENT_KIND_IMAGE: return "m.image";
        case LC_ATTACHMENT_KIND_VIDEO: return "m.video";
        case LC_ATTACHMENT_KIND_FILE:
        default:                       return "m.file";
    }
}

/**
 * matrix_upload_attachment_sync:
 *
 * POST the attachment's file bytes to <homeserver>/_matrix/media/v3/upload
 * and parse the returned content_uri.  Synchronous: blocks the calling
 * thread until the upload completes or fails.
 *
 * @session is passed in rather than taken from @self because this must
 * never run on the main loop -- see upload_attachments_thread().
 *
 * Returns: (transfer full) (nullable): a newly-allocated "mxc://..." URI
 *   on success, NULL on failure (with @error set).
 */
static gchar *
matrix_upload_attachment_sync(
    LcMatrixChannel *self,
    SoupSession     *session,
    GCancellable    *cancellable,
    LcAttachment    *att,
    GError         **error
){
    const gchar *file_path;
    const gchar *filename;
    const gchar *mime_type;
    g_autofree gchar  *bytes_buf = NULL;
    gsize              bytes_len = 0;
    g_autofree gchar  *encoded_filename = NULL;
    g_autofree gchar  *url = NULL;
    g_autoptr(SoupMessage) msg = NULL;
    g_autoptr(GBytes) req_body = NULL;
    g_autoptr(GBytes) resp_body = NULL;
    g_autoptr(JsonParser) parser = NULL;
    JsonNode   *root_node;
    JsonObject *root_obj;
    const gchar *content_uri;
    SoupStatus  status;
    gsize       sz;
    const gchar *data;

    file_path = lc_attachment_get_file_path(att);
    if (file_path == NULL || file_path[0] == '\0') {
        g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                    "Attachment has no file_path; cannot upload");
        return NULL;
    }

    if (!lc_guarded_get_contents(file_path, LC_GUARDED_STORE_MAX, &bytes_buf,
                                 &bytes_len, error))
        return NULL;

    filename  = lc_attachment_get_filename(att);
    mime_type = lc_attachment_get_mime_type(att);
    if (filename == NULL  || filename[0] == '\0')  filename  = "attachment";
    if (mime_type == NULL || mime_type[0] == '\0') mime_type = "application/octet-stream";

    encoded_filename = g_uri_escape_string(filename, NULL, FALSE);
    url = g_strdup_printf(
        "%s/_matrix/media/v3/upload?filename=%s",
        self->homeserver, encoded_filename);

    msg = lc_http_message_new("POST", url, LC_HTTP_CARRIES_CREDENTIALS);
    if (msg == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                    "Failed to create upload request for URL: %s", url);
        return NULL;
    }

    add_auth_headers(self, msg);

    req_body = g_bytes_new(bytes_buf, bytes_len);
    soup_message_set_request_body_from_bytes(msg, mime_type, req_body);

    resp_body = lc_http_send_and_read(session, msg, cancellable, error);
    if (resp_body == NULL)
        return NULL;

    status = soup_message_get_status(msg);
    data = g_bytes_get_data(resp_body, &sz);
    if (status < 200 || status >= 300) {
        g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                    "Matrix media upload failed: HTTP %d, body=%.*s",
                    (int)status, (int)(sz > 256 ? 256 : sz),
                    data != NULL ? data : "");
        return NULL;
    }

    parser = json_parser_new();
    if (!json_parser_load_from_data(parser, data, sz, error))
        return NULL;
    root_node = json_parser_get_root(parser);
    if (root_node == NULL || !JSON_NODE_HOLDS_OBJECT(root_node)) {
        g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                    "Matrix media upload: response is not a JSON object");
        return NULL;
    }
    root_obj = json_node_get_object(root_node);
    content_uri = json_object_get_string_member(root_obj, "content_uri");
    if (content_uri == NULL || content_uri[0] == '\0') {
        g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                    "Matrix media upload: missing content_uri in response");
        return NULL;
    }

    return g_strdup(content_uri);
}

/**
 * matrix_send_media_event_sync:
 *
 * PUT an m.room.message event with msgtype m.audio/m.image/m.video/m.file
 * that references an already-uploaded mxc URI.  Synchronous.
 *
 * Returns: TRUE on success, FALSE on failure (with @error set).
 */
static gboolean
matrix_send_media_event_sync(
    LcMatrixChannel *self,
    SoupSession     *session,
    GCancellable    *cancellable,
    const gchar     *room,
    const gchar     *mxc_uri,
    LcAttachment    *att,
    GError         **error
){
    const gchar *filename;
    const gchar *mime_type;
    gint64       size;
    const gchar *msgtype;
    g_autofree gchar  *txn_id = NULL;
    g_autofree gchar  *encoded_room = NULL;
    g_autofree gchar  *url = NULL;
    g_autoptr(JsonBuilder)  builder = NULL;
    g_autoptr(JsonGenerator) gen = NULL;
    g_autoptr(JsonNode)     root_node = NULL;
    g_autofree gchar  *json_str = NULL;
    g_autoptr(SoupMessage)  msg = NULL;
    g_autoptr(GBytes)       req_body = NULL;
    g_autoptr(GBytes)       resp_body = NULL;
    SoupStatus  status;

    filename  = lc_attachment_get_filename(att);
    mime_type = lc_attachment_get_mime_type(att);
    size      = lc_attachment_get_size(att);
    msgtype   = attachment_kind_to_msgtype(lc_attachment_get_kind(att));

    if (filename == NULL  || filename[0] == '\0')  filename  = "attachment";
    if (mime_type == NULL || mime_type[0] == '\0') mime_type = "application/octet-stream";

    txn_id = g_uuid_string_random();
    encoded_room = g_uri_escape_string(room, NULL, FALSE);
    url = g_strdup_printf(
        "%s/_matrix/client/v3/rooms/%s/send/m.room.message/%s",
        self->homeserver, encoded_room, txn_id);

    builder = json_builder_new();
    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "msgtype");
    json_builder_add_string_value(builder, msgtype);

    json_builder_set_member_name(builder, "body");
    json_builder_add_string_value(builder, filename);

    json_builder_set_member_name(builder, "url");
    json_builder_add_string_value(builder, mxc_uri);

    json_builder_set_member_name(builder, "info");
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "mimetype");
    json_builder_add_string_value(builder, mime_type);
    if (size > 0) {
        json_builder_set_member_name(builder, "size");
        json_builder_add_int_value(builder, size);
    }
    json_builder_end_object(builder);   /* info */

    json_builder_end_object(builder);   /* root */

    root_node = json_builder_get_root(builder);
    gen = json_generator_new();
    json_generator_set_root(gen, root_node);
    json_str = json_generator_to_data(gen, NULL);

    msg = lc_http_message_new("PUT", url, LC_HTTP_CARRIES_CREDENTIALS);
    if (msg == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                    "Failed to create media event request for URL: %s", url);
        return FALSE;
    }

    add_auth_headers(self, msg);

    req_body = g_bytes_new(json_str, strlen(json_str));
    soup_message_set_request_body_from_bytes(msg, "application/json", req_body);

    resp_body = lc_http_send_and_read(session, msg, cancellable, error);
    if (resp_body == NULL)
        return FALSE;

    status = soup_message_get_status(msg);
    if (status < 200 || status >= 300) {
        gsize       sz   = 0;
        const gchar *data = g_bytes_get_data(resp_body, &sz);
        g_set_error(error, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                    "Matrix send media event failed: HTTP %d, body=%.*s",
                    (int)status, (int)(sz > 256 ? 256 : sz),
                    data != NULL ? data : "");
        return FALSE;
    }
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* Outbound attachments                                                 */
/*                                                                      */
/* Uploading media is synchronous (see matrix_upload_attachment_sync),  */
/* so it runs on a worker thread with a SoupSession of its own.  Doing  */
/* it inline on the main loop is what took the bot offline for 68       */
/* minutes on 2026-08-19: the Cloudflare edge dropped one voice-note    */
/* upload, soup_session_send_and_read() never returned, and with the    */
/* main loop parked /sync stopped, so the homeserver marked the bot     */
/* offline.  cron, the turn watchdog and SIGTERM handling died with it, */
/* which is also why systemd had to SIGABRT the process to restart it.  */
/*                                                                      */
/* A session per upload thread is required, not merely tidy: libsoup    */
/* drives a SoupSession from the thread-default main context, and the   */
/* channel's own session belongs to the main loop.  The private session */
/* also keeps uploads out of the connection pool that /sync long-polls  */
/* are holding.                                                         */
/* ------------------------------------------------------------------ */

typedef struct {
    LcMatrixChannel   *channel;        /* ref  */
    LcOutboundMessage *msg;            /* copy: the caller's may be freed */
    GCancellable      *cancel;         /* ref: what actually stops the upload */
    GCancellable      *caller_cancel;  /* ref or NULL: the caller's */
    gulong             caller_handler; /* g_cancellable_connect id, 0 if none */
    guint              deadline_id;    /* g_timeout source, 0 if disarmed */
    guint              deadline_s;     /* snapshot: the worker reads this */
    gint               deadline_fired; /* atomic: read from the worker thread */
} UploadAttachmentsCtx;

static void
upload_attachments_ctx_free(gpointer data)
{
    UploadAttachmentsCtx *ctx = data;

    if (ctx == NULL)
        return;

    /* Disarm first: the deadline source borrows @ctx without a ref,
     * so it must not outlive it. */
    if (ctx->deadline_id != 0) {
        lc_source_remove(ctx->deadline_id);
        ctx->deadline_id = 0;
    }

    if (ctx->caller_cancel != NULL && ctx->caller_handler != 0)
        g_cancellable_disconnect(ctx->caller_cancel, ctx->caller_handler);

    g_clear_object(&ctx->caller_cancel);
    g_clear_object(&ctx->cancel);
    g_clear_object(&ctx->channel);
    g_clear_pointer(&ctx->msg, lc_outbound_message_free);
    g_free(ctx);
}

/*
 * on_caller_cancelled:
 *
 * GCancellable::cancelled hands the callback the cancellable that
 * fired, so g_cancellable_cancel cannot be connected directly -- it
 * would re-cancel the caller's instead of ours.
 */
static void
on_caller_cancelled(GCancellable *caller, gpointer user_data)
{
    (void)caller;

    g_cancellable_cancel(G_CANCELLABLE(user_data));
}

/*
 * on_upload_deadline:
 *
 * The wall-clock bound has passed.  Cancelling is what unblocks the
 * worker thread: it is sitting in a synchronous send, so nothing else
 * can reach it.  upload_return_error() turns the resulting cancel into
 * a deadline-specific error, which is why deadline_fired is set first.
 */
static gboolean
on_upload_deadline(gpointer user_data)
{
    UploadAttachmentsCtx *ctx = user_data;

    ctx->deadline_id = 0;
    g_atomic_int_set(&ctx->deadline_fired, 1);
    g_cancellable_cancel(ctx->cancel);

    return G_SOURCE_REMOVE;
}

static void matrix_send_text_async(LcMatrixChannel   *self,
                                   LcOutboundMessage *msg,
                                   GTask             *task);

/*
 * upload_return_error:
 *
 * Hands @error back to the caller, but relabels the bare "operation was
 * cancelled" that libsoup reports when the deadline fires -- at 3am the
 * difference between "cancelled" and "exceeded its 120s deadline" is the
 * whole diagnosis.
 */
static void
upload_return_error(
    GTask                *task,
    UploadAttachmentsCtx *ctx,
    GError               *error
){
    if (g_atomic_int_get(&ctx->deadline_fired)) {
        g_clear_error(&error);
        g_task_return_new_error(
            task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
            "Matrix media upload exceeded its %u second deadline",
            ctx->deadline_s);
        return;
    }

    g_task_return_error(task, error);
}

/*
 * upload_attachments_thread:
 *
 * Uploads every attachment and posts its media event, in order, on a
 * worker thread.  Returns TRUE once they are all up; the first failure
 * aborts the rest and is handed back to the caller's task.
 */
static void
upload_attachments_thread(
    GTask        *task,
    gpointer      source,
    gpointer      task_data,
    GCancellable *cancellable
){
    UploadAttachmentsCtx  *ctx = task_data;
    g_autoptr(SoupSession) session = NULL;
    GPtrArray             *attachments;
    const gchar           *room;
    guint                  i;

    (void)source;

    session = create_http_session(ctx->channel);

    room        = lc_outbound_message_get_target_room(ctx->msg);
    attachments = lc_outbound_message_get_attachments(ctx->msg);

    for (i = 0; attachments != NULL && i < attachments->len; i++) {
        LcAttachment     *att = g_ptr_array_index(attachments, i);
        g_autofree gchar *mxc = NULL;
        GError           *error = NULL;

        mxc = matrix_upload_attachment_sync(ctx->channel, session,
                                            cancellable, att, &error);
        if (mxc == NULL) {
            upload_return_error(task, ctx, error);
            return;
        }

        if (!matrix_send_media_event_sync(ctx->channel, session, cancellable,
                                          room, mxc, att, &error)) {
            upload_return_error(task, ctx, error);
            return;
        }
    }

    g_task_return_boolean(task, TRUE);
}

/*
 * on_attachments_uploaded:
 *
 * Back on the main loop.  The m.text event is posted only after every
 * attachment is up, so clients render the media next to the reply.
 */
static void
on_attachments_uploaded(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    GTask                *outer = user_data;
    UploadAttachmentsCtx *ctx   = g_task_get_task_data(G_TASK(res));
    GError               *error = NULL;

    (void)source;

    if (!g_task_propagate_boolean(G_TASK(res), &error)) {
        g_task_return_error(outer, error);
        g_object_unref(outer);
        return;
    }

    matrix_send_text_async(ctx->channel, ctx->msg, outer);
}

/* ========================================================================= */
/* Outbound text                                                             */
/* ========================================================================= */

static void
text_job_free(TextJob *job)
{
    if (job->retry_id != 0)
        lc_source_remove(job->retry_id);
    g_clear_pointer(&job->splitter, lc_text_splitter_free);
    lc_outbound_message_free(job->msg);
    g_free(job->body);
    g_free(job->html);
    g_free(job->part);
    g_free(job->json);
    g_free(job->txn_id);
    g_free(job->unreachable);
    g_object_unref(job->task);
    g_free(job);
}

/* The first text to @room that is not finished, or NULL; with @waiting,
 * of those that wait for their turn, and @count says how many do. */
static TextJob *
first_text(
    LcMatrixChannel *self,
    const gchar     *room,
    gboolean         waiting,
    guint           *count
){
    TextJob *first = NULL;
    GList *l;

    *count = 0;
    for (l = self->text_jobs; l != NULL; l = l->next) {
        TextJob *job = l->data;

        if ((waiting && !job->waiting) ||
            g_strcmp0(lc_outbound_message_get_target_room(job->msg),
                      room) != 0)
            continue;
        (*count)++;
        if (first == NULL)
            first = job;
    }
    return first;
}

/*
 * run_next_text:
 *
 * A text to @room is out, or failed: the next one's turn, if it waits for
 * it.  @unreachable: why the server did not take the one before, or NULL.
 * What the next one waited for it counts as tried.  It is not tried at
 * all only when that was long, and the one before was on its @last_try:
 * then the server has not come back.
 */
static void
run_next_text(
    LcMatrixChannel *self,
    const gchar     *room,
    const gchar     *unreachable,
    gboolean         last_try
){
    guint count;
    TextJob *next = first_text(self, room, FALSE, &count);

    if (next == NULL || !next->waiting)
        return;
    next->waiting = FALSE;
    if (unreachable != NULL)
        next->waited_ms = (g_get_monotonic_time() - next->ready_us) / 1000;
    if (unreachable != NULL && last_try &&
        next->waited_ms >= TEXT_WAIT_MAX_MS) {
        g_autofree gchar *why = g_strdup_printf(
            "not tried after %" G_GINT64_FORMAT " s, the homeserver did not "
            "take those before it: %s", next->waited_ms / 1000, unreachable);

        /* its end gives the next one its turn, for the same reason */
        next->unreachable = g_strdup(unreachable);
        text_job_drop(next, why);
        return;
    }
    text_job_run(next);
}

/* Completes the caller's task, with @error (transfer full) or success. */
static void
text_job_finish(
    TextJob *job,
    GError  *error
){
    g_autoptr(LcMatrixChannel) self = g_object_ref(job->self);
    g_autofree gchar *room = g_strdup(
        lc_outbound_message_get_target_room(job->msg));
    g_autofree gchar *unreachable = g_steal_pointer(&job->unreachable);
    gboolean last_try = job->waited_ms >= TEXT_BUDGET_MS;

    self->text_jobs = g_list_remove(self->text_jobs, job);
    if (error != NULL)
        g_task_return_error(job->task, error);
    else
        g_task_return_boolean(job->task, TRUE);
    text_job_free(job);

    if (!self->failing_text)
        run_next_text(self, room, unreachable, last_try);
}

/*
 * text_job_fail:
 *
 * The reply, or the rest of it, is not sent.  Logged before the error is
 * handed back: callers routinely pass no callback (every send in lc-app.c
 * does), and a rule on on_message_failed is not in every pod.  It names
 * the room and the reason, never the words.
 */
static void
text_job_fail(
    TextJob     *job,
    const gchar *reason
){
    GError *error;

    error = g_error_new(LC_ERROR, LC_ERROR_CHANNEL_SEND,
                        "Matrix send failed: %s", reason);
    if (job->parts_sent > 0)
        g_prefix_error(&error, "after %u part%s of the text were sent: ",
                       job->parts_sent, job->parts_sent == 1 ? "" : "s");
    g_warning("matrix-channel: reply to %s failed to send: %s",
              lc_outbound_message_get_target_room(job->msg), error->message);
    text_job_finish(job, error);
}

/* The same for a reply that was waiting when the channel went away. */
static void
text_job_drop(
    TextJob     *job,
    const gchar *reason
){
    g_warning("matrix-channel: dropping queued reply to %s: %s",
              lc_outbound_message_get_target_room(job->msg), reason);
    text_job_finish(job, g_error_new(LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                     "Matrix reply dropped: %s", reason));
}

/*
 * build_text_json:
 *
 * The m.text content for @part of the job's text.  A text sent whole
 * keeps the HTML it came with; a part of one is markdown of its own and
 * is rendered here.  Only the first part names the mentioned and quotes
 * the message it answers, so one reply is one notification.
 */
static gchar *
build_text_json(
    TextJob     *job,
    const gchar *part
){
    LcMatrixChannel *self = job->self;
    const gchar *room;
    const gchar *thread_id;
    const gchar *html = NULL;
    GPtrArray *mentions;
    gboolean first = job->parts_sent == 0;
    g_autofree gchar *rendered = NULL;
    g_autofree gchar *pilled_html = NULL;
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(JsonGenerator) gen = NULL;
    g_autoptr(JsonNode) root_node = NULL;

    room      = lc_outbound_message_get_target_room(job->msg);
    thread_id = lc_outbound_message_get_thread_id(job->msg);
    mentions  = lc_outbound_message_get_mentions(job->msg);

    builder = json_builder_new();
    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "msgtype");
    json_builder_add_string_value(builder, "m.text");

    json_builder_set_member_name(builder, "body");
    json_builder_add_string_value(builder, part);

    /* Inject mention pill links into the HTML body */
    if (job->html != NULL && first && strcmp(part, job->body) == 0) {
        html = job->html;
    } else if (job->html != NULL) {
        gchar *raw = cmark_markdown_to_html(part, strlen(part),
                                            CMARK_OPT_DEFAULT);

        rendered = g_strdup(raw);
        free(raw);
        html = rendered;
    }
    if (html != NULL)
        pilled_html = lc_mention_pill_inject(
            html, mentions, room_display_names(self, room, FALSE));

    /* Include HTML body if provided */
    if (pilled_html != NULL && pilled_html[0] != '\0') {
        json_builder_set_member_name(builder, "format");
        json_builder_add_string_value(builder, "org.matrix.custom.html");

        json_builder_set_member_name(builder, "formatted_body");
        json_builder_add_string_value(builder, pilled_html);
    }

    /* Include mentions if any: an empty list says "nobody", or a client
     * may take a name in a later part for a mention. */
    if (mentions != NULL && mentions->len > 0) {
        guint i;

        json_builder_set_member_name(builder, "m.mentions");
        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "user_ids");
        json_builder_begin_array(builder);

        for (i = 0; first && i < mentions->len; i++) {
            const gchar *mention = (const gchar *)g_ptr_array_index(mentions, i);
            json_builder_add_string_value(builder, mention);
        }

        json_builder_end_array(builder);
        json_builder_end_object(builder);
    }

    /* Smart reply: when thread_id is set (bot was @-mentioned in a group
     * room), anchor the response to the triggering event so readers can
     * see exactly which message is being answered. */
    if (first && thread_id != NULL && thread_id[0] != '\0') {
        json_builder_set_member_name(builder, "m.relates_to");
        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "m.in_reply_to");
        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "event_id");
        json_builder_add_string_value(builder, thread_id);
        json_builder_end_object(builder);  /* m.in_reply_to */
        json_builder_end_object(builder);  /* m.relates_to  */
    }

    json_builder_end_object(builder);

    root_node = json_builder_get_root(builder);
    gen = json_generator_new();
    json_generator_set_root(gen, root_node);
    return json_generator_to_data(gen, NULL);
}

static gboolean
text_part_fits(
    const gchar *part,
    gpointer     user_data
){
    TextJob *job = user_data;

    g_free(job->json);
    job->json = build_text_json(job, part);
    return strlen(job->json) <= job->size_max;
}

/* Prepares the next part; %FALSE when nothing of it fits in an event. */
static gboolean
text_job_next_part(TextJob *job)
{
    g_free(job->part);
    job->part = lc_text_splitter_peek(job->splitter, text_part_fits, job);
    if (job->part == NULL)
        return FALSE;
    job->more_parts = !lc_text_splitter_is_last(job->splitter);
    g_free(job->txn_id);
    job->txn_id = g_uuid_string_random();
    job->tries = 0;
    return TRUE;
}

/* The job's turn has come: resolves its mentions and cuts nothing yet. */
static void
text_job_start(TextJob *job)
{
    LcMatrixChannel *self = job->self;
    const gchar *room = lc_outbound_message_get_target_room(job->msg);
    const gchar *body = lc_outbound_message_get_body(job->msg);
    const gchar *html = lc_outbound_message_get_html_body(job->msg);
    g_autoptr(GPtrArray) resolved = NULL;
    guint i;

    job->started = TRUE;

    /*
     * Resolve against this room even when the caller did not. lc-app
     * may already have filled the list; mentions_contains keeps one
     * id from being written twice.
     */
    resolved = lc_matrix_channel_resolve_mentions_in_room(self, room, body);
    for (i = 0; resolved != NULL && i < resolved->len; i++) {
        const gchar *uid = g_ptr_array_index(resolved, i);

        if (!mentions_contains(lc_outbound_message_get_mentions(job->msg),
                               uid))
            lc_outbound_message_add_mention(job->msg, uid);
    }

    /* Strip Chatterbox vocal tags ([sigh], [laugh], ...) from the
     * Matrix-bound copy. The TTS pipeline reads from the upstream
     * outbound message, so the tags still reach the synthesizer. */
    job->body = lc_text_strip_speech_tags(body);
    if (job->body == NULL)
        job->body = g_strdup(body);
    if (html != NULL && html[0] != '\0') {
        job->html = lc_text_strip_speech_tags(html);
        if (job->html == NULL)
            job->html = g_strdup(html);
    }
    job->splitter = lc_text_splitter_new(job->body);
    job->size_max = TEXT_CONTENT_MAX;
}

static gboolean
on_text_retry(gpointer user_data)
{
    TextJob *job = user_data;

    job->retry_id = 0;
    text_job_run(job);
    return G_SOURCE_REMOVE;
}

/* The errcode and retry_after_ms of a Matrix error answer. */
static gchar *
parse_send_error(
    GBytes *reply,
    gint64 *retry_after_ms
){
    g_autoptr(JsonParser) parser = json_parser_new();
    JsonNode *root;
    JsonNode *node;
    const gchar *data;
    const gchar *errcode = NULL;
    const gchar *c;
    gsize len = 0;

    *retry_after_ms = 0;
    data = reply != NULL ? g_bytes_get_data(reply, &len) : NULL;
    if (data == NULL ||
        !json_parser_load_from_data(parser, data, (gssize)len, NULL))
        return NULL;
    root = json_parser_get_root(parser);
    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
        return NULL;

    node = json_object_get_member(json_node_get_object(root),
                                  "retry_after_ms");
    if (node != NULL && json_node_get_value_type(node) == G_TYPE_INT64)
        *retry_after_ms = json_node_get_int(node);
    node = json_object_get_member(json_node_get_object(root), "errcode");
    if (node != NULL && json_node_get_value_type(node) == G_TYPE_STRING)
        errcode = json_node_get_string(node);
    /* It goes into a log line: a code, not whatever the server wrote. */
    if (errcode == NULL || strlen(errcode) > 64)
        return NULL;
    for (c = errcode; *c != '\0'; c++)
        if (!g_ascii_isalnum(*c) && *c != '_' && *c != '.')
            return NULL;
    return g_strdup(errcode);
}

/*
 * on_send_response:
 *
 * The server's answer to one part.  Any answer used to count as sent, a
 * refusal too, because libsoup reports only a request without an answer
 * as an error (VENTURE #1034).  Now a 2xx sends the next part; no answer,
 * a 429 and a 5xx are tried again with the same transaction id after 1,
 * 2, 4 and 8 seconds; a part the server finds too large is cut shorter;
 * and anything else ends the reply.
 */
static void
on_send_response(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    TextJob *job = user_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) reply = NULL;
    g_autofree gchar *errcode = NULL;
    g_autofree gchar *reason = NULL;
    SoupMessage *message;
    gint64 retry_after = 0;
    gint64 tried_ms;
    guint status;
    gboolean passes;

    message = soup_session_get_async_result_message(SOUP_SESSION(source), res);
    status = message != NULL ? soup_message_get_status(message) : 0;
    reply = lc_http_send_and_read_finish(SOUP_SESSION(source), res, &error);
    job->in_flight = FALSE;

    if (error == NULL && SOUP_STATUS_IS_SUCCESSFUL(status)) {
        /* Keep the sent event's id: a reaction on it is on our words. */
        g_autofree gchar *event_id = event_id_of_reply(reply);

        remember_own_message(job->self, event_id, job->part);
        job->parts_sent++;
        g_clear_pointer(&job->unreachable, g_free);
        job->waited_ms = 0;
        if (!job->more_parts) {
            text_job_finish(job, NULL);
            return;
        }
        lc_text_splitter_advance(job->splitter);
        g_clear_pointer(&job->part, g_free);
        if (job->dropped)
            text_job_drop(job, "channel disconnected");
        else
            text_job_run(job);
        return;
    }

    if (error != NULL) {
        reason = g_strdup(error->message);
        /* A redirect we refuse and a bad certificate stay what they are. */
        passes = !SOUP_STATUS_IS_REDIRECTION(status) &&
                 error->domain != G_TLS_ERROR;
    } else {
        errcode = parse_send_error(reply, &retry_after);
        reason = g_strdup_printf("the homeserver answered HTTP %u%s%s",
                                 status, errcode != NULL ? " " : "",
                                 errcode != NULL ? errcode : "");
        passes = status == 429 || status >= 500;

        if ((status == 413 || g_strcmp0(errcode, "M_TOO_LARGE") == 0) &&
            !job->dropped && job->shrinks < TEXT_MAX_SHRINKS &&
            strlen(job->json) / 2 >= TEXT_MIN_CONTENT) {
            job->shrinks++;
            job->size_max = strlen(job->json) / 2;
            g_clear_pointer(&job->part, g_free);
            text_job_run(job);
            return;
        }
    }

    /* What the waits before this try add up to, with the time spent behind
     * others.  A rate limit is not an outage: the server names the wait,
     * and it says nothing about the next reply. */
    g_clear_pointer(&job->unreachable, g_free);
    if (passes && status != 429)
        job->unreachable = g_strdup(reason);
    tried_ms = job->waited_ms + ((gint64)text_retry_ms << job->tries) -
               text_retry_ms;
    if (passes && !job->dropped && job->tries < TEXT_MAX_RETRIES &&
        (status == 429 || tried_ms < TEXT_BUDGET_MS)) {
        guint delay = text_retry_ms << job->tries;

        /* What the server asks for, within reason. */
        if (retry_after > (gint64)delay)
            delay = (guint)MIN(retry_after, TEXT_RETRY_AFTER_MAX_MS);
        job->tries++;
        g_info("matrix-channel: a reply to %s is not sent yet (%s); retry "
               "%u of %u",
               lc_outbound_message_get_target_room(job->msg), reason,
               job->tries, TEXT_MAX_RETRIES);
        job->retry_id = lc_timeout_add(delay, on_text_retry, job);
        return;
    }

    text_job_fail(job, reason);
}

/*
 * text_job_run:
 *
 * PUTs the job's next part, or the same one again.  May finish the job.
 */
static void
text_job_run(TextJob *job)
{
    LcMatrixChannel *self = job->self;
    const gchar *room = lc_outbound_message_get_target_room(job->msg);
    g_autofree gchar *encoded_room = NULL;
    g_autofree gchar *url = NULL;
    g_autoptr(SoupMessage) soup_msg = NULL;
    g_autoptr(GBytes) request_body = NULL;

    /*
     * Uploading can hold this send on a worker thread for minutes, so
     * the channel may have moved underneath it.  Two cases, and they
     * want opposite answers.
     *
     * The session being gone is terminal: only lc_channel_disconnect_
     * async() clears it, and nothing will bring it back on its own.
     * Handing NULL to soup_session_send_async() fails an assertion deep
     * in libsoup and never completes the task, stranding the caller's
     * callback, so this must be refused outright.
     *
     * Merely not being CONNECTED is not terminal, and refusing it was a
     * bug: schedule_reconnect() flips the state to RECONNECTING
     * immediately but leaves the session alive -- reset_http_session()
     * only runs later, on the backoff timer, and creates a replacement
     * rather than leaving NULL.  A sync watchdog firing mid-upload
     * would therefore throw away a reply whose media had already been
     * posted, leaving a voice note with no words.  Hold it instead.
     */
    if (self->soup == NULL || self->state == LC_CHANNEL_STATE_DISCONNECTED) {
        g_warning("matrix-channel: dropping reply to %s: channel "
                  "disconnected before the message could be sent", room);
        text_job_finish(job, g_error_new_literal(
            LC_ERROR, LC_ERROR_CHANNEL_SEND,
            "Matrix channel disconnected before the message could be sent"));
        return;
    }

    if (self->state != LC_CHANNEL_STATE_CONNECTED) {
        queue_pending_text(self, job);
        return;
    }

    if (!job->started) {
        guint count;

        if (first_text(self, room, FALSE, &count) != job) {
            TextJob *oldest = first_text(self, room, TRUE, &count);

            job->waiting = TRUE;
            if (count >= TEXT_WAITING_MAX)
                text_job_drop(oldest, "too many wait for the same room");
            return;
        }
        text_job_start(job);
    }
    if (job->part == NULL && !text_job_next_part(job)) {
        text_job_fail(job, "the event is too large without any text");
        return;
    }

    /* URL-encode the room ID (it contains '!' and ':') */
    encoded_room = g_uri_escape_string(room, NULL, FALSE);
    url = g_strdup_printf(
        "%s/_matrix/client/v3/rooms/%s/send/m.room.message/%s",
        self->homeserver, encoded_room, job->txn_id);

    /* Build the HTTP request */
    soup_msg = lc_http_message_new("PUT", url, LC_HTTP_CARRIES_CREDENTIALS);
    if (soup_msg == NULL) {
        text_job_fail(job, "the request could not be made");
        return;
    }

    add_auth_headers(self, soup_msg);

    request_body = g_bytes_new(job->json, strlen(job->json));
    soup_message_set_request_body_from_bytes(
        soup_msg, "application/json", request_body);

    job->in_flight = TRUE;
    soup_session_send_and_read_async(
        self->soup, soup_msg,
        G_PRIORITY_DEFAULT,
        NULL,
        on_send_response,
        job);
}

/*
 * matrix_send_text_async:
 *
 * Sends @msg's text (copied).  Takes ownership of @task.
 */
static void
matrix_send_text_async(
    LcMatrixChannel   *self,
    LcOutboundMessage *msg,
    GTask             *task
){
    TextJob *job = g_new0(TextJob, 1);

    job->self = self;
    job->msg = lc_outbound_message_copy(msg);
    job->task = task;
    job->ready_us = g_get_monotonic_time();
    self->text_jobs = g_list_append(self->text_jobs, job);
    text_job_run(job);
}

static void
lc_matrix_channel_send_message_async(
    LcChannel          *channel,
    LcOutboundMessage  *msg,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    LcMatrixChannel *self = LC_MATRIX_CHANNEL(channel);
    GTask       *task;
    GPtrArray   *attachments;
    const gchar *room;
    const gchar *body;

    task = g_task_new(self, NULL, cb, data);
    g_task_set_source_tag(task, lc_matrix_channel_send_message_async);

    /*
     * Only a channel that is gone for good is refused here.  Being
     * mid-reconnect is not that, and treating it as such used to lose
     * the reply outright -- the decision now lives in exactly one
     * place, matrix_send_text_async(), which holds it for the
     * reconnect instead.  Attachments are unaffected either way: the
     * upload runs on a session of its own, not on self->soup.
     */
    if (self->soup == NULL || self->state == LC_CHANNEL_STATE_DISCONNECTED) {
        g_warning("matrix-channel: dropping reply to %s: channel is "
                  "not connected",
                  lc_outbound_message_get_target_room(msg));
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                "Matrix channel is not connected");
        g_object_unref(task);
        return;
    }

    room = lc_outbound_message_get_target_room(msg);
    body = lc_outbound_message_get_body(msg);

    if (room == NULL || body == NULL) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                "Message must have a target room and body");
        g_object_unref(task);
        return;
    }

    attachments = lc_outbound_message_get_attachments(msg);

    if (attachments != NULL && attachments->len > 0) {
        UploadAttachmentsCtx *ctx;
        GTask                *upload_task;

        ctx = g_new0(UploadAttachmentsCtx, 1);
        ctx->channel = g_object_ref(self);
        ctx->msg     = lc_outbound_message_copy(msg);
        ctx->cancel  = g_cancellable_new();

        /* Snapshotted, not read live from the channel: the worker
         * thread reports it, the main loop may re-set it. */
        ctx->deadline_s = self->upload_deadline_s;

        /* A wall-clock bound, not an inactivity one: a peer that
         * dribbles a byte every few seconds resets an io timer for
         * ever, but it cannot outrun this. */
        if (self->upload_deadline_s > 0)
            ctx->deadline_id = lc_timeout_add_seconds(
                self->upload_deadline_s, on_upload_deadline, ctx);

        /* Honour the caller's cancellable by chaining it into ours. */
        if (cancellable != NULL) {
            ctx->caller_cancel  = g_object_ref(cancellable);
            ctx->caller_handler = g_cancellable_connect(
                cancellable, G_CALLBACK(on_caller_cancelled),
                g_object_ref(ctx->cancel), g_object_unref);
        }

        upload_task = g_task_new(self, ctx->cancel,
                                 on_attachments_uploaded, task);
        g_task_set_source_tag(upload_task, upload_attachments_thread);
        g_task_set_task_data(upload_task, ctx, upload_attachments_ctx_free);

        /* The worker decides what the failure was; GTask must not
         * overrule it.  With the default check-cancellable on,
         * g_task_propagate_boolean() reports G_IO_ERROR_CANCELLED
         * whenever ctx->cancel fired, which discards the deadline
         * relabel in upload_return_error() -- and the deadline fires
         * BY cancelling, so that is every deadline expiry.  The
         * worker always returns a value or an error, so nothing is
         * lost by switching the check off. */
        g_task_set_check_cancellable(upload_task, FALSE);
        g_task_run_in_thread(upload_task, upload_attachments_thread);
        g_object_unref(upload_task);
        return;
    }

    matrix_send_text_async(self, msg, task);
}

static gboolean
lc_matrix_channel_send_message_finish(
    LcChannel    *channel,
    GAsyncResult *res,
    GError      **err
){
    (void)channel;
    return g_task_propagate_boolean(G_TASK(res), err);
}

/* ========================================================================= */
/* LcChannel interface: set_typing                                           */
/* ========================================================================= */

/**
 * on_typing_response:
 * @source: the #SoupSession
 * @res: the async result
 * @user_data: unused
 *
 * Completion callback for the typing indicator PUT request. Logs
 * any errors at debug level since typing is best-effort.
 */
static void
on_typing_response(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    GError *error = NULL;
    g_autoptr(GInputStream) stream = NULL;

    (void)user_data;

    stream = lc_http_send_finish(SOUP_SESSION(source), res, &error);
    if (error != NULL) {
        g_debug("matrix-channel: typing request failed: %s", error->message);
        g_error_free(error);
    }
}

/**
 * lc_matrix_channel_set_typing_impl:
 * @channel: the #LcChannel (actually #LcMatrixChannel)
 * @room_id: the Matrix room ID to set typing state in
 * @typing: %TRUE to start typing, %FALSE to stop
 *
 * Sends a PUT request to the Matrix typing endpoint. The request is
 * fire-and-forget: errors are logged at debug level but not propagated,
 * since typing notifications are best-effort.
 */
static void
lc_matrix_channel_set_typing_impl(
    LcChannel   *channel,
    const gchar *room_id,
    gboolean     typing
){
    LcMatrixChannel *self = LC_MATRIX_CHANNEL(channel);
    g_autofree gchar *encoded_room = NULL;
    g_autofree gchar *encoded_user = NULL;
    g_autofree gchar *url = NULL;
    g_autoptr(JsonBuilder) builder = NULL;
    g_autoptr(JsonGenerator) gen = NULL;
    g_autoptr(JsonNode) root_node = NULL;
    g_autofree gchar *json_str = NULL;
    g_autoptr(SoupMessage) soup_msg = NULL;
    g_autoptr(GBytes) request_body = NULL;

    if (self->soup == NULL || self->state != LC_CHANNEL_STATE_CONNECTED)
        return;

    if (room_id == NULL || self->user_id == NULL)
        return;

    /* URL-encode the room ID and user ID (both contain special chars) */
    encoded_room = g_uri_escape_string(room_id, NULL, FALSE);
    encoded_user = g_uri_escape_string(self->user_id, NULL, FALSE);

    url = g_strdup_printf(
        "%s/_matrix/client/v3/rooms/%s/typing/%s",
        self->homeserver, encoded_room, encoded_user);

    /* Build the JSON body */
    builder = json_builder_new();
    json_builder_begin_object(builder);

    json_builder_set_member_name(builder, "typing");
    json_builder_add_boolean_value(builder, typing);

    if (typing) {
        json_builder_set_member_name(builder, "timeout");
        json_builder_add_int_value(builder, TYPING_TIMEOUT_MS);
    }

    json_builder_end_object(builder);

    /* Serialize to string */
    root_node = json_builder_get_root(builder);
    gen = json_generator_new();
    json_generator_set_root(gen, root_node);
    json_str = json_generator_to_data(gen, NULL);

    /* Build the HTTP request */
    soup_msg = lc_http_message_new("PUT", url, LC_HTTP_CARRIES_CREDENTIALS);
    if (soup_msg == NULL) {
        g_debug("matrix-channel: failed to create typing request for URL: %s",
                url);
        return;
    }

    add_auth_headers(self, soup_msg);

    request_body = g_bytes_new(json_str, strlen(json_str));
    soup_message_set_request_body_from_bytes(
        soup_msg, "application/json", request_body);

    /* Fire-and-forget: send async with a minimal callback */
    soup_session_send_async(
        self->soup, soup_msg,
        G_PRIORITY_DEFAULT,
        NULL,
        on_typing_response,
        NULL);
}

/* ========================================================================= */
/* LcChannel interface: send_reaction / get_capabilities (Since 0.32.0)      */
/* ========================================================================= */

typedef struct {
    GWeakRef self;
    gchar   *map_key;  /* own_reactions key, for a reaction put on */
} ReactionSendData;

static void
reaction_send_data_free(ReactionSendData *d)
{
    g_weak_ref_clear(&d->self);
    g_free(d->map_key);
    g_free(d);
}

/* A reaction's or a redaction's reply: keep a new reaction's event id. */
static void
on_reaction_response(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    ReactionSendData *d = user_data;
    g_autoptr(LcMatrixChannel) self = g_weak_ref_get(&d->self);
    g_autoptr(GBytes) reply = NULL;
    GError *error = NULL;

    reply = lc_http_send_and_read_finish(SOUP_SESSION(source), res, &error);
    if (error != NULL) {
        g_warning("matrix-channel: reaction failed to send: %s", error->message);
        g_error_free(error);
    } else if (self != NULL && d->map_key != NULL) {
        g_autofree gchar *event_id = event_id_of_reply(reply);

        if (event_id != NULL) {
            reaction_map_bound(self->own_reactions);
            g_hash_table_replace(self->own_reactions, g_strdup(d->map_key),
                                 g_steal_pointer(&event_id));
        }
    }
    reaction_send_data_free(d);
}

/* PUT a JSON body to URL, with on_reaction_response() as the callback. */
static void
reaction_put(
    LcMatrixChannel *self,
    const gchar     *url,
    const gchar     *json,
    gchar           *map_key   /* (transfer full) (nullable) */
){
    g_autoptr(SoupMessage) soup_msg = NULL;
    g_autoptr(GBytes) request_body = NULL;
    ReactionSendData *d;

    soup_msg = lc_http_message_new("PUT", url, LC_HTTP_CARRIES_CREDENTIALS);
    if (soup_msg == NULL) {
        g_warning("matrix-channel: bad reaction URL %s", url);
        g_free(map_key);
        return;
    }
    add_auth_headers(self, soup_msg);
    request_body = g_bytes_new(json, strlen(json));
    soup_message_set_request_body_from_bytes(soup_msg, "application/json",
                                             request_body);

    d = g_new0(ReactionSendData, 1);
    g_weak_ref_init(&d->self, self);
    d->map_key = map_key;
    soup_session_send_and_read_async(self->soup, soup_msg, G_PRIORITY_DEFAULT,
                                     NULL, on_reaction_response, d);
}

/*
 * lc_matrix_channel_send_reaction:
 *
 * Putting a reaction on sends an m.reaction event whose m.relates_to is
 * an m.annotation of MESSAGE_ID with KEY.  Taking it back redacts that
 * event, which this channel remembers from the send's reply; a reaction
 * it never put on (or has forgotten) is not there to take back, so that
 * is logged and nothing is sent.  Bridged rooms (mautrix Discord,
 * Signal) carry m.reaction both ways, so nothing more is needed there.
 */
static void
lc_matrix_channel_send_reaction(
    LcChannel   *channel,
    const gchar *room_id,
    const gchar *message_id,
    const gchar *key,
    gboolean     add
){
    LcMatrixChannel *self = LC_MATRIX_CHANNEL(channel);
    g_autofree gchar *encoded_room = NULL;
    g_autofree gchar *txn_id = NULL;
    g_autofree gchar *url = NULL;
    g_autofree gchar *map_key = NULL;
    g_autofree gchar *json = NULL;

    if (self->soup == NULL || self->state != LC_CHANNEL_STATE_CONNECTED ||
        room_id == NULL || message_id == NULL || key == NULL)
    {
        g_debug("matrix-channel: reaction not sent (not connected or no target)");
        return;
    }

    encoded_room = g_uri_escape_string(room_id, NULL, FALSE);
    txn_id = g_uuid_string_random();
    map_key = own_reaction_key(room_id, message_id, key);

    if (add) {
        g_autoptr(JsonBuilder) b = json_builder_new();
        g_autoptr(JsonGenerator) gen = json_generator_new();
        g_autoptr(JsonNode) root = NULL;

        /* Already on: Matrix would show it once anyway. */
        if (g_hash_table_contains(self->own_reactions, map_key))
            return;

        json_builder_begin_object(b);
        json_builder_set_member_name(b, "m.relates_to");
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "rel_type");
        json_builder_add_string_value(b, "m.annotation");
        json_builder_set_member_name(b, "event_id");
        json_builder_add_string_value(b, message_id);
        json_builder_set_member_name(b, "key");
        json_builder_add_string_value(b, key);
        json_builder_end_object(b);
        json_builder_end_object(b);
        root = json_builder_get_root(b);
        json_generator_set_root(gen, root);
        json = json_generator_to_data(gen, NULL);

        url = g_strdup_printf("%s/_matrix/client/v3/rooms/%s/send/m.reaction/%s",
                              self->homeserver, encoded_room, txn_id);
        reaction_put(self, url, json, g_steal_pointer(&map_key));
        return;
    }

    /* Removal: redact the reaction event we sent. */
    {
        const gchar *reaction_event = g_hash_table_lookup(self->own_reactions,
                                                          map_key);
        g_autofree gchar *encoded_event = NULL;

        if (reaction_event == NULL) {
            g_debug("matrix-channel: no reaction %s of ours on %s to remove",
                    key, message_id);
            return;
        }
        encoded_event = g_uri_escape_string(reaction_event, NULL, FALSE);
        url = g_strdup_printf("%s/_matrix/client/v3/rooms/%s/redact/%s/%s",
                              self->homeserver, encoded_room, encoded_event,
                              txn_id);
        reaction_put(self, url, "{}", NULL);
        g_hash_table_remove(self->own_reactions, map_key);
    }
}

static LcChannelCapability
lc_matrix_channel_get_capabilities(LcChannel *channel)
{
    (void)channel;
    return LC_CHANNEL_CAPABILITY_REACTIONS;
}

/* ========================================================================= */
/* LcChannel interface: get_id / get_display_name / is_connected             */
/* ========================================================================= */

static const gchar *
lc_matrix_channel_get_id(LcChannel *channel)
{
    (void)channel;
    return "matrix";
}

static const gchar *
lc_matrix_channel_get_display_name(LcChannel *channel)
{
    (void)channel;
    return "Matrix";
}

static gboolean
lc_matrix_channel_is_connected(LcChannel *channel)
{
    LcMatrixChannel *self = LC_MATRIX_CHANNEL(channel);

    return self->state == LC_CHANNEL_STATE_CONNECTED;
}

/* ========================================================================= */
/* Interface init                                                            */
/* ========================================================================= */

static void
lc_matrix_channel_iface_init(LcChannelInterface *iface)
{
    iface->get_id              = lc_matrix_channel_get_id;
    iface->get_display_name    = lc_matrix_channel_get_display_name;
    iface->is_connected        = lc_matrix_channel_is_connected;
    iface->connect_async       = lc_matrix_channel_connect_async;
    iface->connect_finish      = lc_matrix_channel_connect_finish;
    iface->disconnect_async    = lc_matrix_channel_disconnect_async;
    iface->disconnect_finish   = lc_matrix_channel_disconnect_finish;
    iface->send_message_async  = lc_matrix_channel_send_message_async;
    iface->send_message_finish = lc_matrix_channel_send_message_finish;
    iface->set_typing          = lc_matrix_channel_set_typing_impl;
    iface->send_reaction       = lc_matrix_channel_send_reaction;
    iface->get_capabilities    = lc_matrix_channel_get_capabilities;
}

/* ========================================================================= */
/* GObject lifecycle                                                         */
/* ========================================================================= */

static gboolean
dispose_release_guard(gpointer user_data)
{
    LcMatrixChannel *self = LC_MATRIX_CHANNEL(user_data);

    self->dispose_idle_id = 0;
    g_object_unref(self);
    return G_SOURCE_REMOVE;
}

static void
lc_matrix_channel_dispose(GObject *object)
{
    LcMatrixChannel *self = LC_MATRIX_CHANNEL(object);

    /*
     * Before cancel.  A soup callback that runs inside
     * g_cancellable_cancel can weak-get; that unref must not finalize
     * while this dispose is still on the stack.  The idle drops the
     * guard ref, dispose runs again, and the flag blocks a second idle.
     */
    if (!self->dispose_guard) {
        self->dispose_guard = TRUE;
        g_object_ref(self);
        self->dispose_idle_id = lc_idle_add(dispose_release_guard, self);
    }

    self->connect_gen++;
    self->sync_gen++;

    /* Cancel any pending sync */
    if (self->sync_cancellable != NULL) {
        g_cancellable_cancel(self->sync_cancellable);
        g_clear_object(&self->sync_cancellable);
    }

    /* Remove reconnect timer */
    if (self->reconnect_timer_id != 0) {
        lc_source_remove(self->reconnect_timer_id);
        self->reconnect_timer_id = 0;
    }

    /* Remove sync watchdog */
    clear_sync_watchdog(self);

    g_clear_object(&self->soup);

    fail_pending_text(self, "channel shutting down");

    /*
     * Nothing waiting for a reply context is delivered once the
     * channel goes away: the fetches are cancelled and every queued
     * message is dropped.  A fetch still in flight frees its item
     * when its (cancelled) callback runs, without touching @self.
     */
    inbound_drop_all(self);
    if (self->inbound_cancellable != NULL) {
        g_cancellable_cancel(self->inbound_cancellable);
        g_clear_object(&self->inbound_cancellable);
    }

    G_OBJECT_CLASS(lc_matrix_channel_parent_class)->dispose(object);
}

static void
lc_matrix_channel_finalize(GObject *object)
{
    LcMatrixChannel *self = LC_MATRIX_CHANNEL(object);

    g_free(self->homeserver);
    g_free(self->user_id);
    g_free(self->access_token);
    g_free(self->access_token_file);
    g_free(self->sync_token_file);
    g_free(self->since_token);
    g_strfreev(self->rooms);
    g_strfreev(self->allowed_without_mention);
    g_strfreev(self->bot_users);
    g_hash_table_unref(self->bot_runs);
    g_hash_table_unref(self->display_name_cache);
    g_hash_table_unref(self->members_fetched);
    g_clear_pointer(&self->attachments_config, lc_attachments_config_free);
    g_clear_pointer(&self->pending_text, g_queue_free);
    g_clear_pointer(&self->own_messages, g_hash_table_unref);
    g_clear_pointer(&self->own_reactions, g_hash_table_unref);
    g_clear_pointer(&self->seen_reactions, g_hash_table_unref);
    g_clear_pointer(&self->inbound_rooms, g_hash_table_unref);
    g_clear_pointer(&self->inbound_batches, g_queue_free);
    g_clear_pointer(&self->delivered_events, g_hash_table_unref);
    g_free(self->delivered_token);
    g_clear_pointer(&self->token_writer, token_writer_unref);

    G_OBJECT_CLASS(lc_matrix_channel_parent_class)->finalize(object);
}

static void
lc_matrix_channel_class_init(LcMatrixChannelClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose  = lc_matrix_channel_dispose;
    object_class->finalize = lc_matrix_channel_finalize;
}

static void
lc_matrix_channel_init(LcMatrixChannel *self)
{
    self->homeserver          = NULL;
    self->user_id             = NULL;
    self->access_token        = NULL;
    self->access_token_file   = NULL;
    self->sync_token_file     = NULL;
    self->require_mention     = FALSE;
    self->rooms               = NULL;
    self->allowed_without_mention = NULL;
    self->bot_users           = NULL;
    self->max_bot_replies     = DEFAULT_MAX_BOT_REPLIES;
    self->bot_runs            = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, NULL);
    self->soup                = NULL;
    self->since_token         = NULL;
    self->state               = LC_CHANNEL_STATE_DISCONNECTED;
    self->reconnect_timer_id  = 0;
    self->reconnect_delay_ms  = INITIAL_RECONNECT_DELAY_MS;
    self->display_name_cache  = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free,
        (GDestroyNotify)g_hash_table_unref);
    self->members_fetched     = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, NULL);
    self->own_messages        = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, g_free);
    self->own_reactions       = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, g_free);
    self->seen_reactions      = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free,
        (GDestroyNotify)lc_inbound_reaction_free);
    self->sync_cancellable    = NULL;
    self->sync_watchdog_id    = 0;
    self->attachments_config  = NULL;
    self->http_timeout_s      = 60;
    self->upload_deadline_s   = 120;
    self->pending_text        = g_queue_new();
    self->inbound_rooms       = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, NULL);
    self->inbound_batches     = g_queue_new();
    self->inbound_batch       = NULL;
    self->inbound_cancellable = g_cancellable_new();
    self->inbound_epoch       = 0;
    self->delivered_token     = NULL;
    self->delivered_events    = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, NULL);
    self->token_writer        = NULL;
    self->sync_gen            = 0;
    self->connect_gen         = 0;
    self->dispose_guard       = FALSE;
    self->dispose_idle_id     = 0;
}

/* ========================================================================= */
/* Public API                                                                */
/* ========================================================================= */

/*
 * lc_matrix_channel_new:
 * @homeserver: the Matrix homeserver URL
 * @user_id: the fully qualified Matrix user ID
 * @access_token: the access token for authentication
 * @require_mention: whether to ignore messages that don't mention the bot
 *
 * Creates a new #LcMatrixChannel. The channel uses libsoup to
 * communicate with the Matrix client-server API via long-poll /sync.
 *
 * Returns: (transfer full): a new #LcMatrixChannel
 */
LcMatrixChannel *
lc_matrix_channel_new(
    const gchar *homeserver,
    const gchar *user_id,
    const gchar *access_token,
    gboolean     require_mention
){
    LcMatrixChannel *self;

    g_return_val_if_fail(homeserver != NULL, NULL);
    g_return_val_if_fail(user_id != NULL, NULL);

    self = (LcMatrixChannel *)g_object_new(LC_TYPE_MATRIX_CHANNEL, NULL);
    self->homeserver           = g_strdup(homeserver);
    self->user_id              = g_strdup(user_id);
    self->access_token         = g_strdup(access_token);
    self->require_mention      = require_mention;
    self->reply_context_limit  = 500;

    return self;
}

/*
 * lc_matrix_channel_set_rooms:
 * @self: an #LcMatrixChannel
 * @rooms: (array zero-terminated=1): a %NULL-terminated array of room IDs
 *
 * Sets the list of Matrix rooms this channel should monitor. Only
 * messages from these rooms will be processed. If no rooms are set,
 * all joined rooms are monitored.
 */
void
lc_matrix_channel_set_rooms(
    LcMatrixChannel    *self,
    const gchar *const *rooms
){
    g_return_if_fail(LC_IS_MATRIX_CHANNEL(self));

    g_strfreev(self->rooms);
    self->rooms = g_strdupv((gchar **)rooms);
}

/*
 * lc_matrix_channel_set_allowed_without_mention:
 * @self: an #LcMatrixChannel
 * @rooms: (array zero-terminated=1): a %NULL-terminated array of room IDs
 *
 * Sets a list of room IDs that bypass the require_mention filter.
 * Messages from these rooms are always processed regardless of
 * whether they mention the bot. Useful for DM rooms where every
 * message is implicitly directed at the bot.
 */
void
lc_matrix_channel_set_allowed_without_mention(
    LcMatrixChannel    *self,
    const gchar *const *rooms
){
    g_return_if_fail(LC_IS_MATRIX_CHANNEL(self));

    g_strfreev(self->allowed_without_mention);
    self->allowed_without_mention = g_strdupv((gchar **)rooms);
}

void
lc_matrix_channel_set_bot_users(
    LcMatrixChannel    *self,
    const gchar *const *user_ids
){
    g_return_if_fail(LC_IS_MATRIX_CHANNEL(self));

    g_strfreev(self->bot_users);
    self->bot_users = g_strdupv((gchar **)user_ids);
}

void
lc_matrix_channel_set_max_bot_replies(
    LcMatrixChannel *self,
    guint            max_bot_replies
){
    g_return_if_fail(LC_IS_MATRIX_CHANNEL(self));

    self->max_bot_replies = max_bot_replies;
}

void
lc_matrix_channel_process_timeline(
    LcMatrixChannel *self,
    const gchar     *room_id,
    JsonArray       *events
){
    g_return_if_fail(LC_IS_MATRIX_CHANNEL(self));
    g_return_if_fail(room_id != NULL);
    g_return_if_fail(events != NULL);

    process_timeline_events(self, room_id, events, NULL);
}

void
lc_matrix_channel_set_require_mention(
    LcMatrixChannel *self,
    gboolean         require_mention
){
    g_return_if_fail(LC_IS_MATRIX_CHANNEL(self));

    self->require_mention = require_mention;
}

/*
 * lc_matrix_channel_set_access_token_file:
 * @self: an #LcMatrixChannel
 * @path: filesystem path to a JSON file containing the access token
 *
 * Sets a file path from which the access token is read at connect
 * time. The file must contain a JSON object with an "accessToken" key.
 */
void
lc_matrix_channel_set_access_token_file(
    LcMatrixChannel *self,
    const gchar     *path
){
    g_return_if_fail(LC_IS_MATRIX_CHANNEL(self));

    g_free(self->access_token_file);
    self->access_token_file = g_strdup(path);
}

/*
 * lc_matrix_channel_set_sync_token_file:
 * @self: an #LcMatrixChannel
 * @path: filesystem path where the sync pagination token is persisted
 *
 * Sets the file path used to persist the Matrix /sync pagination
 * token across restarts. When set, the token is saved after each
 * successful sync and restored on the next connect, preventing
 * replay of already-processed messages.
 */
void
lc_matrix_channel_set_sync_token_file(
    LcMatrixChannel *self,
    const gchar     *path
)
{
    g_return_if_fail(LC_IS_MATRIX_CHANNEL(self));

    g_free(self->sync_token_file);
    self->sync_token_file = g_strdup(path);
}

/*
 * lc_matrix_channel_set_attachments_config:
 * @self: an #LcMatrixChannel
 * @config: (nullable): the attachments configuration, or %NULL to disable
 *
 * Installs (a deep copy of) the attachments configuration.  When set
 * and enabled, media events (m.image/m.file/m.audio/m.video/m.sticker)
 * are downloaded to the configured tmpdir and attached to the inbound
 * message with a local file_path so CLI-based AI providers can open
 * the files with their built-in Read tool.
 *
 * Pass %NULL to disable downloading.  The channel takes a deep copy of
 * @config; the caller retains ownership of the original.
 */
void
lc_matrix_channel_set_attachments_config(
    LcMatrixChannel           *self,
    const LcAttachmentsConfig *config
){
    g_return_if_fail(LC_IS_MATRIX_CHANNEL(self));

    g_clear_pointer(&self->attachments_config, lc_attachments_config_free);
    if (config != NULL)
        self->attachments_config = lc_attachments_config_copy(config);
}

/*
 * lc_matrix_channel_set_reply_context_limit:
 * @self: an #LcMatrixChannel
 * @limit: maximum number of characters to include from the original
 *   message body when constructing reply context. Use 0 for unlimited.
 *
 * Sets the truncation limit for reply context bodies. When a message
 * is a reply, the original message body is included as context for the
 * AI. This limit prevents excessively long original messages from
 * dominating the prompt.
 */
void
lc_matrix_channel_set_reply_context_limit(
    LcMatrixChannel *self,
    gsize            limit
){
    g_return_if_fail(LC_IS_MATRIX_CHANNEL(self));

    self->reply_context_limit = limit;
}

/*
 * lc_matrix_channel_set_http_timeout:
 * @self: an #LcMatrixChannel
 * @timeout_seconds: io-inactivity timeout in seconds (0 disables)
 *
 * Sets the io-inactivity timeout applied to every Matrix HTTP request
 * (sync, message send, reply-context fetch, media download).  Guards
 * the synchronous receive-path sends against a network flip freezing
 * the main loop forever.  Must exceed the 30 s /sync long-poll hold;
 * values below it would abort every idle sync.  Takes effect on the
 * next (re)connect.  Default: 60.
 *
 * Since: 0.23.3
 */
void
lc_matrix_channel_set_http_timeout(
    LcMatrixChannel *self,
    guint            timeout_seconds
){
    g_return_if_fail(LC_IS_MATRIX_CHANNEL(self));

    self->http_timeout_s = timeout_seconds;
}

/*
 * lc_matrix_channel_set_upload_deadline:
 * @self: an #LcMatrixChannel
 * @deadline_seconds: wall-clock bound on one upload, 0 to disable
 *
 * See the header for why this is separate from the io-inactivity
 * timeout.
 */
void
lc_matrix_channel_set_upload_deadline(
    LcMatrixChannel *self,
    guint            deadline_seconds
){
    g_return_if_fail(LC_IS_MATRIX_CHANNEL(self));

    self->upload_deadline_s = deadline_seconds;
}

/*
 * lc_matrix_channel_get_homeserver:
 * @self: an #LcMatrixChannel
 *
 * Retrieves the Matrix homeserver URL.
 *
 * Returns: (transfer none): the homeserver URL
 */
const gchar *
lc_matrix_channel_get_homeserver(LcMatrixChannel *self)
{
    g_return_val_if_fail(LC_IS_MATRIX_CHANNEL(self), NULL);
    return self->homeserver;
}

/*
 * lc_matrix_channel_get_user_id:
 * @self: an #LcMatrixChannel
 *
 * Retrieves the Matrix user ID.
 *
 * Returns: (transfer none): the fully qualified Matrix user ID
 */
const gchar *
lc_matrix_channel_get_user_id(LcMatrixChannel *self)
{
    g_return_val_if_fail(LC_IS_MATRIX_CHANNEL(self), NULL);
    return self->user_id;
}

/*
 * user_mentioned_in:
 *
 * %TRUE when @lower_body names this user by display name, localpart,
 * or full MXID. One user is reported once even when several forms hit.
 */
static gboolean
user_mentioned_in(
    const gchar *lower_body,
    const gchar *user_id,
    const gchar *display_name
){
    g_autofree gchar *localpart = NULL;

    if (display_name != NULL && display_name[0] != '\0' &&
        mention_token_in_body(lower_body, display_name, TRUE))
        return TRUE;

    localpart = mxid_localpart(user_id);
    if (localpart != NULL &&
        mention_token_in_body(lower_body, localpart, FALSE))
        return TRUE;

    if (user_id != NULL &&
        mention_token_in_body(lower_body, user_id, TRUE))
        return TRUE;

    return FALSE;
}

/*
 * lc_matrix_channel_resolve_mentions_in_room:
 * @self: an #LcMatrixChannel
 * @room_id: (nullable): the room whose member names to scan
 * @body: the message body to scan
 *
 * Resolves @display-name, @localpart and full-MXID mentions against
 * @room_id only. A %NULL or empty @room_id returns an empty array:
 * names are not unique across rooms, so there is nothing to scan.
 *
 * Returns: (transfer full) (element-type utf8): matched user ids.
 *   May be empty but never %NULL when @self and @body are valid.
 */
GPtrArray *
lc_matrix_channel_resolve_mentions_in_room(
    LcMatrixChannel *self,
    const gchar     *room_id,
    const gchar     *body
){
    GPtrArray *result;
    GHashTable *names;
    GHashTableIter iter;
    gpointer key;
    gpointer value;
    g_autofree gchar *lower_body = NULL;

    g_return_val_if_fail(LC_IS_MATRIX_CHANNEL(self), NULL);
    g_return_val_if_fail(body != NULL, NULL);

    result = g_ptr_array_new_with_free_func(g_free);

    if (room_id == NULL || room_id[0] == '\0')
        return result;

    names = room_display_names(self, room_id, FALSE);
    if (names == NULL)
        return result;

    lower_body = g_utf8_strdown(body, -1);
    g_hash_table_iter_init(&iter, names);

    while (g_hash_table_iter_next(&iter, &key, &value)) {
        const gchar *user_id = (const gchar *)key;
        const gchar *display_name = (const gchar *)value;

        if (user_mentioned_in(lower_body, user_id, display_name))
            g_ptr_array_add(result, g_strdup(user_id));
    }

    return result;
}

/*
 * lc_matrix_channel_resolve_mentions:
 * @self: an #LcMatrixChannel
 * @body: the message body to scan for @name mentions
 *
 * Room-blind entry point kept for existing callers. Display names are
 * per room, so this returns an empty array. Use
 * lc_matrix_channel_resolve_mentions_in_room() with the reply's room.
 *
 * Returns: (transfer full) (element-type utf8): a #GPtrArray of
 *   matched Matrix user ID strings. May be empty but never %NULL.
 */
GPtrArray *
lc_matrix_channel_resolve_mentions(
    LcMatrixChannel *self,
    const gchar     *body
){
    g_return_val_if_fail(LC_IS_MATRIX_CHANNEL(self), NULL);
    g_return_val_if_fail(body != NULL, NULL);

    return lc_matrix_channel_resolve_mentions_in_room(self, NULL, body);
}

/* ========================================================================= */
/* Test seam (lc-matrix-channel-private.h)                                   */
/* ========================================================================= */

guint
lc_matrix_channel_test_get_token_writes(LcMatrixChannel *self)
{
    g_return_val_if_fail(LC_IS_MATRIX_CHANNEL(self), 0);

    return self->token_writer != NULL ? self->token_writer->writes : 0;
}

gboolean
lc_matrix_channel_test_token_write_in_flight(LcMatrixChannel *self)
{
    g_return_val_if_fail(LC_IS_MATRIX_CHANNEL(self), FALSE);

    return self->token_writer != NULL && self->token_writer->in_flight;
}

void
lc_matrix_channel_test_set_token_write_delay(guint delay_ms)
{
    token_write_delay_ms = delay_ms;
}

void
lc_matrix_channel_test_set_credential_read_delay(guint delay_ms)
{
    g_atomic_int_set(&credential_read_delay_ms, (gint)delay_ms);
}

void
lc_matrix_channel_test_set_text_retry(guint ms)
{
    text_retry_ms = ms > 0 ? ms : TEXT_RETRY_MS;
}

gint
lc_matrix_channel_test_sync_response_hits(void)
{
    return g_atomic_int_get(&sync_response_hits);
}

/* ========================================================================= */
/* LcMatrixBackend (VENTURE #472)                                            */
/*                                                                           */
/* LcApp used to build this channel itself and call its setters by name.     */
/* It now asks lc_matrix_backend_create(), which comes here unless the        */
/* configuration wants the matrix-glib channel, and reloads through          */
/* lc_matrix_backend_apply_config().  The code below is what lc-app.c did,   */
/* moved, not changed.                                                       */
/* ========================================================================= */

static const gchar *
backend_get_user_id(LcMatrixBackend *backend)
{
    return lc_matrix_channel_get_user_id(LC_MATRIX_CHANNEL(backend));
}

static GPtrArray *
backend_resolve_mentions_in_room(
    LcMatrixBackend *backend,
    const gchar     *room_id,
    const gchar     *body
){
    return lc_matrix_channel_resolve_mentions_in_room(
        LC_MATRIX_CHANNEL(backend), room_id, body);
}

/*
 * backend_apply_config:
 *
 * The keys that are safe to change on a live channel.  The connection
 * itself (homeserver, user_id, access_token) needs a restart.
 */
static void
backend_apply_config(
    LcMatrixBackend *backend,
    LcConfig        *config
){
    LcMatrixChannel *self = LC_MATRIX_CHANNEL(backend);
    g_auto(GStrv) room_ids = NULL;
    gint limit;

    lc_matrix_channel_set_require_mention(
        self, lc_config_get_channel_boolean(config, "matrix",
                                            "require_mention", TRUE));

    /* No room filter means every joined room. */
    room_ids = lc_matrix_backend_config_room_ids(config);
    lc_matrix_channel_set_rooms(self, (const gchar *const *)room_ids);

    lc_matrix_channel_set_allowed_without_mention(
        self, (const gchar *const *)lc_config_get_channel_string_list(
                  config, "matrix", "allowed_without_mention"));

    /* Other bots, and how many of their messages in a row get an answer. */
    lc_matrix_channel_set_bot_users(
        self, (const gchar *const *)lc_config_get_channel_string_list(
                  config, "matrix", "bot_users"));
    lc_matrix_channel_set_max_bot_replies(
        self, (guint)MAX(lc_config_get_channel_int(
                  config, "matrix", "max_bot_replies", 3), 0));

    limit = lc_config_get_channel_int(config, "matrix",
                                      "reply_context_limit", 500);
    if (limit >= 0)
        lc_matrix_channel_set_reply_context_limit(self, (gsize)limit);
}

static void
lc_matrix_channel_backend_init(LcMatrixBackendInterface *iface)
{
    iface->get_user_id              = backend_get_user_id;
    iface->resolve_mentions_in_room = backend_resolve_mentions_in_room;
    iface->apply_config             = backend_apply_config;
}

LcChannel *
lc_matrix_channel_new_from_config(
    LcConfig     *config,
    const gchar  *config_path,
    GError      **error
){
    LcMatrixChannel *matrix;
    const gchar *homeserver;
    const gchar *user_id;
    const gchar *token_file;
    gint http_timeout_s;
    gint upload_deadline_s;

    g_return_val_if_fail(config != NULL, NULL);
    g_return_val_if_fail(error == NULL || *error == NULL, NULL);

    homeserver = lc_config_get_channel_string(config, "matrix", "homeserver");
    user_id    = lc_config_get_channel_string(config, "matrix", "user_id");
    if (homeserver == NULL || user_id == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "channels.matrix needs homeserver and user_id");
        return NULL;
    }

    matrix = lc_matrix_channel_new(
        homeserver, user_id,
        lc_config_get_channel_string(config, "matrix", "access_token"),
        lc_config_get_channel_boolean(config, "matrix",
                                      "require_mention", TRUE));

    /*
     * channels.matrix.http_timeout_seconds: io-inactivity bound on every
     * Matrix HTTP request.  Absent key keeps the channel default (60 s).
     */
    http_timeout_s = lc_config_get_matrix_http_timeout_seconds(config);
    if (http_timeout_s >= 0)
        lc_matrix_channel_set_http_timeout(matrix, (guint)http_timeout_s);

    /*
     * channels.matrix.upload_deadline_seconds: wall-clock bound on one
     * outbound media upload.  Absent key keeps the default (120 s).
     */
    upload_deadline_s = lc_config_get_matrix_upload_deadline_seconds(config);
    if (upload_deadline_s >= 0)
        lc_matrix_channel_set_upload_deadline(matrix,
                                              (guint)upload_deadline_s);

    /* Inbound media download; NULL leaves it disabled. */
    lc_matrix_channel_set_attachments_config(
        matrix, lc_config_get_attachments_config(config));

    /* optional: access token from file (~ expanded; read at connect) */
    token_file = lc_config_get_channel_string(config, "matrix",
                                              "access_token_file");
    if (token_file != NULL) {
        g_autofree gchar *expanded = lc_matrix_backend_expand_home(token_file);

        lc_matrix_channel_set_access_token_file(matrix, expanded);
    }

    /* The sync token is kept next to the configuration file. */
    if (config_path != NULL) {
        g_autofree gchar *cfg_dir = g_path_get_dirname(config_path);
        g_autofree gchar *token_path =
            g_build_filename(cfg_dir, "matrix-sync-token", NULL);

        lc_matrix_channel_set_sync_token_file(matrix, token_path);
    }

    /* Everything that may also change at a reload. */
    backend_apply_config(LC_MATRIX_BACKEND(matrix), config);

    return LC_CHANNEL(matrix);
}
