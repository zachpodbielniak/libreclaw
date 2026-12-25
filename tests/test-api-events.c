/*
 * test-api-events.c - Who may open /api/v1/events, how many, and the
 *                     path segments of the other routes (VENTURE #830)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Item 1: on a loopback bind the event stream needs no key (EventSource
 * cannot send a header), and it answered every page with
 * Access-Control-Allow-Origin: *, so any site the operator visited
 * could read each message the agent received.  It had no limit on open
 * streams either.  Now a keyless request is admitted only from no
 * Origin or a local one, the allowed origin is echoed rather than "*",
 * a key still opens it from anywhere, and streams are capped.
 *
 * Item 5: "channels/typing" carries both "channels/" and "/typing" in
 * one slash, and the route took strlen(sub) - 9 - 7, which wrapped.
 *
 * Every request is made from a thread with blocking sockets while the
 * main loop runs the server; every read has a timeout.
 */

#include "libreclaw.h"
#include "api/lc-api-server-private.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define KEY "events-test-key"
#define FENCED_KEY "events-fenced-key"   /* allowed_ips: another host */
#define RATED_KEY "events-rated-key"     /* rate_limit: 1/hour */

/* Opens a connection and sends @request; the fd, or -1. */
static int
open_request(
    guint        port,
    const gchar *request
){
    struct sockaddr_in addr;
    struct timeval tv = { 5, 0 };
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if (fd < 0)
        return -1;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = g_htons((guint16)port);
    addr.sin_addr.s_addr = g_htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        send(fd, request, strlen(request), MSG_NOSIGNAL) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Reads until the response headers are in; returns them (or what came). */
static gchar *
read_headers(int fd)
{
    GString *acc = g_string_new(NULL);
    gchar buf[4096];
    gssize n;

    while (strstr(acc->str, "\r\n\r\n") == NULL &&
           (n = recv(fd, buf, sizeof(buf), 0)) > 0)
        g_string_append_len(acc, buf, n);
    return g_string_free(acc, FALSE);
}

static gint
status_of(const gchar *response)
{
    if (!g_str_has_prefix(response, "HTTP/"))
        return 0;
    return (gint)g_ascii_strtoll(response + 9, NULL, 10);
}

/* GET /api/v1/events with @extra headers; the response headers.  The
 * stream (if one opened) is left in *@fd for the caller to close. */
static gchar *
events(
    guint        port,
    const gchar *extra,
    const gchar *query,
    int         *fd
){
    g_autofree gchar *req = g_strdup_printf(
        "GET /api/v1/events%s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n%s\r\n",
        query != NULL ? query : "", port, extra != NULL ? extra : "");

    *fd = open_request(port, req);
    if (*fd < 0)
        return g_strdup("");
    return read_headers(*fd);
}

/* A keyless GET of the stream that names @host as its Host. */
static gint
events_status_for_host(guint port, const gchar *host)
{
    g_autofree gchar *req = g_strdup_printf(
        "GET /api/v1/events HTTP/1.1\r\nHost: %s\r\n"
        "Sec-Fetch-Site: same-origin\r\n\r\n", host);
    g_autofree gchar *r = NULL;
    int fd = open_request(port, req);

    if (fd < 0)
        return 0;
    r = read_headers(fd);
    close(fd);
    return status_of(r);
}

typedef struct {
    guint     port;
    GMainLoop *loop;
    gchar    *failure;
    LcApiServer *srv;
    gint      sent;         /* atomic: KiB broadcast by flood_tick() */
    gint      read;         /* atomic: KiB read by flood_thread() */
} Ctx;

#define EXPECT(ctx, cond, what)                                              \
    G_STMT_START {                                                           \
        if (!(cond) && (ctx)->failure == NULL)                               \
            (ctx)->failure = g_strdup(what);                                 \
    } G_STMT_END

static gboolean
quit_idle(gpointer data)
{
    g_main_loop_quit(data);
    return G_SOURCE_REMOVE;
}

static gpointer
events_thread(gpointer data)
{
    Ctx *ctx = data;
    g_autofree gchar *r = NULL;
    int fd = -1;
    guint i;

    /* A page whose own name resolves here now: no Origin, and refused by
     * its Host.  A key opens the stream whatever the Host. */
    EXPECT(ctx, events_status_for_host(ctx->port, "evil.example") == 403,
           "a foreign Host was not refused");
    EXPECT(ctx, events_status_for_host(ctx->port, "evil.example:8081") == 403,
           "a foreign Host with a port was not refused");
    EXPECT(ctx, events_status_for_host(ctx->port, "LocalHost:8081") == 200,
           "localhost was refused");
    EXPECT(ctx, events_status_for_host(ctx->port, "[::1]:8081") == 200,
           "an IPv6 loopback Host was refused");

    /* A web page elsewhere, no key: refused. */
    r = events(ctx->port, "Origin: http://evil.example\r\n", NULL, &fd);
    EXPECT(ctx, status_of(r) == 403, "a foreign page was not refused");
    close(fd);
    g_clear_pointer(&r, g_free);

    /* A rebinding page: its own name, resolved here.  Not local. */
    r = events(ctx->port, "Origin: http://evil.example:8081\r\n", NULL, &fd);
    EXPECT(ctx, status_of(r) == 403, "a rebinding page was not refused");
    close(fd);
    g_clear_pointer(&r, g_free);

    /* The visualizer, served by the dashboard on this machine. */
    r = events(ctx->port, "Origin: http://127.0.0.1:8484\r\n", NULL, &fd);
    EXPECT(ctx, status_of(r) == 200, "the local visualizer was refused");
    EXPECT(ctx, strstr(r, "Access-Control-Allow-Origin: "
                          "http://127.0.0.1:8484") != NULL,
           "the local origin was not echoed");
    EXPECT(ctx, strstr(r, "Access-Control-Allow-Origin: *") == NULL,
           "a keyless stream still says *");
    close(fd);
    g_clear_pointer(&r, g_free);

    /* No Origin at all: a local program. */
    r = events(ctx->port, NULL, NULL, &fd);
    EXPECT(ctx, status_of(r) == 200, "a local program was refused");
    EXPECT(ctx, strstr(r, "Access-Control-Allow-Origin") == NULL,
           "a request with no Origin got a CORS header");
    close(fd);
    g_clear_pointer(&r, g_free);

    /* A key opens it from anywhere. */
    r = events(ctx->port, "Origin: http://evil.example\r\n",
               "?token=" KEY, &fd);
    EXPECT(ctx, status_of(r) == 200, "a key from a page was refused");
    close(fd);
    g_clear_pointer(&r, g_free);

    /*
     * VENTURE #885: a key's allowlist and rate limit hold on the
     * stream as on every other route.  The stream branch returned
     * before both, so a key confined to 10.0.0.5 opened it from here.
     */
    r = events(ctx->port, NULL, "?token=" FENCED_KEY, &fd);
    EXPECT(ctx, status_of(r) == 403,
           "a key fenced to another address opened the stream");
    close(fd);
    g_clear_pointer(&r, g_free);

    r = events(ctx->port, NULL, "?token=" RATED_KEY, &fd);
    EXPECT(ctx, status_of(r) == 200, "a rate-limited key's first stream");
    close(fd);
    g_clear_pointer(&r, g_free);
    r = events(ctx->port, NULL, "?token=" RATED_KEY, &fd);
    EXPECT(ctx, status_of(r) == 429,
           "a key over its rate limit opened another stream");
    EXPECT(ctx, strstr(r, "\r\nRetry-After: ") != NULL,
           "429 does not say when to try again");
    close(fd);
    g_clear_pointer(&r, g_free);

    /* Item 5: a route whose name would be empty is a 404, not a wrap. */
    {
        static const gchar * const paths[] = {
            "POST /api/v1/channels/typing", "POST /api/v1/cron/run",
            "GET /api/v1/skills/runs", "POST /api/v1/skills/run", NULL
        };

        for (i = 0; paths[i] != NULL; i++) {
            g_autofree gchar *req = g_strdup_printf(
                "%s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                "Authorization: Bearer " KEY "\r\n"
                "Content-Type: application/json\r\nContent-Length: 2\r\n"
                "Connection: close\r\n\r\n{}", paths[i], ctx->port);
            g_autofree gchar *what = g_strdup_printf("%s was not a 404",
                                                     paths[i]);

            fd = open_request(ctx->port, req);
            r = fd >= 0 ? read_headers(fd) : g_strdup("");
            EXPECT(ctx, status_of(r) == 404, what);
            if (fd >= 0)
                close(fd);
            g_clear_pointer(&r, g_free);
        }
    }

    g_idle_add(quit_idle, ctx->loop);
    return NULL;
}

static gpointer
limit_thread(gpointer data)
{
    Ctx *ctx = data;
    g_autofree gchar *r = NULL;
    int held[3] = { -1, -1, -1 };
    guint i;

    /* Two streams allowed here: the third is refused while they last. */
    for (i = 0; i < 2; i++) {
        r = events(ctx->port, NULL, NULL, &held[i]);
        EXPECT(ctx, status_of(r) == 200, "a stream under the limit failed");
        g_clear_pointer(&r, g_free);
    }
    r = events(ctx->port, NULL, NULL, &held[2]);
    EXPECT(ctx, status_of(r) == 503, "a stream over the limit was opened");
    for (i = 0; i < 3; i++)
        if (held[i] >= 0)
            close(held[i]);

    g_idle_add(quit_idle, ctx->loop);
    return NULL;
}

/* 64 KiB to every stream, while the one that reads is close behind. */
#define FLOOD_KIB (40 * 1024)

static gboolean
flood_tick(gpointer data)
{
    Ctx *ctx = data;
    static gchar *json = NULL;

    if (json == NULL)
        json = g_strnfill(64 * 1024, 'x');
    if (g_atomic_int_get(&ctx->sent) - g_atomic_int_get(&ctx->read) > 1024)
        return G_SOURCE_CONTINUE;
    lc_api_server_broadcast_event(ctx->srv, "flood", json);
    if (g_atomic_int_add(&ctx->sent, 64) + 64 < FLOOD_KIB)
        return G_SOURCE_CONTINUE;
    g_clear_pointer(&json, g_free);
    return G_SOURCE_REMOVE;
}

/*
 * One client reads a stream far longer than what may wait, and gets all
 * of it; another stops reading and is closed, rather than being sent all
 * of it into the server's memory (VENTURE #1002).
 */
static gpointer
flood_thread(gpointer data)
{
    Ctx *ctx = data;
    g_autofree gchar *r = NULL;
    g_autofree gchar *buf = g_malloc(256 * 1024);
    gsize total = 0;
    gsize held = 0;
    gssize n;
    int reading = -1;
    int stalled = -1;

    r = events(ctx->port, NULL, NULL, &stalled);
    EXPECT(ctx, status_of(r) == 200, "the stalled stream did not open");
    g_clear_pointer(&r, g_free);
    r = events(ctx->port, NULL, NULL, &reading);
    EXPECT(ctx, status_of(r) == 200, "the reading stream did not open");

    g_timeout_add(1, flood_tick, ctx);
    while (total < (gsize)FLOOD_KIB * 1024 &&
           (n = recv(reading, buf, 256 * 1024, 0)) > 0) {
        total += (gsize)n;
        g_atomic_int_set(&ctx->read, (gint)(total / 1024));
    }
    EXPECT(ctx, total >= (gsize)FLOOD_KIB * 1024,
           "a client that reads was not sent everything");

    /* What the kernel had taken, and then the end: a timeout here is a
     * stream still open. */
    while ((n = recv(stalled, buf, 256 * 1024, 0)) > 0)
        held += (gsize)n;
    EXPECT(ctx, n == 0 || errno == ECONNRESET,
           "a client that does not read was not closed");
    EXPECT(ctx, held < (gsize)FLOOD_KIB * 1024,
           "a client that does not read was sent everything");
    close(reading);
    close(stalled);

    g_idle_add(quit_idle, ctx->loop);
    return NULL;
}

static gboolean
deadline_fired(gpointer data)
{
    g_error("the event-stream requests did not finish within 60 seconds");
    return G_SOURCE_REMOVE;
}

static void
run_against_server(
    GThreadFunc client,
    guint       max_streams
){
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("lc-events-XXXXXX", NULL);
    g_autofree gchar *creds = g_build_filename(dir, "keys.yaml", NULL);
    LcApiServer *srv;
    GThread *thr;
    Ctx ctx = { 0 };
    guint deadline;

    g_assert_true(g_file_set_contents(creds,
        "keys:\n  - name: t\n    key: " KEY "\n"
        "    scopes: [read, send, cron.run, skills.run]\n"
        "  - name: fenced\n    key: " FENCED_KEY "\n"
        "    scopes: [read]\n    allowed_ips: [10.0.0.5]\n"
        "  - name: rated\n    key: " RATED_KEY "\n"
        "    scopes: [read]\n    rate_limit: 1/hour\n", -1, NULL));
    srv = lc_api_server_new(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    g_assert_true(lc_api_server_load_credentials(srv, creds, &error));
    g_assert_no_error(error);
    g_assert_true(lc_api_server_start(srv, "127.0.0.1", 0, &error));
    g_assert_no_error(error);
    if (max_streams > 0)
        lc_api_server_test_set_max_sse_clients(srv, max_streams);

    ctx.srv = srv;
    ctx.port = lc_api_server_get_port(srv);
    ctx.loop = g_main_loop_new(NULL, FALSE);
    deadline = g_timeout_add_seconds(60, deadline_fired, NULL);
    thr = g_thread_new("events", client, &ctx);
    g_main_loop_run(ctx.loop);
    g_thread_join(thr);
    g_source_remove(deadline);
    while (g_main_context_pending(NULL))
        g_main_context_iteration(NULL, FALSE);
    g_main_loop_unref(ctx.loop);

    lc_api_server_stop(srv);
    while (g_main_context_pending(NULL))
        g_main_context_iteration(NULL, FALSE);
    g_object_unref(srv);
    g_unlink(creds);
    g_rmdir(dir);
    if (ctx.failure != NULL)
        g_error("%s", ctx.failure);
}

/* The local addresses the server listens on for @bind; NULL when it does
 * not start. */
static gchar *
bound_to(const gchar *bind, GError **error)
{
    g_autoptr(LcApiServer) srv = lc_api_server_new(NULL, NULL, NULL, NULL,
                                                   NULL, NULL, NULL);
    GSList *uris;
    gchar *host;

    if (!lc_api_server_start(srv, bind, 0, error))
        return NULL;
    uris = soup_server_get_uris(lc_api_server_test_get_server(srv));
    g_assert_cmpuint(g_slist_length(uris), ==, 1);
    host = g_strdup(g_uri_get_host(uris->data));
    g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
    lc_api_server_stop(srv);
    return host;
}

/*
 * The server is where it was told to be, or nowhere: "localhost" is the
 * loopback, and a name it does not know is an error.  Both used to be
 * every interface, with the event stream open to anybody on them.
 */
static void
test_bind_address(void)
{
    static const gchar * const refused[] = {
        "", "*", "example.invalid", "127.0.0.1:8081", "127.1.", NULL
    };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *none = bound_to(NULL, NULL);
    g_autofree gchar *name = bound_to("localhost", NULL);
    g_autofree gchar *any = bound_to("0.0.0.0", NULL);
    guint i;

    g_assert_cmpstr(none, ==, "127.0.0.1");
    g_assert_cmpstr(name, ==, "127.0.0.1");
    g_assert_cmpstr(any, ==, "0.0.0.0");
    for (i = 0; refused[i] != NULL; i++) {
        g_test_message("'%s'", refused[i]);
        g_assert_null(bound_to(refused[i], &error));
        g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
        g_clear_error(&error);
    }
}

static void
test_events_and_paths(void)
{
    run_against_server(events_thread, 0);
}

static void
test_events_limit(void)
{
    run_against_server(limit_thread, 2);
}

static void
test_events_unread(void)
{
    run_against_server(flood_thread, 0);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/api-events/origins-and-paths", test_events_and_paths);
    g_test_add_func("/api-events/bind-address", test_bind_address);
    g_test_add_func("/api-events/stream-limit", test_events_limit);
    g_test_add_func("/api-events/unread-stream-is-closed",
                    test_events_unread);
    return g_test_run();
}
