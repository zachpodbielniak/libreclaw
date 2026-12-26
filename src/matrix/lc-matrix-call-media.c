/*
 * lc-matrix-call-media.c - A call's sound and pictures, to and from clawtilla
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * VENTURE #1050.  Two threads for a connection, both blocking: one reads,
 * one writes.  The other two that come here are GStreamer's: the one that
 * plays the agent's voice, which is the call's clock
 * (lc_matrix_call_media_tick()), and the ones that decode what people say.
 */

#include "matrix/lc-matrix-call-media.h"

#include <gio/gunixsocketaddress.h>
#include <gst/audio/audio.h>
#include <json-glib/json-glib.h>
#include <math.h>
#include <string.h>

/* The frame kinds, as clawtilla numbers them. */
enum {
    KIND_READY   = 1,
    KIND_SOUND   = 2,
    KIND_PLAYED  = 3,
    KIND_FLUSH   = 4,
    KIND_PICTURE = 5,
    KIND_BYE     = 6,
    KIND_NOTE    = 7
};

#define HEADER_BYTES     (8)
#define SOUND_HEAD       (8)
#define PICTURE_HEAD     (4)
#define MAX_PICTURE      (2 * 1024 * 1024)
#define MAX_OTHER        (64 * 1024)
#define MAX_ANSWER       (4096)

/* More than this unwritten is a daemon that has stopped reading. */
#define MAX_QUEUED       (8 * 1024 * 1024)
/* And so is one that takes nothing for this long. */
#define WRITE_SECONDS    (5)
#define ANSWER_SECONDS   (15)

/*
 * Two ticks are held before a voice is let through, so that one packet a
 * little late is not a hole in a word.  A voice that runs ahead (its clock
 * is not ours) is cut back.
 */
#define PRIME_TICKS      (2)
#define MOST_TICKS       (20)
#define KEEP_TICKS       (3)

/* Quieter than this is nobody speaking. */
#define SPEAKING_LEVEL   (400.0)

typedef struct {
    guint32  number;
    GBytes  *pcm;      /* at LC_MATRIX_CALL_SPOKEN_RATE */
    gsize    at;       /* samples heard already */
} Sound;

typedef struct {
    gchar    *name;
    GArray   *samples;   /* gint16 */
    gdouble   level;     /* its loudness, smoothed over some 100 ms */
    gboolean  primed;
} Speaker;

struct _LcMatrixCallMedia {
    gint                    refs;       /* atomic */
    GMainContext           *context;

    /* Only on the context. */
    LcMatrixCallMediaFuncs  funcs;
    gpointer                user_data;

    /* Set before the threads are. */
    gchar                  *socket_path;
    gchar                  *hello;      /* holds the token; wiped */
    GCancellable           *cancel;
    GAsyncQueue            *out;        /* GBytes; an empty one: the end */
    gint                    queued;     /* bytes in it; atomic */

    GMutex                  lock;
    /* Under the lock. */
    gboolean                live;       /* frames may be sent */
    gboolean                over;
    GQueue                  sounds;     /* Sound */
    GHashTable             *speakers;   /* id -> Speaker */
    gchar                  *speaking;   /* the id last told */
    guint32                 heard;      /* the number of our last SOUND */
    gchar                 **people;

    /* The reader's. */
    GstAudioConverter      *converter;
    guint32                 converter_rate;
};

static guint32
get_be32(const guint8 *from)
{
    guint32 value;

    memcpy(&value, from, sizeof value);
    return GUINT32_FROM_BE(value);
}

static void
put_be32(guint8 *to, guint32 value)
{
    value = GUINT32_TO_BE(value);
    memcpy(to, &value, sizeof value);
}

static void
sound_free(gpointer data)
{
    Sound *sound = data;

    g_bytes_unref(sound->pcm);
    g_free(sound);
}

static void
speaker_free(gpointer data)
{
    Speaker *speaker = data;

    g_array_unref(speaker->samples);
    g_free(speaker->name);
    g_free(speaker);
}

/* ========================================================================= */
/* Out                                                                       */
/* ========================================================================= */

/* A frame with @head and then @tail in it. */
static GBytes *
frame_new(
    guint8         kind,
    gconstpointer  head,
    gsize          head_length,
    gconstpointer  tail,
    gsize          tail_length
){
    gsize length = HEADER_BYTES + head_length + tail_length;
    guint8 *data = g_malloc0(length);

    data[0] = kind;
    put_be32(data + 4, (guint32)(head_length + tail_length));
    if (head_length > 0)
        memcpy(data + HEADER_BYTES, head, head_length);
    if (tail_length > 0)
        memcpy(data + HEADER_BYTES + head_length, tail, tail_length);
    return g_bytes_new_take(data, length);
}

static GBytes *
frame_json(
    guint8      kind,
    JsonObject *object
){
    g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
    g_autofree gchar *text = NULL;

    json_node_set_object(node, object);
    text = json_to_string(node, FALSE);
    return frame_new(kind, text, strlen(text), NULL, 0);
}

/* Under the lock.  Takes @frame. */
static void
queue_frame(
    LcMatrixCallMedia *self,
    GBytes            *frame
){
    if (!self->live || self->over) {
        g_bytes_unref(frame);
        return;
    }
    g_atomic_int_add(&self->queued, (gint)g_bytes_get_size(frame));
    g_async_queue_push(self->out, frame);
    if (g_atomic_int_get(&self->queued) > MAX_QUEUED)
        g_cancellable_cancel(self->cancel);
}

/* Under the lock. */
static void
queue_people(LcMatrixCallMedia *self)
{
    g_autoptr(JsonObject) note = json_object_new();
    JsonArray *names = json_array_new();
    guint i;

    for (i = 0; self->people != NULL && self->people[i] != NULL; i++)
        json_array_add_string_element(names, self->people[i]);
    json_object_set_array_member(note, "people", names);
    queue_frame(self, frame_json(KIND_NOTE, note));
}

typedef struct {
    LcMatrixCallMedia   *media;
    gboolean             ended;
    gchar               *reason;
    LcMatrixCallPicture  source;
    GBytes              *jpeg;
} Told;

static void
told_free(gpointer data)
{
    Told *told = data;

    lc_matrix_call_media_unref(told->media);
    g_free(told->reason);
    g_clear_pointer(&told->jpeg, g_bytes_unref);
    g_free(told);
}

static gboolean
on_told(gpointer data)
{
    Told *told = data;
    LcMatrixCallMedia *self = told->media;

    if (told->ended) {
        void (*ended)(const gchar *, gpointer) = self->funcs.ended;

        memset(&self->funcs, 0, sizeof self->funcs);
        if (ended != NULL)
            ended(told->reason, self->user_data);
    } else if (self->funcs.picture != NULL) {
        self->funcs.picture(told->source, told->jpeg, self->user_data);
    }
    return G_SOURCE_REMOVE;
}

/* On the context, whichever thread this is.  Takes the ref of nothing. */
static void
tell(
    LcMatrixCallMedia   *self,
    const gchar         *ended,
    LcMatrixCallPicture  source,
    GBytes              *jpeg
){
    g_autoptr(GSource) idle = g_idle_source_new();
    Told *told = g_new0(Told, 1);

    told->media = lc_matrix_call_media_ref(self);
    told->ended = ended != NULL;
    told->reason = g_strdup(ended);
    told->source = source;
    told->jpeg = jpeg != NULL ? g_bytes_ref(jpeg) : NULL;
    g_source_set_priority(idle, G_PRIORITY_DEFAULT);
    g_source_set_callback(idle, on_told, told, told_free);
    g_source_attach(idle, self->context);
}

/* The end, whoever brought it about. */
static void
finish(
    LcMatrixCallMedia *self,
    const gchar       *reason
){
    gboolean first;

    g_mutex_lock(&self->lock);
    first = !self->over;
    self->over = TRUE;
    self->live = FALSE;
    g_queue_clear_full(&self->sounds, sound_free);
    g_mutex_unlock(&self->lock);
    if (first)
        tell(self, reason, 0, NULL);
}

typedef struct {
    LcMatrixCallMedia *media;
    GSocket           *socket;
} Writer;

/* Everything queued, until the empty one or a daemon that takes nothing. */
static gpointer
write_thread(gpointer data)
{
    Writer *writer = data;
    LcMatrixCallMedia *self = writer->media;
    gboolean going = TRUE;

    while (going) {
        g_autoptr(GBytes) frame = g_async_queue_pop(self->out);
        gsize length;
        const guint8 *bytes = g_bytes_get_data(frame, &length);
        gsize at = 0;

        if (length == 0)
            break;
        g_atomic_int_add(&self->queued, -(gint)length);
        while (at < length) {
            g_autoptr(GError) error = NULL;
            gssize wrote = g_socket_send_with_blocking(
                writer->socket, (const gchar *)bytes + at, length - at,
                FALSE, self->cancel, &error);

            if (wrote > 0) {
                at += (gsize)wrote;
            } else if (!g_error_matches(error, G_IO_ERROR,
                                        G_IO_ERROR_WOULD_BLOCK) ||
                       !g_socket_condition_timed_wait(
                           writer->socket, G_IO_OUT,
                           WRITE_SECONDS * G_USEC_PER_SEC, self->cancel,
                           NULL)) {
                going = FALSE;
                break;
            }
        }
    }

    /* The reader is waiting for bytes, and there will be none. */
    g_cancellable_cancel(self->cancel);
    g_object_unref(writer->socket);
    lc_matrix_call_media_unref(self);
    g_free(writer);
    return NULL;
}

/* ========================================================================= */
/* In                                                                        */
/* ========================================================================= */

/*
 * @samples at LC_MATRIX_CALL_SPOKEN_RATE.  The converter is kept from one
 * piece to the next: a sentence comes in many, and starting afresh in each
 * would click.
 */
static GBytes *
at_our_rate(
    LcMatrixCallMedia *self,
    guint32            rate,
    const guint8      *samples,
    gsize              length
){
    g_autofree gint16 *in = g_memdup2(samples, MAX(length, 2));
    gint16 *out;
    gsize frames = length / 2;
    gsize made;
    gpointer from[1];
    gpointer to[1];
    gsize i;

    for (i = 0; i < frames; i++)
        in[i] = GINT16_FROM_LE(in[i]);
    if (rate == LC_MATRIX_CALL_SPOKEN_RATE)
        return g_bytes_new_take(g_steal_pointer(&in), length);

    if (self->converter == NULL || self->converter_rate != rate) {
        GstAudioInfo said;
        GstAudioInfo ours;

        g_clear_pointer(&self->converter, gst_audio_converter_free);
        gst_audio_info_set_format(&said, GST_AUDIO_FORMAT_S16, (gint)rate, 1,
                                  NULL);
        gst_audio_info_set_format(&ours, GST_AUDIO_FORMAT_S16,
                                  LC_MATRIX_CALL_SPOKEN_RATE, 1, NULL);
        self->converter = gst_audio_converter_new(GST_AUDIO_CONVERTER_FLAG_NONE,
                                                  &said, &ours, NULL);
        self->converter_rate = rate;
    }
    made = self->converter != NULL
        ? gst_audio_converter_get_out_frames(self->converter, frames) : 0;
    out = g_new0(gint16, made + 1);
    from[0] = in;
    to[0] = out;
    if (made > 0)
        gst_audio_converter_samples(self->converter, GST_AUDIO_CONVERTER_FLAG_NONE,
                                    from, frames, to, made);
    return g_bytes_new_take(out, made * 2);
}

/* Returns: FALSE for a frame that makes no sense, or the goodbye. */
static gboolean
take_frame(
    LcMatrixCallMedia  *self,
    guint8              kind,
    const guint8       *payload,
    gsize               length,
    gchar             **why
){
    switch (kind) {
    case KIND_SOUND: {
        guint32 rate;
        Sound *sound;

        if (length < SOUND_HEAD || (length - SOUND_HEAD) % 2 != 0)
            break;
        rate = get_be32(payload + 4);
        if (rate < 8000 || rate > 48000)
            break;
        sound = g_new0(Sound, 1);
        sound->number = get_be32(payload);
        sound->pcm = at_our_rate(self, rate, payload + SOUND_HEAD,
                                 length - SOUND_HEAD);
        g_mutex_lock(&self->lock);
        g_queue_push_tail(&self->sounds, sound);
        g_mutex_unlock(&self->lock);
        return TRUE;
    }
    case KIND_FLUSH:
        g_mutex_lock(&self->lock);
        g_queue_clear_full(&self->sounds, sound_free);
        g_mutex_unlock(&self->lock);
        if (self->converter != NULL)
            gst_audio_converter_reset(self->converter);
        return TRUE;
    case KIND_PICTURE: {
        g_autoptr(GBytes) jpeg = NULL;

        if (length < PICTURE_HEAD ||
            (payload[0] != LC_MATRIX_CALL_PICTURE_FACE &&
             payload[0] != LC_MATRIX_CALL_PICTURE_AGENT_SCREEN))
            break;
        if (length > PICTURE_HEAD)
            jpeg = g_bytes_new(payload + PICTURE_HEAD, length - PICTURE_HEAD);
        tell(self, NULL, payload[0], jpeg);
        return TRUE;
    }
    case KIND_BYE: {
        g_autoptr(JsonParser) parser = json_parser_new();
        JsonNode *root;

        if (json_parser_load_from_data(parser, (const gchar *)payload,
                                       (gssize)length, NULL) &&
            (root = json_parser_get_root(parser)) != NULL &&
            JSON_NODE_HOLDS_OBJECT(root))
            *why = g_strdup(json_object_get_string_member_with_default(
                json_node_get_object(root), "reason", NULL));
        if (*why == NULL)
            *why = g_strdup("clawtilla ended the call");
        return FALSE;
    }
    default:
        /* READY tells us what we know, and a newer daemon may say more. */
        return TRUE;
    }
    *why = g_strdup("clawtilla sent something that is not call media");
    return FALSE;
}

/* The line that says which call this is, and the answer to it. */
static gboolean
shake_hands(
    LcMatrixCallMedia  *self,
    GSocketConnection  *connection,
    GError            **error
){
    GOutputStream *out = g_io_stream_get_output_stream(G_IO_STREAM(connection));
    GInputStream *in = g_io_stream_get_input_stream(G_IO_STREAM(connection));
    g_autoptr(GString) answer = g_string_new(NULL);
    g_autoptr(JsonParser) parser = json_parser_new();
    JsonObject *object;
    gboolean sent;

    sent = g_output_stream_write_all(out, self->hello, strlen(self->hello),
                                     NULL, self->cancel, error);
    memset(self->hello, 0, strlen(self->hello));
    if (!sent)
        return FALSE;

    /* A byte at a time: what follows the newline is already media. */
    g_socket_set_timeout(g_socket_connection_get_socket(connection),
                         ANSWER_SECONDS);
    for (;;) {
        gchar c;
        gssize got = g_input_stream_read(in, &c, 1, self->cancel, error);

        if (got < 0)
            return FALSE;
        if (got == 0 || answer->len > MAX_ANSWER) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                                "clawtilla did not take the call's sound");
            return FALSE;
        }
        if (c == '\n')
            break;
        g_string_append_c(answer, c);
    }
    g_socket_set_timeout(g_socket_connection_get_socket(connection), 0);

    if (!json_parser_load_from_data(parser, answer->str, (gssize)answer->len,
                                    error))
        return FALSE;
    if (!JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
        object = NULL;
    else
        object = json_node_get_object(json_parser_get_root(parser));
    if (object == NULL ||
        g_strcmp0(json_object_get_string_member_with_default(object, "kind",
                                                             NULL),
                  "call.media") != 0)
    {
        JsonNode *payload = object != NULL
            ? json_object_get_member(object, "payload") : NULL;

        g_set_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                    "clawtilla did not take the call's sound: %s",
                    payload != NULL && JSON_NODE_HOLDS_OBJECT(payload)
                        ? json_object_get_string_member_with_default(
                              json_node_get_object(payload), "message",
                              "no reason given")
                        : "no reason given");
        return FALSE;
    }
    return TRUE;
}

static gpointer
read_thread(gpointer data)
{
    LcMatrixCallMedia *self = data;
    g_autoptr(GSocketClient) client = g_socket_client_new();
    g_autoptr(GSocketAddress) address =
        g_unix_socket_address_new(self->socket_path);
    g_autoptr(GSocketConnection) connection = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *why = NULL;
    GInputStream *in;
    Writer *writer;

    connection = g_socket_client_connect(client,
                                         G_SOCKET_CONNECTABLE(address),
                                         self->cancel, &error);
    if (connection == NULL || !shake_hands(self, connection, &error)) {
        finish(self, error->message);
        lc_matrix_call_media_unref(self);
        return NULL;
    }

    writer = g_new0(Writer, 1);
    writer->media = lc_matrix_call_media_ref(self);
    writer->socket = g_object_ref(g_socket_connection_get_socket(connection));
    g_thread_unref(g_thread_new("lc-call-write", write_thread, writer));

    g_mutex_lock(&self->lock);
    if (!self->over) {
        self->live = TRUE;
        queue_people(self);
    }
    g_mutex_unlock(&self->lock);

    in = g_io_stream_get_input_stream(G_IO_STREAM(connection));
    for (;;) {
        guint8 head[HEADER_BYTES];
        g_autofree guint8 *payload = NULL;
        gsize got = 0;
        gsize length;

        if (!g_input_stream_read_all(in, head, sizeof head, &got,
                                     self->cancel, &error) ||
            got < sizeof head)
            break;
        length = get_be32(head + 4);
        if (head[1] != 0 || head[2] != 0 || head[3] != 0 ||
            length > (head[0] == KIND_PICTURE ? MAX_PICTURE : MAX_OTHER))
        {
            why = g_strdup("clawtilla sent something that is not call media");
            break;
        }
        payload = g_malloc(MAX(length, 1));
        if (!g_input_stream_read_all(in, payload, length, &got, self->cancel,
                                     &error) ||
            got < length)
            break;
        if (!take_frame(self, head[0], payload, length, &why))
            break;
    }

    finish(self, why != NULL ? why : "the connection to clawtilla was lost");
    /* The writer goes too; a goodbye that was queued is written first. */
    g_async_queue_push(self->out, g_bytes_new_static("", 0));
    lc_matrix_call_media_unref(self);
    return NULL;
}

/* ========================================================================= */
/* The call's side                                                           */
/* ========================================================================= */

/* Under the lock: the agent's next samples. */
static void
speak(
    LcMatrixCallMedia *self,
    gint16            *out
){
    gsize filled = 0;

    memset(out, 0, LC_MATRIX_CALL_SPOKEN_TICK * sizeof *out);
    while (!g_queue_is_empty(&self->sounds)) {
        Sound *sound = g_queue_peek_head(&self->sounds);
        gsize size;
        const gint16 *samples = g_bytes_get_data(sound->pcm, &size);
        gsize left = size / 2 - sound->at;
        gsize take = MIN(left, LC_MATRIX_CALL_SPOKEN_TICK - filled);
        guint8 number[4];

        if (take > 0)
            memcpy(out + filled, samples + sound->at, take * sizeof *out);
        filled += take;
        sound->at += take;
        if (take < left)
            break;
        /* All of it is out: this is how the agent is told where it was
         * when somebody spoke over it. */
        put_be32(number, sound->number);
        queue_frame(self, frame_new(KIND_PLAYED, number, sizeof number,
                                    NULL, 0));
        sound_free(g_queue_pop_head(&self->sounds));
    }
}

/* Under the lock: who is speaking, when it is somebody else than before. */
static void
tell_speaker(
    LcMatrixCallMedia *self,
    const gchar       *id,
    const Speaker     *speaker
){
    g_autoptr(JsonObject) note = NULL;

    if (g_strcmp0(id, self->speaking) == 0)
        return;
    g_free(self->speaking);
    self->speaking = g_strdup(id);
    note = json_object_new();
    json_object_set_string_member(note, "speaker", speaker->name);
    queue_frame(self, frame_json(KIND_NOTE, note));
}

/* Under the lock: what everybody said in this tick, as one. */
static void
listen(LcMatrixCallMedia *self)
{
    gint32 sum[LC_MATRIX_CALL_HEARD_TICK] = { 0 };
    gint16 mixed[LC_MATRIX_CALL_HEARD_TICK];
    guint8 head[SOUND_HEAD];
    GHashTableIter iter;
    gpointer id;
    gpointer value;
    const gchar *loudest_id = NULL;
    const Speaker *loudest = NULL;
    guint i;

    g_hash_table_iter_init(&iter, self->speakers);
    while (g_hash_table_iter_next(&iter, &id, &value)) {
        Speaker *speaker = value;
        const gint16 *samples = (const gint16 *)speaker->samples->data;
        gdouble energy = 0.0;

        if (!speaker->primed &&
            speaker->samples->len >= PRIME_TICKS * LC_MATRIX_CALL_HEARD_TICK)
            speaker->primed = TRUE;
        if (speaker->samples->len < LC_MATRIX_CALL_HEARD_TICK)
            speaker->primed = FALSE;
        if (speaker->primed) {
            for (i = 0; i < LC_MATRIX_CALL_HEARD_TICK; i++) {
                sum[i] += samples[i];
                energy += (gdouble)samples[i] * samples[i];
            }
            g_array_remove_range(speaker->samples, 0,
                                 LC_MATRIX_CALL_HEARD_TICK);
        }
        energy = sqrt(energy / LC_MATRIX_CALL_HEARD_TICK);
        speaker->level += (energy - speaker->level) / 5.0;
        if (speaker->level > SPEAKING_LEVEL &&
            (loudest == NULL || speaker->level > loudest->level))
        {
            loudest = speaker;
            loudest_id = id;
        }
    }
    if (loudest != NULL)
        tell_speaker(self, loudest_id, loudest);

    for (i = 0; i < LC_MATRIX_CALL_HEARD_TICK; i++)
        mixed[i] = GINT16_TO_LE((gint16)CLAMP(sum[i], G_MININT16, G_MAXINT16));
    put_be32(head, ++self->heard);
    put_be32(head + 4, LC_MATRIX_CALL_HEARD_RATE);
    queue_frame(self, frame_new(KIND_SOUND, head, sizeof head, mixed,
                                sizeof mixed));
}

void
lc_matrix_call_media_tick(
    LcMatrixCallMedia *self,
    gint16            *out
){
    g_return_if_fail(self != NULL && out != NULL);

    g_mutex_lock(&self->lock);
    speak(self, out);
    if (self->live)
        listen(self);
    g_mutex_unlock(&self->lock);
}

void
lc_matrix_call_media_hear(
    LcMatrixCallMedia *self,
    const gchar       *speaker,
    const gchar       *name,
    const gint16      *samples,
    gsize              count
){
    Speaker *who;

    g_return_if_fail(self != NULL && speaker != NULL);

    g_mutex_lock(&self->lock);
    who = g_hash_table_lookup(self->speakers, speaker);
    if (who == NULL) {
        who = g_new0(Speaker, 1);
        who->name = g_strdup(name != NULL ? name : speaker);
        who->samples = g_array_new(FALSE, FALSE, sizeof(gint16));
        g_hash_table_insert(self->speakers, g_strdup(speaker), who);
    }
    g_array_append_vals(who->samples, samples, (guint)count);
    if (who->samples->len > MOST_TICKS * LC_MATRIX_CALL_HEARD_TICK)
        g_array_remove_range(who->samples, 0,
                             who->samples->len -
                                 KEEP_TICKS * LC_MATRIX_CALL_HEARD_TICK);
    g_mutex_unlock(&self->lock);
}

void
lc_matrix_call_media_forget(
    LcMatrixCallMedia *self,
    const gchar       *speaker
){
    g_return_if_fail(self != NULL && speaker != NULL);

    g_mutex_lock(&self->lock);
    g_hash_table_remove(self->speakers, speaker);
    g_mutex_unlock(&self->lock);
}

void
lc_matrix_call_media_set_people(
    LcMatrixCallMedia  *self,
    const gchar *const *names
){
    g_return_if_fail(self != NULL);

    g_mutex_lock(&self->lock);
    if (self->people == NULL || names == NULL ||
        !g_strv_equal((const gchar *const *)self->people, names))
    {
        g_strfreev(self->people);
        self->people = g_strdupv((gchar **)names);
        queue_people(self);
    }
    g_mutex_unlock(&self->lock);
}

void
lc_matrix_call_media_send_picture(
    LcMatrixCallMedia   *self,
    LcMatrixCallPicture  source,
    GBytes              *jpeg
){
    guint8 head[PICTURE_HEAD] = { (guint8)source, 0, 0, 0 };
    gsize length = 0;
    gconstpointer data = NULL;

    g_return_if_fail(self != NULL);

    if (jpeg != NULL)
        data = g_bytes_get_data(jpeg, &length);
    /* One over the limit would end the call. */
    if (length > MAX_PICTURE - PICTURE_HEAD)
        return;
    g_mutex_lock(&self->lock);
    queue_frame(self, frame_new(KIND_PICTURE, head, sizeof head, data,
                                length));
    g_mutex_unlock(&self->lock);
}

void
lc_matrix_call_media_open(
    LcMatrixCallMedia *self,
    const gchar       *socket_path,
    const gchar       *call,
    const gchar       *token
){
    g_autoptr(JsonObject) payload = json_object_new();
    g_autoptr(JsonObject) envelope = json_object_new();
    g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
    g_autofree gchar *line = NULL;

    g_return_if_fail(self != NULL && self->socket_path == NULL);

    json_object_set_string_member(payload, "call", call);
    json_object_set_string_member(payload, "token", token);
    json_object_set_int_member(envelope, "v", 1);
    json_object_set_string_member(envelope, "kind", "call.media");
    json_object_set_string_member(envelope, "id", "media");
    json_object_set_object_member(envelope, "payload",
                                  json_object_ref(payload));
    json_node_set_object(node, envelope);
    line = json_to_string(node, FALSE);
    self->hello = g_strconcat(line, "\n", NULL);
    memset(line, 0, strlen(line));
    self->socket_path = g_strdup(socket_path);
    g_thread_unref(g_thread_new("lc-call-read", read_thread,
                                lc_matrix_call_media_ref(self)));
}

void
lc_matrix_call_media_close(
    LcMatrixCallMedia *self,
    const gchar       *reason
){
    g_autoptr(JsonObject) bye = NULL;

    g_return_if_fail(self != NULL);

    memset(&self->funcs, 0, sizeof self->funcs);
    g_mutex_lock(&self->lock);
    if (self->live && !self->over) {
        bye = json_object_new();
        json_object_set_string_member(bye, "reason",
                                      reason != NULL ? reason : "hung up");
        queue_frame(self, frame_json(KIND_BYE, bye));
        g_async_queue_push(self->out, g_bytes_new_static("", 0));
    } else {
        /* Still dialling: there is nobody to say goodbye to. */
        g_cancellable_cancel(self->cancel);
    }
    self->over = TRUE;
    self->live = FALSE;
    g_queue_clear_full(&self->sounds, sound_free);
    g_mutex_unlock(&self->lock);
}

LcMatrixCallMedia *
lc_matrix_call_media_new(
    const LcMatrixCallMediaFuncs *funcs,
    gpointer                      user_data
){
    LcMatrixCallMedia *self = g_new0(LcMatrixCallMedia, 1);

    self->refs = 1;
    self->context = g_main_context_ref_thread_default();
    if (funcs != NULL)
        self->funcs = *funcs;
    self->user_data = user_data;
    self->cancel = g_cancellable_new();
    self->out = g_async_queue_new_full((GDestroyNotify)g_bytes_unref);
    self->speakers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                           speaker_free);
    g_queue_init(&self->sounds);
    g_mutex_init(&self->lock);
    return self;
}

LcMatrixCallMedia *
lc_matrix_call_media_ref(LcMatrixCallMedia *self)
{
    g_atomic_int_inc(&self->refs);
    return self;
}

void
lc_matrix_call_media_unref(LcMatrixCallMedia *self)
{
    if (!g_atomic_int_dec_and_test(&self->refs))
        return;
    if (self->hello != NULL)
        memset(self->hello, 0, strlen(self->hello));
    g_free(self->hello);
    g_free(self->socket_path);
    g_free(self->speaking);
    g_strfreev(self->people);
    g_object_unref(self->cancel);
    g_async_queue_unref(self->out);
    g_queue_clear_full(&self->sounds, sound_free);
    g_hash_table_unref(self->speakers);
    g_clear_pointer(&self->converter, gst_audio_converter_free);
    g_mutex_clear(&self->lock);
    g_main_context_unref(self->context);
    g_free(self);
}
