/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-http-tts-room.c - the room reaches a self-hosted TTS server
 *
 * A self-hosted synthesiser picks its voice from the room it is speaking
 * into.  If the room never leaves libreclaw, every room gets the same
 * default voice and nothing reports an error -- the only symptom is a human
 * saying "that is not the voice from yesterday".  That is what these tests
 * exist to catch, so the wire-level cases assert on the BYTES POSTED, not
 * on the options table that was assembled to produce them.
 *
 * The file covers both halves of the chain and the seam between them:
 *
 *   1. LcHttpTts alone -- what lands in the JSON body for a given voice
 *      and options table, including escaping, omission and the exact
 *      unchanged body when neither is known.
 *   2. LcAudioManager alone -- that a room_id is put into the per-call
 *      options and that the configured options table is not mutated.
 *   3. Both together -- synthesize_sync() through a real LcHttpTts to a
 *      loopback server, which is the path that regressed.
 *
 * A SoupServer on 127.0.0.1:0 captures the request body and answers with a
 * short but valid WAV; no network and no real synthesiser is involved.  It
 * runs its own GMainContext on its own thread because
 * lc_audio_manager_synthesize_sync() iterates a *nested* context and never
 * touches the default one -- a server attached to the default context would
 * simply never accept the connection.
 */

#include "libreclaw.h"

#include <libsoup/soup.h>
#include <json-glib/json-glib.h>
#include <string.h>

/* Nothing here talks to a real network, so a stuck request means a broken
 * build rather than a slow link.  Fail the test instead of hanging the
 * suite forever waiting on a callback that is not coming. */
#define WAIT_TIMEOUT_MS 15000

/* ========================================================================= *
 * A mock TTS server on its own thread.                                       *
 * ========================================================================= */

typedef struct {
    GMainContext *ctx;
    GMainLoop    *loop;
    GThread      *thread;
    SoupServer   *server;
    guint         port;
    GMutex        lock;
    gchar        *last_body;   /* the JSON body of the most recent POST */
    guint         requests;
    gint          status;      /* atomic: refuse with this, 0 to answer */
} MockTtsServer;

/*
 * Sample geometry for the stub's audio: 20 ms of silence, 8 kHz, mono,
 * 16-bit PCM.  20 ms is exactly one Opus frame, so ffmpeg can encode it
 * without padding a partial frame.
 */
#define WAV_SAMPLE_RATE 8000
#define WAV_NUM_SAMPLES 160                     /* 20 ms @ 8 kHz */
#define WAV_DATA_BYTES  (WAV_NUM_SAMPLES * 2)   /* 16-bit mono   */

/*
 * Build a minimal but *valid* PCM WAV.
 *
 * It has to be a real WAV rather than a bare "RIFF" prefix: on the happy
 * path lc_audio_manager_synthesize_sync() pipes the synthesised audio
 * through lc_audio_compress_to_opus(), which shells out to ffmpeg.  A
 * malformed header makes ffmpeg fail, the manager logs a g_warning, and
 * that warning is fatal under GTest.
 */
static GBytes *
make_silent_wav(void)
{
    static const guint8 silence[WAV_DATA_BYTES];  /* zero-initialised */
    GByteArray *a;
    guint32     u32;
    guint16     u16;

    a = g_byte_array_new();

    g_byte_array_append(a, (const guint8 *)"RIFF", 4);
    u32 = GUINT32_TO_LE(36 + WAV_DATA_BYTES);   /* RIFF chunk size  */
    g_byte_array_append(a, (const guint8 *)&u32, 4);
    g_byte_array_append(a, (const guint8 *)"WAVEfmt ", 8);
    u32 = GUINT32_TO_LE(16);                    /* fmt chunk size   */
    g_byte_array_append(a, (const guint8 *)&u32, 4);
    u16 = GUINT16_TO_LE(1);                     /* PCM              */
    g_byte_array_append(a, (const guint8 *)&u16, 2);
    u16 = GUINT16_TO_LE(1);                     /* channels         */
    g_byte_array_append(a, (const guint8 *)&u16, 2);
    u32 = GUINT32_TO_LE(WAV_SAMPLE_RATE);       /* sample rate      */
    g_byte_array_append(a, (const guint8 *)&u32, 4);
    u32 = GUINT32_TO_LE(WAV_SAMPLE_RATE * 2);   /* byte rate        */
    g_byte_array_append(a, (const guint8 *)&u32, 4);
    u16 = GUINT16_TO_LE(2);                     /* block align      */
    g_byte_array_append(a, (const guint8 *)&u16, 2);
    u16 = GUINT16_TO_LE(16);                    /* bits per sample  */
    g_byte_array_append(a, (const guint8 *)&u16, 2);
    g_byte_array_append(a, (const guint8 *)"data", 4);
    u32 = GUINT32_TO_LE(WAV_DATA_BYTES);        /* data chunk size  */
    g_byte_array_append(a, (const guint8 *)&u32, 4);
    g_byte_array_append(a, silence, sizeof silence);

    return g_byte_array_free_to_bytes(a);
}

/* Runs on the server thread; the captured body is read from the test
 * thread, so both sides take the lock. */
static void
mock_tts_cb(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    MockTtsServer   *mock = user_data;
    SoupMessageBody *body;
    g_autoptr(GBytes) wav = NULL;
    gconstpointer    data;
    gsize            len;

    (void)server;
    (void)path;
    (void)query;

    body = soup_server_message_get_request_body(msg);

    g_mutex_lock(&mock->lock);
    g_free(mock->last_body);
    mock->last_body = g_strndup(body->data, body->length);
    mock->requests++;
    g_mutex_unlock(&mock->lock);

    wav  = make_silent_wav();
    data = g_bytes_get_data(wav, &len);

    /* A refusal comes with a body too, as real ones do. */
    if (g_atomic_int_get(&mock->status) != 0) {
        soup_server_message_set_status(msg,
            (guint)g_atomic_int_get(&mock->status), NULL);
        soup_server_message_set_response(msg, "application/json",
            SOUP_MEMORY_STATIC, "{\"error\":\"refused\"}", 19);
        return;
    }

    soup_server_message_set_status(msg, 200, NULL);
    soup_server_message_set_response(msg, "audio/wav",
                                     SOUP_MEMORY_COPY, data, len);
}

static gpointer
mock_tts_thread_func(gpointer user_data)
{
    MockTtsServer *mock = user_data;

    g_main_context_push_thread_default(mock->ctx);
    g_main_loop_run(mock->loop);
    g_main_context_pop_thread_default(mock->ctx);

    return NULL;
}

/*
 * Creates the server and starts listening while @ctx is thread-default, so
 * every source SoupServer creates is attached to @ctx rather than to the
 * default context.  Only then does the worker thread start iterating it.
 */
static MockTtsServer *
mock_tts_server_new(void)
{
    MockTtsServer *mock = g_new0(MockTtsServer, 1);
    g_autoptr(GError) error = NULL;
    GSList *uris;

    g_mutex_init(&mock->lock);

    mock->ctx  = g_main_context_new();
    mock->loop = g_main_loop_new(mock->ctx, FALSE);

    g_main_context_push_thread_default(mock->ctx);

    mock->server = soup_server_new(NULL, NULL);
    soup_server_add_handler(mock->server, "/synthesize", mock_tts_cb,
                            mock, NULL);

    if (!soup_server_listen_local(mock->server, 0,
                                  SOUP_SERVER_LISTEN_IPV4_ONLY, &error))
        g_error("mock TTS server failed to listen: %s",
                error != NULL ? error->message : "unknown");

    uris = soup_server_get_uris(mock->server);
    g_assert_nonnull(uris);
    mock->port = g_uri_get_port((GUri *)uris->data);
    g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);

    g_main_context_pop_thread_default(mock->ctx);

    mock->thread = g_thread_new("mock-tts", mock_tts_thread_func, mock);

    return mock;
}

static gboolean
mock_tts_quit_cb(gpointer user_data)
{
    MockTtsServer *mock = user_data;

    soup_server_disconnect(mock->server);
    g_main_loop_quit(mock->loop);

    return G_SOURCE_REMOVE;
}

static void
mock_tts_server_free(MockTtsServer *mock)
{
    if (mock == NULL)
        return;

    /* Tear the server down on the thread that owns it. */
    g_main_context_invoke(mock->ctx, mock_tts_quit_cb, mock);
    g_thread_join(mock->thread);

    g_clear_object(&mock->server);
    g_main_loop_unref(mock->loop);
    g_main_context_unref(mock->ctx);
    g_free(mock->last_body);
    g_mutex_clear(&mock->lock);
    g_free(mock);
}

static gchar *
mock_tts_server_dup_last_body(MockTtsServer *mock)
{
    gchar *body;

    g_mutex_lock(&mock->lock);
    body = g_strdup(mock->last_body);
    g_mutex_unlock(&mock->lock);

    return body;
}

static gchar *
mock_tts_server_url(MockTtsServer *mock)
{
    return g_strdup_printf("http://127.0.0.1:%u/synthesize", mock->port);
}

/* ========================================================================= *
 * JSON helpers.                                                             *
 *                                                                           *
 * These parse the captured body rather than substring-matching it: a        *
 * substring search cannot tell a member name from the same text appearing   *
 * inside the spoken sentence, and it cannot check escaping at all.          *
 * ========================================================================= */

static JsonObject *
body_parse(const gchar *body)
{
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(GError)     error  = NULL;
    JsonNode             *root;

    g_assert_nonnull(body);

    parser = json_parser_new();
    g_assert_true(json_parser_load_from_data(parser, body, -1, &error));
    g_assert_no_error(error);

    root = json_parser_get_root(parser);
    g_assert_nonnull(root);
    g_assert_true(JSON_NODE_HOLDS_OBJECT(root));

    return json_object_ref(json_node_get_object(root));
}

/* Returns the member as a string, or NULL when it is absent. */
static const gchar *
body_member(JsonObject *obj, const gchar *name)
{
    if (!json_object_has_member(obj, name))
        return NULL;

    return json_object_get_string_member(obj, name);
}

/* ========================================================================= *
 * Driving LcHttpTts directly.                                               *
 * ========================================================================= */

typedef struct {
    GBytes   *audio;
    GError   *error;
    gboolean  done;
} SynthResult;

static void
on_synth_done(GObject *source, GAsyncResult *res, gpointer user_data)
{
    SynthResult *sr = user_data;

    sr->audio = lc_tts_provider_synthesize_finish(LC_TTS_PROVIDER(source),
                                                  res, &sr->error);
    sr->done = TRUE;
}

static gboolean
on_wait_timeout(gpointer user_data)
{
    gboolean *timed_out = user_data;

    *timed_out = TRUE;

    return G_SOURCE_REMOVE;
}

/*
 * Drives @tts to completion on the default context and returns the body the
 * server saw.  Freeing is the caller's problem.
 */
static gchar *
post_and_capture_with(MockTtsServer *mock,
                      LcHttpTts     *tts,
                      const gchar   *text,
                      const gchar   *voice,
                      GHashTable    *options)
{
    SynthResult sr = { NULL, NULL, FALSE };
    gboolean    timed_out = FALSE;
    guint       timeout_id;

    lc_tts_provider_synthesize_async(LC_TTS_PROVIDER(tts), text,
                                     voice, options, NULL,
                                     on_synth_done, &sr);

    timeout_id = g_timeout_add(WAIT_TIMEOUT_MS, on_wait_timeout, &timed_out);

    while (!sr.done && !timed_out)
        g_main_context_iteration(NULL, TRUE);

    g_assert_false(timed_out);
    g_source_remove(timeout_id);

    g_assert_no_error(sr.error);
    g_assert_nonnull(sr.audio);
    g_bytes_unref(sr.audio);

    return mock_tts_server_dup_last_body(mock);
}

/* Same, against a stock provider with the default "text" field. */
static gchar *
post_and_capture(MockTtsServer *mock,
                 const gchar   *voice,
                 GHashTable    *options)
{
    g_autoptr(LcHttpTts) tts = NULL;
    g_autofree gchar    *url = NULL;

    url = mock_tts_server_url(mock);
    tts = lc_http_tts_new(url, NULL, NULL, "audio/wav", NULL);
    g_assert_nonnull(tts);

    return post_and_capture_with(mock, tts, "hello", voice, options);
}

/* An options table that owns nothing, for the string literals below. */
static GHashTable *
opts_new(const gchar *key, const gchar *value)
{
    GHashTable *ht;

    ht = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, NULL);
    if (key != NULL)
        g_hash_table_insert(ht, (gpointer)key, (gpointer)value);

    return ht;
}

/* ========================================================================= *
 * Wire-level tests: what LcHttpTts actually POSTs.                          *
 * ========================================================================= */

/* The room the reply is going to must appear in the POST body: it is the
 * only thing a self-hosted server can key a per-room voice on. */
static void
test_room_reaches_the_server(void)
{
    MockTtsServer        *mock = mock_tts_server_new();
    g_autoptr(GHashTable) options = NULL;
    g_autofree gchar     *body = NULL;
    g_autoptr(JsonObject) obj = NULL;

    options = opts_new("room_id", "!room:example.org");
    body    = post_and_capture(mock, NULL, options);
    obj     = body_parse(body);

    g_assert_cmpstr(body_member(obj, "room"), ==, "!room:example.org");
    g_assert_cmpstr(body_member(obj, "text"), ==, "hello");
    /* Only the text and the room -- no voice was known. */
    g_assert_cmpuint(json_object_get_size(obj), ==, 2);

    mock_tts_server_free(mock);
}

/* A configured voice reaches the server too, by the same route. */
static void
test_voice_reaches_the_server(void)
{
    MockTtsServer        *mock = mock_tts_server_new();
    g_autofree gchar     *body = NULL;
    g_autoptr(JsonObject) obj = NULL;

    body = post_and_capture(mock, "af_bella", NULL);
    obj  = body_parse(body);

    g_assert_cmpstr(body_member(obj, "voice"), ==, "af_bella");
    g_assert_cmpstr(body_member(obj, "text"), ==, "hello");
    g_assert_cmpuint(json_object_get_size(obj), ==, 2);

    mock_tts_server_free(mock);
}

/* Both together, which is the shape of every real call. */
static void
test_room_and_voice_reach_the_server(void)
{
    MockTtsServer        *mock = mock_tts_server_new();
    g_autoptr(GHashTable) options = NULL;
    g_autofree gchar     *body = NULL;
    g_autoptr(JsonObject) obj = NULL;

    options = opts_new("room_id", "!room:example.org");
    body    = post_and_capture(mock, "af_bella", options);
    obj     = body_parse(body);

    g_assert_cmpstr(body_member(obj, "text"),  ==, "hello");
    g_assert_cmpstr(body_member(obj, "room"),  ==, "!room:example.org");
    g_assert_cmpstr(body_member(obj, "voice"), ==, "af_bella");
    g_assert_cmpuint(json_object_get_size(obj), ==, 3);

    mock_tts_server_free(mock);
}

/* Both members are additive: with neither known the body is byte-for-byte
 * what every existing server already accepts, so this cannot break them. */
static void
test_body_unchanged_when_nothing_is_known(void)
{
    MockTtsServer        *mock = mock_tts_server_new();
    g_autofree gchar     *body = NULL;
    g_autoptr(JsonObject) obj = NULL;

    body = post_and_capture(mock, NULL, NULL);

    /* Byte-identical, not merely "has a text member": the whole promise of
     * the change is that a server which ignores room and voice sees exactly
     * the request it saw before. */
    g_assert_cmpstr(body, ==, "{\"text\":\"hello\"}");

    obj = body_parse(body);
    g_assert_null(body_member(obj, "room"));
    g_assert_null(body_member(obj, "voice"));
    g_assert_cmpuint(json_object_get_size(obj), ==, 1);

    mock_tts_server_free(mock);
}

/* An options table with no room_id in it is the common case for a caller
 * that has provider options configured but no room -- a cron job, say. */
static void
test_options_without_room_id_add_nothing(void)
{
    MockTtsServer        *mock = mock_tts_server_new();
    g_autoptr(GHashTable) options = NULL;
    g_autofree gchar     *body = NULL;

    options = opts_new("pronunciation_file", "/etc/libreclaw/pron.yaml");
    body    = post_and_capture(mock, NULL, options);

    /* Unrelated options stay on this side of the wire. */
    g_assert_cmpstr(body, ==, "{\"text\":\"hello\"}");

    mock_tts_server_free(mock);
}

/* An empty room is not a room.  Sending "" would make the server look up a
 * profile for the empty string instead of falling back to its default. */
static void
test_empty_room_is_omitted(void)
{
    MockTtsServer        *mock = mock_tts_server_new();
    g_autoptr(GHashTable) options = NULL;
    g_autofree gchar     *body = NULL;
    g_autoptr(JsonObject) obj = NULL;

    options = opts_new("room_id", "");
    body    = post_and_capture(mock, "", options);
    obj     = body_parse(body);

    g_assert_null(body_member(obj, "room"));
    g_assert_null(body_member(obj, "voice"));
    g_assert_cmpuint(json_object_get_size(obj), ==, 1);

    mock_tts_server_free(mock);
}

/* Room ids and voice names are operator-supplied strings, so they have to
 * survive the JSON encoder.  A quote or a backslash built into the body by
 * hand would produce a document the server cannot parse; going through
 * JsonBuilder is what makes this safe, and this test is what keeps it that
 * way. */
static void
test_room_and_voice_are_escaped(void)
{
    MockTtsServer        *mock = mock_tts_server_new();
    g_autoptr(GHashTable) options = NULL;
    g_autofree gchar     *body = NULL;
    g_autoptr(JsonObject) obj = NULL;

    options = opts_new("room_id", "!quote\"back\\slash\nnewline:example.org");
    body    = post_and_capture(mock, "voice \"with\" quotes", options);
    obj     = body_parse(body);   /* would fail outright on bad escaping */

    g_assert_cmpstr(body_member(obj, "room"), ==,
                    "!quote\"back\\slash\nnewline:example.org");
    g_assert_cmpstr(body_member(obj, "voice"), ==, "voice \"with\" quotes");

    mock_tts_server_free(mock);
}

/* Non-ASCII must round-trip too: room display names and voice ids are not
 * guaranteed to be ASCII, and json-glib is what handles the encoding. */
static void
test_utf8_room_round_trips(void)
{
    MockTtsServer        *mock = mock_tts_server_new();
    g_autoptr(GHashTable) options = NULL;
    g_autofree gchar     *body = NULL;
    g_autoptr(JsonObject) obj = NULL;

    options = opts_new("room_id", "!café-ünïcode-日本:example.org");
    body    = post_and_capture(mock, NULL, options);
    obj     = body_parse(body);

    g_assert_cmpstr(body_member(obj, "room"), ==,
                    "!café-ünïcode-日本:example.org");

    mock_tts_server_free(mock);
}

/* A server with a differently-named text field still gets room and voice.
 * The text field is configurable; "room" and "voice" are not, so a custom
 * text_field must not disturb them. */
static void
test_custom_text_field_keeps_room_and_voice(void)
{
    MockTtsServer        *mock = mock_tts_server_new();
    g_autoptr(LcHttpTts)  tts = NULL;
    g_autofree gchar     *url = NULL;
    g_autoptr(GHashTable) options = NULL;
    g_autofree gchar     *body = NULL;
    g_autoptr(JsonObject) obj = NULL;

    url = mock_tts_server_url(mock);
    tts = lc_http_tts_new(url, NULL, "input", "audio/wav", NULL);
    g_assert_nonnull(tts);

    options = opts_new("room_id", "!room:example.org");
    body    = post_and_capture_with(mock, tts, "hello", "af_bella", options);
    obj     = body_parse(body);

    g_assert_cmpstr(body_member(obj, "input"), ==, "hello");
    g_assert_null(body_member(obj, "text"));
    g_assert_cmpstr(body_member(obj, "room"),  ==, "!room:example.org");
    g_assert_cmpstr(body_member(obj, "voice"), ==, "af_bella");

    mock_tts_server_free(mock);
}

/* A server whose text field is literally "room" or "voice" would otherwise
 * get a duplicate member.  json-glib keeps the last one set, so assert the
 * document still parses and still carries the room -- the text is what
 * loses, which is the operator's own doing for choosing that name. */
static void
test_text_field_named_room_still_parses(void)
{
    MockTtsServer        *mock = mock_tts_server_new();
    g_autoptr(LcHttpTts)  tts = NULL;
    g_autofree gchar     *url = NULL;
    g_autoptr(GHashTable) options = NULL;
    g_autofree gchar     *body = NULL;
    g_autoptr(JsonObject) obj = NULL;

    url = mock_tts_server_url(mock);
    tts = lc_http_tts_new(url, NULL, "room", "audio/wav", NULL);
    g_assert_nonnull(tts);

    options = opts_new("room_id", "!room:example.org");
    body    = post_and_capture_with(mock, tts, "hello", NULL, options);
    obj     = body_parse(body);

    g_assert_cmpuint(json_object_get_size(obj), ==, 1);
    g_assert_cmpstr(body_member(obj, "room"), ==, "!room:example.org");

    mock_tts_server_free(mock);
}

/* ========================================================================= *
 * A recording TTS provider, for the manager half of the chain.              *
 * ========================================================================= */

#define TEST_TYPE_RECORDING_TTS (test_recording_tts_get_type())
G_DECLARE_FINAL_TYPE(TestRecordingTts, test_recording_tts,
                     TEST, RECORDING_TTS, GObject)

struct _TestRecordingTts {
    GObject     parent_instance;
    gchar      *last_voice;     /* owned */
    GHashTable *last_options;   /* owned copy, so it outlives the call */
    guint       calls;
};

static void test_recording_tts_tts_iface_init(LcTtsProviderInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestRecordingTts, test_recording_tts,
    G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_TTS_PROVIDER,
                          test_recording_tts_tts_iface_init))

static void
test_recording_tts_finalize(GObject *object)
{
    TestRecordingTts *self = TEST_RECORDING_TTS(object);

    g_free(self->last_voice);
    g_clear_pointer(&self->last_options, g_hash_table_unref);

    G_OBJECT_CLASS(test_recording_tts_parent_class)->finalize(object);
}

static void
test_recording_tts_class_init(TestRecordingTtsClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = test_recording_tts_finalize;
}

static void
test_recording_tts_init(TestRecordingTts *self)
{
    self->last_voice   = NULL;
    self->last_options = NULL;
    self->calls        = 0;
}

static const gchar *
recording_get_name(LcTtsProvider *self)
{
    (void)self;
    return "test-recording";
}

static const gchar * const *
recording_get_voices(LcTtsProvider *self)
{
    (void)self;
    return NULL;
}

static const gchar *
recording_get_mime(LcTtsProvider *self)
{
    (void)self;
    return "audio/wav";
}

static void
recording_synthesize_async(LcTtsProvider       *provider,
                           const gchar         *text,
                           const gchar         *voice,
                           GHashTable          *options,
                           GCancellable        *cancellable,
                           GAsyncReadyCallback  callback,
                           gpointer             user_data)
{
    TestRecordingTts *self = TEST_RECORDING_TTS(provider);
    GTask            *task;

    (void)text;

    g_free(self->last_voice);
    self->last_voice = g_strdup(voice);

    /* Copy rather than ref: the manager frees its per-call table as soon
     * as the wait loop ends, and a ref would only prove the pointer was
     * still alive, not what it held at call time. */
    g_clear_pointer(&self->last_options, g_hash_table_unref);
    if (options != NULL) {
        GHashTableIter iter;
        gpointer       k, v;

        self->last_options = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                   g_free, g_free);
        g_hash_table_iter_init(&iter, options);
        while (g_hash_table_iter_next(&iter, &k, &v))
            g_hash_table_insert(self->last_options,
                                g_strdup((const gchar *)k),
                                g_strdup((const gchar *)v));
    }

    self->calls++;

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_return_pointer(task, make_silent_wav(),
                          (GDestroyNotify)g_bytes_unref);
    g_object_unref(task);
}

static GBytes *
recording_synthesize_finish(LcTtsProvider  *self,
                            GAsyncResult   *result,
                            GError        **error)
{
    (void)self;
    return (GBytes *)g_task_propagate_pointer(G_TASK(result), error);
}

static void
test_recording_tts_tts_iface_init(LcTtsProviderInterface *iface)
{
    iface->get_name             = recording_get_name;
    iface->get_supported_voices = recording_get_voices;
    iface->get_output_mime_type = recording_get_mime;
    iface->synthesize_async     = recording_synthesize_async;
    iface->synthesize_finish    = recording_synthesize_finish;
}

/*
 * A successful synth runs the audio through the Opus compressor.  Where
 * ffmpeg exists that succeeds silently; where it does not, the manager logs
 * a warning and falls back to raw WAV, and an unexpected warning is fatal
 * under GTest.  Declare the warning up front on hosts without ffmpeg so
 * these tests pass either way.
 */
static gboolean
expect_compression_warning_if_needed(void)
{
    gchar   *ff = g_find_program_in_path("ffmpeg");
    gboolean have_ffmpeg = (ff != NULL);

    g_free(ff);

    if (!have_ffmpeg)
        g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                              "*compression failed*");

    return !have_ffmpeg;
}

/* ========================================================================= *
 * Manager-level tests: what LcAudioManager hands the provider.              *
 * ========================================================================= */

/* The manager is the only thing that knows the room, so it is the only
 * thing that can put it into the options table. */
static void
test_manager_adds_room_to_options(void)
{
    g_autoptr(LcAudioManager) mgr = NULL;
    LcAudioConfig            *cfg;
    TestRecordingTts         *rec;
    g_autoptr(GHashTable)     tts_opts = NULL;
    g_autoptr(GBytes)         audio = NULL;
    g_autoptr(GError)         error = NULL;
    g_autofree gchar         *mime = NULL;
    gboolean                  expected;

    tts_opts = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, NULL);
    g_hash_table_insert(tts_opts, (gpointer)"url",
                        (gpointer)"http://tts.example.org/synthesize");

    cfg = lc_audio_config_new(0, NULL, 1, "test-recording", "af_bella",
                              NULL, tts_opts);
    mgr = lc_audio_manager_new(cfg);
    lc_audio_config_free(cfg);

    rec = TEST_RECORDING_TTS(g_object_new(TEST_TYPE_RECORDING_TTS, NULL));
    lc_audio_manager_register_tts(mgr, LC_TTS_PROVIDER(rec));

    expected = expect_compression_warning_if_needed();
    audio = lc_audio_manager_synthesize_sync(mgr, "hello",
                                             "matrix", "!room:example.org",
                                             NULL, NULL, &mime, &error);
    if (expected)
        g_test_assert_expected_messages();

    g_assert_no_error(error);
    g_assert_nonnull(audio);

    g_assert_nonnull(rec->last_options);
    g_assert_cmpstr(g_hash_table_lookup(rec->last_options, "room_id"), ==,
                    "!room:example.org");
    /* The configured options must survive the copy alongside the room. */
    g_assert_cmpstr(g_hash_table_lookup(rec->last_options, "url"), ==,
                    "http://tts.example.org/synthesize");
    /* And the configured voice reaches the provider. */
    g_assert_cmpstr(rec->last_voice, ==, "af_bella");

    g_object_unref(rec);
}

/*
 * The per-call table is a copy precisely so the config's own table -- shared
 * across every call and outliving all of them -- is never written to.  Prove
 * it by synthesising into a room and then without one: if the room had been
 * stashed in the shared table it would still be there on the second call,
 * and every subsequent room would inherit the first one's voice.
 */
static void
test_manager_does_not_leak_room_between_calls(void)
{
    g_autoptr(LcAudioManager) mgr = NULL;
    LcAudioConfig            *cfg;
    TestRecordingTts         *rec;
    g_autoptr(GHashTable)     tts_opts = NULL;
    g_autoptr(GError)         error = NULL;
    gboolean                  expected;
    GBytes                   *audio;
    gchar                    *mime = NULL;

    tts_opts = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, NULL);
    g_hash_table_insert(tts_opts, (gpointer)"url",
                        (gpointer)"http://tts.example.org/synthesize");

    cfg = lc_audio_config_new(0, NULL, 1, "test-recording", NULL,
                              NULL, tts_opts);
    mgr = lc_audio_manager_new(cfg);
    lc_audio_config_free(cfg);

    rec = TEST_RECORDING_TTS(g_object_new(TEST_TYPE_RECORDING_TTS, NULL));
    lc_audio_manager_register_tts(mgr, LC_TTS_PROVIDER(rec));

    expected = expect_compression_warning_if_needed();
    audio = lc_audio_manager_synthesize_sync(mgr, "hello",
                                             "matrix", "!first:example.org",
                                             NULL, NULL, &mime, &error);
    if (expected)
        g_test_assert_expected_messages();
    g_assert_no_error(error);
    g_assert_nonnull(audio);
    g_bytes_unref(audio);
    g_clear_pointer(&mime, g_free);

    g_assert_cmpstr(g_hash_table_lookup(rec->last_options, "room_id"), ==,
                    "!first:example.org");

    /* Second call, no room at all. */
    expected = expect_compression_warning_if_needed();
    audio = lc_audio_manager_synthesize_sync(mgr, "hello",
                                             "matrix", NULL,
                                             NULL, NULL, &mime, &error);
    if (expected)
        g_test_assert_expected_messages();
    g_assert_no_error(error);
    g_assert_nonnull(audio);
    g_bytes_unref(audio);
    g_clear_pointer(&mime, g_free);

    g_assert_cmpuint(rec->calls, ==, 2);
    g_assert_null(g_hash_table_lookup(rec->last_options, "room_id"));
    /* The configured option is still there -- the copy was not clobbered. */
    g_assert_cmpstr(g_hash_table_lookup(rec->last_options, "url"), ==,
                    "http://tts.example.org/synthesize");

    g_object_unref(rec);
}

/* An empty room id is dropped at the manager too, not just at the provider,
 * so nothing downstream has to special-case "". */
static void
test_manager_omits_empty_room(void)
{
    g_autoptr(LcAudioManager) mgr = NULL;
    LcAudioConfig            *cfg;
    TestRecordingTts         *rec;
    g_autoptr(GBytes)         audio = NULL;
    g_autoptr(GError)         error = NULL;
    g_autofree gchar         *mime = NULL;
    gboolean                  expected;

    cfg = lc_audio_config_new(0, NULL, 1, "test-recording", NULL,
                              NULL, NULL);
    mgr = lc_audio_manager_new(cfg);
    lc_audio_config_free(cfg);

    rec = TEST_RECORDING_TTS(g_object_new(TEST_TYPE_RECORDING_TTS, NULL));
    lc_audio_manager_register_tts(mgr, LC_TTS_PROVIDER(rec));

    expected = expect_compression_warning_if_needed();
    audio = lc_audio_manager_synthesize_sync(mgr, "hello", "matrix", "",
                                             NULL, NULL, &mime, &error);
    if (expected)
        g_test_assert_expected_messages();

    g_assert_no_error(error);
    g_assert_nonnull(audio);

    /* Options table exists (it is always built) but carries no room. */
    g_assert_nonnull(rec->last_options);
    g_assert_null(g_hash_table_lookup(rec->last_options, "room_id"));

    g_object_unref(rec);
}

/*
 * A manager built with no audio config at all is legal, and a
 * $OVERRIDE(tts=...) can still reach a registered provider through it.
 * Asking a NULL config for its options table is a g_return_val_if_fail,
 * which GTest promotes to a fatal CRITICAL -- so this path has to check
 * before it asks.
 */
static void
test_manager_without_config_still_synthesizes(void)
{
    g_autoptr(LcAudioManager) mgr = NULL;
    TestRecordingTts         *rec;
    g_autoptr(GBytes)         audio = NULL;
    g_autoptr(GError)         error = NULL;
    g_autofree gchar         *mime = NULL;
    gboolean                  expected;

    mgr = lc_audio_manager_new(NULL);

    rec = TEST_RECORDING_TTS(g_object_new(TEST_TYPE_RECORDING_TTS, NULL));
    lc_audio_manager_register_tts(mgr, LC_TTS_PROVIDER(rec));

    expected = expect_compression_warning_if_needed();
    audio = lc_audio_manager_synthesize_sync(mgr, "hello",
                                             "matrix", "!room:example.org",
                                             "test-recording", NULL,
                                             &mime, &error);
    if (expected)
        g_test_assert_expected_messages();

    g_assert_no_error(error);
    g_assert_nonnull(audio);

    g_assert_cmpstr(g_hash_table_lookup(rec->last_options, "room_id"), ==,
                    "!room:example.org");

    g_object_unref(rec);
}

/* A per-message $OVERRIDE(voice=...) must still beat whatever the config
 * resolved to, or the override silently does nothing. */
static void
test_manager_voice_override_wins(void)
{
    g_autoptr(LcAudioManager) mgr = NULL;
    LcAudioConfig            *cfg;
    TestRecordingTts         *rec;
    g_autoptr(GBytes)         audio = NULL;
    g_autoptr(GError)         error = NULL;
    g_autofree gchar         *mime = NULL;
    gboolean                  expected;

    cfg = lc_audio_config_new(0, NULL, 1, "test-recording", "af_bella",
                              NULL, NULL);
    mgr = lc_audio_manager_new(cfg);
    lc_audio_config_free(cfg);

    rec = TEST_RECORDING_TTS(g_object_new(TEST_TYPE_RECORDING_TTS, NULL));
    lc_audio_manager_register_tts(mgr, LC_TTS_PROVIDER(rec));

    expected = expect_compression_warning_if_needed();
    audio = lc_audio_manager_synthesize_sync(mgr, "hello",
                                             "matrix", "!room:example.org",
                                             NULL, "am_michael",
                                             &mime, &error);
    if (expected)
        g_test_assert_expected_messages();

    g_assert_no_error(error);
    g_assert_nonnull(audio);
    g_assert_cmpstr(rec->last_voice, ==, "am_michael");

    g_object_unref(rec);
}

/* ========================================================================= *
 * End to end: manager -> LcHttpTts -> the wire.                             *
 * ========================================================================= */

/*
 * The seam is where this broke.  Both halves were individually defensible
 * on master -- the manager assembled a correct-looking call, the provider
 * posted a valid request -- and the room still never left the process.
 * Only a test that spans both notices.
 */
static void
test_end_to_end_room_and_voice_on_the_wire(void)
{
    MockTtsServer            *mock = mock_tts_server_new();
    g_autoptr(LcAudioManager) mgr = NULL;
    LcAudioConfig            *cfg;
    g_autoptr(LcHttpTts)      tts = NULL;
    g_autofree gchar         *url = NULL;
    g_autoptr(GHashTable)     tts_opts = NULL;
    g_autoptr(GBytes)         audio = NULL;
    g_autoptr(GError)         error = NULL;
    g_autofree gchar         *mime = NULL;
    g_autofree gchar         *body = NULL;
    g_autoptr(JsonObject)     obj = NULL;
    gboolean                  expected;

    url = mock_tts_server_url(mock);

    tts_opts = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, NULL);
    g_hash_table_insert(tts_opts, (gpointer)"url", (gpointer)url);

    cfg = lc_audio_config_new(0, NULL, 1, "http", "af_bella",
                              NULL, tts_opts);
    mgr = lc_audio_manager_new(cfg);
    lc_audio_config_free(cfg);

    tts = lc_http_tts_new(url, NULL, NULL, "audio/wav", NULL);
    g_assert_nonnull(tts);
    lc_audio_manager_register_tts(mgr, LC_TTS_PROVIDER(tts));

    expected = expect_compression_warning_if_needed();
    audio = lc_audio_manager_synthesize_sync(mgr, "hello",
                                             "matrix", "!room:example.org",
                                             NULL, NULL, &mime, &error);
    if (expected)
        g_test_assert_expected_messages();

    g_assert_no_error(error);
    g_assert_nonnull(audio);

    body = mock_tts_server_dup_last_body(mock);
    obj  = body_parse(body);

    g_assert_cmpstr(body_member(obj, "text"),  ==, "hello");
    g_assert_cmpstr(body_member(obj, "room"),  ==, "!room:example.org");
    g_assert_cmpstr(body_member(obj, "voice"), ==, "af_bella");

    mock_tts_server_free(mock);
}

/*
 * A server that refuses is an error, never its error body handed on as
 * the voice message.
 */
static void
test_error_status_is_not_audio(void)
{
    static const gint statuses[] = { 401, 429, 500 };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(statuses); i++) {
        MockTtsServer          *mock  = mock_tts_server_new();
        g_autofree gchar       *url   = mock_tts_server_url(mock);
        g_autoptr(LcHttpTts)    tts   = lc_http_tts_new(url, NULL, NULL, NULL,
                                                        NULL);
        g_autofree gchar       *code  = NULL;
        SynthResult             sr    = { 0 };

        g_atomic_int_set(&mock->status, statuses[i]);
        lc_tts_provider_synthesize_async(LC_TTS_PROVIDER(tts), "hello",
                                         NULL, NULL, NULL, on_synth_done, &sr);
        while (!sr.done)
            g_main_context_iteration(NULL, TRUE);
        g_assert_null(sr.audio);
        g_assert_nonnull(sr.error);
        code = g_strdup_printf("%d", statuses[i]);
        g_assert_nonnull(strstr(sr.error->message, code));

        g_clear_error(&sr.error);
        mock_tts_server_free(mock);
    }
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/libreclaw/tts/error-status-is-not-audio",
                    test_error_status_is_not_audio);

    g_test_add_func("/libreclaw/http-tts/room-reaches-server",
                    test_room_reaches_the_server);
    g_test_add_func("/libreclaw/http-tts/voice-reaches-server",
                    test_voice_reaches_the_server);
    g_test_add_func("/libreclaw/http-tts/room-and-voice-reach-server",
                    test_room_and_voice_reach_the_server);
    g_test_add_func("/libreclaw/http-tts/body-unchanged-when-unknown",
                    test_body_unchanged_when_nothing_is_known);
    g_test_add_func("/libreclaw/http-tts/options-without-room-id",
                    test_options_without_room_id_add_nothing);
    g_test_add_func("/libreclaw/http-tts/empty-room-omitted",
                    test_empty_room_is_omitted);
    g_test_add_func("/libreclaw/http-tts/room-and-voice-escaped",
                    test_room_and_voice_are_escaped);
    g_test_add_func("/libreclaw/http-tts/utf8-room-round-trips",
                    test_utf8_room_round_trips);
    g_test_add_func("/libreclaw/http-tts/custom-text-field",
                    test_custom_text_field_keeps_room_and_voice);
    g_test_add_func("/libreclaw/http-tts/text-field-named-room",
                    test_text_field_named_room_still_parses);

    g_test_add_func("/libreclaw/tts-room/manager-adds-room",
                    test_manager_adds_room_to_options);
    g_test_add_func("/libreclaw/tts-room/manager-no-leak-between-calls",
                    test_manager_does_not_leak_room_between_calls);
    g_test_add_func("/libreclaw/tts-room/manager-omits-empty-room",
                    test_manager_omits_empty_room);
    g_test_add_func("/libreclaw/tts-room/manager-without-config",
                    test_manager_without_config_still_synthesizes);
    g_test_add_func("/libreclaw/tts-room/manager-voice-override-wins",
                    test_manager_voice_override_wins);

    g_test_add_func("/libreclaw/tts-room/end-to-end-on-the-wire",
                    test_end_to_end_room_and_voice_on_the_wire);

    return g_test_run();
}
