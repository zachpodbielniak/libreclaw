/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-http-tts-room.c - the room reaches a self-hosted TTS server
 *
 * A self-hosted synthesiser picks its voice from the room it is speaking
 * into.  If the room never leaves libreclaw, every room gets the same
 * default voice and nothing reports an error -- the only symptom is a human
 * saying "that is not the voice from yesterday".  That is what these tests
 * exist to catch, so they assert on the BYTES POSTED, not on the options
 * table that was assembled to produce them.
 *
 * A SoupServer on 127.0.0.1:0 captures the request body and answers with a
 * few bytes of audio; no network and no real synthesiser is involved.
 */

#include "libreclaw.h"

typedef struct {
    SoupServer *server;
    guint       port;
    gchar      *last_body;   /* the JSON body of the most recent POST */
} MockTtsServer;

static void
mock_tts_cb(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    MockTtsServer *mock = user_data;
    SoupMessageBody *body;

    (void)server;
    (void)path;
    (void)query;

    body = soup_server_message_get_request_body(msg);
    g_free(mock->last_body);
    mock->last_body = g_strndup(body->data, body->length);

    soup_server_message_set_status(msg, 200, NULL);
    soup_server_message_set_response(msg, "audio/wav",
                                     SOUP_MEMORY_COPY, "RIFFfake", 8);
}

static MockTtsServer *
mock_tts_server_new(void)
{
    MockTtsServer *mock = g_new0(MockTtsServer, 1);
    g_autoptr(GError) error = NULL;
    GSList *uris;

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

    return mock;
}

static void
mock_tts_server_free(MockTtsServer *mock)
{
    if (mock == NULL)
        return;

    soup_server_disconnect(mock->server);
    g_clear_object(&mock->server);
    g_free(mock->last_body);
    g_free(mock);
}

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

/*
 * Drives the provider to completion on the thread-default context and
 * returns the body the server saw.  Freeing is the caller's problem.
 */
static gchar *
post_and_capture(MockTtsServer *mock,
                 const gchar   *voice,
                 GHashTable    *options)
{
    g_autoptr(LcHttpTts) tts = NULL;
    g_autofree gchar *url = NULL;
    SynthResult sr = { NULL, NULL, FALSE };

    url = g_strdup_printf("http://127.0.0.1:%u/synthesize", mock->port);
    tts = lc_http_tts_new(url, NULL, NULL, "audio/wav", NULL);
    g_assert_nonnull(tts);

    lc_tts_provider_synthesize_async(LC_TTS_PROVIDER(tts), "hello",
                                     voice, options, NULL,
                                     on_synth_done, &sr);

    while (!sr.done)
        g_main_context_iteration(NULL, TRUE);

    g_assert_no_error(sr.error);
    g_assert_nonnull(sr.audio);
    g_bytes_unref(sr.audio);

    return g_strdup(mock->last_body);
}

/* The room the reply is going to must appear in the POST body: it is the
 * only thing a self-hosted server can key a per-room voice on. */
static void
test_room_reaches_the_server(void)
{
    MockTtsServer *mock = mock_tts_server_new();
    g_autoptr(GHashTable) options = NULL;
    g_autofree gchar *body = NULL;

    options = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, NULL);
    g_hash_table_insert(options, (gpointer)"room_id",
                        (gpointer)"!room:example.org");

    body = post_and_capture(mock, NULL, options);

    g_assert_nonnull(body);
    g_assert_nonnull(g_strstr_len(body, -1, "\"room\""));
    g_assert_nonnull(g_strstr_len(body, -1, "!room:example.org"));

    mock_tts_server_free(mock);
}

/* A configured voice reaches the server too, by the same route. */
static void
test_voice_reaches_the_server(void)
{
    MockTtsServer *mock = mock_tts_server_new();
    g_autofree gchar *body = NULL;

    body = post_and_capture(mock, "af_bella", NULL);

    g_assert_nonnull(body);
    g_assert_nonnull(g_strstr_len(body, -1, "\"voice\""));
    g_assert_nonnull(g_strstr_len(body, -1, "af_bella"));

    mock_tts_server_free(mock);
}

/* Both members are additive: with neither known the body is exactly what
 * every existing server already accepts, so this cannot break them. */
static void
test_body_unchanged_when_nothing_is_known(void)
{
    MockTtsServer *mock = mock_tts_server_new();
    g_autofree gchar *body = NULL;

    body = post_and_capture(mock, NULL, NULL);

    g_assert_nonnull(body);
    g_assert_nonnull(g_strstr_len(body, -1, "\"text\""));
    g_assert_null(g_strstr_len(body, -1, "\"room\""));
    g_assert_null(g_strstr_len(body, -1, "\"voice\""));

    mock_tts_server_free(mock);
}

/* An empty room is not a room.  Sending "" would make the server look up a
 * profile for the empty string instead of falling back to its default. */
static void
test_empty_room_is_omitted(void)
{
    MockTtsServer *mock = mock_tts_server_new();
    g_autoptr(GHashTable) options = NULL;
    g_autofree gchar *body = NULL;

    options = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, NULL);
    g_hash_table_insert(options, (gpointer)"room_id", (gpointer)"");

    body = post_and_capture(mock, "", options);

    g_assert_nonnull(body);
    g_assert_null(g_strstr_len(body, -1, "\"room\""));
    g_assert_null(g_strstr_len(body, -1, "\"voice\""));

    mock_tts_server_free(mock);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/libreclaw/http-tts/room-reaches-server",
                    test_room_reaches_the_server);
    g_test_add_func("/libreclaw/http-tts/voice-reaches-server",
                    test_voice_reaches_the_server);
    g_test_add_func("/libreclaw/http-tts/body-unchanged-when-unknown",
                    test_body_unchanged_when_nothing_is_known);
    g_test_add_func("/libreclaw/http-tts/empty-room-omitted",
                    test_empty_room_is_omitted);

    return g_test_run();
}
