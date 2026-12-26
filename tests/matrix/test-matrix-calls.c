/*
 * test-matrix-calls.c - A call's media connection, its GStreamer ends and
 *                       the call itself (VENTURE #1050)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * clawtilla is a thread behind a unix socket, the homeserver and the
 * LiveKit server are matrix-glib's mock and a small WebSocket server on
 * 127.0.0.1, and every sound is made here: no device is opened.
 */

#include "mock-homeserver.c"
#include "mock-livekit.c"
#include "rooms/matrix-room-private.h"

#include "matrix/lc-matrix-call.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <string.h>

#define ROOM   "!call:example.org"
#define AGENT  "@agent:example.org"
#define BOB    "@bob:example.org"
#define EVE    "@eve:example.org"

#define WAIT_MS (15 * 1000)

static gboolean
tick(gpointer data)
{
    (void)data;
    return G_SOURCE_CONTINUE;
}

#define PUMP_UNTIL(cond) G_STMT_START { \
    gint64 _deadline = g_get_monotonic_time() + WAIT_MS * 1000; \
    guint _tick = g_timeout_add(20, tick, NULL); \
    while (!(cond)) { \
        g_main_context_iteration(NULL, TRUE); \
        if (g_get_monotonic_time() > _deadline) \
            g_error("timed out waiting for " #cond); \
    } \
    g_source_remove(_tick); \
} G_STMT_END

/* ========================================================================= */
/* clawtilla, as far as a call's media goes                                  */
/* ========================================================================= */

typedef struct {
    guint8  kind;
    GBytes *payload;
} Frame;

typedef struct {
    gchar             *dir;
    gchar             *path;
    GSocketService    *service;
    GSocketConnection *conn;       /* set once the hello was answered */
    GThread           *reader;
    gchar             *hello;
    const gchar       *answer;     /* NULL: take it */
    gboolean           deaf;       /* never reads after the hello */
    GMutex             lock;
    GPtrArray         *frames;     /* under the lock */
    gint               closed;     /* atomic */
} Daemon;

static void
frame_free(gpointer data)
{
    Frame *frame = data;

    g_bytes_unref(frame->payload);
    g_free(frame);
}

static gpointer
daemon_read(gpointer data)
{
    Daemon *d = data;
    GInputStream *in = g_io_stream_get_input_stream(G_IO_STREAM(d->conn));

    for (;;) {
        guint8 head[8];
        gsize got = 0;
        guint32 length;
        guint8 *payload;
        Frame *frame;

        if (!g_input_stream_read_all(in, head, 8, &got, NULL, NULL) || got < 8)
            break;
        memcpy(&length, head + 4, 4);
        length = GUINT32_FROM_BE(length);
        payload = g_malloc(length + 1);
        if (!g_input_stream_read_all(in, payload, length, &got, NULL, NULL) ||
            got < length) {
            g_free(payload);
            break;
        }
        payload[length] = '\0';
        frame = g_new0(Frame, 1);
        frame->kind = head[0];
        frame->payload = g_bytes_new_take(payload, length);
        g_mutex_lock(&d->lock);
        g_ptr_array_add(d->frames, frame);
        g_mutex_unlock(&d->lock);
    }
    g_atomic_int_set(&d->closed, 1);
    return NULL;
}

static gboolean
on_incoming(
    GSocketService    *service,
    GSocketConnection *conn,
    GObject           *source,
    gpointer           user_data
){
    Daemon *d = user_data;
    GInputStream *in = g_io_stream_get_input_stream(G_IO_STREAM(conn));
    GOutputStream *out = g_io_stream_get_output_stream(G_IO_STREAM(conn));
    g_autoptr(GString) line = g_string_new(NULL);
    const gchar *answer = d->answer != NULL ? d->answer
        : "{\"v\":1,\"kind\":\"call.media\",\"re\":\"media\",\"payload\":{}}\n";
    gchar c;

    (void)service;
    (void)source;
    while (g_input_stream_read(in, &c, 1, NULL, NULL) == 1 && c != '\n')
        g_string_append_c(line, c);
    g_free(d->hello);
    d->hello = g_strdup(line->str);
    g_assert_true(g_output_stream_write_all(out, answer, strlen(answer), NULL,
                                            NULL, NULL));
    if (d->answer != NULL)
        return TRUE;
    g_set_object(&d->conn, conn);
    if (!d->deaf)
        d->reader = g_thread_new("daemon", daemon_read, d);
    return TRUE;
}

static Daemon *
daemon_new(void)
{
    Daemon *d = g_new0(Daemon, 1);
    g_autoptr(GSocketAddress) address = NULL;
    g_autoptr(GError) error = NULL;

    d->dir = g_dir_make_tmp("lc-call-XXXXXX", &error);
    g_assert_no_error(error);
    d->path = g_build_filename(d->dir, "link.sock", NULL);
    d->frames = g_ptr_array_new_with_free_func(frame_free);
    g_mutex_init(&d->lock);
    d->service = g_socket_service_new();
    address = g_unix_socket_address_new(d->path);
    g_assert_true(g_socket_listener_add_address(
        G_SOCKET_LISTENER(d->service), address, G_SOCKET_TYPE_STREAM,
        G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL, &error));
    g_assert_no_error(error);
    g_signal_connect(d->service, "incoming", G_CALLBACK(on_incoming), d);
    return d;
}

static void
daemon_free(Daemon *d)
{
    g_socket_service_stop(d->service);
    g_socket_listener_close(G_SOCKET_LISTENER(d->service));
    if (d->conn != NULL)
        g_socket_shutdown(g_socket_connection_get_socket(d->conn), TRUE, TRUE,
                          NULL);
    if (d->reader != NULL)
        g_thread_join(d->reader);
    g_clear_object(&d->conn);
    g_object_unref(d->service);
    g_unlink(d->path);
    g_assert_cmpint(g_rmdir(d->dir), ==, 0);
    g_ptr_array_unref(d->frames);
    g_mutex_clear(&d->lock);
    g_free(d->hello);
    g_free(d->path);
    g_free(d->dir);
    g_free(d);
}

static void
daemon_send(
    Daemon        *d,
    guint8         kind,
    gconstpointer  payload,
    gsize          length
){
    GOutputStream *out = g_io_stream_get_output_stream(G_IO_STREAM(d->conn));
    guint8 head[8] = { kind, 0, 0, 0, 0, 0, 0, 0 };
    guint32 size = GUINT32_TO_BE((guint32)length);

    memcpy(head + 4, &size, 4);
    g_assert_true(g_output_stream_write_all(out, head, 8, NULL, NULL, NULL));
    if (length > 0)
        g_assert_true(g_output_stream_write_all(out, payload, length, NULL,
                                                NULL, NULL));
}

/* @count samples of @value. */
static void
daemon_say(
    Daemon  *d,
    guint32  number,
    guint32  rate,
    gint16   value,
    gsize    count
){
    g_autofree guint8 *payload = g_malloc0(8 + count * 2);
    guint32 n = GUINT32_TO_BE(number);
    guint32 r = GUINT32_TO_BE(rate);
    gsize i;

    memcpy(payload, &n, 4);
    memcpy(payload + 4, &r, 4);
    for (i = 0; i < count; i++)
        ((gint16 *)(gpointer)(payload + 8))[i] = GINT16_TO_LE(value);
    daemon_send(d, 2, payload, 8 + count * 2);
}

/* How many of @kind arrived; the last of them in @last. */
static guint
daemon_got(
    Daemon  *d,
    guint8   kind,
    GBytes **last
){
    guint found = 0;
    guint i;

    g_mutex_lock(&d->lock);
    for (i = 0; i < d->frames->len; i++) {
        Frame *frame = g_ptr_array_index(d->frames, i);

        if (frame->kind != kind)
            continue;
        found++;
        if (last != NULL) {
            g_clear_pointer(last, g_bytes_unref);
            *last = g_bytes_ref(frame->payload);
        }
    }
    g_mutex_unlock(&d->lock);
    return found;
}

/* Whether a note or a goodbye holding @text arrived. */
static gboolean
daemon_was_told(
    Daemon      *d,
    guint8       kind,
    const gchar *text
){
    gboolean found = FALSE;
    guint i;

    g_mutex_lock(&d->lock);
    for (i = 0; !found && i < d->frames->len; i++) {
        Frame *frame = g_ptr_array_index(d->frames, i);

        found = frame->kind == kind &&
                strstr(g_bytes_get_data(frame->payload, NULL), text) != NULL;
    }
    g_mutex_unlock(&d->lock);
    return found;
}

/* The loudest sample of the sounds from the @from th on. */
static gint
daemon_loudest(
    Daemon *d,
    guint   from
){
    gint loudest = 0;
    guint at = 0;
    guint i;

    g_mutex_lock(&d->lock);
    for (i = 0; i < d->frames->len; i++) {
        Frame *frame = g_ptr_array_index(d->frames, i);
        const guint8 *data;
        gsize size;
        gsize j;

        if (frame->kind != 2 || at++ < from)
            continue;
        data = g_bytes_get_data(frame->payload, &size);
        for (j = 8; j + 1 < size; j += 2) {
            gint16 sample;

            memcpy(&sample, data + j, 2);
            loudest = MAX(loudest, ABS((gint)GINT16_FROM_LE(sample)));
        }
    }
    g_mutex_unlock(&d->lock);
    return loudest;
}

/* ========================================================================= */
/* The media connection                                                      */
/* ========================================================================= */

typedef struct {
    Daemon            *daemon;
    LcMatrixCallMedia *media;
    gchar             *ended;
    guint              endings;
    GPtrArray         *pictures;    /* "source:length" */
} Leg;

static void
on_ended(
    const gchar *reason,
    gpointer     user_data
){
    Leg *leg = user_data;

    leg->endings++;
    g_free(leg->ended);
    leg->ended = g_strdup(reason);
}

static void
on_picture(
    LcMatrixCallPicture  source,
    GBytes              *jpeg,
    gpointer             user_data
){
    Leg *leg = user_data;

    g_ptr_array_add(leg->pictures, g_strdup_printf(
        "%d:%" G_GSIZE_FORMAT, source,
        jpeg != NULL ? g_bytes_get_size(jpeg) : (gsize)0));
}

static void
leg_set_up(
    Leg           *leg,
    gconstpointer  answer
){
    static const LcMatrixCallMediaFuncs funcs = { on_ended, on_picture };

    leg->daemon = daemon_new();
    leg->daemon->answer = answer;
    leg->pictures = g_ptr_array_new_with_free_func(g_free);
    leg->media = lc_matrix_call_media_new(&funcs, leg);
    lc_matrix_call_media_open(leg->media, leg->daemon->path, "call-1",
                              "one-time-word");
    /* The first note says who is there: from then on it is live. */
    if (answer == NULL)
        PUMP_UNTIL(daemon_got(leg->daemon, 7, NULL) > 0);
}

static void
leg_tear_down(
    Leg           *leg,
    gconstpointer  answer
){
    (void)answer;
    lc_matrix_call_media_close(leg->media, "the test is over");
    lc_matrix_call_media_unref(leg->media);
    daemon_free(leg->daemon);
    g_ptr_array_unref(leg->pictures);
    g_free(leg->ended);
}

static void
hear(
    Leg         *leg,
    const gchar *who,
    gint16       value,
    guint        ticks
){
    gint16 samples[LC_MATRIX_CALL_HEARD_TICK];
    guint i;

    for (i = 0; i < G_N_ELEMENTS(samples); i++)
        samples[i] = value;
    for (i = 0; i < ticks; i++)
        lc_matrix_call_media_hear(leg->media, who, who, samples,
                                  G_N_ELEMENTS(samples));
}

static void
test_hello(
    Leg           *leg,
    gconstpointer  data
){
    (void)data;
    g_assert_nonnull(strstr(leg->daemon->hello, "\"kind\":\"call.media\""));
    g_assert_nonnull(strstr(leg->daemon->hello, "\"call\":\"call-1\""));
    g_assert_nonnull(strstr(leg->daemon->hello, "\"token\":\"one-time-word\""));
}

/* A daemon that does not know the token says why, and that is the end. */
static void
test_refused(
    Leg           *leg,
    gconstpointer  data
){
    (void)data;
    PUMP_UNTIL(leg->ended != NULL);
    g_assert_nonnull(strstr(leg->ended, "that call is over"));
    g_assert_null(strstr(leg->ended, "one-time-word"));
    g_assert_cmpuint(leg->endings, ==, 1);
}

static void
test_nobody_there(void)
{
    static const LcMatrixCallMediaFuncs funcs = { on_ended, NULL };
    Leg leg = { 0 };

    leg.media = lc_matrix_call_media_new(&funcs, &leg);
    lc_matrix_call_media_open(leg.media, "/nonexistent/link.sock", "call-1",
                              "word");
    PUMP_UNTIL(leg.ended != NULL);
    g_assert_cmpuint(leg.endings, ==, 1);
    lc_matrix_call_media_unref(leg.media);
    g_free(leg.ended);
}

/*
 * The agent's words: in order, at the call's rate, and each piece answered
 * when the last of it is out and not before.
 */
static void
test_speaks(
    Leg           *leg,
    gconstpointer  data
){
    gint16 out[LC_MATRIX_CALL_SPOKEN_TICK];
    g_autoptr(GBytes) played = NULL;
    guint32 number;
    guint spoken = 0;

    (void)data;
    /* One and a half ticks at the call's rate, then a tick at another. */
    daemon_say(leg->daemon, 7, LC_MATRIX_CALL_SPOKEN_RATE, 1000,
               LC_MATRIX_CALL_SPOKEN_TICK * 3 / 2);
    PUMP_UNTIL((lc_matrix_call_media_tick(leg->media, out), out[0] != 0));
    g_assert_cmpint(out[0], ==, 1000);
    g_assert_cmpint(out[LC_MATRIX_CALL_SPOKEN_TICK - 1], ==, 1000);
    g_assert_cmpuint(daemon_got(leg->daemon, 3, NULL), ==, 0);
    lc_matrix_call_media_tick(leg->media, out);
    g_assert_cmpint(out[LC_MATRIX_CALL_SPOKEN_TICK / 2 - 1], ==, 1000);
    g_assert_cmpint(out[LC_MATRIX_CALL_SPOKEN_TICK / 2], ==, 0);
    PUMP_UNTIL(daemon_got(leg->daemon, 3, &played) == 1);
    memcpy(&number, g_bytes_get_data(played, NULL), 4);
    g_assert_cmpuint(GUINT32_FROM_BE(number), ==, 7);

    /* 100 ms at 16000: 100 ms at 24000, more or less the resampler's
     * own delay. */
    daemon_say(leg->daemon, 8, 16000, 1000, 1600);
    PUMP_UNTIL((lc_matrix_call_media_tick(leg->media, out),
                spoken += out[LC_MATRIX_CALL_SPOKEN_TICK / 2] > 500,
                daemon_got(leg->daemon, 3, NULL) == 2));
    g_assert_cmpuint(spoken, >=, 3);
    g_assert_cmpuint(spoken, <=, 6);
}

/* Talked over: what was still to be said is not. */
static void
test_flush(
    Leg           *leg,
    gconstpointer  data
){
    gint16 out[LC_MATRIX_CALL_SPOKEN_TICK];
    guint i;

    (void)data;
    daemon_say(leg->daemon, 1, LC_MATRIX_CALL_SPOKEN_RATE, 1000, 24000);
    PUMP_UNTIL((lc_matrix_call_media_tick(leg->media, out), out[0] != 0));
    daemon_send(leg->daemon, 4, NULL, 0);
    PUMP_UNTIL((lc_matrix_call_media_tick(leg->media, out), out[0] == 0));
    for (i = 0; i < 5; i++) {
        lc_matrix_call_media_tick(leg->media, out);
        g_assert_cmpint(out[0], ==, 0);
    }
    /* Nobody heard the end of it, so nobody is told so. */
    g_assert_cmpuint(daemon_got(leg->daemon, 3, NULL), ==, 0);
}

/*
 * A tick is always a sound: somebody who mutes themselves in the middle of
 * a sentence must become silence, or its end is never noticed.
 */
static void
test_silence_is_sent(
    Leg           *leg,
    gconstpointer  data
){
    gint16 out[LC_MATRIX_CALL_SPOKEN_TICK];
    g_autoptr(GBytes) last = NULL;
    guint i;

    (void)data;
    for (i = 0; i < 5; i++)
        lc_matrix_call_media_tick(leg->media, out);
    PUMP_UNTIL(daemon_got(leg->daemon, 2, &last) == 5);
    g_assert_cmpuint(g_bytes_get_size(last), ==,
                     8 + LC_MATRIX_CALL_HEARD_TICK * 2);
    g_assert_cmpint(daemon_loudest(leg->daemon, 0), ==, 0);
}

/* Two at once are added up, and never wrap round. */
static void
test_mixes(
    Leg           *leg,
    gconstpointer  data
){
    gint16 out[LC_MATRIX_CALL_SPOKEN_TICK];

    (void)data;
    hear(leg, "@bob", 1000, 3);
    hear(leg, "@carol", 2000, 3);
    lc_matrix_call_media_tick(leg->media, out);
    PUMP_UNTIL(daemon_got(leg->daemon, 2, NULL) == 1);
    g_assert_cmpint(daemon_loudest(leg->daemon, 0), ==, 3000);

    lc_matrix_call_media_forget(leg->media, "@bob");
    lc_matrix_call_media_tick(leg->media, out);
    PUMP_UNTIL(daemon_got(leg->daemon, 2, NULL) == 2);
    g_assert_cmpint(daemon_loudest(leg->daemon, 1), ==, 2000);

    lc_matrix_call_media_forget(leg->media, "@carol");
    hear(leg, "@bob", 30000, 3);
    hear(leg, "@carol", 30000, 3);
    lc_matrix_call_media_tick(leg->media, out);
    PUMP_UNTIL(daemon_got(leg->daemon, 2, NULL) == 3);
    g_assert_cmpint(daemon_loudest(leg->daemon, 2), ==, G_MAXINT16);
}

/* A voice whose clock runs ahead does not get later and later. */
static void
test_never_far_behind(
    Leg           *leg,
    gconstpointer  data
){
    gint16 out[LC_MATRIX_CALL_SPOKEN_TICK];
    guint i;

    (void)data;
    hear(leg, "@bob", 1000, 100);
    for (i = 0; i < 100; i++)
        lc_matrix_call_media_tick(leg->media, out);
    PUMP_UNTIL(daemon_got(leg->daemon, 2, NULL) == 100);
    g_assert_cmpint(daemon_loudest(leg->daemon, 0), ==, 1000);
    /* At most 400 ms of it was kept. */
    g_assert_cmpint(daemon_loudest(leg->daemon, 21), ==, 0);
}

/* A little is kept back, so a packet that is late is not a hole. */
static void
test_primed(
    Leg           *leg,
    gconstpointer  data
){
    gint16 out[LC_MATRIX_CALL_SPOKEN_TICK];

    (void)data;
    hear(leg, "@bob", 1000, 1);
    lc_matrix_call_media_tick(leg->media, out);
    PUMP_UNTIL(daemon_got(leg->daemon, 2, NULL) == 1);
    g_assert_cmpint(daemon_loudest(leg->daemon, 0), ==, 0);
    hear(leg, "@bob", 1000, 1);
    lc_matrix_call_media_tick(leg->media, out);
    PUMP_UNTIL(daemon_got(leg->daemon, 2, NULL) == 2);
    g_assert_cmpint(daemon_loudest(leg->daemon, 1), ==, 1000);
}

/* A room that hums is passed on, and is nobody speaking. */
static void
test_a_hum_is_nobody(
    Leg           *leg,
    gconstpointer  data
){
    gint16 out[LC_MATRIX_CALL_SPOKEN_TICK];
    guint i;

    (void)data;
    for (i = 0; i < 20; i++) {
        hear(leg, "Bob", 100, i == 0 ? 3 : 1);
        lc_matrix_call_media_tick(leg->media, out);
    }
    PUMP_UNTIL(daemon_got(leg->daemon, 2, NULL) == 20);
    g_assert_cmpint(daemon_loudest(leg->daemon, 5), ==, 100);
    g_assert_false(daemon_was_told(leg->daemon, 7, "speaker"));
}

/* clawtilla is told who speaks when it is somebody else, once. */
static void
test_who_speaks(
    Leg           *leg,
    gconstpointer  data
){
    static const gchar *const people[] = { "Bob", "Carol", NULL };
    gint16 out[LC_MATRIX_CALL_SPOKEN_TICK];
    guint before;
    guint i;

    (void)data;
    lc_matrix_call_media_set_people(leg->media, people);
    lc_matrix_call_media_set_people(leg->media, people);
    PUMP_UNTIL(daemon_was_told(leg->daemon, 7,
                               "\"people\":[\"Bob\",\"Carol\"]"));
    before = daemon_got(leg->daemon, 7, NULL);
    g_assert_cmpuint(before, ==, 2);
    for (i = 0; i < 10; i++) {
        hear(leg, "Bob", 5000, i == 0 ? 3 : 1);
        hear(leg, "Carol", 100, i == 0 ? 3 : 1);
        lc_matrix_call_media_tick(leg->media, out);
    }
    PUMP_UNTIL(daemon_got(leg->daemon, 2, NULL) == 10);
    g_assert_true(daemon_was_told(leg->daemon, 7, "\"speaker\":\"Bob\""));
    g_assert_false(daemon_was_told(leg->daemon, 7, "\"speaker\":\"Carol\""));
    g_assert_cmpuint(daemon_got(leg->daemon, 7, NULL), ==, before + 1);
}

static void
test_pictures(
    Leg           *leg,
    gconstpointer  data
){
    static const guint8 face[] = { 3, 0, 0, 0, 0xff, 0xd8 };
    static const guint8 screen_off[] = { 4, 0, 0, 0 };
    g_autoptr(GBytes) jpeg = g_bytes_new_static("\xff\xd8\xff", 3);
    g_autoptr(GBytes) seen = NULL;

    (void)data;
    daemon_send(leg->daemon, 5, face, sizeof face);
    daemon_send(leg->daemon, 5, screen_off, sizeof screen_off);
    PUMP_UNTIL(leg->pictures->len == 2);
    g_assert_cmpstr(g_ptr_array_index(leg->pictures, 0), ==, "3:2");
    g_assert_cmpstr(g_ptr_array_index(leg->pictures, 1), ==, "4:0");

    lc_matrix_call_media_send_picture(leg->media,
                                      LC_MATRIX_CALL_PICTURE_CAMERA, jpeg);
    PUMP_UNTIL(daemon_got(leg->daemon, 5, &seen) == 1);
    g_assert_cmpmem(g_bytes_get_data(seen, NULL), g_bytes_get_size(seen),
                    "\x01\0\0\0\xff\xd8\xff", 7);
    lc_matrix_call_media_send_picture(leg->media,
                                      LC_MATRIX_CALL_PICTURE_SCREEN, NULL);
    PUMP_UNTIL(daemon_got(leg->daemon, 5, &seen) == 2);
    g_assert_cmpuint(g_bytes_get_size(seen), ==, 4);
}

/* Nonsense from the other end is an end, not a guess. */
static void
test_nonsense(
    Leg           *leg,
    gconstpointer  data
){
    static const guint8 too_long[] = { 2, 0, 0, 0, 0x7f, 0xff, 0xff, 0xff };
    GOutputStream *out =
        g_io_stream_get_output_stream(G_IO_STREAM(leg->daemon->conn));

    (void)data;
    g_assert_true(g_output_stream_write_all(out, too_long, 8, NULL, NULL,
                                            NULL));
    PUMP_UNTIL(leg->ended != NULL);
    g_assert_nonnull(strstr(leg->ended, "not call media"));
}

static void
test_goodbye(
    Leg           *leg,
    gconstpointer  data
){
    static const gchar bye[] = "{\"reason\":\"the budget is spent\"}";

    (void)data;
    daemon_send(leg->daemon, 6, bye, strlen(bye));
    PUMP_UNTIL(leg->ended != NULL);
    g_assert_cmpstr(leg->ended, ==, "the budget is spent");
}

/* Ours is written before the connection goes, and nothing comes back. */
static void
test_our_goodbye(
    Leg           *leg,
    gconstpointer  data
){
    (void)data;
    lc_matrix_call_media_close(leg->media, "everybody left the call");
    PUMP_UNTIL(g_atomic_int_get(&leg->daemon->closed) != 0);
    g_assert_true(daemon_was_told(leg->daemon, 6, "everybody left the call"));
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_assert_cmpuint(leg->endings, ==, 0);
}

/* A daemon that stops reading ends the call; it does not fill memory. */
static void
test_deaf_daemon(void)
{
    static const LcMatrixCallMediaFuncs funcs = { on_ended, NULL };
    g_autofree guint8 *big = g_malloc0(1024 * 1024);
    g_autoptr(GBytes) picture = g_bytes_new(big, 1024 * 1024);
    Leg leg = { 0 };

    leg.daemon = daemon_new();
    leg.daemon->deaf = TRUE;
    leg.media = lc_matrix_call_media_new(&funcs, &leg);
    lc_matrix_call_media_open(leg.media, leg.daemon->path, "call-1", "word");
    PUMP_UNTIL((lc_matrix_call_media_send_picture(
                    leg.media, LC_MATRIX_CALL_PICTURE_SCREEN, picture),
                leg.ended != NULL));
    lc_matrix_call_media_unref(leg.media);
    daemon_free(leg.daemon);
    g_free(leg.ended);
}

/* ========================================================================= */
/* The GStreamer ends                                                        */
/* ========================================================================= */

/* Plays @source into an appsink, which the caller pulls from. */
static GstElement *
pipeline_of(
    GstElement  *source,
    const gchar *caps,
    GstElement **sink
){
    GstElement *pipeline = gst_pipeline_new(NULL);
    g_autoptr(GstCaps) wanted = gst_caps_from_string(caps);

    *sink = gst_element_factory_make("appsink", NULL);
    g_object_set(*sink, "sync", FALSE, "caps", wanted, NULL);
    gst_bin_add_many(GST_BIN(pipeline), source, *sink, NULL);
    g_assert_true(gst_element_link(source, *sink));
    gst_element_set_state(pipeline, GST_STATE_PLAYING);
    return pipeline;
}

/* The call's microphone is what clawtilla sent. */
static void
test_voice_source(
    Leg           *leg,
    gconstpointer  data
){
    GstElement *sink;
    GstElement *pipeline;
    guint heard = 0;
    guint i;

    (void)data;
    daemon_say(leg->daemon, 1, LC_MATRIX_CALL_SPOKEN_RATE, 1234, 24000 / 5);
    pipeline = pipeline_of(lc_matrix_call_voice_source_new(leg->media),
                           "audio/x-raw", &sink);
    for (i = 0; i < 200 && heard < 10; i++) {
        g_autoptr(GstSample) sample = gst_app_sink_try_pull_sample(
            GST_APP_SINK(sink), 5 * GST_SECOND);
        GstMapInfo map;
        gint16 first;

        g_assert_nonnull(sample);
        g_assert_true(gst_buffer_map(gst_sample_get_buffer(sample), &map,
                                     GST_MAP_READ));
        memcpy(&first, map.data, 2);
        gst_buffer_unmap(gst_sample_get_buffer(sample), &map);
        g_assert_false(GST_BUFFER_FLAG_IS_SET(gst_sample_get_buffer(sample),
                                              GST_BUFFER_FLAG_GAP));
        heard += first == 1234;
    }
    /* 200 ms of it: ten buffers of 20 ms, none lost and none twice. */
    g_assert_cmpuint(heard, ==, 10);
    PUMP_UNTIL(daemon_got(leg->daemon, 3, NULL) == 1);
    /* The same clock carries what is heard. */
    g_assert_cmpuint(daemon_got(leg->daemon, 2, NULL), >=, 10);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);
}

/* What somebody says arrives as 16 kHz mono, whatever it was. */
static void
test_voice_sink(
    Leg           *leg,
    gconstpointer  data
){
    gint16 out[LC_MATRIX_CALL_SPOKEN_TICK];
    g_autoptr(GError) error = NULL;
    GstElement *pipeline = gst_parse_launch(
        "audiotestsrc num-buffers=20 samplesperbuffer=960 volume=0.5 "
        "! audio/x-raw,format=S16LE,rate=48000,channels=2 "
        "! identity name=end", &error);
    g_autoptr(GstElement) end = gst_bin_get_by_name(GST_BIN(pipeline), "end");
    GstElement *sink = lc_matrix_call_voice_sink_new(leg->media, "PA_1",
                                                     "Bob");
    g_autoptr(GstMessage) message = NULL;
    g_autoptr(GstBus) bus = gst_element_get_bus(pipeline);
    guint i;

    (void)data;
    g_assert_no_error(error);
    gst_bin_add(GST_BIN(pipeline), sink);
    g_assert_true(gst_element_link(end, sink));
    gst_element_set_state(pipeline, GST_STATE_PLAYING);
    message = gst_bus_timed_pop_filtered(bus, 10 * GST_SECOND,
                                         GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
    g_assert_nonnull(message);
    g_assert_cmpint(GST_MESSAGE_TYPE(message), ==, GST_MESSAGE_EOS);
    for (i = 0; i < 10; i++)
        lc_matrix_call_media_tick(leg->media, out);
    PUMP_UNTIL(daemon_got(leg->daemon, 2, NULL) == 10);
    g_assert_cmpint(daemon_loudest(leg->daemon, 0), >, 10000);
    g_assert_true(daemon_was_told(leg->daemon, 7, "\"speaker\":\"Bob\""));
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);
}

/* A camera becomes JPEGs, small ones, and few. */
static void
test_picture_sink(
    Leg           *leg,
    gconstpointer  data
){
    g_autoptr(GError) error = NULL;
    GstElement *pipeline = gst_parse_launch(
        "videotestsrc num-buffers=61 "
        "! video/x-raw,width=2560,height=1440,framerate=30/1 "
        "! identity name=end", &error);
    g_autoptr(GstElement) end = gst_bin_get_by_name(GST_BIN(pipeline), "end");
    GstElement *sink = lc_matrix_call_picture_sink_new(
        leg->media, LC_MATRIX_CALL_PICTURE_CAMERA);
    g_autoptr(GstMessage) message = NULL;
    g_autoptr(GstBus) bus = gst_element_get_bus(pipeline);
    g_autoptr(GBytes) seen = NULL;
    const guint8 *bytes;
    gsize size;
    gsize i;
    gint width = 0;

    (void)data;
    g_assert_no_error(error);
    gst_bin_add(GST_BIN(pipeline), sink);
    g_assert_true(gst_element_link(end, sink));
    gst_element_set_state(pipeline, GST_STATE_PLAYING);
    message = gst_bus_timed_pop_filtered(bus, 20 * GST_SECOND,
                                         GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
    g_assert_nonnull(message);
    g_assert_cmpint(GST_MESSAGE_TYPE(message), ==, GST_MESSAGE_EOS);
    PUMP_UNTIL(daemon_got(leg->daemon, 5, &seen) > 0);
    /* Two seconds of thirty a second. */
    g_assert_cmpuint(daemon_got(leg->daemon, 5, NULL), <=, 3);
    bytes = g_bytes_get_data(seen, &size);
    g_assert_cmpint(bytes[0], ==, 1);
    g_assert_cmpmem(bytes + 4, 2, "\xff\xd8", 2);
    /* Its frame header says how wide it is. */
    for (i = 4; width == 0 && i + 8 < size; i++)
        if (bytes[i] == 0xff && bytes[i + 1] == 0xc0)
            width = bytes[i + 7] << 8 | bytes[i + 8];
    g_assert_cmpint(width, ==, 1280);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);
}

/* The agent's face: JPEGs in, video out. */
static void
test_picture_source(void)
{
    g_autoptr(GError) error = NULL;
    GstElement *maker = gst_parse_launch(
        "videotestsrc num-buffers=1 ! video/x-raw,width=320,height=240 "
        "! jpegenc ! appsink name=out", &error);
    g_autoptr(GstElement) made = gst_bin_get_by_name(GST_BIN(maker), "out");
    g_autoptr(GstSample) jpeg = NULL;
    g_autoptr(GstSample) shown = NULL;
    g_autoptr(GstElement) feed = NULL;
    GstElement *pipeline;
    GstElement *sink;
    gint width = 0;

    g_assert_no_error(error);
    gst_element_set_state(maker, GST_STATE_PLAYING);
    jpeg = gst_app_sink_try_pull_sample(GST_APP_SINK(made), 10 * GST_SECOND);
    g_assert_nonnull(jpeg);

    pipeline = pipeline_of(lc_matrix_call_picture_source_new(&feed),
                           "video/x-raw", &sink);
    g_assert_cmpint(gst_app_src_push_buffer(
        GST_APP_SRC(feed), gst_buffer_ref(gst_sample_get_buffer(jpeg))), ==,
        GST_FLOW_OK);
    shown = gst_app_sink_try_pull_sample(GST_APP_SINK(sink), 10 * GST_SECOND);
    g_assert_nonnull(shown);
    g_assert_true(gst_structure_get_int(
        gst_caps_get_structure(gst_sample_get_caps(shown), 0), "width",
        &width));
    g_assert_cmpint(width, ==, 320);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_element_set_state(maker, GST_STATE_NULL);
    gst_object_unref(pipeline);
    gst_object_unref(maker);
}

/* ========================================================================= */
/* A call, against a homeserver and a LiveKit server that are not            */
/* ========================================================================= */

typedef struct {
    MockHomeserver *mock;
    MockLivekit    *livekit;
    MatrixClient   *client;
    MatrixRoom     *room;
    LcMatrixCall   *call;
    Daemon         *daemon;
    GPtrArray      *states;     /* "state: reason" */
} CallFx;

/* State events of the room, as a sync brings them. */
static void
sync_state(
    CallFx      *f,
    const gchar *events
){
    g_autofree gchar *json = g_strdup_printf(
        "{\"next_batch\":\"x\",\"rooms\":{\"join\":{\"" ROOM "\":{\"state\":"
        "{\"events\":[%s]},\"timeline\":{\"events\":[]}}}}}", events);
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) root = json_from_string(json, &error);

    g_assert_no_error(error);
    g_assert_true(matrix_client_process_sync_internal(
        f->client, json_node_get_object(root), &error));
    g_assert_no_error(error);
}

/* @user is in the call from their device DEV, or has left it. */
static void
sync_membership(
    CallFx      *f,
    const gchar *user,
    gboolean     in
){
    g_autofree gchar *content = in ? g_strdup_printf(
        "{\"application\":\"m.call\",\"call_id\":\"\",\"scope\":\"m.room\","
        "\"device_id\":\"DEV\",\"expires\":14400000,\"created_ts\":%"
        G_GINT64_FORMAT ",\"focus_active\":{\"type\":\"livekit\","
        "\"focus_selection\":\"oldest_membership\"},\"foci_preferred\":[]}",
        g_get_real_time() / 1000) : g_strdup("{}");
    g_autofree gchar *event = g_strdup_printf(
        "{\"type\":\"org.matrix.msc3401.call.member\",\"state_key\":"
        "\"_%s_DEV_m.call\",\"sender\":\"%s\",\"event_id\":\"$call-%s-%d\","
        "\"origin_server_ts\":%" G_GINT64_FORMAT ",\"content\":%s}",
        user, user, user + 1, in, g_get_real_time() / 1000, content);

    sync_state(f, event);
}

/* In the call, as the room and the call's server both say. */
static void
is_in_call(
    CallFx      *f,
    const gchar *user,
    gboolean     in
){
    sync_membership(f, user, in);
    mock_livekit_has(f->livekit, user, "DEV", in);
}

static void
on_state(
    LcMatrixCall *call,
    const gchar  *state,
    const gchar  *reason,
    gpointer      user_data
){
    CallFx *f = user_data;

    (void)call;
    g_ptr_array_add(f->states, g_strdup_printf("%s: %s", state,
                                               reason != NULL ? reason : ""));
}

static gboolean
told(
    CallFx      *f,
    const gchar *what
){
    guint i;

    for (i = 0; i < f->states->len; i++)
        if (g_str_has_prefix(g_ptr_array_index(f->states, i), what))
            return TRUE;
    return FALSE;
}

/* Everybody but Eve. */
static gboolean
not_eve(
    MatrixRoom  *room,
    const gchar *user_id,
    gpointer     user_data
){
    (void)room;
    (void)user_data;
    return g_strcmp0(user_id, EVE) != 0;
}

#define MEMBER(user, name) \
    "{\"type\":\"m.room.member\",\"state_key\":\"" user "\",\"sender\":\"" \
    user "\",\"event_id\":\"$m" name "\",\"origin_server_ts\":1,\"content\":" \
    "{\"membership\":\"join\",\"displayname\":\"" name "\"}}"

static void
call_set_up(
    CallFx        *f,
    gconstpointer  data
){
    g_autoptr(MatrixHttp) http = NULL;
    g_autoptr(MatrixSession) session = NULL;
    g_autoptr(MatrixStore) store = NULL;

    (void)data;
    f->mock = mock_homeserver_new();
    f->livekit = mock_livekit_new(f->mock, ROOM, AGENT, "AGENT");
    f->daemon = daemon_new();
    f->states = g_ptr_array_new_with_free_func(g_free);

    http = mock_http_new(f->mock);
    matrix_http_set_max_retries(http, 0);
    store = MATRIX_STORE(matrix_store_memory_new());
    f->client = matrix_client_new(http, NULL, store);
    session = matrix_session_new(mock_homeserver_get_url(f->mock), AGENT,
                                 "AGENT", "tok");
    g_assert_true(matrix_client_set_session(f->client, session, NULL));
    sync_state(f, "{\"type\":\"m.room.create\",\"state_key\":\"\",\"sender\":"
                  "\"" BOB "\",\"event_id\":\"$c\",\"origin_server_ts\":1,"
                  "\"content\":{\"room_version\":\"11\"}},"
                  MEMBER(AGENT, "Agent") "," MEMBER(BOB, "Bob") ","
                  MEMBER(EVE, "Eve"));
    f->room = matrix_client_get_room(f->client, ROOM);
    g_assert_nonnull(f->room);

    mock_homeserver_add_response(f->mock, "PUT",
        "/_matrix/client/v3/rooms/" ROOM "/send/*", 200,
        "{\"event_id\":\"$ring\"}", NULL, NULL);

    f->call = lc_matrix_call_new("call-1", f->client, f->room, NULL, not_eve,
                                 NULL);
    g_signal_connect(f->call, "state", G_CALLBACK(on_state), f);
}

static void
call_tear_down(
    CallFx        *f,
    gconstpointer  data
){
    (void)data;
    lc_matrix_call_leave(f->call, "the test is over");
    /* The pipeline and the last requests end on their own time. */
    g_object_add_weak_pointer(G_OBJECT(f->call), (gpointer *)&f->call);
    g_object_unref(f->call);
    PUMP_UNTIL(f->call == NULL);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_clear_object(&f->client);
    mock_livekit_free(f->livekit);
    mock_homeserver_free(f->mock);
    daemon_free(f->daemon);
    g_ptr_array_unref(f->states);
    lc_matrix_call_set_haste(1);
}

/* A call that was answered: joined, its media open, its people named. */
static void
test_joins(
    CallFx        *f,
    gconstpointer  data
){
    (void)data;
    lc_matrix_call_open_media(f->call, f->daemon->path, "word");
    lc_matrix_call_join(f->call, TRUE, NULL);
    PUMP_UNTIL(told(f, "joined"));
    is_in_call(f, BOB, TRUE);
    PUMP_UNTIL(daemon_was_told(f->daemon, 7, "\"people\":[\"Bob\"]"));
    g_assert_false(told(f, "answered"));
    g_assert_false(told(f, "ringing"));

    lc_matrix_call_leave(f->call, "hung up");
    g_assert_true(told(f, "left: hung up"));
    PUMP_UNTIL(daemon_was_told(f->daemon, 6, "hung up"));
    lc_matrix_call_leave(f->call, "again");
    g_assert_false(told(f, "left: again"));
}

/* Somebody whose messages the agent does not take is not in the call as
 * far as clawtilla knows. */
static void
test_stranger_is_not_heard(
    CallFx        *f,
    gconstpointer  data
){
    (void)data;
    lc_matrix_call_open_media(f->call, f->daemon->path, "word");
    lc_matrix_call_join(f->call, FALSE, NULL);
    PUMP_UNTIL(told(f, "joined"));
    is_in_call(f, EVE, TRUE);
    is_in_call(f, BOB, TRUE);
    PUMP_UNTIL(daemon_was_told(f->daemon, 7, "\"people\":[\"Bob\"]"));
    g_assert_false(daemon_was_told(f->daemon, 7, "Eve"));
}

/* The ring that was sent, or NULL. */
static const gchar *
ring_sent(CallFx *f)
{
    guint i;

    for (i = 0; i < f->mock->requests->len; i++) {
        MockRequest *request = g_ptr_array_index(f->mock->requests, i);

        if (strstr(request->path, "/send/" MATRIX_RTC_NOTIFICATION_TYPE))
            return request->body;
    }
    return NULL;
}

/* A placed call rings whom it was asked to, and says when they come. */
static void
test_rings_and_is_answered(
    CallFx        *f,
    gconstpointer  data
){
    static const gchar *const bob[] = { BOB, NULL };

    (void)data;
    lc_matrix_call_join(f->call, TRUE, bob);
    PUMP_UNTIL(told(f, "ringing"));
    PUMP_UNTIL(ring_sent(f) != NULL);
    g_assert_nonnull(strstr(ring_sent(f), "\"notification_type\":\"ring\""));
    g_assert_nonnull(strstr(ring_sent(f), BOB));
    /* A membership that nobody is connected behind is not an answer. */
    sync_membership(f, BOB, TRUE);
    /* And a stranger in the call is not one either. */
    is_in_call(f, EVE, TRUE);
    g_usleep(300 * 1000);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_assert_false(told(f, "answered"));
    is_in_call(f, BOB, TRUE);
    PUMP_UNTIL(told(f, "answered"));
}

/* Nobody named, in a room of many: the room is told, and nobody rung. */
static void
test_tells_the_room(
    CallFx        *f,
    gconstpointer  data
){
    static const gchar *const nobody[] = { NULL };

    (void)data;
    lc_matrix_call_join(f->call, TRUE, nobody);
    PUMP_UNTIL(ring_sent(f) != NULL);
    g_assert_nonnull(strstr(ring_sent(f),
                            "\"notification_type\":\"notification\""));
}

static void
test_declined(
    CallFx        *f,
    gconstpointer  data
){
    static const gchar *const bob[] = { BOB, NULL };
    g_autoptr(JsonNode) root = NULL;
    g_autoptr(GError) error = NULL;

    (void)data;
    lc_matrix_call_join(f->call, TRUE, bob);
    PUMP_UNTIL(ring_sent(f) != NULL);
    root = json_from_string(
        "{\"next_batch\":\"y\",\"rooms\":{\"join\":{\"" ROOM "\":{\"state\":"
        "{\"events\":[]},\"timeline\":{\"events\":[{\"type\":\""
        MATRIX_RTC_DECLINE_TYPE "\",\"sender\":\"" BOB "\",\"event_id\":"
        "\"$no\",\"origin_server_ts\":5,\"content\":{\"m.relates_to\":"
        "{\"rel_type\":\"m.reference\",\"event_id\":\"$ring\"}}}]}}}}}",
        &error);
    g_assert_no_error(error);
    g_usleep(100 * 1000);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_assert_true(matrix_client_process_sync_internal(
        f->client, json_node_get_object(root), &error));
    PUMP_UNTIL(told(f, "left"));
    g_assert_true(told(f, "left: Bob declined the call"));
}

/* Nobody comes: over, and the reason says so. */
static void
test_not_answered(
    CallFx        *f,
    gconstpointer  data
){
    static const gchar *const bob[] = { BOB, NULL };

    (void)data;
    lc_matrix_call_set_haste(100);
    lc_matrix_call_join(f->call, TRUE, bob);
    PUMP_UNTIL(told(f, "left"));
    g_assert_true(told(f, "ringing"));
    g_assert_true(told(f, "left: nobody came to the call"));
}

/* A ring taken up too late: whoever rang has gone, and nobody else is
 * coming to end it. */
static void
test_nobody_there_any_more(
    CallFx        *f,
    gconstpointer  data
){
    (void)data;
    lc_matrix_call_set_haste(200);
    lc_matrix_call_join(f->call, TRUE, NULL);
    PUMP_UNTIL(told(f, "left"));
    g_assert_true(told(f, "joined"));
    g_assert_true(told(f, "left: nobody came to the call"));
}

/* The last one gone is the end, a little later; a stranger who stays does
 * not keep the agent there. */
static void
test_everybody_left(
    CallFx        *f,
    gconstpointer  data
){
    (void)data;
    lc_matrix_call_set_haste(20);
    lc_matrix_call_open_media(f->call, f->daemon->path, "word");
    lc_matrix_call_join(f->call, TRUE, NULL);
    PUMP_UNTIL(told(f, "joined"));
    is_in_call(f, BOB, TRUE);
    is_in_call(f, EVE, TRUE);
    PUMP_UNTIL(daemon_was_told(f->daemon, 7, "\"people\":[\"Bob\"]"));
    /* Longer than the wait: it is not begun while Bob is there. */
    g_usleep(100 * 1000);
    g_assert_false(told(f, "left"));
    is_in_call(f, BOB, FALSE);
    PUMP_UNTIL(told(f, "left"));
    g_assert_true(told(f, "left: everybody left the call"));
}

/* In a call that is going on nobody is rung: it is joined. */
static void
test_joins_what_is_going_on(
    CallFx        *f,
    gconstpointer  data
){
    static const gchar *const bob[] = { BOB, NULL };

    (void)data;
    sync_membership(f, BOB, TRUE);
    lc_matrix_call_join(f->call, TRUE, bob);
    PUMP_UNTIL(f->livekit->conn != NULL);
    mock_livekit_has(f->livekit, BOB, "DEV", TRUE);
    PUMP_UNTIL(told(f, "answered"));
    g_assert_false(told(f, "ringing"));
    g_assert_null(ring_sent(f));
}

/* A server that will not have the agent: said in words, and over. */
static void
test_cannot_join(
    CallFx        *f,
    gconstpointer  data
){
    (void)data;
    f->livekit->refuse = TRUE;
    lc_matrix_call_join(f->call, TRUE, NULL);
    PUMP_UNTIL(told(f, "left"));
    g_assert_true(told(f, "left: the call could not be joined: "));
    g_assert_false(told(f, "joined"));
}

/* clawtilla hanging up ends it here. */
static void
test_daemon_hangs_up(
    CallFx        *f,
    gconstpointer  data
){
    (void)data;
    lc_matrix_call_open_media(f->call, f->daemon->path, "word");
    lc_matrix_call_join(f->call, TRUE, NULL);
    PUMP_UNTIL(told(f, "joined"));
    is_in_call(f, BOB, TRUE);
    PUMP_UNTIL(daemon_got(f->daemon, 7, NULL) > 0);
    daemon_send(f->daemon, 6, "{\"reason\":\"30 minutes are up\"}", 29);
    PUMP_UNTIL(told(f, "left: "));
}

int
main(int argc, char **argv)
{
    static const gchar no[] =
        "{\"v\":1,\"kind\":\"control.error\",\"re\":\"media\",\"payload\":"
        "{\"code\":\"not-found\",\"message\":\"that call is over\"}}\n";

    g_test_init(&argc, &argv, NULL);
    gst_init(NULL, NULL);

#define LEG(name, answer, func) \
    g_test_add("/matrix-calls/" name, Leg, answer, leg_set_up, func, \
               leg_tear_down)
#define CALL(name, func) \
    g_test_add("/matrix-calls/call/" name, CallFx, NULL, call_set_up, func, \
               call_tear_down)

    LEG("media/hello", NULL, test_hello);
    LEG("media/refused", no, test_refused);
    g_test_add_func("/matrix-calls/media/nobody-there", test_nobody_there);
    LEG("media/speaks", NULL, test_speaks);
    LEG("media/flush", NULL, test_flush);
    LEG("media/silence-is-sent", NULL, test_silence_is_sent);
    LEG("media/mixes", NULL, test_mixes);
    LEG("media/never-far-behind", NULL, test_never_far_behind);
    LEG("media/primed", NULL, test_primed);
    LEG("media/a-hum-is-nobody", NULL, test_a_hum_is_nobody);
    LEG("media/who-speaks", NULL, test_who_speaks);
    LEG("media/pictures", NULL, test_pictures);
    LEG("media/nonsense", NULL, test_nonsense);
    LEG("media/goodbye", NULL, test_goodbye);
    LEG("media/our-goodbye", NULL, test_our_goodbye);
    g_test_add_func("/matrix-calls/media/deaf-daemon", test_deaf_daemon);
    LEG("gst/voice-source", NULL, test_voice_source);
    LEG("gst/voice-sink", NULL, test_voice_sink);
    LEG("gst/picture-sink", NULL, test_picture_sink);
    g_test_add_func("/matrix-calls/gst/picture-source", test_picture_source);
    CALL("joins", test_joins);
    CALL("stranger-is-not-heard", test_stranger_is_not_heard);
    CALL("rings-and-is-answered", test_rings_and_is_answered);
    CALL("tells-the-room", test_tells_the_room);
    CALL("declined", test_declined);
    CALL("not-answered", test_not_answered);
    CALL("nobody-there-any-more", test_nobody_there_any_more);
    CALL("everybody-left", test_everybody_left);
    CALL("joins-what-is-going-on", test_joins_what_is_going_on);
    CALL("cannot-join", test_cannot_join);
    CALL("daemon-hangs-up", test_daemon_hangs_up);
    return g_test_run();
}
