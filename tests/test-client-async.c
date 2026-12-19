/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-client-async.c - LcClient's async calls never block the caller's
 * loop while a body streams in (VENTURE #704)
 *
 * The async paths read the response body with g_output_stream_splice()
 * -- synchronous -- from the completion callback, so a reply whose body
 * took two seconds to arrive held the caller's main loop for those two
 * seconds.  The fake API (tests/slow-api.h) runs on a thread of its own
 * and streams /api/v1/status in five pieces over two seconds; a
 * heartbeat on the caller's context must keep firing throughout, and
 * the answer must still be parsed whole.
 *
 * Linked against liblc-client only (a rule of its own in the Makefile).
 */

#include <libsoup/soup.h>
#include <json-glib/json-glib.h>

#include "lc-client.h"
#include "slow-api.h"

typedef struct {
    gint64 last;
    gint64 max_gap;
} Beat;

static gboolean
beat_tick(gpointer user_data)
{
    Beat  *b = user_data;
    gint64 now = g_get_monotonic_time();

    b->max_gap = MAX(b->max_gap, now - b->last);
    b->last = now;
    return G_SOURCE_CONTINUE;
}

typedef struct {
    JsonNode *node;
    GError   *error;
    gboolean  done;
} Answer;

static void
on_status(GObject *source, GAsyncResult *res, gpointer user_data)
{
    Answer *a = user_data;

    a->node = lc_client_get_status_finish(LC_CLIENT(source), res, &a->error);
    a->done = TRUE;
}

static void
test_body_streams_off_loop(void)
{
    SlowApi *api = slow_api_start();
    g_autoptr(GMainContext) ctx = g_main_context_new();
    g_autoptr(LcClient) client = NULL;
    g_autofree gchar *url = NULL;
    Answer   a = { NULL, NULL, FALSE };
    Beat     b;
    GSource *beat;
    gint64   deadline;
    gint64   t0;

    g_main_context_push_thread_default(ctx);
    url = g_strdup_printf("http://127.0.0.1:%u", api->port);
    client = lc_client_new(url, "key");

    b.last = g_get_monotonic_time();
    b.max_gap = 0;
    beat = g_timeout_source_new(20);
    g_source_set_callback(beat, beat_tick, &b, NULL);
    g_source_attach(beat, ctx);

    t0 = g_get_monotonic_time();
    lc_client_get_status_async(client, NULL, on_status, &a);
    deadline = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;
    while (!a.done && g_get_monotonic_time() < deadline)
        g_main_context_iteration(ctx, TRUE);
    /* The gap still open counts: a callback that blocked until the body
     * was in leaves no later heartbeat to record it. */
    b.max_gap = MAX(b.max_gap, g_get_monotonic_time() - b.last);

    g_test_message("answered after %" G_GINT64_FORMAT " ms; longest gap "
                   "between heartbeats %" G_GINT64_FORMAT " ms",
                   (g_get_monotonic_time() - t0) / 1000, b.max_gap / 1000);
    g_source_destroy(beat);
    g_source_unref(beat);

    g_assert_true(a.done);
    g_assert_no_error(a.error);
    g_assert_nonnull(a.node);
    g_assert_cmpint(json_object_get_int_member(
        json_node_get_object(a.node), "uptime_seconds"), ==, 42);
    g_assert_true(json_object_get_boolean_member(
        json_node_get_object(a.node), "slow"));
    /* The body took about two seconds; the loop never waited on it. */
    g_assert_cmpint(g_get_monotonic_time() - t0, >=,
                    (SLOW_API_DELAY_MS - 500) * 1000);
    g_assert_cmpint(b.max_gap, <, 300 * 1000);

    json_node_unref(a.node);
    g_clear_object(&client);
    while (g_main_context_pending(ctx))
        g_main_context_iteration(ctx, FALSE);
    g_main_context_pop_thread_default(ctx);
    slow_api_stop(api);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/client-async/body-streams-off-loop",
                    test_body_streams_off_loop);

    return g_test_run();
}
