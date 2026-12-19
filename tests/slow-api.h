/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * slow-api.h - A fake LibreClaw API that takes its time (VENTURE #704)
 *
 * Included (not compiled on its own: the name does not match test-*.c)
 * by the tests that must show a caller's main loop keeps running while
 * the API is slow: tests/test-client-async.c (LcClient's async paths)
 * and tests/test-mcp-server.c (libreclaw-mcp-server's tools).
 *
 * The server runs on a thread of its own with its own main context, so
 * a caller that blocks cannot stall it -- the stall the tests look for
 * is the caller's, never the server's.  GET /api/v1/status answers
 * after SLOW_API_DELAY_MS, with its body streamed in SLOW_API_CHUNKS
 * chunked pieces spread over that time; anything else answers {} at
 * once.
 *
 * Static functions only; the includer provides <libsoup/soup.h> first.
 */

#ifndef LC_TEST_SLOW_API_H
#define LC_TEST_SLOW_API_H

#include <string.h>

#define SLOW_API_DELAY_MS (2000)
#define SLOW_API_CHUNKS   (5)

typedef struct {
    GThread      *thread;
    GMainContext *ctx;
    GMainLoop    *loop;
    SoupServer   *server;
    guint         port;
    GMutex        lock;
    GCond         ready;
    gboolean      started;
} SlowApi;

typedef struct {
    SoupServerMessage *msg;
    guint              sent;
} SlowReply;

/* Streams one more piece; the last one completes the body. */
static gboolean
slow_api_tick(gpointer user_data)
{
    SlowReply          *r = user_data;
    SoupMessageBody    *body;
    static const gchar *pieces[SLOW_API_CHUNKS] = {
        "{\"uptime_seconds\":", "42,", "\"sessions\":", "0,",
        "\"slow\":true}"
    };

    body = soup_server_message_get_response_body(r->msg);
    soup_message_body_append(body, SOUP_MEMORY_STATIC, pieces[r->sent],
                             strlen(pieces[r->sent]));
    r->sent++;
    if (r->sent == SLOW_API_CHUNKS)
        soup_message_body_complete(body);
    soup_server_message_unpause(r->msg);

    if (r->sent < SLOW_API_CHUNKS)
        return G_SOURCE_CONTINUE;
    g_object_unref(r->msg);
    g_free(r);
    return G_SOURCE_REMOVE;
}

static void
slow_api_handle(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    (void)server;
    (void)query;
    (void)user_data;

    if (g_strcmp0(path, "/api/v1/status") == 0) {
        SlowReply *r = g_new0(SlowReply, 1);
        GSource   *src;

        soup_server_message_set_status(msg, 200, NULL);
        soup_message_headers_set_encoding(
            soup_server_message_get_response_headers(msg),
            SOUP_ENCODING_CHUNKED);
        soup_message_headers_set_content_type(
            soup_server_message_get_response_headers(msg),
            "application/json", NULL);
        r->msg = g_object_ref(msg);
        soup_server_message_pause(msg);

        src = g_timeout_source_new(SLOW_API_DELAY_MS / SLOW_API_CHUNKS);
        g_source_set_callback(src, slow_api_tick, r, NULL);
        g_source_attach(src, g_main_context_get_thread_default());
        g_source_unref(src);
        return;
    }

    soup_server_message_set_response(msg, "application/json",
                                     SOUP_MEMORY_STATIC, "{}", 2);
    soup_server_message_set_status(msg, 200, NULL);
}

static gpointer
slow_api_thread(gpointer user_data)
{
    SlowApi *api = user_data;
    g_autoptr(GError) error = NULL;
    GSList *uris;

    g_main_context_push_thread_default(api->ctx);
    api->server = soup_server_new(NULL, NULL);
    soup_server_add_handler(api->server, NULL, slow_api_handle, api, NULL);
    g_assert_true(soup_server_listen_local(api->server, 0,
                                           SOUP_SERVER_LISTEN_IPV4_ONLY,
                                           &error));
    g_assert_no_error(error);
    uris = soup_server_get_uris(api->server);
    api->port = (guint)g_uri_get_port(uris->data);
    g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);

    g_mutex_lock(&api->lock);
    api->started = TRUE;
    g_cond_signal(&api->ready);
    g_mutex_unlock(&api->lock);

    g_main_loop_run(api->loop);

    soup_server_disconnect(api->server);
    g_clear_object(&api->server);
    while (g_main_context_pending(api->ctx))
        g_main_context_iteration(api->ctx, FALSE);
    g_main_context_pop_thread_default(api->ctx);
    return NULL;
}

static SlowApi *
slow_api_start(void)
{
    SlowApi *api = g_new0(SlowApi, 1);

    g_mutex_init(&api->lock);
    g_cond_init(&api->ready);
    api->ctx  = g_main_context_new();
    api->loop = g_main_loop_new(api->ctx, FALSE);
    api->thread = g_thread_new("slow-api", slow_api_thread, api);

    g_mutex_lock(&api->lock);
    while (!api->started)
        g_cond_wait(&api->ready, &api->lock);
    g_mutex_unlock(&api->lock);
    return api;
}

static gboolean
slow_api_quit(gpointer user_data)
{
    g_main_loop_quit(user_data);
    return G_SOURCE_REMOVE;
}

static void
slow_api_stop(SlowApi *api)
{
    GSource *src = g_idle_source_new();

    g_source_set_callback(src, slow_api_quit, api->loop, NULL);
    g_source_attach(src, api->ctx);
    g_source_unref(src);
    g_thread_join(api->thread);
    g_main_loop_unref(api->loop);
    g_main_context_unref(api->ctx);
    g_mutex_clear(&api->lock);
    g_cond_clear(&api->ready);
    g_free(api);
}

#endif /* LC_TEST_SLOW_API_H */
