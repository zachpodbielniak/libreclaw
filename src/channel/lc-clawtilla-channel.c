/*
 * lc-clawtilla-channel.c - Channel that dials out to a clawtilla daemon
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "util/lc-guarded-file.h"
#include "util/lc-source.h"
#include "channel/lc-clawtilla-channel.h"
#include "channel/lc-clawtilla-channel-private.h"
#include "bridge/lc-bridge-proto.h"

#include <gio/gunixsocketaddress.h>
#include <json-glib/json-glib.h>
#include <string.h>

/*
 * Framing is one JSON object per line.
 *
 * The bridge's own transport is a WebSocket, which brings its own framing.
 * Over a unix socket there is nothing to bring it, and NDJSON is the same
 * thing every other tool on this socket already speaks -- gowl's MCP
 * endpoint included.  A length prefix would be marginally cheaper and would
 * make the stream unreadable with `cat`, which is a bad trade for a socket
 * people debug by hand.
 */
#define MAX_FRAME_BYTES (8 * 1024 * 1024)
#define READ_CHUNK_BYTES (64 * 1024)
#define RECONNECT_BACKOFF_CAP_SECONDS 300

/*
 * How long a disconnect waits for its control.bye to reach the socket when
 * frames are still queued ahead of it.  A daemon that has stopped reading
 * would otherwise hold the disconnect -- and the shutdown behind it --
 * forever; this is what the blocking write used to do.
 */
#define DISCONNECT_FLUSH_MS 2000

/*
 * How long one connect to the daemon's socket may take before it is given
 * up and retried on the usual backoff (VENTURE #340).
 */
#define DEFAULT_CONNECT_TIMEOUT_MS 10000

/*
 * How many bytes may wait in one connection's frame queue before the
 * connection is given up (VENTURE #341): a daemon that stops reading
 * without closing must cost bounded memory, not memory without end.
 */
#define DEFAULT_MAX_QUEUED_BYTES (64 * 1024 * 1024)

typedef struct _FrameQueue FrameQueue;

/*
 * One connect to the daemon in flight (VENTURE #340).
 *
 * The connect runs with g_socket_client_connect_async(), never on the
 * calling thread, and finishes in on_connected().  At most one is in
 * flight per channel (self->connecting); a reconnect or a second
 * connect_async never starts another beside it.
 *
 * Ownership: the attempt belongs to the async connect, and on_connected()
 * frees it, whatever the outcome.  self->connecting is a borrowed pointer
 * to it while it is the channel's current attempt.  Abandoning it --
 * drop_connection(), so a disconnect or dispose -- cancels it and clears
 * attempt->channel, and from then on on_connected() touches nothing of the
 * channel: it closes whatever connection arrived anyway and answers the
 * caller's task (if any) with G_IO_ERROR_CANCELLED.
 *
 * The deadline is a timer of the channel's own, and it is the only bound
 * on the connect.  g_socket_client_set_timeout() is deliberately not
 * used: GSocketClient hands its timeout on to the GSocket of the
 * connection it returns, so the connect's bound became a permanent I/O
 * timeout on a link that is idle by design between frames -- every quiet
 * spell longer than it failed the pending read with
 * G_IO_ERROR_TIMED_OUT, the channel took that for a dead daemon and
 * reconnected, and a frame sent meanwhile was lost (VENTURE #429).  It
 * would not have bounded the address enumeration before the connect
 * either.  When the timer fires it cancels the attempt and marks it
 * timed out, and on_connected() reports G_IO_ERROR_TIMED_OUT and goes on
 * to the backoff exactly as for a refused connect.
 */
typedef struct {
    LcClawtillaChannel *channel;     /* (unowned) (nullable): NULL once abandoned */
    GCancellable       *cancellable; /* owned; cancelled on abandon and deadline */
    GTask              *task;        /* (nullable) owned; connect_async's caller */
    guint               timeout_id;  /* the deadline (lc_source token), or 0 */
    gboolean            timed_out;   /* the deadline, not an abandon, cancelled it */
} ConnectAttempt;

struct _LcClawtillaChannel {
    GObject parent_instance;

    gchar *socket_path;
    gchar *agent_id;
    gchar *agent_name;
    gchar *token;
    gchar *token_file;          /* (nullable) read before each connect */
    gboolean token_file_warned; /* a failed read was reported; reset on success */

    GSocketConnection *connection;
    GInputStream      *input;            /* the connection's, ref'd */
    GByteArray        *inbuf;            /* bytes of the line being read */
    guint8            *chunk;            /* READ_CHUNK_BYTES, the read's target */
    gboolean           discarding;       /* dropping an oversized line */
    guint              read_generation;  /* bumped when a connection ends */
    FrameQueue        *queue;            /* outbound frames; see below */
    GCancellable      *conn_cancellable; /* this connection's read and writes */

    ConnectAttempt     *connecting;      /* (nullable) the connect in flight */
    guint               connect_timeout_ms;
    GSocketConnectable *connectable;     /* (nullable) test seam; else socket_path */

    gsize max_queued_bytes;    /* each new queue's cap (VENTURE #341) */

    guint bye_timeout_id;      /* disconnect's flush deadline (lc_source token) */

    gboolean connected;
    gboolean shutting_down;

    JsonObject *failover;      /* last agent.failover payload, for reconnects */
    GHashTable *channel_turns; /* turn id -> its chat.turn payload, likewise */

    guint reconnect_backoff;   /* base, seconds; 0 disables reconnection */
    guint reconnect_attempts;
    guint reconnect_source_id;

    /* What answers chat.session_drop (Since 0.30.18) */
    LcClawtillaSessionDropFunc session_drop_func;
    gpointer                   session_drop_data;
    GDestroyNotify             session_drop_notify;

    /* What answers chat.session_fork (Since 0.31.0) */
    LcClawtillaTurnCancelFunc  turn_cancel_func;
    gpointer                   turn_cancel_data;
    GDestroyNotify             turn_cancel_notify;
    LcClawtillaSessionForkFunc session_fork_func;
    gpointer                   session_fork_data;
    GDestroyNotify             session_fork_notify;

    /* What answers matrix.verify (Since 0.42.0, VENTURE #595) */
    LcClawtillaVerifyFunc      verify_func;
    gpointer                   verify_data;
    GDestroyNotify             verify_notify;

    /* Open verification flows: id -> last matrix.verification payload,
     * sent again after every hello. */
    GHashTable                *verifications;

    /* What answers matrix.tool (Since 0.44.0, VENTURE #735): the Matrix
     * channel, held weakly -- the channel manager owns it. */
    GWeakRef                   matrix_tools;
    GWeakRef                   call_carrier;
};

static void lc_clawtilla_channel_iface_init(LcChannelInterface *iface);
static void handle_matrix_verify(LcClawtillaChannel  *self,
                                 const LcBridgeFrame *frame);
static void resend_verifications(LcClawtillaChannel *self);
static void handle_matrix_tool(LcClawtillaChannel  *self,
                               const LcBridgeFrame *frame);
static void start_read(LcClawtillaChannel *self);
static void schedule_reconnect(LcClawtillaChannel *self);
static void drop_connection(LcClawtillaChannel *self);
static void on_queue_broken(LcClawtillaChannel *self, FrameQueue *queue,
                            const gchar *what, const GError *error);

G_DEFINE_FINAL_TYPE_WITH_CODE(
    LcClawtillaChannel, lc_clawtilla_channel, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, lc_clawtilla_channel_iface_init))

/* ── The outbound frame queue ────────────────────────────────────── */

/*
 * Every frame this channel sends goes through one FIFO per connection, and
 * the main loop never waits on the socket (VENTURE #285).  This used to be
 * a blocking g_output_stream_write_all() per frame: a daemon that stopped
 * reading filled the socket's send buffer, and the next typing indicator
 * froze libreclaw's whole main loop -- every channel, timer and turn.
 *
 * How a frame travels:
 *
 *   - It is serialised up front, line and "\n" in one GBytes, so a frame
 *     is never split by anything but the socket.
 *   - While nothing is waiting for the socket, it is written at once with
 *     g_pollable_output_stream_write_nonblocking(): as much as the send
 *     buffer takes, never a wait.  A frame the buffer took whole is done.
 *   - When the buffer is full the queue arms ONE writable source and
 *     stops.  Everything sent meanwhile queues behind the head, and the
 *     source resumes from the byte the head stopped at.  At most one
 *     source is armed, so frames reach the socket in the order they were
 *     sent and never interleave.
 *
 * (Not g_output_stream_write_all_async(): that always completes in a
 * later iteration, so a frame queued behind one whose bytes were already
 * out waited for that callback.  The non-blocking first attempt sends a
 * frame immediately whenever the socket has room, exactly as the blocking
 * write did, and is the same non-blocking send GIO's own async write path
 * makes on a socket.)
 *
 * Completion: a frame's GTask (if it has one) completes once the frame's
 * last byte is in the socket, or with the error that stopped it.  Written
 * and failed frames go to the queue's `done` list in queue order and one
 * idle on the queue's context completes them in that order, so every
 * callback fires once, in send order, never from inside the call that
 * sent the frame.
 *
 * Failure: a write error fails the frame being written and every frame
 * behind it with that error, closes the queue, and tells the channel,
 * which marks itself disconnected and reconnects just as a failed read
 * does (on_queue_broken()).
 *
 * Bound (VENTURE #341): `queued_bytes` is what the queue still holds,
 * the unwritten bytes of every pending frame.  A send that leaves it over
 * `max_bytes` breaks the queue exactly as a write error does -- the frame
 * being written, every frame behind it and the new one fail, in order,
 * with G_IO_ERROR_NO_SPACE -- and the channel logs one warning naming the
 * size.  The producer is never made to wait: the cap is checked after the
 * frame is queued and the socket has taken what it will.  So a queue never
 * holds more than its cap once a send has returned, and a daemon that has
 * stopped reading without closing costs at most that much memory.  Closing the queue -- drop_connection(), so
 * a disconnect, a reconnect or dispose -- fails every pending frame with
 * G_IO_ERROR_CANCELLED.  A closed queue never writes again; the next
 * connection gets a new one.
 *
 * Ownership:
 *
 *   - FrameQueue is refcounted.  The channel holds one reference while it
 *     is the connection's queue (self->queue), the armed writable source
 *     holds one, and the done idle holds one, so a queue outlives the
 *     channel that dropped it until its last callback has run.
 *   - queue->channel is a plain back pointer for error reports, never a
 *     reference.  frame_queue_close() clears it, and the channel always
 *     closes its queue before letting go of it (drop_connection(), which
 *     dispose runs), so it never dangles.
 *   - An OutFrame belongs to the queue from frame_queue_push() on: in
 *     `frames` while pending, in `done` once written or failed, and freed
 *     by the done idle right after its task is completed -- on success,
 *     error and cancel alike.  Frames still in `done` when the last
 *     queue reference goes (the context was never iterated again) are
 *     freed with it, their tasks unreturned.
 *   - An OutFrame's task is a reference of its own: the caller keeps and
 *     drops its own.  A GTask holds its source object, so a channel with
 *     sends pending lives until they complete; dispose (or disconnect)
 *     fails them.
 */
typedef struct {
    GBytes *bytes;    /* line + "\n" */
    gsize   offset;   /* bytes of it already in the socket */
    GTask  *task;     /* (nullable) completed when written or failed */
    gchar  *what;     /* (nullable) names it in the warning if it fails */
    GError *error;    /* set once it failed */
    gboolean secret;  /* holds a secret: its bytes are wiped when freed */
} OutFrame;

/* Test seam: told about every buffer wiped for a secret, after the wipe. */
static LcClawtillaWipeHook wipe_hook = NULL;

/* Overwrites @length bytes of @data, then tells the test seam. */
static void
wipe_buffer(const gchar *what,
            gpointer     data,
            gsize        length)
{
    if (length > 0)
        explicit_bzero(data, length);
    if (wipe_hook != NULL)
        wipe_hook(what, data, length);
}

struct _FrameQueue {
    gint                ref_count;
    LcClawtillaChannel *channel;      /* (unowned) (nullable) */
    GOutputStream      *output;       /* owned */
    GCancellable       *cancellable;  /* owned; cancelled on close */
    GMainContext       *context;      /* owned; where its sources run */
    GQueue              frames;       /* OutFrame *, pending, head first */
    GQueue              done;         /* OutFrame *, awaiting completion */
    GSource            *wait_source;  /* owned; the one writable watch */
    GSource            *done_source;  /* owned; the completion idle */
    gsize               queued_bytes; /* unwritten bytes of `frames` */
    gsize               max_bytes;    /* the bound on queued_bytes */
    gboolean            closed;
};

static void
out_frame_free(OutFrame *frame)
{
    /* A frame carrying a secret (a recovery key) leaves no copy in freed
     * memory: the queue held the only reference to its bytes. */
    if (frame->secret && frame->bytes != NULL) {
        gsize length = 0;
        gconstpointer data = g_bytes_get_data(frame->bytes, &length);

        wipe_buffer("frame", (gpointer)data, length);
    }
    g_bytes_unref(frame->bytes);
    g_clear_object(&frame->task);
    g_free(frame->what);
    g_clear_error(&frame->error);
    g_free(frame);
}

static FrameQueue *
frame_queue_ref(FrameQueue *queue)
{
    g_atomic_int_inc(&queue->ref_count);
    return queue;
}

static void
frame_queue_unref(gpointer data)
{
    FrameQueue *queue = data;

    if (!g_atomic_int_dec_and_test(&queue->ref_count))
        return;

    /* Both sources hold a reference, so neither can still be armed. */
    g_assert(queue->wait_source == NULL);
    g_assert(queue->done_source == NULL);

    g_queue_clear_full(&queue->frames, (GDestroyNotify)out_frame_free);
    g_queue_clear_full(&queue->done, (GDestroyNotify)out_frame_free);
    g_clear_object(&queue->output);
    g_clear_object(&queue->cancellable);
    g_main_context_unref(queue->context);
    g_free(queue);
}

static FrameQueue *
frame_queue_new(LcClawtillaChannel *channel,
                GOutputStream      *output,
                GCancellable       *cancellable,
                gsize               max_bytes)
{
    FrameQueue *queue = g_new0(FrameQueue, 1);

    queue->ref_count = 1;
    queue->max_bytes = max_bytes;
    queue->channel = channel;
    queue->output = g_object_ref(output);
    queue->cancellable = g_object_ref(cancellable);
    queue->context = g_main_context_ref_thread_default();
    g_queue_init(&queue->frames);
    g_queue_init(&queue->done);

    return queue;
}

/*
 * The done idle: completes every written or failed frame, oldest first.
 * A frame that has no task and failed for any reason but cancellation is
 * logged under its `what`, when it has one; one with neither is a best
 * effort frame (typing, a step) whose loss nobody needs to hear about.
 */
static gboolean
frame_queue_on_done(gpointer data)
{
    FrameQueue *queue = data;
    OutFrame *frame;

    g_clear_pointer(&queue->done_source, g_source_unref);

    while ((frame = g_queue_pop_head(&queue->done)) != NULL) {
        if (frame->task != NULL) {
            if (frame->error != NULL)
                g_task_return_error(frame->task,
                                    g_steal_pointer(&frame->error));
            else
                g_task_return_boolean(frame->task, TRUE);
        } else if (frame->error != NULL && frame->what != NULL &&
                   !g_error_matches(frame->error, G_IO_ERROR,
                                    G_IO_ERROR_CANCELLED) &&
                   !g_error_matches(frame->error, G_IO_ERROR,
                                    G_IO_ERROR_NO_SPACE)) {
            /* (An overflow was reported once, by the channel, already.) */
            g_warning("clawtilla: %s not sent: %s", frame->what,
                      frame->error->message);
        }

        out_frame_free(frame);
    }

    return G_SOURCE_REMOVE;
}

/* Moves @frame to the done list and makes sure the idle will run. */
static void
frame_queue_finish(FrameQueue *queue, OutFrame *frame, const GError *error)
{
    if (error != NULL)
        frame->error = g_error_copy(error);

    g_queue_push_tail(&queue->done, frame);

    if (queue->done_source == NULL) {
        queue->done_source = g_idle_source_new();
        g_source_set_priority(queue->done_source, G_PRIORITY_DEFAULT);
        g_source_set_callback(queue->done_source, frame_queue_on_done,
                              frame_queue_ref(queue), frame_queue_unref);
        g_source_set_static_name(queue->done_source,
                                 "[libreclaw] clawtilla frames done");
        g_source_attach(queue->done_source, queue->context);
    }
}

/* The bytes of @frame not yet in the socket. */
static gsize
out_frame_remaining(OutFrame *frame)
{
    return g_bytes_get_size(frame->bytes) - frame->offset;
}

/* Fails every pending frame with @error, in queue order. */
static void
frame_queue_fail_pending(FrameQueue *queue, const GError *error)
{
    OutFrame *frame;

    while ((frame = g_queue_pop_head(&queue->frames)) != NULL) {
        queue->queued_bytes -= out_frame_remaining(frame);
        frame_queue_finish(queue, frame, error);
    }

    g_assert(queue->queued_bytes == 0);
}

static void
frame_queue_disarm(FrameQueue *queue)
{
    if (queue->wait_source != NULL) {
        g_source_destroy(queue->wait_source);
        g_clear_pointer(&queue->wait_source, g_source_unref);
    }
}

/*
 * Closes @queue for good: no frame is written after this, and every one
 * still pending fails with G_IO_ERROR_CANCELLED.  Idempotent.
 */
static void
frame_queue_close(FrameQueue *queue)
{
    g_autoptr(GError) error = NULL;

    if (queue->closed)
        return;

    queue->closed = TRUE;
    queue->channel = NULL;
    g_cancellable_cancel(queue->cancellable);
    frame_queue_disarm(queue);

    error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                "the clawtilla connection was closed");
    frame_queue_fail_pending(queue, error);
}

static void frame_queue_pump(FrameQueue *queue);

static gboolean
frame_queue_on_writable(GObject *stream, gpointer data)
{
    FrameQueue *queue = data;

    (void)stream;

    /* The source is done either way; the pump arms a new one if needed. */
    g_clear_pointer(&queue->wait_source, g_source_unref);
    frame_queue_pump(queue);

    return G_SOURCE_REMOVE;
}

/*
 * Writes as much of the queue as the socket takes without waiting.  Stops
 * at the first frame the socket cannot take whole, and arms the one
 * writable source to carry on from there.
 */
static void
frame_queue_pump(FrameQueue *queue)
{
    GPollableOutputStream *pollable = G_POLLABLE_OUTPUT_STREAM(queue->output);
    OutFrame *frame;

    /* on_queue_broken() may drop the channel's reference mid-pump. */
    frame_queue_ref(queue);

    while (!queue->closed && queue->wait_source == NULL &&
           (frame = g_queue_peek_head(&queue->frames)) != NULL)
    {
        g_autoptr(GError) error = NULL;
        const guint8 *data;
        gsize length;
        gssize written;

        data = g_bytes_get_data(frame->bytes, &length);
        written = g_pollable_output_stream_write_nonblocking(
            pollable, data + frame->offset, length - frame->offset,
            queue->cancellable, &error);

        if (written < 0 &&
            g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK))
        {
            /* Full: wait for room, holding a reference while armed. */
            queue->wait_source = g_pollable_output_stream_create_source(
                pollable, queue->cancellable);
            g_source_set_callback(queue->wait_source,
                                  G_SOURCE_FUNC(frame_queue_on_writable),
                                  frame_queue_ref(queue), frame_queue_unref);
            g_source_set_static_name(queue->wait_source,
                                     "[libreclaw] clawtilla frames writable");
            g_source_attach(queue->wait_source, queue->context);
            break;
        }

        if (written < 0) {
            LcClawtillaChannel *channel = queue->channel;

            /* The connection is unusable: nothing behind this goes out. */
            queue->closed = TRUE;
            queue->channel = NULL;
            frame_queue_fail_pending(queue, error);

            if (channel != NULL)
                on_queue_broken(channel, queue, "write failed", error);
            break;
        }

        frame->offset += (gsize)written;
        queue->queued_bytes -= (gsize)written;
        if (frame->offset == length)
            frame_queue_finish(queue, g_queue_pop_head(&queue->frames),
                               NULL);
    }

    frame_queue_unref(queue);
}

/*
 * The queue holds more than its cap (VENTURE #341): the daemon is not
 * reading.  Broken exactly as by a write error -- every pending frame
 * fails, in order, with G_IO_ERROR_NO_SPACE, the queue closes, and the
 * channel goes down and reconnects (on_queue_broken(), which logs the one
 * warning).  The armed writable source, if any, is let go of too.
 */
static void
frame_queue_overflow(FrameQueue *queue)
{
    LcClawtillaChannel *channel = queue->channel;
    g_autoptr(GError) error = NULL;

    error = g_error_new(G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                        "%" G_GSIZE_FORMAT " bytes queued for the daemon, "
                        "over the %" G_GSIZE_FORMAT " byte limit; it is not "
                        "reading", queue->queued_bytes, queue->max_bytes);

    /* on_queue_broken() drops the channel's reference. */
    frame_queue_ref(queue);

    queue->closed = TRUE;
    queue->channel = NULL;
    frame_queue_disarm(queue);
    frame_queue_fail_pending(queue, error);

    if (channel != NULL)
        on_queue_broken(channel, queue, "send queue full", error);

    frame_queue_unref(queue);
}

/*
 * Queues one frame.  @task (nullable) is referenced and completed once
 * the frame is written or has failed; @what (nullable) names the frame in
 * the warning a failure without a task is logged as.  Returns FALSE with
 * @error set, and @task untouched, only when the frame could not be
 * queued at all: no connection, or a payload that would not serialise.
 */
static gboolean
send_frame_impl(LcClawtillaChannel *self,
                LcBridgeFrameKind   kind,
                const gchar        *id,
                JsonObject         *payload,
                GTask              *task,
                const gchar        *what,
                gboolean            secret,
                GError            **error);

static gboolean
send_frame_full(LcClawtillaChannel *self,
                LcBridgeFrameKind   kind,
                const gchar        *id,
                JsonObject         *payload,
                GTask              *task,
                const gchar        *what,
                GError            **error)
{
    return send_frame_impl(self, kind, id, payload, task, what, FALSE, error);
}

/*
 * The one place a frame is built.  With @secret the line is never
 * reallocated (a realloc may leave the old block in freed memory): it is
 * copied once into a buffer of the right size and the generator's
 * buffer wiped, and the queued frame is wiped again when freed.
 */
static gboolean
send_frame_impl(LcClawtillaChannel *self,
                LcBridgeFrameKind   kind,
                const gchar        *id,
                JsonObject         *payload,
                GTask              *task,
                const gchar        *what,
                gboolean            secret,
                GError            **error)
{
    g_autoptr(JsonNode) envelope = NULL;
    g_autoptr(JsonGenerator) generator = NULL;
    g_autofree gchar *line = NULL;
    OutFrame *frame;
    gsize length;

    /* Nothing is queued behind a disconnect's bye, or on a dead queue. */
    if (self->queue == NULL || self->queue->closed || self->shutting_down) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                            "clawtilla channel is not connected");
        return FALSE;
    }

    envelope = lc_bridge_proto_encode(kind, id, payload);
    generator = json_generator_new();
    json_generator_set_root(generator, envelope);

    line = json_generator_to_data(generator, &length);
    if (line == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                            "could not serialise a clawtilla frame");
        return FALSE;
    }

    /* The line and its newline as one buffer, so they leave together. */
    if (secret) {
        gchar *whole = g_malloc(length + 1);

        memcpy(whole, line, length);
        whole[length] = '\n';
        wipe_buffer("generated", line, length);
        g_free(g_steal_pointer(&line));
        line = whole;
    } else {
        line = g_realloc(line, length + 1);
        line[length] = '\n';
    }

    frame = g_new0(OutFrame, 1);
    frame->secret = secret;
    frame->bytes = g_bytes_new_take(g_steal_pointer(&line), length + 1);
    frame->task = (task != NULL) ? g_object_ref(task) : NULL;
    frame->what = g_strdup(what);

    g_queue_push_tail(&self->queue->frames, frame);
    self->queue->queued_bytes += length + 1;

    /* Behind an armed source it waits its turn; otherwise it goes now. */
    if (self->queue->wait_source == NULL)
        frame_queue_pump(self->queue);

    /*
     * What the socket did not take stays queued, up to the cap.  The
     * frame is queued either way: past the cap it fails with the rest,
     * from the queue's done idle, like any frame a broken queue held.
     */
    if (self->queue != NULL && !self->queue->closed &&
        self->queue->queued_bytes > self->queue->max_bytes)
        frame_queue_overflow(self->queue);

    return TRUE;
}

/* A best-effort frame: nobody is told when it lands or fails. */
static gboolean
send_frame(LcClawtillaChannel *self,
           LcBridgeFrameKind   kind,
           const gchar        *id,
           JsonObject         *payload,
           GError            **error)
{
    return send_frame_full(self, kind, id, payload, NULL, NULL, error);
}

/*
 * The handshake.  Says who we are and what protocol version we speak, so
 * the daemon can bind the connection to an agent before any chat flows.
 * It is the first frame on a new connection's queue, so nothing can go
 * out ahead of it; @task (nullable) completes when it has been written.
 */
static gboolean
send_hello(LcClawtillaChannel *self, GTask *task, GError **error)
{
    g_autoptr(JsonObject) payload = json_object_new();

    json_object_set_string_member(payload, "agent_id", self->agent_id);
    json_object_set_string_member(payload, "client", "libreclaw");
    json_object_set_int_member(payload, "protocol",
                               LC_BRIDGE_PROTOCOL_VERSION);

    if (self->agent_name != NULL)
        json_object_set_string_member(payload, "agent_name", self->agent_name);

    if (self->token != NULL)
        json_object_set_string_member(payload, "token", self->token);

    /*
     * What other channels have running or waiting here, in the hello
     * itself: a daemon hands over its backlog, and drops a session that
     * is too old, the moment it has read this frame.  The chat.turn
     * frames that follow (connect_established()) would come too late for that
     * (VENTURE #1125).  They are still sent, for a daemon that reads
     * only those.
     */
    if (g_hash_table_size(self->channel_turns) > 0) {
        JsonArray     *turns = json_array_new();
        GHashTableIter iter;
        gpointer       turn;

        g_hash_table_iter_init(&iter, self->channel_turns);
        while (g_hash_table_iter_next(&iter, NULL, &turn))
            json_array_add_object_element(turns, json_object_ref(turn));
        json_object_set_array_member(payload, "turns", turns);
    }

    /*
     * What this build can do beyond the protocol version, by name, so a
     * daemon asks for it only of an agent that will answer.  "steer":
     * a chat.message_in may carry `steer: true`, and every one that does
     * is answered with one chat.steered (Since 0.30.0).  A daemon that
     * sent `steer` to an older agent would wait for an answer that never
     * comes, and the message would run as an ordinary turn under a
     * description the daemon had set aside for a steer.
     */
    {
        JsonArray *features = json_array_new();

        json_array_add_string_element(features, "steer");

        /*
         * "inject": a chat.message_in may name another `channel`, and
         * the turn it starts runs in that channel's session and answers
         * there (Since 0.30.4).  Sent to an older agent the field would
         * be ignored and the message would run -- and be answered -- on
         * this link, in a session holding nothing of the conversation
         * it was meant for.
         */
        json_array_add_string_element(features, "inject");

        /*
         * "session_key": a chat.message_in may carry `session_key`, and
         * the turn runs in exactly that session whatever the routing
         * mode (Since 0.30.18).  An older agent would ignore the member
         * and run the message in its main session -- in agent mode, with
         * every other conversation it has.  "session_drop": it answers
         * chat.session_drop with chat.session_dropped; an older one
         * would never answer.
         */
        json_array_add_string_element(features, "session_key");
        json_array_add_string_element(features, "session_drop");

        /*
         * "session_fork": it answers chat.session_fork with
         * chat.session_forked (Since 0.31.0).  Without it a daemon has
         * only transcript replay to start a conversation from another.
         */
        json_array_add_string_element(features, "session_fork");

        /*
         * "turn_session": a typing frame may name the CLI session the
         * turn runs in, once it is saved (Since 0.34.1, VENTURE #230),
         * so a daemon restart can carry the turn on in that session.
         */
        json_array_add_string_element(features, "turn_session");

        /*
         * "reactions": it sends and takes chat.reaction frames, and
         * reads `reactions` on a chat.message_in (Since 0.32.0).  The
         * daemon decides whether a conversation is with a person; it
         * sets `reactions: true` on such a turn, and this agent then
         * tells the model that an emoji-only reply is a reaction.
         */
        json_array_add_string_element(features, "reactions");
        json_array_add_string_element(features, "task_scope");

        /*
         * "reply_deltas": a chat.message_in may say `deltas: true`, and
         * its reply is then sent as it is written, in chat.delta frames,
         * before the chat.message_out.  "turn_cancel": every chat.cancel
         * is answered with one chat.cancelled.  "effort", "images" and
         * "keep_process": it reads those members of a chat.message_in; an
         * older agent ignores them (Since 0.49.0, VENTURE #1047).
         */
        json_array_add_string_element(features, "reply_deltas");
        json_array_add_string_element(features, "turn_cancel");
        json_array_add_string_element(features, "effort");
        json_array_add_string_element(features, "images");
        json_array_add_string_element(features, "keep_process");

        /*
         * "matrix_verify": it answers matrix.verify with one
         * matrix.verify_result and reports its Matrix device
         * verifications as matrix.verification (Since 0.42.0, VENTURE
         * #595).  Only when something answers: an agent without an
         * encrypted Matrix channel has nothing to verify.
         */
        if (self->verify_func != NULL)
            json_array_add_string_element(features, "matrix_verify");

        /*
         * "matrix_tools": it answers matrix.tool with one
         * matrix.tool_result, acting in Matrix as its own account (Since
         * 0.44.0, VENTURE #735).  Only with a Matrix channel that can:
         * the matrix-glib backend.  An agent on another backend answers
         * every request `unsupported`.
         */
        {
            g_autoptr(GObject) tools = g_weak_ref_get(&self->matrix_tools);

            if (tools != NULL)
                json_array_add_string_element(features, "matrix_tools");
        }

        /*
         * "calls": it reports rings, and joins, places and leaves calls
         * (Since 0.50.0, VENTURE #1050).
         *
         * A daemon that is met anew knows of no call: whatever was going
         * on ended with the connection before this one.
         */
        {
            g_autoptr(GObject) carrier = g_weak_ref_get(&self->call_carrier);

            if (carrier != NULL) {
                json_array_add_string_element(features, "calls");
                lc_call_carrier_leave(LC_CALL_CARRIER(carrier), NULL,
                                      "the connection to clawtilla was lost");
            }
        }
        json_object_set_array_member(payload, "features", features);
    }

    return send_frame_full(self, LC_BRIDGE_FRAME_CONTROL_HELLO, NULL, payload,
                           task, "control.hello", error);
}

/* ── Receiving ───────────────────────────────────────────────────── */

/*
 * json_object_get_string_member() is a critical on anything but a
 * value, so a malformed member is a warning here.
 */
static const gchar *
frame_string_member(JsonObject *payload, const gchar *name)
{
    JsonNode *node;

    if (!json_object_has_member(payload, name))
        return NULL;

    node = json_object_get_member(payload, name);
    if (JSON_NODE_HOLDS_VALUE(node) &&
        json_node_get_value_type(node) == G_TYPE_STRING)
        return json_node_get_string(node);
    if (!JSON_NODE_HOLDS_NULL(node))
        g_warning("clawtilla: chat.message_in %s is not a string; ignored",
                  name);
    return NULL;
}

/*
 * The frame's session_dir (Since 0.34.0), or %NULL.  Advisory: the
 * daemon made the directory and owns it, and nothing here looks at the
 * disk.  But the frame is parsed input, so only an absolute path on one
 * line is taken -- a newline or carriage return would let the value pass
 * for more than one variable to whatever reads the environment back --
 * and anything else is ignored with one warning.  An empty value is
 * simply none.
 */
static const gchar *
frame_session_dir(JsonObject *payload)
{
    const gchar *value = frame_string_member(payload, "session_dir");

    if (value == NULL || *value == '\0')
        return NULL;

    if (!g_path_is_absolute(value) || strpbrk(value, "\n\r") != NULL ||
        !g_utf8_validate(value, -1, NULL)) {
        g_warning("clawtilla: chat.message_in session_dir is not an "
                  "absolute single-line path; ignored");
        return NULL;
    }

    return value;
}

/*
 * The pictures a message carries: `images`, a list of {path, mime, name}
 * (Since 0.49.0).  Files the daemon wrote where this agent can read them,
 * so only an absolute path is one.  They become the message's attachments,
 * and the session decides whether the model is shown them or told where
 * they are.
 */
static void
frame_images(JsonObject *payload, LcInboundMessage *message)
{
    JsonNode *node = json_object_get_member(payload, "images");
    JsonArray *images;
    guint i;

    if (node == NULL || JSON_NODE_HOLDS_NULL(node))
        return;
    images = JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
    if (images == NULL) {
        g_warning("clawtilla: chat.message_in images is not a list; ignored");
        return;
    }

    for (i = 0; i < json_array_get_length(images); i++) {
        JsonNode *one = json_array_get_element(images, i);
        JsonObject *image = JSON_NODE_HOLDS_OBJECT(one)
            ? json_node_get_object(one) : NULL;
        const gchar *path = image != NULL
            ? frame_string_member(image, "path") : NULL;
        g_autoptr(LcAttachment) attachment = NULL;

        if (path == NULL || !g_path_is_absolute(path)) {
            g_warning("clawtilla: chat.message_in image %u has no absolute "
                      "path; ignored", i + 1);
            continue;
        }

        attachment = lc_attachment_new(LC_ATTACHMENT_KIND_IMAGE,
                                       frame_string_member(image, "name"),
                                       frame_string_member(image, "mime"),
                                       NULL, path, -1);
        lc_inbound_message_add_attachment(message, attachment);
    }
}

/*
 * Turns a chat.message_in frame into an inbound message and emits it.
 *
 * Everything downstream -- routing, sessions, hooks -- then treats it as it
 * would a message from Matrix, which is the point of being a channel rather
 * than a side door.
 */
static void
handle_chat_message(LcClawtillaChannel *self, JsonObject *payload)
{
    g_autoptr(LcInboundMessage) message = NULL;
    const gchar *room_id = NULL;
    const gchar *sender_id = NULL;
    const gchar *sender_name = NULL;
    const gchar *body = NULL;
    const gchar *thread_id = NULL;
    const gchar *session_peer = NULL;
    const gchar *session_key = NULL;
    const gchar *model = NULL;
    const gchar *message_id = NULL;
    const gchar *channel = NULL;

    if (payload == NULL)
        return;

    /*
     * Another channel's conversation (Since 0.30.4).  The daemon hands
     * an agent the answer to something it asked a teammate, and the
     * agent asked while answering somebody on Matrix: the turn that
     * answer starts belongs in that Matrix session, with the
     * conversation behind it, and its reply belongs in that room.  The
     * message is built *as* that channel's, and the app runs it there
     * if `channels.clawtilla.inject_channels` allows the channel -- see
     * on_message_received().  An empty name is this channel, as before.
     */
    if (json_object_has_member(payload, "channel"))
        channel = json_object_get_string_member(payload, "channel");
    if (channel != NULL && (*channel == '\0' ||
                            g_strcmp0(channel, "clawtilla") == 0))
        channel = NULL;

    if (json_object_has_member(payload, "room_id"))
        room_id = json_object_get_string_member(payload, "room_id");
    if (json_object_has_member(payload, "sender"))
        sender_id = json_object_get_string_member(payload, "sender");
    if (json_object_has_member(payload, "sender_name"))
        sender_name = json_object_get_string_member(payload, "sender_name");
    if (json_object_has_member(payload, "body"))
        body = json_object_get_string_member(payload, "body");
    if (json_object_has_member(payload, "thread_id"))
        thread_id = json_object_get_string_member(payload, "thread_id");
    if (json_object_has_member(payload, "session_peer"))
        session_peer = json_object_get_string_member(payload, "session_peer");
    if (json_object_has_member(payload, "model"))
        model = json_object_get_string_member(payload, "model");

    /*
     * The session the message belongs to, named outright (Since 0.30.18).
     * Read by type rather than with get_string_member(), which is a
     * critical on anything but a value: a malformed member is a warning
     * here, not a crash in a test harness.
     */
    if (json_object_has_member(payload, "session_key")) {
        JsonNode *node = json_object_get_member(payload, "session_key");

        if (node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
            json_node_get_value_type(node) == G_TYPE_STRING)
            session_key = json_node_get_string(node);
        else if (node != NULL && !JSON_NODE_HOLDS_NULL(node))
            g_warning("clawtilla: chat.message_in session_key is not a "
                      "string; ignored");
    }
    if (json_object_has_member(payload, "message_id"))
        message_id = json_object_get_string_member(payload, "message_id");

    /* A frame with no body has nothing for the agent to act on. */
    if (body == NULL)
        return;

    message = lc_inbound_message_new(channel != NULL ? channel : "clawtilla",
                                     sender_id != NULL ? sender_id : "clawtilla",
                                     sender_name,
                                     room_id,
                                     thread_id,
                                     body,
                                     g_get_real_time() / G_USEC_PER_SEC);

    /*
     * Which conversation the message belongs to, when that is not the
     * conversation with its sender.  The daemon stamps this on system
     * notices so the router resumes the session the notice is about --
     * without it a task-settle notice, sent as "clawtilla", allocated a
     * brand-new session per room and then acted from a context holding
     * nothing but itself.
     */
    if (session_peer != NULL)
        lc_inbound_message_set_session_peer(message, session_peer);

    /*
     * An explicit session, which the router uses verbatim in every
     * routing mode -- clawtilla's session rooms, each its own
     * conversation with one agent.  Only for this channel's own
     * conversations: a message built as another channel's (`channel`
     * above) keeps that channel's routing, because a key naming a
     * session there is exactly what no other channel may do.  The
     * router would refuse it too; refusing here says where it came from.
     */
    if (session_key != NULL) {
        if (channel != NULL)
            g_warning("clawtilla: ignoring session_key '%s' on a message "
                      "for channel '%s': only the clawtilla channel's own "
                      "conversations may name a session",
                      session_key, channel);
        else
            lc_inbound_message_set_session_key(message, session_key);
    }

    /*
     * The model the daemon chose for this one turn -- a routine's or a
     * delegated task's -- applied by the session when the turn starts.
     */
    lc_inbound_message_set_model(message, model);

    /*
     * Whether a `$OVERRIDE(...)` in the body is the daemon's word or
     * somebody's text.  The daemon sends `overrides: false` on a message
     * one agent wrote to another: without it, a peer's sentence could
     * pick the recipient's model.  Absent means allowed, as before.
     */
    if (json_object_has_member(payload, "overrides") &&
        !json_object_get_boolean_member_with_default(payload, "overrides",
                                                     TRUE))
        lc_inbound_message_set_overrides_allowed(message, FALSE);

    /* Never in another channel's conversation: it quotes a peer. */
    if (channel != NULL)
        lc_inbound_message_set_overrides_allowed(message, FALSE);

    /*
     * The daemon's id for the message, and whether it asked for the
     * message to steer the turn already running in its session.  The
     * id is what chat.steered names when the answer comes back, so a
     * steer without one is taken as an ordinary message: there would
     * be no way to say what became of it.
     */
    lc_inbound_message_set_message_id(message, message_id);
    /* Only on this link: another channel answers no steer request. */
    if (message_id != NULL && channel == NULL &&
        json_object_get_boolean_member_with_default(payload, "steer", FALSE))
        lc_inbound_message_set_steer(message, TRUE);

    /*
     * Whether the daemon lets this turn's reply be a reaction: it sets
     * `reactions: true` only for a person's message in a conversation
     * whose clients show reactions.  Only on this link -- a message
     * injected into another channel is that channel's to judge.
     */
    if (channel == NULL &&
        json_object_get_boolean_member_with_default(payload, "reactions",
                                                    FALSE))
        lc_inbound_message_set_reactions(message, TRUE);

    lc_inbound_message_set_task(message,
        frame_string_member(payload, "task_id"),
        frame_string_member(payload, "task_cgroup"));

    /*
     * The room's own directory (Since 0.34.0), exported to the turn as
     * CLAWT_SESSION_DIR.  Only from this link: it names a path the
     * daemon made, and a message injected into another channel has no
     * daemon behind it.
     */
    if (channel == NULL)
        lc_inbound_message_set_session_dir(message,
            frame_session_dir(payload));

    /*
     * How the turn runs (Since 0.49.0).  The effort is the daemon's word
     * wherever the message goes, like the model.  The pieces of the reply
     * and the kept process are for a conversation held on this link.
     */
    lc_inbound_message_set_effort(message,
                                  frame_string_member(payload, "effort"));
    if (channel == NULL) {
        lc_inbound_message_set_deltas(message,
            json_object_get_boolean_member_with_default(payload, "deltas",
                                                        FALSE));
        lc_inbound_message_set_keep_process(message,
            json_object_get_boolean_member_with_default(
                payload, "keep_process", FALSE));
    }
    frame_images(payload, message);

    g_signal_emit_by_name(LC_CHANNEL(self), "message-received", message);
}

/*
 * Turns a chat.reaction frame from the daemon into "reaction-received"
 * (Since 0.32.0): someone reacted to a message in one of this agent's
 * rooms, or took a reaction back.  A frame without a message id or a key
 * says nothing and is dropped.
 */
static void
handle_chat_reaction(LcClawtillaChannel *self, JsonObject *payload)
{
    const gchar *room_id;
    const gchar *message_id;
    const gchar *key;
    const gchar *sender;
    g_autoptr(LcInboundReaction) reaction = NULL;

    if (payload == NULL)
        return;

    room_id    = json_object_get_string_member_with_default(payload, "room_id", NULL);
    message_id = json_object_get_string_member_with_default(payload, "message_id", NULL);
    key        = json_object_get_string_member_with_default(payload, "key", NULL);
    sender     = json_object_get_string_member_with_default(payload, "sender", "clawtilla");
    if (message_id == NULL || key == NULL || *key == '\0')
        return;

    reaction = lc_inbound_reaction_new(
        "clawtilla", sender, room_id, message_id, key,
        json_object_get_boolean_member_with_default(payload, "added", TRUE));
    lc_inbound_reaction_set_sender_name(reaction,
        json_object_get_string_member_with_default(payload, "sender_name", NULL));
    lc_inbound_reaction_set_target(reaction,
        json_object_get_boolean_member_with_default(payload, "own", FALSE),
        json_object_get_string_member_with_default(payload, "excerpt", NULL));

    lc_channel_emit_reaction(LC_CHANNEL(self), reaction);
}

/* ── chat.session_drop: a request answered later ───────────────── */

/*
 * One chat.session_drop waiting for its answer (Since 0.36.0).  The
 * channel is held weakly: the app's drop may outlive it.  The queue --
 * the connection the request came on -- is held strongly, by its own
 * refcount, so it can be compared with the channel's current one when
 * the answer is ready: an answer is only sent where it was asked.
 */
struct _LcClawtillaSessionDrop {
    GObject parent_instance;

    GWeakRef    channel;
    FrameQueue *queue;
    gchar      *id;
    gchar      *session_key;
    gboolean    answered;
};

G_DEFINE_FINAL_TYPE(LcClawtillaSessionDrop, lc_clawtilla_session_drop,
                    G_TYPE_OBJECT)

/*
 * Builds and queues one chat.session_dropped on @self's current
 * connection.  Always the same shape: {session_key?, dropped, reason?,
 * error?}.  A failure to queue it is logged.
 */
static void
send_session_dropped(LcClawtillaChannel *self,
                     const gchar        *id,
                     const gchar        *session_key,
                     gboolean            dropped,
                     const gchar        *reason,
                     const gchar        *error_message)
{
    g_autoptr(JsonObject) answer = json_object_new();
    g_autoptr(GError) send_error = NULL;
    g_autofree gchar *what = NULL;

    if (session_key != NULL)
        json_object_set_string_member(answer, "session_key", session_key);
    json_object_set_boolean_member(answer, "dropped", dropped);
    if (!dropped && reason != NULL)
        json_object_set_string_member(answer, "reason", reason);
    if (!dropped && error_message != NULL)
        json_object_set_string_member(answer, "error", error_message);

    /* Queued: a failure to write it is logged under this name. */
    what = g_strdup_printf("chat.session_dropped for %s",
                           session_key != NULL ? session_key : "(none)");
    if (!send_frame_full(self, LC_BRIDGE_FRAME_CHAT_SESSION_DROPPED,
                         id, answer, NULL, what, &send_error))
        g_warning("clawtilla: %s not sent: %s", what, send_error->message);
}

/*
 * Sends the answer if the channel and the connection the request came
 * on are both still there.  The one place an answer leaves.
 */
static void
session_drop_answer(LcClawtillaSessionDrop *self,
                    gboolean                dropped,
                    const gchar            *reason,
                    const gchar            *error_message)
{
    g_autoptr(LcClawtillaChannel) channel = NULL;

    self->answered = TRUE;

    if (!dropped && reason == NULL)
        reason = (error_message != NULL) ? LC_SESSION_DROP_FAILED
                                         : LC_SESSION_DROP_ABSENT;

    channel = g_weak_ref_get(&self->channel);
    if (channel == NULL) {
        g_message("clawtilla: chat.session_dropped for %s not sent: the "
                  "channel is gone (dropped=%s%s%s)", self->session_key,
                  dropped ? "true" : "false",
                  dropped ? "" : ", reason=", dropped ? "" : reason);
        return;
    }
    if (channel->queue == NULL || channel->queue != self->queue) {
        g_message("clawtilla: chat.session_dropped for %s not sent: the "
                  "connection it was asked on is gone (dropped=%s%s%s)",
                  self->session_key, dropped ? "true" : "false",
                  dropped ? "" : ", reason=", dropped ? "" : reason);
        return;
    }

    send_session_dropped(channel, self->id, self->session_key, dropped,
                         reason, error_message);
}

static void
lc_clawtilla_session_drop_dispose(GObject *object)
{
    LcClawtillaSessionDrop *self = LC_CLAWTILLA_SESSION_DROP(object);

    /* Released without an answer: the daemon still gets one */
    if (!self->answered) {
        g_warning("clawtilla: chat.session_drop for %s released without "
                  "an answer; answering failed", self->session_key);
        session_drop_answer(self, FALSE, LC_SESSION_DROP_FAILED,
                            "the session drop ended without an answer");
    }

    G_OBJECT_CLASS(lc_clawtilla_session_drop_parent_class)->dispose(object);
}

static void
lc_clawtilla_session_drop_finalize(GObject *object)
{
    LcClawtillaSessionDrop *self = LC_CLAWTILLA_SESSION_DROP(object);

    g_weak_ref_clear(&self->channel);
    g_clear_pointer(&self->queue, frame_queue_unref);
    g_free(self->id);
    g_free(self->session_key);

    G_OBJECT_CLASS(lc_clawtilla_session_drop_parent_class)->finalize(object);
}

static void
lc_clawtilla_session_drop_class_init(LcClawtillaSessionDropClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = lc_clawtilla_session_drop_dispose;
    object_class->finalize = lc_clawtilla_session_drop_finalize;
}

static void
lc_clawtilla_session_drop_init(LcClawtillaSessionDrop *self)
{
    g_weak_ref_init(&self->channel, NULL);
}

/* A request on @channel's current connection. */
static LcClawtillaSessionDrop *
session_drop_new(LcClawtillaChannel *channel,
                 const gchar        *id,
                 const gchar        *session_key)
{
    LcClawtillaSessionDrop *self;

    self = g_object_new(LC_TYPE_CLAWTILLA_SESSION_DROP, NULL);
    g_weak_ref_set(&self->channel, channel);
    self->queue = (channel->queue != NULL) ? frame_queue_ref(channel->queue)
                                           : NULL;
    self->id = g_strdup(id);
    self->session_key = g_strdup(session_key);
    return self;
}

const gchar *
lc_clawtilla_session_drop_get_session_key(LcClawtillaSessionDrop *self)
{
    g_return_val_if_fail(LC_IS_CLAWTILLA_SESSION_DROP(self), NULL);

    return self->session_key;
}

const gchar *
lc_clawtilla_session_drop_get_request_id(LcClawtillaSessionDrop *self)
{
    g_return_val_if_fail(LC_IS_CLAWTILLA_SESSION_DROP(self), NULL);

    return self->id;
}

LcClawtillaChannel *
lc_clawtilla_session_drop_dup_channel(LcClawtillaSessionDrop *self)
{
    g_return_val_if_fail(LC_IS_CLAWTILLA_SESSION_DROP(self), NULL);

    return g_weak_ref_get(&self->channel);
}

gboolean
lc_clawtilla_session_drop_is_answered(LcClawtillaSessionDrop *self)
{
    g_return_val_if_fail(LC_IS_CLAWTILLA_SESSION_DROP(self), FALSE);

    return self->answered;
}

void
lc_clawtilla_session_drop_return(LcClawtillaSessionDrop *self,
                                 gboolean                dropped,
                                 const gchar            *reason,
                                 const GError           *error)
{
    g_return_if_fail(LC_IS_CLAWTILLA_SESSION_DROP(self));
    g_return_if_fail(!self->answered);

    session_drop_answer(self, dropped, dropped ? NULL : reason,
                        (!dropped && error != NULL) ? error->message
                                                    : NULL);
}

/*
 * Answers one chat.session_drop with one chat.session_dropped (Since
 * 0.30.18).  Always exactly one answer, whatever happens, echoing the
 * request's envelope id: a daemon that hears nothing cannot tell "it
 * said no" from "it never said", which is the distinction the answer
 * exists to make.
 *
 * The key must be one of this channel's own sessions -- `clawtilla:`
 * followed by something.  The daemon may forget its own conversations,
 * including the agent-mode main one (`clawtilla:agent`), never a Matrix
 * room's.
 *
 * Since 0.36.0 a usable request is handed to the drop function as an
 * #LcClawtillaSessionDrop and answered whenever that is returned: the
 * storage write runs off the main loop, and this handler returns at
 * once.  "invalid" and "unsupported" are still answered here.
 */
static void
handle_session_drop(LcClawtillaChannel  *self,
                    const LcBridgeFrame *frame)
{
    g_autoptr(LcClawtillaSessionDrop) drop = NULL;
    const gchar *session_key = NULL;

    /* ---- The key: a string, and one of this channel's sessions ---- */
    if (frame->payload != NULL &&
        json_object_has_member(frame->payload, "session_key"))
    {
        JsonNode *node = json_object_get_member(frame->payload,
                                                "session_key");

        if (node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
            json_node_get_value_type(node) == G_TYPE_STRING)
            session_key = json_node_get_string(node);
    }

    if (session_key == NULL ||
        !g_str_has_prefix(session_key, "clawtilla:") ||
        session_key[strlen("clawtilla:")] == '\0' ||
        strlen(session_key) > LC_SESSION_KEY_MAX_LENGTH ||
        !g_utf8_validate(session_key, -1, NULL))
    {
        g_warning("clawtilla: chat.session_drop without a usable "
                  "session_key ('%s'); refused",
                  session_key != NULL ? session_key : "(none)");
        send_session_dropped(self, frame->id, session_key, FALSE,
                             "invalid", NULL);
        return;
    }

    if (self->session_drop_func == NULL) {
        send_session_dropped(self, frame->id, session_key, FALSE,
                             "unsupported", NULL);
        return;
    }

    /*
     * The function answers @drop now or later.  Ours is released here;
     * one the function did not keep, and did not answer, answers
     * "failed" as it goes.
     */
    drop = session_drop_new(self, frame->id, session_key);
    self->session_drop_func(self, session_key, drop,
                            self->session_drop_data);
}

/*
 * A usable session key of this channel's: `clawtilla:` and something,
 * valid UTF-8, within the length a key may have.  The same rule
 * chat.session_drop applies.
 */
static gboolean
session_key_usable(const gchar *key)
{
    return key != NULL &&
           g_str_has_prefix(key, "clawtilla:") &&
           key[strlen("clawtilla:")] != '\0' &&
           strlen(key) <= LC_SESSION_KEY_MAX_LENGTH &&
           g_utf8_validate(key, -1, NULL);
}

/* A string member of @payload, or NULL for anything else. */
static const gchar *
payload_string(JsonObject *payload, const gchar *name)
{
    JsonNode *node;

    if (payload == NULL || !json_object_has_member(payload, name))
        return NULL;

    node = json_object_get_member(payload, name);
    if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_STRING)
        return NULL;

    return json_node_get_string(node);
}

/*
 * Answers one chat.cancel with one chat.cancelled (Since 0.49.0), always
 * exactly one, echoing the request's envelope id: "there was no such turn"
 * and "I never heard you" need different things of the daemon.
 *
 * The answer goes out before the turn has ended.  Its end is the falling
 * edge of chat.typing, as for any other turn, and no reply comes.
 */
static void
handle_cancel(LcClawtillaChannel *self, const LcBridgeFrame *frame)
{
    g_autoptr(JsonObject) answer = json_object_new();
    g_autoptr(GError) error = NULL;
    const gchar *room_id = payload_string(frame->payload, "room_id");
    const gchar *message_id = payload_string(frame->payload, "message_id");
    const gchar *outcome;

    if (room_id == NULL || *room_id == '\0')
        outcome = "invalid";
    else if (self->turn_cancel_func == NULL)
        outcome = "unsupported";
    else
        outcome = self->turn_cancel_func(self, room_id, message_id,
                                         self->turn_cancel_data);

    if (room_id != NULL)
        json_object_set_string_member(answer, "room_id", room_id);
    if (message_id != NULL)
        json_object_set_string_member(answer, "message_id", message_id);
    json_object_set_string_member(answer, "sender", self->agent_id);
    json_object_set_string_member(answer, "outcome", outcome);

    if (!send_frame_full(self, LC_BRIDGE_FRAME_CHAT_CANCELLED, frame->id,
                         answer, NULL, "chat.cancelled", &error))
        g_warning("clawtilla: chat.cancelled not sent: %s", error->message);
}

/*
 * Answers one chat.session_fork with one chat.session_forked (Since
 * 0.31.0), echoing the request's envelope id -- always exactly one
 * answer, as chat.session_drop does, for the same reason.
 *
 * The keys must both be this channel's own sessions, and at_message a
 * non-empty string.  Anything else is "invalid" with an `error` saying
 * which, and the fork function is not called.
 */
static void
handle_session_fork(LcClawtillaChannel  *self,
                    const LcBridgeFrame *frame)
{
    g_autoptr(JsonObject) answer = json_object_new();
    g_autoptr(GError) error = NULL;
    g_autoptr(GError) send_error = NULL;
    g_autofree gchar *invalid = NULL;
    g_autofree gchar *what = NULL;
    const gchar *from_key;
    const gchar *at_message;
    const gchar *new_key;
    const gchar *reason = NULL;
    gboolean     forked = FALSE;

    from_key   = payload_string(frame->payload, "from_key");
    at_message = payload_string(frame->payload, "at_message");
    new_key    = payload_string(frame->payload, "new_key");

    /* ---- The request: two keys of this channel's and a message id ---- */
    if (!session_key_usable(from_key))
        invalid = g_strdup_printf("from_key '%s' is not a session key of "
                                  "this channel",
                                  from_key != NULL ? from_key : "(none)");
    else if (!session_key_usable(new_key))
        invalid = g_strdup_printf("new_key '%s' is not a session key of "
                                  "this channel",
                                  new_key != NULL ? new_key : "(none)");
    else if (at_message == NULL || at_message[0] == '\0' ||
             !g_utf8_validate(at_message, -1, NULL))
        invalid = g_strdup("at_message is missing or not a message id");

    if (invalid != NULL) {
        g_warning("clawtilla: chat.session_fork refused: %s", invalid);
        reason = LC_SESSION_FORK_INVALID;
    } else if (self->session_fork_func == NULL) {
        reason = "unsupported";
    } else {
        forked = self->session_fork_func(self, from_key, at_message,
                                         new_key, &reason, &error,
                                         self->session_fork_data);
        if (!forked && reason == NULL)
            reason = (error != NULL) ? LC_SESSION_FORK_FAILED
                                     : LC_SESSION_FORK_NO_RECORD;
    }

    /* ---- The answer ---- */
    if (from_key != NULL)
        json_object_set_string_member(answer, "from_key", from_key);
    if (at_message != NULL)
        json_object_set_string_member(answer, "at_message", at_message);
    if (new_key != NULL)
        json_object_set_string_member(answer, "new_key", new_key);
    json_object_set_string_member(answer, "mode",
                                  forked ? "native" : "unavailable");
    if (!forked) {
        json_object_set_string_member(answer, "reason", reason);
        if (invalid != NULL)
            json_object_set_string_member(answer, "error", invalid);
        else if (error != NULL)
            json_object_set_string_member(answer, "error", error->message);
    }

    /* Queued: a failure to write it is logged under this name. */
    what = g_strdup_printf("chat.session_forked for %s",
                           new_key != NULL ? new_key : "(none)");
    if (!send_frame_full(self, LC_BRIDGE_FRAME_CHAT_SESSION_FORKED,
                         frame->id, answer, NULL, what, &send_error))
        g_warning("clawtilla: %s not sent: %s", what, send_error->message);
}


/* ── matrix.verify: Matrix device verification (Since 0.42.0) ──── */

/*
 * One matrix.verify waiting for its answer (VENTURE #595).  The same
 * ownership as LcClawtillaSessionDrop: the channel weakly, the
 * connection (its queue) strongly, so an answer only ever goes where it
 * was asked.  The payload is a reference to the frame's own object, with
 * the password taken out of it as the frame was read.
 */
struct _LcClawtillaVerify {
    GObject parent_instance;

    GWeakRef    channel;
    FrameQueue *queue;
    gchar      *id;
    gchar      *action;
    JsonObject *payload;
    gchar      *password;   /* wiped: lc_verification_secret_free() */
    gboolean    answered;
};

G_DEFINE_FINAL_TYPE(LcClawtillaVerify, lc_clawtilla_verify, G_TYPE_OBJECT)

/* Queues one matrix.verify_result on @self's current connection. */
static void
send_verify_result(LcClawtillaChannel *self,
                   const gchar        *id,
                   const gchar        *action,
                   JsonObject         *result,
                   const gchar        *reason,
                   const gchar        *error_message)
{
    g_autoptr(JsonObject) answer = json_object_new();
    g_autoptr(GError) send_error = NULL;
    g_autofree gchar *what = NULL;
    gboolean secret;

    json_object_set_string_member(answer, "action",
                                  action != NULL ? action : "");
    json_object_set_boolean_member(answer, "ok", reason == NULL);
    if (reason != NULL) {
        json_object_set_string_member(answer, "reason", reason);
        if (error_message != NULL)
            json_object_set_string_member(answer, "error", error_message);
    } else if (result != NULL) {
        GList *members = json_object_get_members(result);
        GList *l;

        for (l = members; l != NULL; l = l->next) {
            const gchar *name = l->data;

            if (g_str_equal(name, "action") || g_str_equal(name, "ok"))
                continue;
            json_object_set_member(answer, name,
                                   json_node_copy(json_object_get_member(
                                       result, name)));
        }
        g_list_free(members);
    }

    /* Named without its payload: a bootstrap's carries the recovery key. */
    what = g_strdup_printf("matrix.verify_result (%s)",
                           action != NULL ? action : "none");
    secret = json_object_has_member(answer, "recovery_key");
    if (!send_frame_impl(self, LC_BRIDGE_FRAME_MATRIX_VERIFY_RESULT, id,
                         answer, NULL, what, secret, &send_error))
        g_warning("clawtilla: %s not sent: %s", what, send_error->message);

    /* The answer's own copy of the key, wiped before it is freed. */
    if (secret) {
        gchar *key = (gchar *)json_object_get_string_member(answer,
                                                            "recovery_key");

        if (key != NULL)
            wipe_buffer("answer", key, strlen(key));
    }
}

static void
verify_answer(LcClawtillaVerify *self,
              JsonObject        *result,
              const gchar       *reason,
              const gchar       *error_message)
{
    g_autoptr(LcClawtillaChannel) channel = NULL;

    self->answered = TRUE;
    lc_verification_secret_free(g_steal_pointer(&self->password));

    channel = g_weak_ref_get(&self->channel);
    if (channel == NULL || channel->queue == NULL ||
        channel->queue != self->queue) {
        g_message("clawtilla: matrix.verify_result (%s) not sent: the %s is "
                  "gone (ok=%s)", self->action,
                  channel == NULL ? "channel" : "connection it was asked on",
                  reason == NULL ? "true" : "false");
        return;
    }
    send_verify_result(channel, self->id, self->action, result, reason,
                       error_message);
}

static void
lc_clawtilla_verify_dispose(GObject *object)
{
    LcClawtillaVerify *self = LC_CLAWTILLA_VERIFY(object);

    if (!self->answered) {
        g_warning("clawtilla: matrix.verify (%s) released without an "
                  "answer; answering failed", self->action);
        verify_answer(self, NULL, "failed",
                      "the request ended without an answer");
    }
    lc_verification_secret_free(g_steal_pointer(&self->password));

    G_OBJECT_CLASS(lc_clawtilla_verify_parent_class)->dispose(object);
}

static void
lc_clawtilla_verify_finalize(GObject *object)
{
    LcClawtillaVerify *self = LC_CLAWTILLA_VERIFY(object);

    g_weak_ref_clear(&self->channel);
    g_clear_pointer(&self->queue, frame_queue_unref);
    g_free(self->id);
    g_free(self->action);
    g_clear_pointer(&self->payload, json_object_unref);

    G_OBJECT_CLASS(lc_clawtilla_verify_parent_class)->finalize(object);
}

static void
lc_clawtilla_verify_class_init(LcClawtillaVerifyClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = lc_clawtilla_verify_dispose;
    object_class->finalize = lc_clawtilla_verify_finalize;
}

static void
lc_clawtilla_verify_init(LcClawtillaVerify *self)
{
    g_weak_ref_init(&self->channel, NULL);
}

const gchar *
lc_clawtilla_verify_get_action(LcClawtillaVerify *self)
{
    g_return_val_if_fail(LC_IS_CLAWTILLA_VERIFY(self), NULL);
    return self->action;
}

const gchar *
lc_clawtilla_verify_get_request_id(LcClawtillaVerify *self)
{
    g_return_val_if_fail(LC_IS_CLAWTILLA_VERIFY(self), NULL);
    return self->id;
}

const gchar *
lc_clawtilla_verify_get_string(LcClawtillaVerify *self,
                               const gchar       *name)
{
    g_return_val_if_fail(LC_IS_CLAWTILLA_VERIFY(self), NULL);
    g_return_val_if_fail(name != NULL, NULL);
    return payload_string(self->payload, name);
}

gboolean
lc_clawtilla_verify_get_boolean(LcClawtillaVerify *self,
                                const gchar       *name)
{
    JsonNode *node;

    g_return_val_if_fail(LC_IS_CLAWTILLA_VERIFY(self), FALSE);
    g_return_val_if_fail(name != NULL, FALSE);

    if (self->payload == NULL || !json_object_has_member(self->payload, name))
        return FALSE;
    node = json_object_get_member(self->payload, name);
    return node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
           json_node_get_value_type(node) == G_TYPE_BOOLEAN &&
           json_node_get_boolean(node);
}

const gchar *
lc_clawtilla_verify_get_password(LcClawtillaVerify *self)
{
    g_return_val_if_fail(LC_IS_CLAWTILLA_VERIFY(self), NULL);
    return self->password;
}

gboolean
lc_clawtilla_verify_is_answered(LcClawtillaVerify *self)
{
    g_return_val_if_fail(LC_IS_CLAWTILLA_VERIFY(self), FALSE);
    return self->answered;
}

void
lc_clawtilla_verify_return(LcClawtillaVerify *self,
                           JsonObject        *result,
                           const GError      *error)
{
    g_return_if_fail(LC_IS_CLAWTILLA_VERIFY(self));
    g_return_if_fail(!self->answered);

    if (error != NULL)
        verify_answer(self, NULL, lc_verification_error_reason(error),
                      error->message);
    else
        verify_answer(self, result, NULL, NULL);
}

/*
 * Takes the password out of a bootstrap's payload: copied into memory
 * that is wiped, and the frame's own copy overwritten in place before
 * the member is removed, so the parsed frame does not keep it.
 */
static gchar *
take_password(JsonObject *payload)
{
    JsonNode *node;
    gchar *password = NULL;

    if (payload == NULL || !json_object_has_member(payload, "password"))
        return NULL;

    node = json_object_get_member(payload, "password");
    if (node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
        json_node_get_value_type(node) == G_TYPE_STRING) {
        gchar *inside = (gchar *)json_node_get_string(node);

        if (inside != NULL) {
            password = g_strdup(inside);
            explicit_bzero(inside, strlen(inside));
        }
    }
    json_object_remove_member(payload, "password");
    return password;
}

/*
 * Answers one matrix.verify with one matrix.verify_result, echoing the
 * envelope id -- always exactly one, whatever happens, as
 * chat.session_drop does.  An unknown action is "invalid", no function
 * "unsupported"; the rest goes to the verify function, which answers
 * now or later.  Nothing of the request is logged: a bootstrap's
 * carries the account's password.
 */
static void
handle_matrix_verify(LcClawtillaChannel  *self,
                     const LcBridgeFrame *frame)
{
    g_autoptr(LcClawtillaVerify) verify = NULL;
    g_autofree gchar *password = NULL;
    const gchar *action;

    /* Out of the frame first, whatever else is wrong with it. */
    password = take_password(frame->payload);

    action = payload_string(frame->payload, "action");
    if (action == NULL ||
        !(g_str_equal(action, "list") || g_str_equal(action, "start") ||
          g_str_equal(action, "decide") || g_str_equal(action, "bootstrap"))) {
        g_message("clawtilla: matrix.verify with no known action; refused");
        lc_verification_secret_free(g_steal_pointer(&password));
        send_verify_result(self, frame->id, action, NULL, "invalid",
                           "action must be list, start, decide or "
                           "bootstrap");
        return;
    }
    if (self->verify_func == NULL) {
        lc_verification_secret_free(g_steal_pointer(&password));
        send_verify_result(self, frame->id, action, NULL, "unsupported",
                           "this agent has no encrypted Matrix channel");
        return;
    }

    verify = g_object_new(LC_TYPE_CLAWTILLA_VERIFY, NULL);
    g_weak_ref_set(&verify->channel, self);
    verify->queue = (self->queue != NULL) ? frame_queue_ref(self->queue)
                                          : NULL;
    verify->id = g_strdup(frame->id);
    verify->action = g_strdup(action);
    verify->payload = frame->payload != NULL
                          ? json_object_ref(frame->payload) : NULL;
    verify->password = g_steal_pointer(&password);

    self->verify_func(self, verify, self->verify_data);
}

/* ── matrix.tool: acting in Matrix (Since 0.44.0) ──────────────── */

/*
 * One matrix.tool waiting for its answer (VENTURE #735): the same
 * ownership as LcClawtillaVerify -- the channel weakly, the connection it
 * arrived on (its queue) strongly -- so an answer only ever goes where
 * it was asked, and an answer finished after a reconnect is dropped
 * rather than sent to a daemon that never asked for it.
 */
typedef struct {
    GWeakRef    channel;
    FrameQueue *queue;
    gchar      *id;
    gchar      *action;
} MatrixToolCall;

static void
matrix_tool_call_free(MatrixToolCall *call)
{
    g_weak_ref_clear(&call->channel);
    g_clear_pointer(&call->queue, frame_queue_unref);
    g_free(call->id);
    g_free(call->action);
    g_free(call);
}

/*
 * Queues one matrix.tool_result on @self's current connection: `action`
 * and `ok`, then either the answer's members or `reason` and `error`.
 * Named in a log by its action only: a history answer carries other
 * people's words, and the frame is no business of the log.
 */
static void
send_tool_result(LcClawtillaChannel *self,
                 const gchar        *id,
                 const gchar        *action,
                 JsonObject         *result,
                 const gchar        *reason,
                 const gchar        *error_message)
{
    g_autoptr(JsonObject) answer = json_object_new();
    g_autoptr(GError) send_error = NULL;
    g_autofree gchar *what = NULL;

    json_object_set_string_member(answer, "action",
                                  action != NULL ? action : "");
    json_object_set_boolean_member(answer, "ok", reason == NULL);
    if (reason != NULL) {
        json_object_set_string_member(answer, "reason", reason);
        if (error_message != NULL)
            json_object_set_string_member(answer, "error", error_message);
    } else if (result != NULL) {
        GList *members = json_object_get_members(result);
        GList *l;

        for (l = members; l != NULL; l = l->next) {
            const gchar *name = l->data;

            if (g_str_equal(name, "action") || g_str_equal(name, "ok") ||
                g_str_equal(name, "reason") || g_str_equal(name, "error"))
                continue;
            json_object_set_member(answer, name,
                                   json_node_copy(json_object_get_member(
                                       result, name)));
        }
        g_list_free(members);
    }

    what = g_strdup_printf("matrix.tool_result (%s)",
                           action != NULL ? action : "none");
    if (!send_frame_full(self, LC_BRIDGE_FRAME_MATRIX_TOOL_RESULT, id, answer,
                         NULL, what, &send_error))
        g_warning("clawtilla: %s not sent: %s", what, send_error->message);
}

static void
on_matrix_tool_done(GObject      *source,
                    GAsyncResult *result,
                    gpointer      user_data)
{
    MatrixToolCall *call = user_data;
    g_autoptr(LcClawtillaChannel) channel = NULL;
    g_autoptr(JsonObject) answer = NULL;
    g_autoptr(GError) error = NULL;

    answer = lc_matrix_tools_call_finish(LC_MATRIX_TOOLS(source), result,
                                         &error);

    channel = g_weak_ref_get(&call->channel);
    if (channel == NULL || channel->queue == NULL ||
        channel->queue != call->queue) {
        g_message("clawtilla: matrix.tool_result (%s) not sent: the %s is "
                  "gone (ok=%s)", call->action,
                  channel == NULL ? "channel" : "connection it was asked on",
                  answer != NULL ? "true" : "false");
        matrix_tool_call_free(call);
        return;
    }

    if (answer == NULL) {
        g_info("clawtilla: matrix.tool %s refused: %s", call->action,
               lc_matrix_tools_error_reason(error));
        send_tool_result(channel, call->id, call->action, NULL,
                         lc_matrix_tools_error_reason(error), error->message);
    } else {
        send_tool_result(channel, call->id, call->action, answer, NULL, NULL);
    }
    matrix_tool_call_free(call);
}

/*
 * Answers one matrix.tool with one matrix.tool_result, echoing the
 * envelope id -- always exactly one, whatever happens, as matrix.verify
 * does.  An unknown action is "invalid", no Matrix channel that can act
 * "unsupported"; the rest goes to the channel, which answers later.
 * What is allowed (which rooms, whether at all) is the daemon's to
 * decide before it asks: this only carries the request.
 */
static void
handle_matrix_tool(LcClawtillaChannel  *self,
                   const LcBridgeFrame *frame)
{
    g_autoptr(GObject) tools = NULL;
    MatrixToolCall *call;
    const gchar *action;

    action = payload_string(frame->payload, "action");
    if (!lc_matrix_tools_action_is_valid(action)) {
        g_message("clawtilla: matrix.tool with no known action; refused");
        send_tool_result(self, frame->id, action, NULL, "invalid",
                         "action must be send, rooms, history, "
                         "media_download, media_upload or react");
        return;
    }

    tools = g_weak_ref_get(&self->matrix_tools);
    if (tools == NULL) {
        send_tool_result(self, frame->id, action, NULL, "unsupported",
                         "this agent has no Matrix channel on the "
                         "matrix-glib backend");
        return;
    }

    call = g_new0(MatrixToolCall, 1);
    g_weak_ref_init(&call->channel, self);
    call->queue = (self->queue != NULL) ? frame_queue_ref(self->queue) : NULL;
    call->id = g_strdup(frame->id);
    call->action = g_strdup(action);

    lc_matrix_tools_call_async(LC_MATRIX_TOOLS(tools), frame->payload, NULL,
                               on_matrix_tool_done, call);
}

/* ── call.*: being called, and calling (Since 0.50.0) ─────────── */

/* A frame about a call, best effort: a daemon that is not there has no
 * call either. */
static void
send_call_frame(LcClawtillaChannel *self,
                LcBridgeFrameKind   kind,
                JsonObject         *payload)
{
    g_autoptr(GError) error = NULL;

    if (self->connected && !send_frame(self, kind, NULL, payload, &error))
        g_warning("clawtilla: %s not sent: %s",
                  lc_bridge_frame_kind_to_string(kind), error->message);
}

static void
on_carrier_ring(LcCallCarrier *carrier, JsonObject *ring, gpointer user_data)
{
    (void)carrier;
    send_call_frame(user_data, LC_BRIDGE_FRAME_CALL_RING, ring);
}

static void
on_carrier_state(LcCallCarrier *carrier, JsonObject *state, gpointer user_data)
{
    (void)carrier;
    send_call_frame(user_data, LC_BRIDGE_FRAME_CALL_STATE, state);
}

/* What could not be begun has ended, and the daemon waits to hear it. */
static void
send_call_failed(LcClawtillaChannel *self, const gchar *call,
                 const gchar *reason)
{
    g_autoptr(JsonObject) state = json_object_new();

    json_object_set_string_member(state, "call", call != NULL ? call : "");
    json_object_set_string_member(state, "state", "left");
    json_object_set_string_member(state, "reason", reason);
    send_call_frame(self, LC_BRIDGE_FRAME_CALL_STATE, state);
}

static void
handle_call(LcClawtillaChannel *self, const LcBridgeFrame *frame)
{
    g_autoptr(GObject) object = g_weak_ref_get(&self->call_carrier);
    g_autoptr(GError) error = NULL;
    LcCallCarrier *carrier = (LcCallCarrier *)object;
    const gchar *call = payload_string(frame->payload, "call");
    const gchar *ring = payload_string(frame->payload, "ring");
    gboolean begun = TRUE;

    switch (frame->kind) {
    case LC_BRIDGE_FRAME_CALL_REFUSE:
        if (carrier != NULL)
            lc_call_carrier_refuse(carrier, ring,
                                   payload_string(frame->payload, "text"));
        return;
    case LC_BRIDGE_FRAME_CALL_LEAVE:
        /* With no id it would be every call. */
        if (carrier != NULL && call != NULL)
            lc_call_carrier_leave(carrier, call,
                                  payload_string(frame->payload, "reason"));
        return;
    case LC_BRIDGE_FRAME_CALL_JOIN:
        begun = carrier != NULL &&
                lc_call_carrier_join(carrier, call, ring, self->socket_path,
                                     payload_string(frame->payload, "token"),
                                     &error);
        break;
    case LC_BRIDGE_FRAME_CALL_PLACE: {
        JsonNode *video =
            frame->payload != NULL &&
            json_object_has_member(frame->payload, "video")
                ? json_object_get_member(frame->payload, "video") : NULL;

        begun = carrier != NULL &&
                lc_call_carrier_place(carrier, call,
                                      payload_string(frame->payload, "room"),
                                      payload_string(frame->payload, "user"),
                                      video != NULL &&
                                          JSON_NODE_HOLDS_VALUE(video) &&
                                          json_node_get_boolean(video),
                                      &error);
        break;
    }
    default:
        return;
    }
    if (!begun)
        send_call_failed(self, call, error != NULL
            ? error->message : "this agent has no channel that carries calls");
}

/* After a hello: every open flow's last snapshot, again. */
static void
resend_verifications(LcClawtillaChannel *self)
{
    GHashTableIter iter;
    gpointer value;

    g_hash_table_iter_init(&iter, self->verifications);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        g_autoptr(GError) error = NULL;

        send_frame(self, LC_BRIDGE_FRAME_MATRIX_VERIFICATION, NULL,
                   value, &error);
    }
}

static void
handle_frame(LcClawtillaChannel *self, const LcBridgeFrame *frame)
{
    switch (frame->kind) {
    case LC_BRIDGE_FRAME_CONTROL_WELCOME:
        g_info("clawtilla: daemon accepted agent '%s'", self->agent_id);
        self->reconnect_attempts = 0;
        break;

    case LC_BRIDGE_FRAME_CONTROL_PING: {
        g_autoptr(GError) error = NULL;

        if (!send_frame_full(self, LC_BRIDGE_FRAME_CONTROL_PONG, frame->id,
                             NULL, NULL, "keepalive answer", &error))
            g_warning("clawtilla: could not answer a keepalive: %s",
                      error->message);
        break;
    }

    case LC_BRIDGE_FRAME_CHAT_MESSAGE_IN:
        handle_chat_message(self, frame->payload);
        break;

    case LC_BRIDGE_FRAME_CHAT_REACTION:
        handle_chat_reaction(self, frame->payload);
        break;

    case LC_BRIDGE_FRAME_CHAT_CANCEL:
        handle_cancel(self, frame);
        break;

    case LC_BRIDGE_FRAME_CHAT_SESSION_DROP:
        handle_session_drop(self, frame);
        break;

    case LC_BRIDGE_FRAME_CHAT_SESSION_FORK:
        handle_session_fork(self, frame);
        break;

    case LC_BRIDGE_FRAME_MATRIX_VERIFY:
        handle_matrix_verify(self, frame);
        break;

    case LC_BRIDGE_FRAME_MATRIX_TOOL:
        handle_matrix_tool(self, frame);
        break;

    case LC_BRIDGE_FRAME_CALL_JOIN:
    case LC_BRIDGE_FRAME_CALL_PLACE:
    case LC_BRIDGE_FRAME_CALL_REFUSE:
    case LC_BRIDGE_FRAME_CALL_LEAVE:
        handle_call(self, frame);
        break;

    case LC_BRIDGE_FRAME_CONTROL_ERROR: {
        const gchar *message = "unspecified";

        if (frame->payload != NULL &&
            json_object_has_member(frame->payload, "message"))
            message = json_object_get_string_member(frame->payload, "message");

        g_warning("clawtilla: daemon reported an error: %s", message);
        break;
    }

    case LC_BRIDGE_FRAME_CONTROL_BYE:
        g_info("clawtilla: daemon closed the connection");
        self->connected = FALSE;
        break;

    case LC_BRIDGE_FRAME_UNKNOWN:
    default:
        /*
         * Forward compatibility: a newer daemon may send kinds this build
         * has never heard of.  Ignoring them keeps an old agent working
         * against a new daemon, which is the whole reason the codec reports
         * unknown kinds instead of failing.
         */
        break;
    }
}

/*
 * Every line read is wiped before it is freed, whatever became of it --
 * handled, unparseable, undecodable, over the limit: a matrix.verify
 * carries the account's password, and a malformed or oversized one must
 * not leave it in freed memory either (VENTURE #595 review).  The NUL
 * read_line() added is part of the allocation and goes too.  json-glib's
 * own scanner copies of a parsed line cannot be reached from here; the
 * parsed tree's copy of a password is wiped by wipe_parsed_password().
 * The reader is ours since VENTURE #830 (on_chunk_read()): the bytes a
 * read lands in and a line's partial bytes are wiped as they are used,
 * which closes the GBufferedInputStream ring buffer VENTURE #605 named
 * as out of reach.
 */
static void
line_release(gchar *line, gsize length)
{
    wipe_buffer("line", line, length + 1);
    g_free(line);
}

/*
 * The parsed tree's copy of a password, wiped in place before the parser
 * frees it (VENTURE #605).  take_password() does this for a matrix.verify
 * that decoded and reached its handler; a line that parsed but did not
 * decode (no kind, a wrong version), or a frame of another kind that
 * carried one, kept its "payload.password" string in the tree and freed
 * it unwiped.  Only that one place, read without recursion: a deep tree
 * is not walked on the strength of a line from the socket.
 */
static void
wipe_parsed_password(JsonNode *root)
{
    JsonObject *obj;
    JsonNode *payload;
    JsonNode *password;
    gchar *inside;

    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
        return;
    obj = json_node_get_object(root);
    payload = obj != NULL ? json_object_get_member(obj, "payload") : NULL;
    if (payload == NULL || !JSON_NODE_HOLDS_OBJECT(payload))
        return;
    obj = json_node_get_object(payload);
    password = obj != NULL ? json_object_get_member(obj, "password") : NULL;
    if (password == NULL || !JSON_NODE_HOLDS_VALUE(password) ||
        json_node_get_value_type(password) != G_TYPE_STRING)
        return;
    inside = (gchar *)json_node_get_string(password);
    if (inside != NULL)
        wipe_buffer("password", inside, strlen(inside));
}

/* Peak bytes held for one line, for the test seam. */
static gsize read_peak_buffered;

/*
 * One complete line from the socket, without its newline: parsed,
 * handed to handle_frame(), and wiped.  Takes @line.
 */
static void
process_line(
    LcClawtillaChannel *self,
    gchar              *line,
    gsize               length
){
    if (length > 0) {
        g_autoptr(JsonParser) parser = json_parser_new();
        g_autoptr(GError) parse_error = NULL;

        if (json_parser_load_from_data(parser, line, (gssize)length,
                                       &parse_error)) {
            LcBridgeFrame frame;

            if (lc_bridge_proto_decode(json_parser_get_root(parser), &frame,
                                       &parse_error)) {
                handle_frame(self, &frame);
            } else
                g_warning("clawtilla: undecodable frame: %s",
                          parse_error->message);
        } else {
            /*
             * A malformed line is skipped rather than fatal.  One corrupt
             * frame should not take down an agent that is otherwise fine,
             * and the next line is very likely well-formed.
             */
            g_warning("clawtilla: unparseable frame: %s",
                      parse_error->message);
        }
        wipe_parsed_password(json_parser_get_root(parser));
    }

    line_release(line, length);
}

/*
 * The read finished with an error or the end of the stream: what is
 * held of a partial line goes (wiped), and the channel reconnects.
 */
static void
read_ended(
    LcClawtillaChannel *self,
    GError             *error
){
    if (self->inbuf != NULL && self->inbuf->len > 0) {
        wipe_buffer("partial", self->inbuf->data, self->inbuf->len);
        g_byte_array_set_size(self->inbuf, 0);
    }

    if (error != NULL) {
        if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            g_warning("clawtilla: read failed: %s", error->message);
            self->connected = FALSE;
            g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed",
                                  FALSE);
            schedule_reconnect(self);
        }
        return;
    }

    /* Clean end of stream: the daemon went away. */
    if (!self->shutting_down) {
        g_info("clawtilla: daemon disconnected");
        self->connected = FALSE;
        g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed",
                              FALSE);
        schedule_reconnect(self);
    }
}

/*
 * on_chunk_read:
 *
 * Bytes from the socket, split into lines here (VENTURE #830).  The
 * read used to be g_data_input_stream_read_line_async(), which grows its
 * buffer until it finds a newline, and MAX_FRAME_BYTES was then checked
 * on the finished line -- a cap on memory already committed, so a
 * daemon (or anything holding the socket) sending one endless line had
 * the agent hold all of it.  Now no more than MAX_FRAME_BYTES of a line
 * is ever kept: past it, what is held is wiped and dropped, and the rest
 * of that line is discarded as it arrives, up to its newline.
 */
static void
on_chunk_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
    LcClawtillaChannel *self = user_data;
    g_autoptr(GError) error = NULL;
    gssize n;
    guint generation;
    gsize start = 0;
    gsize i;

    n = g_input_stream_read_finish(G_INPUT_STREAM(source), result, &error);
    /* A cancelled read may outlive the channel: touch nothing of it. */
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        return;
    /* A read of a connection since replaced: the buffers are the new
     * connection's now. */
    if (G_INPUT_STREAM(source) != self->input)
        return;
    if (n <= 0) {
        read_ended(self, error);
        return;
    }

    generation = self->read_generation;
    for (i = 0; i < (gsize)n; i++) {
        gsize piece;

        if (self->chunk[i] != '\n')
            continue;
        piece = i - start;
        if (self->discarding) {
            /* The end of an oversized line: drop it and read on. */
            self->discarding = FALSE;
        } else {
            gchar *line;
            gsize length = self->inbuf->len + piece;

            if (length > MAX_FRAME_BYTES) {
                g_warning("clawtilla: ignoring a %" G_GSIZE_FORMAT " byte "
                          "frame; the limit is %d", length, MAX_FRAME_BYTES);
                wipe_buffer("line", self->inbuf->data, self->inbuf->len);
                g_byte_array_set_size(self->inbuf, 0);
            } else {
                line = g_malloc(length + 1);
                if (self->inbuf->len > 0)
                    memcpy(line, self->inbuf->data, self->inbuf->len);
                memcpy(line + self->inbuf->len, self->chunk + start, piece);
                line[length] = '\0';
                wipe_buffer("partial", self->inbuf->data, self->inbuf->len);
                g_byte_array_set_size(self->inbuf, 0);
                process_line(self, line, length);
                /* The frame may have ended this connection. */
                if (generation != self->read_generation ||
                    self->input == NULL) {
                    wipe_buffer("chunk", self->chunk + i, (gsize)n - i);
                    return;
                }
            }
        }
        start = i + 1;
    }

    /* What is left is the start of a line still arriving. */
    if (start < (gsize)n && !self->discarding) {
        gsize piece = (gsize)n - start;

        if (self->inbuf->len + piece > MAX_FRAME_BYTES) {
            g_warning("clawtilla: ignoring a frame over the %d byte limit",
                      MAX_FRAME_BYTES);
            wipe_buffer("line", self->inbuf->data, self->inbuf->len);
            g_byte_array_set_size(self->inbuf, 0);
            self->discarding = TRUE;
        } else {
            g_byte_array_append(self->inbuf, self->chunk + start, piece);
            if (self->inbuf->len > read_peak_buffered)
                read_peak_buffered = self->inbuf->len;
        }
    }
    wipe_buffer("chunk", self->chunk, (gsize)n);
    start_read(self);
}

static void
start_read(LcClawtillaChannel *self)
{
    if (self->input == NULL || self->shutting_down)
        return;

    g_input_stream_read_async(self->input, self->chunk, READ_CHUNK_BYTES,
                              G_PRIORITY_DEFAULT, self->conn_cancellable,
                              on_chunk_read, self);
}

/* ── Connecting ──────────────────────────────────────────────────── */

/*
 * The connection's close has finished.  Nothing is waiting on it: the
 * outcome of closing a connection being let go of is not worth a word.
 */
static void
on_connection_closed(GObject      *source,
                     GAsyncResult *result,
                     gpointer      user_data)
{
    GSocketConnection *connection = user_data;

    g_io_stream_close_finish(G_IO_STREAM(source), result, NULL);
    g_object_unref(connection);
}

/*
 * Closes @connection without waiting on it (VENTURE #340).  The close
 * holds its own reference to the connection until it completes, so the
 * caller may drop its reference at once.
 */
static void
close_connection_async(GSocketConnection *connection)
{
    g_io_stream_close_async(G_IO_STREAM(connection), G_PRIORITY_DEFAULT,
                            NULL, on_connection_closed,
                            g_object_ref(connection));
}

/*
 * Lets go of a connect in flight: it is cancelled, and its completion
 * (on_connected()) only cleans up after it.  No-op without one.
 */
static void
abandon_connect(LcClawtillaChannel *self)
{
    ConnectAttempt *attempt = self->connecting;

    if (attempt == NULL)
        return;

    self->connecting = NULL;
    attempt->channel = NULL;

    if (attempt->timeout_id != 0) {
        lc_source_remove(attempt->timeout_id);
        attempt->timeout_id = 0;
    }

    g_cancellable_cancel(attempt->cancellable);
}

/*
 * Lets go of the connection.  A connect still in flight is abandoned.
 * The queue is closed first, so every frame still pending fails with
 * G_IO_ERROR_CANCELLED (its callback runs from the queue's done idle),
 * and the connection's cancellable stops the pending read, whose callback
 * then touches nothing.  The connection itself is closed asynchronously.
 */
static void
drop_connection(LcClawtillaChannel *self)
{
    abandon_connect(self);

    if (self->queue != NULL) {
        frame_queue_close(self->queue);
        g_clear_pointer(&self->queue, frame_queue_unref);
    }

    if (self->conn_cancellable != NULL) {
        g_cancellable_cancel(self->conn_cancellable);
        g_clear_object(&self->conn_cancellable);
    }

    g_clear_object(&self->input);
    self->read_generation++;
    if (self->inbuf != NULL && self->inbuf->len > 0) {
        wipe_buffer("partial", self->inbuf->data, self->inbuf->len);
        g_byte_array_set_size(self->inbuf, 0);
    }
    self->discarding = FALSE;

    if (self->connection != NULL) {
        close_connection_async(self->connection);
        g_clear_object(&self->connection);
    }

    self->connected = FALSE;
}

/*
 * A write failed, or the queue went over its cap (@what says which, for
 * the one warning): the queue has already failed every frame it held and
 * closed itself.  The channel is down the same way a failed read leaves
 * it -- marked disconnected, connection-changed(FALSE) said once, and a
 * reconnect scheduled -- and the dead connection is let go now rather
 * than at the next connect, so its read stops too.
 */
static void
on_queue_broken(LcClawtillaChannel *self,
                FrameQueue         *queue,
                const gchar        *what,
                const GError       *error)
{
    gboolean was_connected;

    if (self->queue != queue)
        return;

    was_connected = self->connected;
    g_warning("clawtilla: %s: %s", what, error->message);

    drop_connection(self);

    if (was_connected)
        g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", FALSE);

    schedule_reconnect(self);
}

/*
 * The hello is on the wire (or is not): connect_async's answer.  A hello
 * that could not be written left the channel down with a reconnect
 * scheduled, which is the same "not up yet, will keep trying" success a
 * daemon that refused the connection gets; with reconnection off it is
 * the error.
 */
static void
on_hello_written(GObject      *source,
                 GAsyncResult *result,
                 gpointer      user_data)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(source);
    g_autoptr(GTask) task = G_TASK(user_data);
    g_autoptr(GError) error = NULL;

    if (g_task_propagate_boolean(G_TASK(result), &error)) {
        g_task_return_boolean(task, TRUE);
        return;
    }

    if (self->reconnect_backoff > 0 && !self->shutting_down) {
        g_info("clawtilla: hello not delivered (%s); will keep trying",
               error->message);
        g_task_return_boolean(task, TRUE);
        return;
    }

    g_task_return_error(task, g_steal_pointer(&error));
}

/*
 * The socket is connected: sets up the read side and the frame queue,
 * queues the hello and says the channel is up.  With @connect_task
 * (nullable, not consumed) given, it is answered by on_hello_written()
 * once the hello has been written or has failed -- and a hello that
 * failed to write has already marked the channel down and scheduled the
 * reconnect (on_queue_broken()).
 */
static void
connect_established(LcClawtillaChannel *self,
                    GSocketConnection  *connection,
                    GTask              *connect_task)
{
    g_autoptr(GTask) hello_task = NULL;
    g_autoptr(GError) hello_error = NULL;

    self->connection = connection;
    self->conn_cancellable = g_cancellable_new();

    self->input = g_object_ref(
        g_io_stream_get_input_stream(G_IO_STREAM(self->connection)));
    if (self->inbuf == NULL)
        self->inbuf = g_byte_array_new();
    g_byte_array_set_size(self->inbuf, 0);
    if (self->chunk == NULL)
        self->chunk = g_malloc(READ_CHUNK_BYTES);
    self->discarding = FALSE;

    self->queue = frame_queue_new(
        self,
        g_io_stream_get_output_stream(G_IO_STREAM(self->connection)),
        self->conn_cancellable,
        self->max_queued_bytes);

    if (connect_task != NULL)
        hello_task = g_task_new(self, NULL, on_hello_written,
                                g_object_ref(connect_task));

    /*
     * The hello heads a fresh queue: it is the first frame out.  It can
     * only fail to queue if it would not serialise, which leaves nothing
     * to talk to the daemon with; that is handled as a failed write.
     */
    if (!send_hello(self, hello_task, &hello_error)) {
        g_warning("clawtilla: hello not sent: %s", hello_error->message);
        drop_connection(self);
        schedule_reconnect(self);
        if (hello_task != NULL)
            g_task_return_error(hello_task, g_steal_pointer(&hello_error));
        return;
    }

    /*
     * A daemon that accepts and closes at once can fail the hello's write
     * inside send_hello().  on_queue_broken() has then let the link go and
     * scheduled the reconnect; saying "connected" here left the agent up
     * and unreachable, with a read on nothing (VENTURE #1002).
     */
    if (self->queue == NULL)
        return;

    self->connected = TRUE;
    start_read(self);

    /*
     * The daemon is restarted whenever its config changes, and a frame
     * sent while it was away is gone -- so an agent still running on a
     * fallback says so again on every new connection.  The state is a
     * level, not an edge: the daemon learning it late is fine, never
     * learning it is the bug.
     */
    if (self->failover != NULL) {
        g_autoptr(GError) failover_error = NULL;

        send_frame(self, LC_BRIDGE_FRAME_AGENT_FAILOVER, NULL,
                   self->failover, &failover_error);
    }

    /* What other channels have running or waiting here, likewise. */
    {
        GHashTableIter iter;
        gpointer turn;

        g_hash_table_iter_init(&iter, self->channel_turns);
        while (g_hash_table_iter_next(&iter, NULL, &turn))
            send_frame(self, LC_BRIDGE_FRAME_CHAT_TURN, NULL, turn, NULL);
    }

    /* Open verifications, likewise: a level the daemon must not miss. */
    resend_verifications(self);

    /* Either of those writes may have found the link gone, likewise. */
    if (self->connected)
        g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", TRUE);
}

/*
 * The socket could not be connected (refused, absent, timed out).  For a
 * connect_async caller (@connect_task, nullable, not consumed): a daemon
 * that is not up yet is not a startup failure.  The agent and the daemon
 * are separate services and either may start first, so the channel
 * schedules a retry and reports success -- the alternative is an agent
 * that refuses to run because its orchestrator is a second behind.  With
 * reconnection off it is the caller's error.  A reconnect attempt just
 * tries again later.
 */
static void
connect_failed(LcClawtillaChannel *self,
               GTask              *connect_task,
               GError             *error)
{
    if (connect_task == NULL) {
        g_debug("clawtilla: reconnect attempt %u failed: %s",
                self->reconnect_attempts, error->message);
        schedule_reconnect(self);
        return;
    }

    if (self->reconnect_backoff > 0 && !self->shutting_down) {
        g_info("clawtilla: daemon not reachable yet (%s); will keep trying",
               error->message);
        schedule_reconnect(self);
        g_task_return_boolean(connect_task, TRUE);
        return;
    }

    g_task_return_error(connect_task, g_error_copy(error));
}

static void
connect_attempt_free(ConnectAttempt *attempt)
{
    g_assert(attempt->timeout_id == 0);

    g_clear_object(&attempt->cancellable);
    g_clear_object(&attempt->task);
    g_free(attempt);
}

/*
 * The connect's deadline: the attempt is cancelled and marked timed out,
 * and on_connected() reports it as a failed connect.
 */
static gboolean
on_connect_timeout(gpointer user_data)
{
    ConnectAttempt *attempt = user_data;

    attempt->timeout_id = 0;
    attempt->timed_out = TRUE;
    g_cancellable_cancel(attempt->cancellable);

    return G_SOURCE_REMOVE;
}

/*
 * The attempt is over, one way or the other: @connection (transfer full,
 * nullable) is the dialled socket, or %NULL with @error saying why.
 * Runs on the main context the connect was started from, and frees the
 * attempt.  Reached from on_connected(), and from on_token_read() when
 * the attempt ended before it dialled.
 */
static void
attempt_complete(ConnectAttempt    *attempt,
                 GSocketConnection *connection_in,
                 GError            *error_in)
{
    LcClawtillaChannel *self = attempt->channel;
    g_autoptr(GSocketConnection) connection = connection_in;
    g_autoptr(GError) error = error_in;
    g_autoptr(GTask) task = g_steal_pointer(&attempt->task);

    /* Abandoned: the channel was dropped, disconnected or disposed. */
    if (self == NULL) {
        if (connection != NULL)
            close_connection_async(connection);
        if (task != NULL)
            g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                    "the clawtilla connect was abandoned");
        connect_attempt_free(attempt);
        return;
    }

    g_assert(self->connecting == attempt);
    self->connecting = NULL;

    if (attempt->timeout_id != 0) {
        lc_source_remove(attempt->timeout_id);
        attempt->timeout_id = 0;
    }

    /* The deadline cancelled it; a connect that won the race still counts. */
    if (connection == NULL && attempt->timed_out) {
        g_clear_error(&error);
        g_set_error(&error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                    "connect timed out after %u ms", self->connect_timeout_ms);
    }

    if (connection == NULL) {
        g_prefix_error(&error, "clawtilla socket %s: ", self->socket_path);
        connect_failed(self, task, error);
        connect_attempt_free(attempt);
        return;
    }

    connect_established(self, g_steal_pointer(&connection), task);

    if (task == NULL && self->connected)
        g_info("clawtilla: reconnected as '%s'", self->agent_id);

    connect_attempt_free(attempt);
}

/* The async connect is done; see attempt_complete(). */
static void
on_connected(GObject      *source,
             GAsyncResult *result,
             gpointer      user_data)
{
    GSocketConnection *connection;
    GError *error = NULL;

    connection = g_socket_client_connect_finish(G_SOCKET_CLIENT(source),
                                                result, &error);
    attempt_complete(user_data, connection, error);
}

/* Dials the daemon for @attempt; the outcome arrives in on_connected(). */
static void
connect_dial(LcClawtillaChannel *self, ConnectAttempt *attempt)
{
    g_autoptr(GSocketClient) client = NULL;
    g_autoptr(GSocketConnectable) address = NULL;

    if (self->connectable != NULL)
        address = g_object_ref(self->connectable);
    else
        address = G_SOCKET_CONNECTABLE(
            g_unix_socket_address_new(self->socket_path));

    /*
     * No g_socket_client_set_timeout(): it would outlive the connect as
     * the link's I/O timeout (see ConnectAttempt).  The attempt's own
     * timer is the deadline.
     */
    client = g_socket_client_new();

    /* The client is held by the operation until on_connected() runs. */
    g_socket_client_connect_async(client, address, attempt->cancellable,
                                  on_connected, attempt);
}

/* Wipes a token before freeing it: it is a shared secret. */
static void
token_free_wiped(gpointer data)
{
    gchar *token = data;

    if (token == NULL)
        return;
    memset(token, 0, strlen(token));
    g_free(token);
}

/*
 * Worker thread: reads the token file (VENTURE #399).  It used to be
 * read with g_file_get_contents() during channel setup on the caller's
 * thread, which in embedded mode is the host's main loop -- a token on a
 * hung NFS or FUSE mount, or a FIFO, stalled the host.  A read that
 * never returns leaves this thread blocked; the task returns on cancel,
 * so the attempt's deadline still ends the connect.
 */
static void
token_read_thread(GTask        *task,
                  gpointer      source_object,
                  gpointer      task_data,
                  GCancellable *cancellable)
{
    const gchar *path = task_data;
    gchar *contents = NULL;
    GError *error = NULL;

    (void)source_object;
    (void)cancellable;

    if (!lc_guarded_get_contents(path, LC_GUARDED_TEXT_MAX, &contents, NULL,
                                 &error)) {
        g_task_return_error(task, error);
        return;
    }

    g_strstrip(contents);
    g_task_return_pointer(task, contents, token_free_wiped);
}

/*
 * The token file has been read (or the attempt ended while it was).
 * Applies the token and dials.  A failed read is not fatal, as before:
 * the daemon may not require a token, and failing over a missing one
 * would be worse than being turned away at the handshake with a clear
 * message.  The previous token, if any, is kept.
 */
static void
on_token_read(GObject      *source,
              GAsyncResult *result,
              gpointer      user_data)
{
    ConnectAttempt *attempt = user_data;
    LcClawtillaChannel *self = attempt->channel;
    GError *error = NULL;
    gchar *token;

    (void)source;

    token = g_task_propagate_pointer(G_TASK(result), &error);

    /* Abandoned, or out of time: nothing was dialled. */
    if (self == NULL || attempt->timed_out) {
        token_free_wiped(token);
        if (error == NULL)
            error = g_error_new(G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                "the clawtilla connect was cancelled");
        attempt_complete(attempt, NULL, error);
        return;
    }

    if (token != NULL) {
        lc_clawtilla_channel_set_token(self, token);
        token_free_wiped(token);
        self->token_file_warned = FALSE;
    } else {
        /* Once per run of failures, not on every reconnect. */
        if (!self->token_file_warned)
            g_warning("Clawtilla token file %s: %s",
                      self->token_file, error->message);
        self->token_file_warned = TRUE;
        g_clear_error(&error);
    }

    connect_dial(self, attempt);
}

/*
 * Starts dialling the daemon (VENTURE #340).  Nothing here waits: the
 * outcome arrives in on_connected().  @connect_task (nullable, not
 * consumed) is connect_async's caller, answered once the hello is out or
 * the connect has failed.  The previous connection is let go of first.
 * Never called while a connect is in flight.
 *
 * With a token file, the file is read first, on a worker (VENTURE #399),
 * on every connect so a token the daemon rotated is picked up by the
 * next reconnect.  The deadline covers the read and the dial together.
 */
static void
connect_begin(LcClawtillaChannel *self, GTask *connect_task)
{
    ConnectAttempt *attempt;

    g_assert(self->connecting == NULL);

    drop_connection(self);

    attempt = g_new0(ConnectAttempt, 1);
    attempt->channel = self;
    attempt->cancellable = g_cancellable_new();
    attempt->task = (connect_task != NULL) ? g_object_ref(connect_task)
                                           : NULL;
    attempt->timeout_id = lc_timeout_add(self->connect_timeout_ms,
                                         on_connect_timeout, attempt);
    self->connecting = attempt;

    if (self->token_file != NULL) {
        GTask *read;

        read = g_task_new(NULL, attempt->cancellable, on_token_read,
                          attempt);
        g_task_set_source_tag(read, connect_begin);
        g_task_set_return_on_cancel(read, TRUE);
        g_task_set_task_data(read, g_strdup(self->token_file), g_free);
        g_task_run_in_thread(read, token_read_thread);
        g_object_unref(read);
        return;
    }

    connect_dial(self, attempt);
}

static gboolean
on_reconnect_timeout(gpointer user_data)
{
    LcClawtillaChannel *self = user_data;

    self->reconnect_source_id = 0;

    /* Never a second connect beside one in flight. */
    if (self->shutting_down || self->connecting != NULL)
        return G_SOURCE_REMOVE;

    /* A hello that then fails to write reconnects via on_queue_broken(). */
    connect_begin(self, NULL);

    return G_SOURCE_REMOVE;
}

/*
 * Reconnection matters more here than for most channels: the daemon is
 * restarted whenever its configuration changes, and an agent that gave up
 * after the first drop would sit idle until somebody noticed.
 *
 * The delay doubles and is capped, so a daemon that is down for an hour
 * does not mean an hour of connection attempts every few seconds.
 */
static void
schedule_reconnect(LcClawtillaChannel *self)
{
    guint delay;

    if (self->shutting_down || self->reconnect_backoff == 0)
        return;

    if (self->reconnect_source_id != 0)
        return;

    delay = self->reconnect_backoff << MIN(self->reconnect_attempts, 6);
    delay = MIN(delay, RECONNECT_BACKOFF_CAP_SECONDS);

    self->reconnect_attempts++;
    self->reconnect_source_id =
        lc_timeout_add_seconds(delay, on_reconnect_timeout, self);
}

/* ── LcChannel implementation ────────────────────────────────────── */

static const gchar *
clawtilla_channel_get_id(LcChannel *channel)
{
    (void)channel;
    return "clawtilla";
}

static const gchar *
clawtilla_channel_get_display_name(LcChannel *channel)
{
    (void)channel;
    return "clawtilla";
}

static gboolean
clawtilla_channel_is_connected(LcChannel *channel)
{
    return LC_CLAWTILLA_CHANNEL(channel)->connected;
}

static void
clawtilla_channel_connect_async(LcChannel          *channel,
                                GCancellable       *cancellable,
                                GAsyncReadyCallback callback,
                                gpointer            user_data)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(channel);
    g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);

    self->shutting_down = FALSE;

    /*
     * A connect already in flight is never doubled (VENTURE #340).  A
     * reconnect's attempt answers to nobody, so this caller takes it
     * over; one some other caller is waiting on is that caller's.
     */
    if (self->connecting != NULL) {
        if (self->connecting->task == NULL) {
            self->connecting->task = g_object_ref(task);
            return;
        }

        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PENDING,
                                "a clawtilla connect is already in progress");
        return;
    }

    /* This connect supersedes a scheduled reconnect. */
    if (self->reconnect_source_id != 0) {
        lc_source_remove(self->reconnect_source_id);
        self->reconnect_source_id = 0;
    }

    /*
     * Answered from on_connected(): once the hello is out, or when the
     * connect fails (connect_failed() says how).
     */
    connect_begin(self, task);
}

static gboolean
clawtilla_channel_connect_finish(LcChannel     *channel,
                                 GAsyncResult  *result,
                                 GError       **error)
{
    (void)channel;
    return g_task_propagate_boolean(G_TASK(result), error);
}

/*
 * The end of a disconnect: the bye was written, failed, or ran out of
 * time.  Everything still queued fails with G_IO_ERROR_CANCELLED here.
 */
static void
finish_disconnect(LcClawtillaChannel *self, GTask *task)
{
    if (self->bye_timeout_id != 0) {
        lc_source_remove(self->bye_timeout_id);
        self->bye_timeout_id = 0;
    }

    /*
     * A write that failed while the bye was being queued may have
     * scheduled a reconnect before the disconnect began: not after one.
     */
    if (self->reconnect_source_id != 0) {
        lc_source_remove(self->reconnect_source_id);
        self->reconnect_source_id = 0;
    }

    /* Abandons a connect still in flight, too. */
    drop_connection(self);

    g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", FALSE);
    g_task_return_boolean(task, TRUE);
}

static void
on_bye_written(GObject      *source,
               GAsyncResult *result,
               gpointer      user_data)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(source);
    g_autoptr(GTask) task = G_TASK(user_data);

    /* Written or not, we are closing: the outcome is not worth a word. */
    (void)result;

    finish_disconnect(self, task);
}

/*
 * The bye did not reach the socket in time: the daemon is not reading.
 * Closing the connection fails the bye, and on_bye_written() finishes.
 */
static gboolean
on_bye_timeout(gpointer user_data)
{
    LcClawtillaChannel *self = user_data;

    self->bye_timeout_id = 0;
    drop_connection(self);

    return G_SOURCE_REMOVE;
}

static void
clawtilla_channel_disconnect_async(LcChannel          *channel,
                                   GCancellable       *cancellable,
                                   GAsyncReadyCallback callback,
                                   gpointer            user_data)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(channel);
    g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
    g_autoptr(GTask) bye_task = NULL;

    if (self->reconnect_source_id != 0) {
        lc_source_remove(self->reconnect_source_id);
        self->reconnect_source_id = 0;
    }

    /*
     * Say goodbye before closing, so the daemon can mark the agent stopped
     * rather than waiting for a keepalive to time out and reporting it as a
     * crash.  The bye queues behind whatever is still going out, and the
     * close waits for it -- at most DISCONNECT_FLUSH_MS, since a daemon
     * that is not reading would otherwise hold the disconnect forever.  A
     * failure here is not worth surfacing: we are closing anyway.
     */
    if (self->connected && !self->shutting_down) {
        g_autoptr(GError) error = NULL;

        bye_task = g_task_new(self, NULL, on_bye_written, g_object_ref(task));

        if (send_frame_full(self, LC_BRIDGE_FRAME_CONTROL_BYE, NULL, NULL,
                            bye_task, NULL, &error))
        {
            /* Nothing goes out after the bye. */
            self->shutting_down = TRUE;
            self->connected = FALSE;
            self->bye_timeout_id = lc_timeout_add(DISCONNECT_FLUSH_MS,
                                                  on_bye_timeout, self);
            return;
        }

        /* Not queued: on_bye_written() finishes all the same. */
        self->shutting_down = TRUE;
        g_task_return_error(bye_task, g_steal_pointer(&error));
        return;
    }

    self->shutting_down = TRUE;
    finish_disconnect(self, task);
}

static gboolean
clawtilla_channel_disconnect_finish(LcChannel     *channel,
                                    GAsyncResult  *result,
                                    GError       **error)
{
    (void)channel;
    return g_task_propagate_boolean(G_TASK(result), error);
}

static void
clawtilla_channel_send_message_async(LcChannel          *channel,
                                     LcOutboundMessage  *message,
                                     GCancellable       *cancellable,
                                     GAsyncReadyCallback callback,
                                     gpointer            user_data)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(channel);
    g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
    g_autoptr(JsonObject) payload = json_object_new();
    g_autoptr(GError) error = NULL;
    const gchar *body;
    const gchar *room;
    const gchar *thread;
    const gchar *html;

    body   = lc_outbound_message_get_body(message);
    room   = lc_outbound_message_get_target_room(message);
    thread = lc_outbound_message_get_thread_id(message);
    html   = lc_outbound_message_get_html_body(message);

    if (body != NULL)
        json_object_set_string_member(payload, "body", body);
    if (room != NULL)
        json_object_set_string_member(payload, "room_id", room);
    if (thread != NULL)
        json_object_set_string_member(payload, "thread_id", thread);
    if (html != NULL)
        json_object_set_string_member(payload, "html_body", html);

    json_object_set_string_member(payload, "sender", self->agent_id);

    if (self->agent_name != NULL)
        json_object_set_string_member(payload, "sender_name", self->agent_name);

    /*
     * A failed turn says so (0.32.1): the daemon settles a task on the
     * last reply of a turn, and without this an expired login's error
     * text was settled as the task's completed result.
     */
    if (lc_outbound_message_get_failure(message) != NULL) {
        json_object_set_boolean_member(payload, "failed", TRUE);
        json_object_set_string_member(payload, "failure",
                                      lc_outbound_message_get_failure(message));
    }

    /*
     * One part of a reply in parts says which one it is, so the daemon
     * knows which frame ends the turn.  A whole reply carries neither.
     */
    if (lc_outbound_message_get_segment_count(message) > 0) {
        json_object_set_int_member(payload, "segment",
            (gint64)lc_outbound_message_get_segment_index(message));
        json_object_set_int_member(payload, "segments",
            (gint64)lc_outbound_message_get_segment_count(message));
    }

    /*
     * Queued, not written: @task completes from the queue once this frame
     * is in the socket, or with the error that kept it out (a write
     * error, G_IO_ERROR_NO_SPACE when the queue went over its bound, or
     * G_IO_ERROR_CANCELLED on disconnect and dispose).
     */
    if (!send_frame_full(self, LC_BRIDGE_FRAME_CHAT_MESSAGE_OUT, NULL,
                         payload, task, NULL, &error))
        g_task_return_error(task, g_steal_pointer(&error));
}

static gboolean
clawtilla_channel_send_message_finish(LcChannel     *channel,
                                      GAsyncResult  *result,
                                      GError       **error)
{
    (void)channel;
    return g_task_propagate_boolean(G_TASK(result), error);
}

/* One chat.typing frame.  @cli_session and @ended are left out when unset. */
static void
send_typing(LcClawtillaChannel *self,
            const gchar        *room_id,
            gboolean            typing,
            const gchar        *cli_session,
            const gchar        *ended)
{
    g_autoptr(JsonObject) payload = NULL;
    g_autoptr(GError) error = NULL;

    if (!self->connected)
        return;

    payload = json_object_new();

    if (room_id != NULL)
        json_object_set_string_member(payload, "room_id", room_id);

    json_object_set_string_member(payload, "sender", self->agent_id);
    json_object_set_boolean_member(payload, "typing", typing);

    if (cli_session != NULL && *cli_session != '\0')
        json_object_set_string_member(payload, "cli_session", cli_session);

    if (ended != NULL && *ended != '\0')
        json_object_set_string_member(payload, "ended", ended);

    /*
     * Best effort.  A typing indicator that failed to send is not worth
     * telling anybody about, and definitely not worth failing a turn over.
     */
    send_frame(self, LC_BRIDGE_FRAME_CHAT_TYPING, NULL, payload, &error);
}

/**
 * lc_clawtilla_channel_set_typing_with_session:
 * @self: an #LcClawtillaChannel
 * @room_id: (nullable): the room
 * @typing: whether a turn is running there
 * @cli_session: (nullable): the CLI session the turn runs in, already
 *   saved with its session; %NULL to say nothing about it
 *
 * The typing indicator, naming the CLI session the turn runs in
 * (`cli_session`, Since 0.34.1, VENTURE #230).  clawtilla keeps it on
 * the turn's record, and a restart that cuts the turn sends a short note
 * into the same room to carry it on, rather than the message again --
 * which only works if this agent resumes that session after its own
 * restart, so name only a session that has been saved.
 */
void
lc_clawtilla_channel_set_typing_with_session(LcClawtillaChannel *self,
                                             const gchar        *room_id,
                                             gboolean            typing,
                                             const gchar        *cli_session)
{
    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    send_typing(self, room_id, typing, typing ? cli_session : NULL, NULL);
}

/**
 * lc_clawtilla_channel_end_typing:
 * @self: an #LcClawtillaChannel
 * @room_id: (nullable): the room
 * @ended: (nullable): how the turn ended, or %NULL when there is nothing
 *   to say about it
 *
 * Drops the typing indicator and says how the turn ended, as `ended` on
 * the same `chat.typing` frame (VENTURE #975).  On that frame because it
 * is the one that ends the turn: clawtilla settles the turn on it, so a
 * frame of its own could arrive once the turn's room is somebody else's.
 * %LC_CLAWTILLA_ENDED_STOP_HOOK_CAPPED is the only value so far.  A
 * daemon that does not know the member reads an ordinary end.
 *
 * Since: 0.46.2
 */
void
lc_clawtilla_channel_end_typing(LcClawtillaChannel *self,
                                const gchar        *room_id,
                                const gchar        *ended)
{
    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    send_typing(self, room_id, FALSE, NULL, ended);
}

static void
clawtilla_channel_set_typing(LcChannel   *channel,
                             const gchar *room_id,
                             gboolean     typing)
{
    lc_clawtilla_channel_set_typing_with_session(LC_CLAWTILLA_CHANNEL(channel),
                                                 room_id, typing, NULL);
}

/*
 * One step of the turn that is running, out to clawtilla.
 *
 * The room matters more here than anywhere else on this channel.  An
 * agent runs a turn per room and can be mid-turn in three at once, so a
 * step with no room is a step clawtilla has to guess a home for -- and
 * the wrong guess puts one conversation's tool calls in another's
 * transcript, where they read as the agent having done something it was
 * never asked to do.  The room round-trips the same way the typing
 * frame's does.
 */
static void
clawtilla_channel_send_step(LcChannel        *channel,
                            const gchar      *room_id,
                            const LcTurnStep *step)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(channel);
    g_autoptr(JsonObject) payload = json_object_new();
    g_autoptr(GError) error = NULL;
    LcTurnStep *mutable_step = (LcTurnStep *)step;
    const gchar *text;
    const gchar *tool;
    const gchar *detail;

    if (!self->connected)
        return;

    if (room_id != NULL)
        json_object_set_string_member(payload, "room_id", room_id);

    json_object_set_string_member(payload, "sender", self->agent_id);
    json_object_set_string_member(
        payload, "kind",
        lc_turn_step_kind_to_string(lc_turn_step_get_kind(mutable_step)));

    text   = lc_turn_step_get_text(mutable_step);
    tool   = lc_turn_step_get_tool_name(mutable_step);
    detail = lc_turn_step_get_detail(mutable_step);

    if (text != NULL)
        json_object_set_string_member(payload, "text", text);
    if (tool != NULL)
        json_object_set_string_member(payload, "tool", tool);
    if (detail != NULL)
        json_object_set_string_member(payload, "detail", detail);

    if (lc_turn_step_get_kind(mutable_step) == LC_TURN_STEP_TOOL)
        json_object_set_boolean_member(payload, "failed",
                                       lc_turn_step_get_failed(mutable_step));

    /*
     * Best effort, for the same reason as the typing indicator: a step
     * that failed to send is not worth failing a turn over, and the
     * answer still arrives by the path that has always carried it.
     */
    send_frame(self, LC_BRIDGE_FRAME_CHAT_STEP, NULL, payload, &error);
}

/*
 * A piece of the reply, as chat.delta (Since 0.49.0).  Best effort, like a
 * step: chat.message_out carries the whole reply.
 */
static void
clawtilla_channel_send_reply_delta(LcChannel          *channel,
                                   const gchar        *room_id,
                                   const gchar        *message_id,
                                   const LcReplyDelta *delta)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(channel);
    g_autoptr(JsonObject) payload = json_object_new();
    g_autoptr(GError) error = NULL;

    if (!self->connected)
        return;

    if (room_id != NULL)
        json_object_set_string_member(payload, "room_id", room_id);
    if (message_id != NULL)
        json_object_set_string_member(payload, "message_id", message_id);
    json_object_set_string_member(payload, "sender", self->agent_id);
    json_object_set_int_member(payload, "seq", lc_reply_delta_get_seq(delta));
    json_object_set_string_member(payload, "kind",
        lc_reply_delta_kind_to_string(lc_reply_delta_get_kind(delta)));
    if (lc_reply_delta_get_block(delta) > 0)
        json_object_set_int_member(payload, "block",
                                   lc_reply_delta_get_block(delta));
    if (lc_reply_delta_get_text(delta) != NULL)
        json_object_set_string_member(payload, "text",
                                      lc_reply_delta_get_text(delta));

    if (!send_frame(self, LC_BRIDGE_FRAME_CHAT_DELTA, NULL, payload, &error))
        g_debug("clawtilla: chat.delta not sent: %s", error->message);
}

/*
 * What became of a message that asked to steer, back to clawtilla.
 *
 * The daemon parked the message's turn description when it asked; this
 * is what tells it whether to fold that description into the running
 * turn (delivered, indeterminate) or let the message's own turn take it
 * (refused).  Best effort like a step, but sent before the refused
 * message can start a turn -- the session reports before it queues --
 * so on one ordered socket the answer always arrives first.
 */
static void
clawtilla_channel_send_steered(LcChannel   *channel,
                               const gchar *room_id,
                               const gchar *message_id,
                               const gchar *outcome,
                               const gchar *reason,
                               gboolean     asked)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(channel);
    g_autoptr(JsonObject) payload = json_object_new();
    g_autoptr(GError) error = NULL;
    g_autofree gchar *what = NULL;

    if (!self->connected)
        return;

    if (room_id != NULL)
        json_object_set_string_member(payload, "room_id", room_id);

    json_object_set_string_member(payload, "sender", self->agent_id);
    json_object_set_string_member(payload, "message_id", message_id);
    json_object_set_string_member(payload, "outcome", outcome);

    if (reason != NULL)
        json_object_set_string_member(payload, "reason", reason);

    /*
     * Whether the engine was asked.  A refusal decided before asking was
     * queued the moment the message arrived, in arrival order; one the
     * engine gave joins the queue's tail after it.  The daemon keeps its
     * own list of turn descriptions in libreclaw's queue order, and this
     * is what tells it where the refused message now stands.
     */
    json_object_set_boolean_member(payload, "asked", asked);

    what = g_strdup_printf("chat.steered for %s", message_id);
    if (!send_frame_full(self, LC_BRIDGE_FRAME_CHAT_STEERED, NULL, payload,
                         NULL, what, &error))
        g_warning("clawtilla: %s not sent: %s", what, error->message);
}

/*
 * Sends one chat.reaction (Since 0.32.0): this agent puts a reaction on
 * a message in a clawtilla room, or takes one back.  The daemon applies
 * it as the agent's, by the message's daemon id.
 */
static void
clawtilla_channel_send_reaction(
    LcChannel   *channel,
    const gchar *room_id,
    const gchar *message_id,
    const gchar *key,
    gboolean     add
){
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(channel);
    g_autoptr(JsonObject) payload = json_object_new();
    g_autoptr(GError) error = NULL;
    g_autofree gchar *what = NULL;

    if (!self->connected)
        return;

    if (room_id != NULL)
        json_object_set_string_member(payload, "room_id", room_id);
    json_object_set_string_member(payload, "sender", self->agent_id);
    json_object_set_string_member(payload, "message_id", message_id);
    json_object_set_string_member(payload, "key", key);
    json_object_set_boolean_member(payload, "added", add);

    what = g_strdup_printf("chat.reaction on %s", message_id);
    if (!send_frame_full(self, LC_BRIDGE_FRAME_CHAT_REACTION, NULL, payload,
                         NULL, what, &error))
        g_warning("clawtilla: %s not sent: %s", what, error->message);
}

static LcChannelCapability
clawtilla_channel_get_capabilities(LcChannel *channel)
{
    (void)channel;

    return LC_CHANNEL_CAPABILITY_REACTIONS |
           LC_CHANNEL_CAPABILITY_SEND_TEXT |
           LC_CHANNEL_CAPABILITY_SEND_HTML |
           LC_CHANNEL_CAPABILITY_TYPING |
           LC_CHANNEL_CAPABILITY_STEPS |
           LC_CHANNEL_CAPABILITY_STEER |
           LC_CHANNEL_CAPABILITY_THREADING;
}

static void
lc_clawtilla_channel_iface_init(LcChannelInterface *iface)
{
    iface->get_id              = clawtilla_channel_get_id;
    iface->get_display_name    = clawtilla_channel_get_display_name;
    iface->is_connected        = clawtilla_channel_is_connected;
    iface->connect_async       = clawtilla_channel_connect_async;
    iface->connect_finish      = clawtilla_channel_connect_finish;
    iface->disconnect_async    = clawtilla_channel_disconnect_async;
    iface->disconnect_finish   = clawtilla_channel_disconnect_finish;
    iface->send_message_async  = clawtilla_channel_send_message_async;
    iface->send_message_finish = clawtilla_channel_send_message_finish;
    iface->set_typing          = clawtilla_channel_set_typing;
    iface->send_step           = clawtilla_channel_send_step;
    iface->send_steered        = clawtilla_channel_send_steered;
    iface->send_reply_delta    = clawtilla_channel_send_reply_delta;
    iface->send_reaction       = clawtilla_channel_send_reaction;
    iface->get_capabilities    = clawtilla_channel_get_capabilities;
}

/* ── Object lifecycle ────────────────────────────────────────────── */

static void
lc_clawtilla_channel_dispose(GObject *object)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(object);

    self->shutting_down = TRUE;

    if (self->reconnect_source_id != 0) {
        lc_source_remove(self->reconnect_source_id);
        self->reconnect_source_id = 0;
    }

    if (self->bye_timeout_id != 0) {
        lc_source_remove(self->bye_timeout_id);
        self->bye_timeout_id = 0;
    }

    /*
     * Abandons a connect in flight and closes the frame queue: every
     * frame still pending fails with G_IO_ERROR_CANCELLED from the
     * queue's done idle, which holds the queue (not the channel) and so
     * runs after this object is gone.
     */
    drop_connection(self);
    g_clear_object(&self->connectable);

    G_OBJECT_CLASS(lc_clawtilla_channel_parent_class)->dispose(object);
}

static void
lc_clawtilla_channel_finalize(GObject *object)
{
    LcClawtillaChannel *self = LC_CLAWTILLA_CHANNEL(object);

    g_clear_pointer(&self->socket_path, g_free);
    g_clear_pointer(&self->agent_id, g_free);
    g_clear_pointer(&self->agent_name, g_free);
    g_clear_pointer(&self->token_file, g_free);
    g_clear_pointer(&self->failover, json_object_unref);
    g_clear_pointer(&self->channel_turns, g_hash_table_unref);
    if (self->inbuf != NULL) {
        wipe_buffer("partial", self->inbuf->data, self->inbuf->len);
        g_byte_array_unref(self->inbuf);
        self->inbuf = NULL;
    }
    g_clear_pointer(&self->chunk, g_free);

    if (self->session_drop_notify != NULL)
        self->session_drop_notify(self->session_drop_data);
    self->session_drop_func = NULL;
    self->session_drop_data = NULL;
    self->session_drop_notify = NULL;

    if (self->turn_cancel_notify != NULL)
        self->turn_cancel_notify(self->turn_cancel_data);
    self->turn_cancel_func = NULL;
    self->turn_cancel_data = NULL;
    self->turn_cancel_notify = NULL;

    if (self->session_fork_notify != NULL)
        self->session_fork_notify(self->session_fork_data);
    self->session_fork_func = NULL;
    self->session_fork_data = NULL;
    self->session_fork_notify = NULL;

    if (self->verify_notify != NULL)
        self->verify_notify(self->verify_data);
    self->verify_func = NULL;
    self->verify_data = NULL;
    self->verify_notify = NULL;
    g_clear_pointer(&self->verifications, g_hash_table_unref);
    g_weak_ref_clear(&self->matrix_tools);
    g_weak_ref_clear(&self->call_carrier);

    /*
     * The token is a shared secret, so it is wiped rather than merely
     * freed: a core dump taken after shutdown should not still hold it.
     */
    if (self->token != NULL) {
        memset(self->token, 0, strlen(self->token));
        g_clear_pointer(&self->token, g_free);
    }

    G_OBJECT_CLASS(lc_clawtilla_channel_parent_class)->finalize(object);
}

static void
lc_clawtilla_channel_class_init(LcClawtillaChannelClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = lc_clawtilla_channel_dispose;
    object_class->finalize = lc_clawtilla_channel_finalize;
}

static void
lc_clawtilla_channel_init(LcClawtillaChannel *self)
{
    self->reconnect_backoff = 5;
    self->connect_timeout_ms = DEFAULT_CONNECT_TIMEOUT_MS;
    self->max_queued_bytes = DEFAULT_MAX_QUEUED_BYTES;
    self->connected = FALSE;
    self->channel_turns = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, (GDestroyNotify)json_object_unref);
    self->verifications = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, (GDestroyNotify)json_object_unref);
    g_weak_ref_init(&self->matrix_tools, NULL);
    g_weak_ref_init(&self->call_carrier, NULL);
}

LcClawtillaChannel *
lc_clawtilla_channel_new(const gchar *socket_path, const gchar *agent_id)
{
    LcClawtillaChannel *self;

    g_return_val_if_fail(socket_path != NULL, NULL);
    g_return_val_if_fail(agent_id != NULL, NULL);

    self = g_object_new(LC_TYPE_CLAWTILLA_CHANNEL, NULL);
    self->socket_path = g_strdup(socket_path);
    self->agent_id = g_strdup(agent_id);

    return self;
}

void
lc_clawtilla_channel_set_token(LcClawtillaChannel *self, const gchar *token)
{
    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    if (self->token != NULL) {
        memset(self->token, 0, strlen(self->token));
        g_clear_pointer(&self->token, g_free);
    }

    self->token = g_strdup(token);
}

void
lc_clawtilla_channel_set_token_file(LcClawtillaChannel *self,
                                    const gchar        *path)
{
    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    g_free(self->token_file);
    self->token_file = g_strdup(path);
    self->token_file_warned = FALSE;
}

void
lc_clawtilla_channel_set_agent_name(LcClawtillaChannel *self,
                                    const gchar        *agent_name)
{
    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    g_free(self->agent_name);
    self->agent_name = g_strdup(agent_name);
}

void
lc_clawtilla_channel_set_reconnect_backoff(LcClawtillaChannel *self,
                                           guint               seconds)
{
    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    self->reconnect_backoff = seconds;
}

void
lc_clawtilla_channel_set_connect_timeout(LcClawtillaChannel *self,
                                         guint               milliseconds)
{
    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    /* 0 is the default, not "no deadline": a connect is always bounded. */
    self->connect_timeout_ms = (milliseconds > 0) ? milliseconds
                                                  : DEFAULT_CONNECT_TIMEOUT_MS;
}

void
lc_clawtilla_channel_set_max_queued_bytes(LcClawtillaChannel *self,
                                          guint64             bytes)
{
    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    /* 0 is the default, not "no limit": the queue is always bounded. */
    if (bytes == 0)
        bytes = DEFAULT_MAX_QUEUED_BYTES;

    self->max_queued_bytes = (gsize)MIN(bytes, (guint64)G_MAXSIZE);

    /* The live connection's queue too; the next send checks it. */
    if (self->queue != NULL)
        self->queue->max_bytes = self->max_queued_bytes;
}

void
lc_clawtilla_channel_test_set_wipe_hook(LcClawtillaWipeHook hook)
{
    wipe_hook = hook;
}

gsize
lc_clawtilla_channel_test_get_queued_bytes(LcClawtillaChannel *self)
{
    g_return_val_if_fail(LC_IS_CLAWTILLA_CHANNEL(self), 0);

    return (self->queue != NULL) ? self->queue->queued_bytes : 0;
}

void
lc_clawtilla_channel_test_set_connectable(LcClawtillaChannel *self,
                                          GSocketConnectable *connectable)
{
    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    g_set_object(&self->connectable, connectable);
}

gboolean
lc_clawtilla_channel_test_is_connecting(LcClawtillaChannel *self)
{
    g_return_val_if_fail(LC_IS_CLAWTILLA_CHANNEL(self), FALSE);

    return self->connecting != NULL;
}

const gchar *
lc_clawtilla_channel_get_agent_id(LcClawtillaChannel *self)
{
    g_return_val_if_fail(LC_IS_CLAWTILLA_CHANNEL(self), NULL);

    return self->agent_id;
}

void
lc_clawtilla_channel_send_failover(LcClawtillaChannel *self,
                                   JsonObject         *payload)
{
    g_autoptr(GError) error = NULL;

    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));
    g_return_if_fail(payload != NULL);

    g_clear_pointer(&self->failover, json_object_unref);

    /*
     * Back on the primary is remembered as nothing: there is no state
     * left to repeat on a reconnect, and a daemon that never heard the
     * agent had left needs no news that it is back.  A fallback is
     * remembered, and so is a hold: a daemon that restarts while every
     * turn is refused must hear it again, or it delivers into a login
     * that is gone.
     */
    {
        const gchar *state = json_object_get_string_member_with_default(
            payload, "state", "");

        if (g_strcmp0(state, "fallback") == 0 ||
            g_strcmp0(state, "held") == 0)
            self->failover = json_object_ref(payload);
    }

    if (!self->connected)
        return;

    /* Best effort, like a step: the reconnect resend is the backstop. */
    if (!send_frame(self, LC_BRIDGE_FRAME_AGENT_FAILOVER, NULL, payload,
                    &error))
        g_debug("clawtilla channel: agent.failover not sent: %s",
                error->message);
}

/*
 * One chat.turn, kept to be said again.  A message that waits is not
 * running and says `waiting` besides: a daemon older than the member
 * reads the end of a turn it was never told of, which changes nothing.
 */
static void
tell_channel_turn(LcClawtillaChannel *self,
                  const gchar        *turn_id,
                  gboolean            running,
                  const gchar        *room_id,
                  const gchar        *channel_id,
                  const gchar        *sender)
{
    JsonObject *payload = json_object_new();

    json_object_set_string_member(payload, "turn", turn_id);
    json_object_set_boolean_member(payload, "running", running);
    if (!running)
        json_object_set_boolean_member(payload, "waiting", TRUE);
    if (room_id != NULL)
        json_object_set_string_member(payload, "room_id", room_id);
    json_object_set_string_member(payload, "channel", channel_id);
    if (sender != NULL)
        json_object_set_string_member(payload, "sender", sender);

    /* Kept until it ends, for a daemon that is not there now. */
    g_hash_table_replace(self->channel_turns, g_strdup(turn_id), payload);

    if (self->connected)
        send_frame(self, LC_BRIDGE_FRAME_CHAT_TURN, NULL, payload, NULL);
}

void
lc_clawtilla_channel_wait_channel_turn(LcClawtillaChannel *self,
                                       const gchar        *turn_id,
                                       const gchar        *room_id,
                                       const gchar        *channel_id,
                                       const gchar        *sender)
{
    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));
    g_return_if_fail(turn_id != NULL);
    g_return_if_fail(channel_id != NULL);

    tell_channel_turn(self, turn_id, FALSE, room_id, channel_id, sender);
}

void
lc_clawtilla_channel_begin_channel_turn(LcClawtillaChannel *self,
                                        const gchar        *turn_id,
                                        const gchar        *room_id,
                                        const gchar        *channel_id,
                                        const gchar        *sender)
{
    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));
    g_return_if_fail(turn_id != NULL);
    g_return_if_fail(room_id != NULL);
    g_return_if_fail(channel_id != NULL);

    tell_channel_turn(self, turn_id, TRUE, room_id, channel_id, sender);
}

void
lc_clawtilla_channel_end_channel_turn(LcClawtillaChannel *self,
                                      const gchar        *turn_id)
{
    g_autoptr(JsonObject) payload = NULL;

    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));
    g_return_if_fail(turn_id != NULL);

    if (!g_hash_table_remove(self->channel_turns, turn_id) ||
        !self->connected)
        return;

    payload = json_object_new();
    json_object_set_string_member(payload, "turn", turn_id);
    json_object_set_boolean_member(payload, "running", FALSE);
    send_frame(self, LC_BRIDGE_FRAME_CHAT_TURN, NULL, payload, NULL);
}

void
lc_clawtilla_channel_set_session_drop_func(LcClawtillaChannel         *self,
                                           LcClawtillaSessionDropFunc  func,
                                           gpointer                    user_data,
                                           GDestroyNotify              notify)
{
    GDestroyNotify old_notify;
    gpointer       old_data;

    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    /* Swap first, free after: the notify may not see a half-set channel */
    old_notify = self->session_drop_notify;
    old_data   = self->session_drop_data;

    self->session_drop_func   = func;
    self->session_drop_data   = user_data;
    self->session_drop_notify = notify;

    if (old_notify != NULL)
        old_notify(old_data);
}

void
lc_clawtilla_channel_set_turn_cancel_func(LcClawtillaChannel        *self,
                                          LcClawtillaTurnCancelFunc  func,
                                          gpointer                   user_data,
                                          GDestroyNotify             notify)
{
    GDestroyNotify old_notify;
    gpointer       old_data;

    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    old_notify = self->turn_cancel_notify;
    old_data   = self->turn_cancel_data;

    self->turn_cancel_func   = func;
    self->turn_cancel_data   = user_data;
    self->turn_cancel_notify = notify;

    if (old_notify != NULL)
        old_notify(old_data);
}

void
lc_clawtilla_channel_set_session_fork_func(LcClawtillaChannel         *self,
                                           LcClawtillaSessionForkFunc  func,
                                           gpointer                    user_data,
                                           GDestroyNotify              notify)
{
    GDestroyNotify old_notify;
    gpointer       old_data;

    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    /* Swap first, free after: the notify may not see a half-set channel */
    old_notify = self->session_fork_notify;
    old_data   = self->session_fork_data;

    self->session_fork_func   = func;
    self->session_fork_data   = user_data;
    self->session_fork_notify = notify;

    if (old_notify != NULL)
        old_notify(old_data);
}

void
lc_clawtilla_channel_set_verify_func(LcClawtillaChannel    *self,
                                     LcClawtillaVerifyFunc  func,
                                     gpointer               user_data,
                                     GDestroyNotify         notify)
{
    GDestroyNotify old_notify;
    gpointer       old_data;

    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));

    old_notify = self->verify_notify;
    old_data   = self->verify_data;

    self->verify_func   = func;
    self->verify_data   = user_data;
    self->verify_notify = notify;

    if (old_notify != NULL)
        old_notify(old_data);
}

void
lc_clawtilla_channel_set_matrix_tools(LcClawtillaChannel *self,
                                      LcMatrixTools      *tools)
{
    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));
    g_return_if_fail(tools == NULL || LC_IS_MATRIX_TOOLS(tools));

    g_weak_ref_set(&self->matrix_tools, tools);
}

void
lc_clawtilla_channel_set_call_carrier(LcClawtillaChannel *self,
                                      LcCallCarrier      *carrier)
{
    g_autoptr(GObject) old = NULL;

    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));
    g_return_if_fail(carrier == NULL || LC_IS_CALL_CARRIER(carrier));

    old = g_weak_ref_get(&self->call_carrier);
    if (old != NULL)
        g_signal_handlers_disconnect_by_data(old, self);
    g_weak_ref_set(&self->call_carrier, carrier);
    if (carrier == NULL)
        return;
    g_signal_connect_object(carrier, "ring", G_CALLBACK(on_carrier_ring),
                            self, 0);
    g_signal_connect_object(carrier, "state", G_CALLBACK(on_carrier_state),
                            self, 0);
}

void
lc_clawtilla_channel_send_verification(LcClawtillaChannel *self,
                                       LcVerification     *verification)
{
    g_autoptr(JsonObject) payload = NULL;
    g_autoptr(GError) error = NULL;

    g_return_if_fail(LC_IS_CLAWTILLA_CHANNEL(self));
    g_return_if_fail(LC_IS_VERIFICATION(verification));

    payload = lc_verification_to_json(verification);

    /* Kept while open, for the next hello; forgotten once it ended. */
    if (lc_verification_is_final(verification))
        g_hash_table_remove(self->verifications,
                            lc_verification_get_id(verification));
    else
        g_hash_table_replace(self->verifications,
                             g_strdup(lc_verification_get_id(verification)),
                             json_object_ref(payload));

    if (!self->connected)
        return;
    if (!send_frame(self, LC_BRIDGE_FRAME_MATRIX_VERIFICATION, NULL, payload,
                    &error))
        g_debug("clawtilla channel: matrix.verification not sent: %s",
                error->message);
}

/*
 * lc_clawtilla_channel_test_get_read_peak:
 *
 * See lc-clawtilla-channel-private.h.
 */
gsize
lc_clawtilla_channel_test_get_read_peak(void)
{
    return read_peak_buffered;
}
