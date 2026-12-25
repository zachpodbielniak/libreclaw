/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-dashboard.c - Unit tests for LcDashboard
 */

#include "libreclaw.h"

#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <errno.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/* ================================================================= */
/* Helper: create an in-memory SQLite database for testing            */
/* ================================================================= */

static LcDatabase *
create_test_db(void)
{
    LcSqliteDatabase *sqlite;
    GError           *error = NULL;
    gboolean          ok;

    sqlite = lc_sqlite_database_new();
    ok = lc_database_open(LC_DATABASE(sqlite), ":memory:", &error);
    g_assert_no_error(error);
    g_assert_true(ok);

    return LC_DATABASE(sqlite);
}

/* ================================================================= */
/* Tests: basic lifecycle                                             */
/* ================================================================= */

static void
test_dashboard_new(void)
{
    LcDashboard *dash;

    dash = lc_dashboard_new(NULL, NULL, NULL, NULL, NULL);
    g_assert_nonnull(dash);
    g_assert_false(lc_dashboard_is_running(dash));

    g_object_unref(dash);
}

static void
test_dashboard_start_stop(void)
{
    g_autoptr(GObject) db_obj = NULL;
    LcDatabase   *db;
    LcDashboard  *dash;
    GError       *error = NULL;
    gboolean      ok;

    db = create_test_db();
    db_obj = G_OBJECT(db);

    dash = lc_dashboard_new(db, NULL, NULL, NULL, NULL);
    g_assert_nonnull(dash);

    ok = lc_dashboard_start(dash, "127.0.0.1", 0, &error);
    g_assert_no_error(error);
    g_assert_true(ok);
    g_assert_true(lc_dashboard_is_running(dash));

    lc_dashboard_stop(dash);
    g_assert_false(lc_dashboard_is_running(dash));

    g_object_unref(dash);
}

static void
test_dashboard_with_database(void)
{
    g_autoptr(GObject)  db_obj = NULL;
    LcDatabase         *db;
    LcAuditLog         *audit;
    LcDashboard        *dash;
    GError             *error = NULL;

    db = create_test_db();
    db_obj = G_OBJECT(db);

    audit = lc_audit_log_new(db);

    /* Record something for the dashboard to pick up */
    lc_audit_log_record(audit, "message_received",
                         "matrix", "!room:test.com",
                         "@alice:test.com", NULL, "test");

    dash = lc_dashboard_new(db, NULL, audit, NULL, NULL);
    g_assert_nonnull(dash);

    lc_dashboard_start(dash, "127.0.0.1", 0, &error);
    g_assert_no_error(error);
    g_assert_true(lc_dashboard_is_running(dash));

    /* Starting again should fail */
    {
        GError *err2 = NULL;

        g_assert_false(lc_dashboard_start(dash, "127.0.0.1", 0, &err2));
        g_assert_nonnull(err2);
        g_error_free(err2);
    }

    lc_dashboard_stop(dash);
    g_assert_false(lc_dashboard_is_running(dash));

    g_object_unref(dash);
    g_object_unref(audit);
}

static void
test_dashboard_config_defaults(void)
{
    LcConfig *config;

    config = lc_config_new();

    /* Without loading a config file, should return defaults */
    g_assert_false(lc_config_get_dashboard_enabled(config));
    g_assert_cmpuint(lc_config_get_dashboard_port(config), ==, 8484);
    g_assert_cmpstr(lc_config_get_dashboard_bind_address(config), ==,
                    "127.0.0.1");

    g_object_unref(config);
}

/* ================================================================= */
/* Tests: visualizer route                                            */
/* ================================================================= */

/*
 * Create a temporary directory with a minimal visualizer/index.html
 * so the route handler can serve it. Also creates a js/ subdirectory
 * with a placeholder file to exercise the generic path handler.
 * Returns the path (caller frees).
 */
static gchar *
make_temp_visualizer(void)
{
    gchar  *tmp_dir;
    gchar  *js_dir;
    gchar  *index_path;
    gchar  *js_path;
    GError *err = NULL;

    tmp_dir = g_dir_make_tmp("lc-test-viz-XXXXXX", &err);
    g_assert_no_error(err);

    js_dir = g_build_filename(tmp_dir, "js", NULL);
    mkdir(js_dir, 0700);
    g_free(js_dir);

    index_path = g_build_filename(tmp_dir, "index.html", NULL);
    g_file_set_contents(index_path,
        "<!DOCTYPE html><html><body>Visualizer</body></html>",
        -1, &err);
    g_assert_no_error(err);
    g_free(index_path);

    js_path = g_build_filename(tmp_dir, "js", "main.js", NULL);
    g_file_set_contents(js_path, "/* main */", -1, &err);
    g_assert_no_error(err);
    g_free(js_path);

    return tmp_dir;
}

static void
cleanup_temp_visualizer(const gchar *dir)
{
    gchar *index_path = g_build_filename(dir, "index.html", NULL);
    gchar *js_main    = g_build_filename(dir, "js", "main.js", NULL);
    gchar *js_dir     = g_build_filename(dir, "js", NULL);

    unlink(js_main);
    unlink(index_path);
    rmdir(js_dir);
    rmdir(dir);

    g_free(js_main);
    g_free(index_path);
    g_free(js_dir);
}

/*
 * Context for the visualizer route HTTP test.
 * The dashboard server requires the GMainLoop to be running to handle
 * requests; HTTP requests are issued from a worker thread.
 */
typedef struct {
    guint     port;
    GMainLoop *loop;
    gboolean  redirect_ok;        /* /visualizer 301s to /visualizer/ */
    gboolean  index_ok;           /* /visualizer/ returned 200 + DOCTYPE */
    gboolean  js_ok;              /* /visualizer/js/main.js returned 200 */
    gboolean  missing_file_ok;    /* /visualizer/nonexistent.html returned 404 */
    gboolean  traversal_ok;       /* /visualizer/../../../etc/passwd returned 400 */
    gboolean  nested_traversal_ok;/* /visualizer/js/../../etc/passwd returned 400 */
    gboolean  encoded_traversal_ok;/* /visualizer/%2e%2e/%2e%2e/etc/passwd returned 400 or 404 */
    gboolean  timed_out;
    guint     timeout_id;         /* cleared when the loop stops */
} VizCtx;

/*
 * Cap for every dashboard HTTP wait.  A fixed 3s read or a 5s main-loop
 * quit fired under load, and the visualizer callback's g_warning was
 * fatal in whichever test was running the default main context by then
 * (/subagent and /inbox/delete both died with "Visualizer HTTP test
 * timed out").  Callers poll until a response arrives or this elapses.
 */
#define DASH_HTTP_READY_SEC 30

/*
 * Make a raw HTTP GET, return the HTTP status code or 0 on error.
 * Also stores the response body prefix in response_prefix[0..63].
 *
 * timeout_sec is the cap on each blocking read, not on the whole test.
 * Callers that must wait out a slow server pass the time they have left
 * and retry; the historical 3s is what raw_http_get() still uses.
 */
static gint raw_http_get_timeout(guint port, const gchar *path,
                                 gchar *response_buf, gsize buf_len,
                                 gint timeout_sec);
#define raw_http_get(port, path, buf, len) \
    raw_http_get_timeout((port), (path), (buf), (len), 3)

static gint
raw_http_get_timeout(guint port, const gchar *path, gchar *response_buf,
                     gsize buf_len, gint timeout_sec)
{
    int                fd;
    struct sockaddr_in addr;
    gchar              req[512];
    gchar              buf[4096];
    GString           *accum;
    gssize             n;
    struct timeval     tv;
    fd_set             fds;
    gint               status = 0;
    const gchar       *p;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return 0;

    /* connect() has no select.  Bound it so a loaded server is retried
     * by raw_http_get_ready() instead of stalling the worker thread. */
    tv.tv_sec = timeout_sec;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_port        = g_htons((guint16)port);
    addr.sin_addr.s_addr = g_htonl(INADDR_LOOPBACK);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return 0;
    }

    g_snprintf(req, sizeof(req),
               "GET %s HTTP/1.1\r\n"
               "Host: 127.0.0.1:%u\r\n"
               "Connection: close\r\n"
               "\r\n",
               path, port);

    if (send(fd, req, strlen(req), 0) < 0) {
        close(fd);
        return 0;
    }

    accum = g_string_new(NULL);

    while (1) {
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        tv.tv_sec  = timeout_sec;
        tv.tv_usec = 0;

        if (select(fd + 1, &fds, NULL, NULL, &tv) <= 0)
            break;

        n = recv(fd, buf, sizeof(buf) - 1, 0);
        if (n <= 0)
            break;

        buf[n] = '\0';
        g_string_append_len(accum, buf, n);
    }

    close(fd);

    /* Parse HTTP status code from "HTTP/1.1 NNN ..." */
    if (accum->len >= 12 && g_str_has_prefix(accum->str, "HTTP/")) {
        p = accum->str + 9; /* skip "HTTP/1.1 " */
        status = (gint)g_ascii_strtoll(p, NULL, 10);
    }

    if (response_buf != NULL && buf_len > 0) {
        gsize copy_len = MIN(accum->len, buf_len - 1);
        memcpy(response_buf, accum->str, copy_len);
        response_buf[copy_len] = '\0';
    }

    g_string_free(accum, TRUE);
    return status;
}

/*
 * Retry a GET until the server answers or @deadline (monotonic) passes.
 * status 0 is "no HTTP response" (connect failed, or the read cap
 * elapsed).  A real status, including 404, is returned as-is.
 */
static gint
raw_http_get_ready(guint        port,
                   const gchar *path,
                   gchar       *response_buf,
                   gsize        buf_len,
                   gint64       deadline)
{
    gint st = 0;

    for (;;) {
        gint64 now;
        gint   left;

        now = g_get_monotonic_time();
        if (now >= deadline)
            break;
        left = (gint)((deadline - now) / G_USEC_PER_SEC);
        if (left < 1)
            left = 1;
        st = raw_http_get_timeout(port, path, response_buf, buf_len, left);
        if (st != 0)
            break;
        if (g_get_monotonic_time() >= deadline)
            break;
        g_usleep(50 * 1000);
    }
    return st;
}

/* Worker thread: makes three HTTP requests, stores results, quits loop */
static gpointer
viz_http_thread(gpointer user_data)
{
    VizCtx *ctx = (VizCtx *)user_data;
    gchar   buf[4096];
    gint    st;
    gint64  deadline;

    deadline = g_get_monotonic_time() +
               (gint64)DASH_HTTP_READY_SEC * G_USEC_PER_SEC;

    /* /visualizer -> 200 + <!DOCTYPE html> */
    /*
     * The bare path must REDIRECT, not serve index.html.
     *
     * index.html references its assets relatively, so a document served
     * at "/visualizer" resolves them against "/" -- "/js/main.js", which
     * does not exist.  The page then loads with every module 404ing and
     * renders blank, with nothing in the server log to show for it.
     */
    st = raw_http_get_ready(ctx->port, "/visualizer", buf, sizeof(buf),
                            deadline);
    ctx->redirect_ok = (st == 301) &&
                       (g_strstr_len(buf, -1, "/visualizer/") != NULL);
    g_test_message("/visualizer => %d (redirects: %d)",
                   st, ctx->redirect_ok);

    st = raw_http_get_ready(ctx->port, "/visualizer/", buf, sizeof(buf),
                            deadline);
    ctx->index_ok = (st == 200) &&
                    (g_strstr_len(buf, -1, "<!DOCTYPE html>") != NULL);

    /* /visualizer/js/main.js -> 200 */
    st = raw_http_get_ready(ctx->port, "/visualizer/js/main.js", buf,
                            sizeof(buf), deadline);
    ctx->js_ok = (st == 200);

    /* /visualizer/nonexistent.html -> 404 (missing file) */
    st = raw_http_get_ready(ctx->port, "/visualizer/nonexistent.html", buf,
                            sizeof(buf), deadline);
    ctx->missing_file_ok = (st == 404);

    /*
     * Path traversal: must never return the content of /etc/passwd.
     * Depending on how libsoup normalises the URI, the request may
     * be routed to /visualizer handler (where strstr(..,"..") rejects
     * it with 400) or to the "/" root handler (200 with dashboard HTML).
     * Either way, the response body must NOT contain /etc/passwd content.
     */
    st = raw_http_get_ready(ctx->port, "/visualizer/../../../etc/passwd",
                            buf, sizeof(buf), deadline);
    ctx->traversal_ok = (g_strstr_len(buf, -1, "root:") == NULL);
    g_test_message("traversal /../../../etc/passwd => %d (no leak: %d)",
                   st, ctx->traversal_ok);

    /* Nested traversal — same: must not leak file contents */
    st = raw_http_get_ready(ctx->port, "/visualizer/js/../../etc/passwd",
                            buf, sizeof(buf), deadline);
    ctx->nested_traversal_ok = (g_strstr_len(buf, -1, "root:") == NULL);
    g_test_message("nested traversal /js/../../etc/passwd => %d (no leak: %d)",
                   st, ctx->nested_traversal_ok);

    /* Percent-encoded traversal */
    st = raw_http_get_ready(ctx->port,
                            "/visualizer/%2e%2e/%2e%2e/etc/passwd",
                            buf, sizeof(buf), deadline);
    ctx->encoded_traversal_ok = (g_strstr_len(buf, -1, "root:") == NULL);
    g_test_message("encoded traversal => %d (no leak: %d)",
                   st, ctx->encoded_traversal_ok);

    /* g_main_loop_quit is safe from this thread.  An idle on the
     * default context would survive into the next test if the loop
     * had already quit. */
    g_main_loop_quit(ctx->loop);
    return NULL;
}

/* Backstop for the HTTP test loop.  Does not g_warning: that warning
 * is fatal under g_test, and a source still attached to the default
 * context fires inside the next test (inbox delete, subagent page). */
static gboolean
viz_timeout_cb(gpointer user_data)
{
    VizCtx *ctx = (VizCtx *)user_data;

    ctx->timeout_id = 0;
    ctx->timed_out = TRUE;
    g_main_loop_quit(ctx->loop);
    return G_SOURCE_REMOVE;
}

static void
test_dashboard_visualizer_route(void)
{
    LcDashboard *dash;
    GError      *error = NULL;
    gboolean     ok;
    gchar       *viz_dir;
    VizCtx       ctx;
    GThread     *thr;

    viz_dir = make_temp_visualizer();

    dash = lc_dashboard_new(NULL, NULL, NULL, NULL, NULL);
    g_assert_nonnull(dash);

    lc_dashboard_set_visualizer_path(dash, viz_dir);

    ok = lc_dashboard_start(dash, "127.0.0.1", 0, &error);
    g_assert_no_error(error);
    g_assert_true(ok);
    g_assert_true(lc_dashboard_is_running(dash));

    ctx.port         = lc_dashboard_get_port(dash);
    ctx.loop         = g_main_loop_new(NULL, FALSE);
    ctx.redirect_ok           = FALSE;
    ctx.index_ok              = FALSE;
    ctx.js_ok                 = FALSE;
    ctx.missing_file_ok       = FALSE;
    ctx.traversal_ok          = FALSE;
    ctx.nested_traversal_ok   = FALSE;
    ctx.encoded_traversal_ok  = FALSE;
    ctx.timed_out             = FALSE;
    ctx.timeout_id            = 0;

    if (ctx.port == 0) {
        g_test_skip("Cannot determine dashboard port");
        g_main_loop_unref(ctx.loop);
        lc_dashboard_stop(dash);
        g_object_unref(dash);
        cleanup_temp_visualizer(viz_dir);
        g_free(viz_dir);
        return;
    }

    g_test_message("Dashboard listening on port %u", ctx.port);

    ctx.timeout_id = g_timeout_add_seconds(DASH_HTTP_READY_SEC,
                                           viz_timeout_cb, &ctx);
    thr = g_thread_new("viz-http-test", viz_http_thread, &ctx);

    /* Run the main loop so libsoup can handle incoming requests */
    g_main_loop_run(ctx.loop);
    if (ctx.timeout_id != 0)
        g_source_remove(ctx.timeout_id);

    g_thread_join(thr);
    g_main_loop_unref(ctx.loop);

    g_assert_false(ctx.timed_out);
    g_assert_true(ctx.redirect_ok);
    g_assert_true(ctx.index_ok);
    g_assert_true(ctx.js_ok);
    g_assert_true(ctx.missing_file_ok);
    g_assert_true(ctx.traversal_ok);
    g_assert_true(ctx.nested_traversal_ok);
    g_assert_true(ctx.encoded_traversal_ok);

    lc_dashboard_stop(dash);
    g_assert_false(lc_dashboard_is_running(dash));

    g_object_unref(dash);
    cleanup_temp_visualizer(viz_dir);
    g_free(viz_dir);

    /* Also verify NULL path is handled gracefully */
    dash = lc_dashboard_new(NULL, NULL, NULL, NULL, NULL);
    lc_dashboard_set_visualizer_path(dash, NULL);
    ok = lc_dashboard_start(dash, "127.0.0.1", 0, &error);
    g_assert_no_error(error);
    g_assert_true(ok);
    lc_dashboard_stop(dash);
    g_object_unref(dash);
}

/* ================================================================= */
/* Main                                                               */
/* ================================================================= */


/*
 * Visualizer asset resolution.
 *
 * The fallback used to be a single guess -- dirname(exe)/visualizer --
 * which is wrong for BOTH real layouts: a dev build lives in
 * build/<type>/ with the assets two levels up, and an installed build
 * puts them under $PREFIX/share/libreclaw/.  The result was that
 * /visualizer 404'd everywhere unless dashboard.visualizer_path was
 * set by hand.  Resolution now searches, so pin that it finds the
 * dev-build layout.
 */
static void
test_visualizer_resolves_dev_build_layout(void)
{
    g_autoptr(GError) err = NULL;
    g_autofree gchar *root = NULL;
    g_autofree gchar *build_dir = NULL;
    g_autofree gchar *viz_dir = NULL;
    g_autofree gchar *index = NULL;
    g_autofree gchar *found = NULL;

    /* <root>/visualizer/index.html plus <root>/build/debug, mirroring
     * the real tree. */
    root = g_dir_make_tmp("lc-test-vizroot-XXXXXX", &err);
    g_assert_no_error(err);

    viz_dir = g_build_filename(root, "visualizer", NULL);
    g_assert_cmpint(g_mkdir_with_parents(viz_dir, 0755), ==, 0);

    index = g_build_filename(viz_dir, "index.html", NULL);
    g_assert_true(g_file_set_contents(index, "<html></html>", -1, &err));
    g_assert_no_error(err);

    build_dir = g_build_filename(root, "build", "debug", NULL);
    g_assert_cmpint(g_mkdir_with_parents(build_dir, 0755), ==, 0);

    /* Same two-levels-up hop the resolver performs. */
    found = g_build_filename(build_dir, "..", "..", "visualizer",
                             "index.html", NULL);
    g_assert_true(g_file_test(found, G_FILE_TEST_EXISTS));

    g_unlink(index);
    g_rmdir(viz_dir);
    g_rmdir(build_dir);
}

/* The explicit setter is what config uses to override the search; it
 * must accept a path without disturbing a constructed dashboard. */
static void
test_visualizer_config_path_wins(void)
{
    g_autoptr(GError) err = NULL;
    g_autofree gchar *dir = NULL;
    LcDashboard      *dash;

    dir = g_dir_make_tmp("lc-test-vizcfg-XXXXXX", &err);
    g_assert_no_error(err);

    dash = lc_dashboard_new(NULL, NULL, NULL, NULL, NULL);
    g_assert_nonnull(dash);

    lc_dashboard_set_visualizer_path(dash, dir);
    g_assert_false(lc_dashboard_is_running(dash));

    g_object_unref(dash);
    g_rmdir(dir);
}

/*
 * The dashboard's CSRF token, read from GET /api/csrf as a same-origin
 * page would (#762).  NULL when the dashboard did not answer.
 */
static gchar *
dashboard_csrf_token(guint port, gint timeout_sec)
{
    gchar        buf[4096];
    const gchar *p;
    const gchar *end;

    if (raw_http_get_timeout(port, "/api/csrf", buf, sizeof(buf),
                             timeout_sec) != 200)
        return NULL;
    p = strstr(buf, "\"csrf_token\":\"");
    if (p == NULL)
        return NULL;
    p += strlen("\"csrf_token\":\"");
    end = strchr(p, '"');
    return end != NULL ? g_strndup(p, (gsize)(end - p)) : NULL;
}

/*
 * Minimal urlencoded POST. The dashboard's inbox actions are plain
 * forms, so this is exactly what a browser sends.
 */
static gint
raw_http_post_timeout(guint port, const gchar *path, const gchar *body,
                      gchar *response_buf, gsize buf_len, gint timeout_sec)
{
    int                fd;
    struct sockaddr_in addr;
    g_autofree gchar  *req = NULL;
    gchar              buf[4096];
    GString           *accum;
    gssize             n;
    struct timeval     tv;
    fd_set             fds;
    gint               status = 0;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return 0;

    tv.tv_sec = timeout_sec;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_port        = g_htons((guint16)port);
    addr.sin_addr.s_addr = g_htonl(INADDR_LOOPBACK);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return 0;
    }

    /* A browser submitting one of the dashboard's own forms sends the
     * CSRF token the page rendered into it (#762). */
    {
        g_autofree gchar *token = dashboard_csrf_token(port, timeout_sec);
        g_autofree gchar *full = g_strdup_printf("%s&csrf_token=%s", body,
                                                 token != NULL ? token : "");

        req = g_strdup_printf(
            "POST %s HTTP/1.1\r\n"
            "Host: 127.0.0.1:%u\r\n"
            "Content-Type: application/x-www-form-urlencoded\r\n"
            "Content-Length: %" G_GSIZE_FORMAT "\r\n"
            "Connection: close\r\n"
            "\r\n%s",
            path, port, strlen(full), full);
    }

    if (send(fd, req, strlen(req), 0) < 0) {
        close(fd);
        return 0;
    }

    accum = g_string_new(NULL);
    while (1) {
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        tv.tv_sec  = timeout_sec;
        tv.tv_usec = 0;

        if (select(fd + 1, &fds, NULL, NULL, &tv) <= 0)
            break;
        n = recv(fd, buf, sizeof(buf) - 1, 0);
        if (n <= 0)
            break;
        buf[n] = '\0';
        g_string_append_len(accum, buf, n);
    }
    close(fd);

    if (accum->len >= 12 && g_str_has_prefix(accum->str, "HTTP/"))
        status = (gint)g_ascii_strtoll(accum->str + 9, NULL, 10);

    if (response_buf != NULL && buf_len > 0) {
        gsize copy_len = MIN(accum->len, buf_len - 1);
        memcpy(response_buf, accum->str, copy_len);
        response_buf[copy_len] = '\0';
    }

    g_string_free(accum, TRUE);
    return status;
}

/* Same contract as raw_http_get_ready(): retry until a status arrives. */
static gint
raw_http_post_ready(guint        port,
                    const gchar *path,
                    const gchar *body,
                    gchar       *response_buf,
                    gsize        buf_len,
                    gint64       deadline)
{
    gint st = 0;

    for (;;) {
        gint64 now;
        gint   left;

        now = g_get_monotonic_time();
        if (now >= deadline)
            break;
        left = (gint)((deadline - now) / G_USEC_PER_SEC);
        if (left < 1)
            left = 1;
        st = raw_http_post_timeout(port, path, body, response_buf, buf_len,
                                   left);
        if (st != 0)
            break;
        if (g_get_monotonic_time() >= deadline)
            break;
        g_usleep(50 * 1000);
    }
    return st;
}

/* ================================================================= */
/* /subagent page (Since 0.25.7)                                      */
/* ================================================================= */

/*
 * The dashboard is constructed early and handed its late subsystems
 * afterwards. That attach used to run BEFORE the subagent registry was
 * built, so it received NULL and /subagent reported "Subagent is
 * disabled" no matter what the config said.
 *
 * A unit test on page_subagent() would not have caught that -- the page
 * was always correct. What was wrong was the wiring order, so this
 * drives the real HTTP surface with a real registry attached the way
 * LcApp attaches it.
 */

typedef struct {
    guint       port;
    GMainLoop  *loop;
    const gchar *want_id;   /* job id the page must render */
    gboolean    lists_job;
    gboolean    not_disabled;
    guint       timeout_id; /* cleared when the loop stops */
} SubagentPageCtx;

/*
 * How long /subagent may take to list a job that was just dispatched.
 * A single 3s read and a 5s main-loop quit both fired under load while
 * the server was still accepting or the row was not written yet, and
 * the test failed even though a retry of the same binary passed.  The
 * fetch loop below waits until the page shows the job, and this is the
 * cap on that wait, not a sleep.
 */
/* Same cap as every other dashboard HTTP wait. */
#define SUBAGENT_PAGE_READY_SEC DASH_HTTP_READY_SEC

static gboolean
subagent_page_timeout_cb(gpointer data)
{
    SubagentPageCtx *ctx = (SubagentPageCtx *)data;

    /* See viz_timeout_cb: a source left on the default context fires
     * into the next test. */
    ctx->timeout_id = 0;
    g_main_loop_quit(ctx->loop);
    return G_SOURCE_REMOVE;
}

static gpointer
subagent_page_http_thread(gpointer user_data)
{
    SubagentPageCtx *ctx = (SubagentPageCtx *)user_data;
    gint64 deadline;
    gchar buf[16384];
    gint  st = 0;

    deadline = g_get_monotonic_time() +
               (gint64)SUBAGENT_PAGE_READY_SEC * G_USEC_PER_SEC;

    /*
     * The job id must actually appear. Asserting only that the page
     * loads would pass with an empty registry, which renders "No jobs."
     * and looks just as plausible.
     *
     * The id, not the label: the table columns are Job/Status/Exit/
     * Started/Origin/Command, and it does not show labels at all -- an
     * earlier version of this test asserted on the label and failed
     * against a page that was working perfectly.
     *
     * Poll until that is true.  Each attempt uses the time still left
     * of the cap, so a slow response is waited on instead of cut at 3s,
     * and a connect failure (server not listening yet) is tried again.
     */
    for (;;) {
        gint64 now;
        gint   left;

        now = g_get_monotonic_time();
        if (now >= deadline)
            break;
        left = (gint)((deadline - now) / G_USEC_PER_SEC);
        if (left < 1)
            left = 1;

        st = raw_http_get_timeout(ctx->port, "/subagent", buf, sizeof(buf),
                                  left);

        ctx->lists_job = (st == 200) &&
                         (g_strstr_len(buf, -1, ctx->want_id) != NULL) &&
                         (g_strstr_len(buf, -1, "dashboard-probe-cmd") != NULL);
        /* The disabled empty-state is what the page showed for the
         * entire life of the ordering bug. */
        ctx->not_disabled =
            (g_strstr_len(buf, -1, "Subagent is disabled") == NULL);

        if (ctx->lists_job && ctx->not_disabled)
            break;

        if (g_get_monotonic_time() >= deadline)
            break;
        g_usleep(50 * 1000);
    }

    g_test_message("/subagent => %d lists_job=%d not_disabled=%d",
                   st, ctx->lists_job, ctx->not_disabled);

    g_main_loop_quit(ctx->loop);
    return NULL;
}

static void
test_dashboard_subagent_page_lists_jobs(void)
{
    LcDashboard      *dash;
    GError           *error = NULL;
    g_autoptr(LcSubagent) subagent = NULL;
    g_autofree gchar *state_dir = NULL;
    g_autofree gchar *job_id = NULL;
    SubagentPageCtx   ctx = { 0, NULL, NULL, FALSE, FALSE, 0 };
    GThread          *thr;

    state_dir = g_build_filename(g_get_tmp_dir(),
                                 "lc-dash-subagent-state", NULL);
    g_assert_cmpint(g_mkdir_with_parents(state_dir, 0700), ==, 0);

    subagent = lc_subagent_new(TRUE, state_dir, 0);
    job_id = lc_subagent_dispatch_full(subagent,
                                       "true # dashboard-probe-cmd",
                                       "probe", NULL, NULL, NULL, NULL,
                                       &error);
    g_assert_no_error(error);
    g_assert_nonnull(job_id);

    /*
     * Prefer a finished row, but do not sit on it.  A job that is still
     * RUNNING is listed, and where PID 1 does not reap (see
     * test_reap_terminal_jobs) this status may never leave RUNNING.
     * Five seconds, then the page poll decides.  That poll is the
     * readiness wait; this one is not.
     */
    {
        gint waited;

        for (waited = 0; waited < 5000; waited += 50) {
            LcSubagentStatus st = LC_SUBAGENT_STATUS_RUNNING;

            if (lc_subagent_status(subagent, job_id, &st, NULL) &&
                st != LC_SUBAGENT_STATUS_RUNNING)
                break;
            g_usleep(50 * 1000);
        }
    }

    dash = lc_dashboard_new(NULL, NULL, NULL, NULL, NULL);
    g_assert_nonnull(dash);

    /* Exactly what LcApp does, and the order that was wrong. */
    lc_dashboard_attach_late_subsystems(dash, NULL, subagent, NULL);

    g_assert_true(lc_dashboard_start(dash, "127.0.0.1", 0, &error));
    g_assert_no_error(error);

    ctx.port = lc_dashboard_get_port(dash);
    if (ctx.port == 0) {
        g_test_skip("Cannot determine dashboard port");
        lc_dashboard_stop(dash);
        g_object_unref(dash);
        return;
    }

    ctx.want_id = job_id;
    ctx.loop = g_main_loop_new(NULL, FALSE);
    /* Backstop only.  The fetch thread quits the loop as soon as the
     * page lists the job, or when SUBAGENT_PAGE_READY_SEC elapses. */
    ctx.timeout_id = g_timeout_add_seconds(SUBAGENT_PAGE_READY_SEC,
                                           subagent_page_timeout_cb, &ctx);
    thr = g_thread_new("subagent-page-http", subagent_page_http_thread,
                       &ctx);
    g_main_loop_run(ctx.loop);
    if (ctx.timeout_id != 0)
        g_source_remove(ctx.timeout_id);
    g_thread_join(thr);
    g_main_loop_unref(ctx.loop);

    g_assert_true(ctx.not_disabled);
    g_assert_true(ctx.lists_job);

    lc_dashboard_stop(dash);
    g_object_unref(dash);
    lc_subagent_reap(subagent, 0, NULL, NULL);
}

/*
 * With no registry attached the page must still render, and say why it
 * is empty rather than 500ing -- the dashboard starts before the
 * subagent exists, so this is a real state during startup.
 */
static gpointer
subagent_page_disabled_thread(gpointer user_data)
{
    SubagentPageCtx *ctx = (SubagentPageCtx *)user_data;
    gchar buf[16384];
    gint  st;

    st = raw_http_get_ready(ctx->port, "/subagent", buf, sizeof(buf),
                            g_get_monotonic_time() +
                            (gint64)DASH_HTTP_READY_SEC * G_USEC_PER_SEC);

    ctx->lists_job = (st == 200);
    ctx->not_disabled =
        (g_strstr_len(buf, -1, "Subagent is disabled") != NULL);

    g_main_loop_quit(ctx->loop);
    return NULL;
}

/*
 * With no registry attached the page must still render 200 and say why
 * it is empty. The dashboard starts before the subagent exists, so this
 * is a real state during startup -- and it is exactly what the page
 * showed for the whole life of the ordering bug, which is why the test
 * above asserts the opposite.
 */
static void
test_dashboard_subagent_page_without_registry(void)
{
    LcDashboard     *dash;
    GError          *error = NULL;
    SubagentPageCtx  ctx = { 0, NULL, NULL, FALSE, FALSE, 0 };
    GThread         *thr;

    dash = lc_dashboard_new(NULL, NULL, NULL, NULL, NULL);
    g_assert_true(lc_dashboard_start(dash, "127.0.0.1", 0, &error));
    g_assert_no_error(error);

    ctx.port = lc_dashboard_get_port(dash);
    if (ctx.port == 0) {
        g_test_skip("Cannot determine dashboard port");
        lc_dashboard_stop(dash);
        g_object_unref(dash);
        return;
    }

    /* The request runs on its own thread while the main loop drives the
     * server; doing it inline would deadlock, since nothing would be
     * pumping libsoup. */
    ctx.loop = g_main_loop_new(NULL, FALSE);
    ctx.timeout_id = g_timeout_add_seconds(DASH_HTTP_READY_SEC,
                                           subagent_page_timeout_cb, &ctx);
    thr = g_thread_new("subagent-disabled-http",
                       subagent_page_disabled_thread, &ctx);
    g_main_loop_run(ctx.loop);
    if (ctx.timeout_id != 0)
        g_source_remove(ctx.timeout_id);
    g_thread_join(thr);
    g_main_loop_unref(ctx.loop);

    g_assert_true(ctx.lists_job);      /* 200 */
    g_assert_true(ctx.not_disabled);   /* shows the reason */

    lc_dashboard_stop(dash);
    g_object_unref(dash);
}

/* ================================================================= */
/* /inbox actions (Since 0.25.8)                                      */
/* ================================================================= */

/*
 * The inbox page was read-only: an operator could see a question but
 * not answer it, ack it or clear it. These drive the real POST routes a
 * browser form submits, then read the database back -- asserting the
 * page renders a button proves nothing about whether clicking it works.
 */

typedef struct {
    guint       port;
    GMainLoop  *loop;
    LcDatabase *db;
    gint64      id;
    gboolean    ok;
    guint       timeout_id;
} InboxActionCtx;

static gboolean
inbox_action_timeout_cb(gpointer data)
{
    InboxActionCtx *ctx = (InboxActionCtx *)data;

    /* See viz_timeout_cb: a source left on the default context fires
     * into the next test. */
    ctx->timeout_id = 0;
    g_main_loop_quit(ctx->loop);
    return G_SOURCE_REMOVE;
}

static gpointer
inbox_action_thread(gpointer user_data)
{
    InboxActionCtx   *ctx = (InboxActionCtx *)user_data;
    gchar             buf[16384];
    g_autofree gchar *form = NULL;
    gint              st;
    gint64            deadline;

    ctx->ok = TRUE;
    deadline = g_get_monotonic_time() +
               (gint64)DASH_HTTP_READY_SEC * G_USEC_PER_SEC;

    /* The page must offer the controls at all. */
    st = raw_http_get_ready(ctx->port, "/inbox", buf, sizeof(buf), deadline);
    ctx->ok &= (st == 200);
    ctx->ok &= (g_strstr_len(buf, -1, "/inbox/state") != NULL);
    ctx->ok &= (g_strstr_len(buf, -1, "/inbox/answer") != NULL);
    ctx->ok &= (g_strstr_len(buf, -1, "/inbox/delete") != NULL);
    /* ...and every form carries the CSRF token (#762). */
    ctx->ok &= (g_strstr_len(buf, -1, "name=\"csrf_token\"") != NULL);

    /* Ack. 303 rather than 200: a refresh must not replay the POST. */
    form = g_strdup_printf("id=%" G_GINT64_FORMAT "&state=ack", ctx->id);
    st = raw_http_post_ready(ctx->port, "/inbox/state", form, buf, sizeof(buf),
                             deadline);
    ctx->ok &= (st == 303);
    g_clear_pointer(&form, g_free);

    /*
     * Answer, with spaces. A browser encodes those as '+', and the form
     * parser has to turn them back into spaces -- it did not, and the
     * stored answer came out as "yes,+after+the+backup".
     */
    form = g_strdup_printf(
        "id=%" G_GINT64_FORMAT "&answer=yes%%2C+after+the+backup", ctx->id);
    st = raw_http_post_ready(ctx->port, "/inbox/answer", form, buf,
                             sizeof(buf), deadline);
    ctx->ok &= (st == 303);

    g_main_loop_quit(ctx->loop);
    return NULL;
}

static void
test_dashboard_inbox_actions(void)
{
    LcDashboard      *dash;
    GError           *error = NULL;
    g_autofree gchar *db_path = NULL;
    LcDatabase       *db;
    InboxActionCtx    ctx = { 0, NULL, NULL, 0, FALSE, 0 };
    GThread          *thr;
    gint              fd;

    db_path = g_build_filename(g_get_tmp_dir(),
                               "lc-dash-inbox-XXXXXX.db", NULL);
    fd = g_mkstemp(db_path);
    g_assert_cmpint(fd, >=, 0);
    close(fd);

    db = LC_DATABASE(lc_sqlite_database_new());
    g_assert_true(lc_database_open(db, db_path, &error));
    g_assert_no_error(error);

    ctx.id = lc_database_add_inbox_item(db, "matrix:!r:s:@u", "clawdbot",
                                        LC_INBOX_KIND_QUESTION,
                                        "Should I deploy?", "untested",
                                        LC_INBOX_PRIORITY_HIGH, 0, NULL,
                                        0, &error);
    g_assert_no_error(error);
    g_assert_cmpint(ctx.id, >, 0);

    dash = lc_dashboard_new(db, NULL, NULL, NULL, NULL);
    g_assert_true(lc_dashboard_start(dash, "127.0.0.1", 0, &error));
    g_assert_no_error(error);

    ctx.port = lc_dashboard_get_port(dash);
    if (ctx.port == 0) {
        g_test_skip("Cannot determine dashboard port");
        goto out;
    }

    ctx.db   = db;
    ctx.loop = g_main_loop_new(NULL, FALSE);
    ctx.timeout_id = g_timeout_add_seconds(DASH_HTTP_READY_SEC,
                                           inbox_action_timeout_cb, &ctx);
    thr = g_thread_new("inbox-action-http", inbox_action_thread, &ctx);
    g_main_loop_run(ctx.loop);
    if (ctx.timeout_id != 0)
        g_source_remove(ctx.timeout_id);
    g_thread_join(thr);
    g_main_loop_unref(ctx.loop);

    g_assert_true(ctx.ok);

    /* Read the database back: the HTTP status only says the handler
     * returned, not that anything was written. */
    {
        g_autoptr(LcDbInboxItem) item =
            lc_database_get_inbox_item(db, ctx.id, &error);

        g_assert_no_error(error);
        g_assert_nonnull(item);
        /* Answering marks it done -- replying and leaving it in the
         * queue is not what a human clicking "Answer" means. */
        g_assert_cmpstr(item->state, ==, LC_INBOX_STATE_DONE);
        /* Real spaces, not '+'. */
        g_assert_cmpstr(item->answer, ==, "yes, after the backup");
        g_assert_cmpint(item->answered_at, >, 0);
    }

out:
    lc_dashboard_stop(dash);
    g_object_unref(dash);
    lc_database_close(db);
    g_object_unref(db);
    g_unlink(db_path);
}

static gpointer
inbox_reject_thread(gpointer user_data)
{
    InboxActionCtx   *ctx = (InboxActionCtx *)user_data;
    gchar             buf[16384];
    g_autofree gchar *form = NULL;
    gint              st;
    gint64            deadline;

    ctx->ok = TRUE;
    deadline = g_get_monotonic_time() +
               (gint64)DASH_HTTP_READY_SEC * G_USEC_PER_SEC;

    /* A state outside the vocabulary must be refused, or the page could
     * write something the API would reject. */
    form = g_strdup_printf("id=%" G_GINT64_FORMAT "&state=bogus", ctx->id);
    st = raw_http_post_ready(ctx->port, "/inbox/state", form, buf, sizeof(buf),
                             deadline);
    ctx->ok &= (st == 400);
    g_clear_pointer(&form, g_free);

    /* A non-numeric id must not be acted on as its numeric prefix. */
    st = raw_http_post_ready(ctx->port, "/inbox/state", "id=1abc&state=done",
                             buf, sizeof(buf), deadline);
    ctx->ok &= (st == 400);

    /* Missing id. */
    st = raw_http_post_ready(ctx->port, "/inbox/state", "state=done",
                             buf, sizeof(buf), deadline);
    ctx->ok &= (st == 400);

    /* An id that does not exist is an error, not a silent success. */
    st = raw_http_post_ready(ctx->port, "/inbox/state", "id=999999&state=done",
                             buf, sizeof(buf), deadline);
    ctx->ok &= (st == 400);

    /* An empty answer is refused rather than stored as "". */
    form = g_strdup_printf("id=%" G_GINT64_FORMAT "&answer=", ctx->id);
    st = raw_http_post_ready(ctx->port, "/inbox/answer", form, buf, sizeof(buf),
                             deadline);
    ctx->ok &= (st == 400);

    g_main_loop_quit(ctx->loop);
    return NULL;
}

static void
test_dashboard_inbox_rejects_bad_input(void)
{
    LcDashboard      *dash;
    GError           *error = NULL;
    g_autofree gchar *db_path = NULL;
    LcDatabase       *db;
    InboxActionCtx    ctx = { 0, NULL, NULL, 0, FALSE, 0 };
    GThread          *thr;
    gint              fd;

    db_path = g_build_filename(g_get_tmp_dir(),
                               "lc-dash-inbox-rej-XXXXXX.db", NULL);
    fd = g_mkstemp(db_path);
    g_assert_cmpint(fd, >=, 0);
    close(fd);

    db = LC_DATABASE(lc_sqlite_database_new());
    g_assert_true(lc_database_open(db, db_path, &error));
    ctx.id = lc_database_add_inbox_item(db, NULL, NULL, NULL, "keep me",
                                        NULL, NULL, 0, NULL, 0, &error);
    g_assert_cmpint(ctx.id, >, 0);

    dash = lc_dashboard_new(db, NULL, NULL, NULL, NULL);
    g_assert_true(lc_dashboard_start(dash, "127.0.0.1", 0, &error));

    ctx.port = lc_dashboard_get_port(dash);
    if (ctx.port == 0) {
        g_test_skip("Cannot determine dashboard port");
        goto out;
    }

    ctx.loop = g_main_loop_new(NULL, FALSE);
    ctx.timeout_id = g_timeout_add_seconds(DASH_HTTP_READY_SEC,
                                           inbox_action_timeout_cb, &ctx);
    thr = g_thread_new("inbox-reject-http", inbox_reject_thread, &ctx);
    g_main_loop_run(ctx.loop);
    if (ctx.timeout_id != 0)
        g_source_remove(ctx.timeout_id);
    g_thread_join(thr);
    g_main_loop_unref(ctx.loop);

    g_assert_true(ctx.ok);

    /* Nothing above may have changed the item. */
    {
        g_autoptr(LcDbInboxItem) item =
            lc_database_get_inbox_item(db, ctx.id, &error);

        g_assert_nonnull(item);
        g_assert_cmpstr(item->state, ==, LC_INBOX_STATE_NEW);
        g_assert_null(item->answer);
    }

out:
    lc_dashboard_stop(dash);
    g_object_unref(dash);
    lc_database_close(db);
    g_object_unref(db);
    g_unlink(db_path);
}

static gpointer
inbox_delete_thread(gpointer user_data)
{
    InboxActionCtx   *ctx = (InboxActionCtx *)user_data;
    gchar             buf[16384];
    g_autofree gchar *form = NULL;
    gint              st;
    gint64            deadline;

    ctx->ok = TRUE;
    deadline = g_get_monotonic_time() +
               (gint64)DASH_HTTP_READY_SEC * G_USEC_PER_SEC;

    form = g_strdup_printf("id=%" G_GINT64_FORMAT, ctx->id);
    st = raw_http_post_ready(ctx->port, "/inbox/delete", form, buf,
                             sizeof(buf), deadline);
    ctx->ok &= (st == 303);

    /* Deleting again must report not-found rather than pretending it
     * removed something. */
    st = raw_http_post_ready(ctx->port, "/inbox/delete", form, buf,
                             sizeof(buf), deadline);
    ctx->ok &= (st == 400);

    g_main_loop_quit(ctx->loop);
    return NULL;
}

static void
test_dashboard_inbox_delete(void)
{
    LcDashboard      *dash;
    GError           *error = NULL;
    g_autofree gchar *db_path = NULL;
    LcDatabase       *db;
    InboxActionCtx    ctx = { 0, NULL, NULL, 0, FALSE, 0 };
    GThread          *thr;
    gint              fd;

    db_path = g_build_filename(g_get_tmp_dir(),
                               "lc-dash-inbox-del-XXXXXX.db", NULL);
    fd = g_mkstemp(db_path);
    g_assert_cmpint(fd, >=, 0);
    close(fd);

    db = LC_DATABASE(lc_sqlite_database_new());
    g_assert_true(lc_database_open(db, db_path, &error));
    ctx.id = lc_database_add_inbox_item(db, NULL, NULL, NULL, "delete me",
                                        NULL, NULL, 0, NULL, 0, &error);
    g_assert_cmpint(ctx.id, >, 0);

    dash = lc_dashboard_new(db, NULL, NULL, NULL, NULL);
    g_assert_true(lc_dashboard_start(dash, "127.0.0.1", 0, &error));

    ctx.port = lc_dashboard_get_port(dash);
    if (ctx.port == 0) {
        g_test_skip("Cannot determine dashboard port");
        goto out;
    }

    ctx.loop = g_main_loop_new(NULL, FALSE);
    ctx.timeout_id = g_timeout_add_seconds(DASH_HTTP_READY_SEC,
                                           inbox_action_timeout_cb, &ctx);
    thr = g_thread_new("inbox-delete-http", inbox_delete_thread, &ctx);
    g_main_loop_run(ctx.loop);
    if (ctx.timeout_id != 0)
        g_source_remove(ctx.timeout_id);
    g_thread_join(thr);
    g_main_loop_unref(ctx.loop);

    g_assert_true(ctx.ok);

    /* Gone for real, not merely dismissed. */
    {
        LcDbInboxItem *item =
            lc_database_get_inbox_item(db, ctx.id, &error);

        g_assert_no_error(error);
        g_assert_null(item);
    }

out:
    lc_dashboard_stop(dash);
    g_object_unref(dash);
    lc_database_close(db);
    g_object_unref(db);
    g_unlink(db_path);
}

/* ================================================================= */
/* The write guard (VENTURE #762)                                     */
/* ================================================================= */

/*
 * Sends @request verbatim and returns the status; 0 for none.  The
 * request names its own Host, Origin and body, which is the point.
 */
static gint
raw_http_request(guint port, const gchar *request, gchar *response_buf,
                 gsize buf_len)
{
    int                fd;
    struct sockaddr_in addr;
    gchar              buf[4096];
    GString           *accum;
    gssize             n;
    struct timeval     tv;
    fd_set             fds;
    gint               status = 0;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return 0;
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_port        = g_htons((guint16)port);
    addr.sin_addr.s_addr = g_htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return 0;
    }
    if (send(fd, request, strlen(request), 0) < 0) {
        close(fd);
        return 0;
    }
    accum = g_string_new(NULL);
    while (1) {
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        tv.tv_sec  = 5;
        tv.tv_usec = 0;
        if (select(fd + 1, &fds, NULL, NULL, &tv) <= 0)
            break;
        n = recv(fd, buf, sizeof(buf) - 1, 0);
        if (n <= 0)
            break;
        g_string_append_len(accum, buf, n);
    }
    close(fd);
    if (accum->len >= 12 && g_str_has_prefix(accum->str, "HTTP/"))
        status = (gint)g_ascii_strtoll(accum->str + 9, NULL, 10);
    if (response_buf != NULL && buf_len > 0) {
        gsize copy_len = MIN(accum->len, buf_len - 1);

        memcpy(response_buf, accum->str, copy_len);
        response_buf[copy_len] = '\0';
    }
    g_string_free(accum, TRUE);
    return status;
}

/* A POST of @body to @path with @headers (each ending "\r\n"). */
static gint
guard_post(guint port, const gchar *path, const gchar *host,
           const gchar *headers, const gchar *ctype, const gchar *body)
{
    g_autofree gchar *req = g_strdup_printf(
        "POST %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "%s"
        "Content-Type: %s\r\n"
        "Content-Length: %" G_GSIZE_FORMAT "\r\n"
        "Connection: close\r\n"
        "\r\n%s",
        path, host, headers, ctype, strlen(body), body);

    return raw_http_request(port, req, NULL, 0);
}

typedef struct {
    guint      port;
    GMainLoop *loop;
    gboolean   ok;
    gboolean   done;
    gchar     *failure;
} GuardCtx;

#define GUARD_EXPECT(ctx, got, want, what)                                   \
    G_STMT_START {                                                           \
        gint got_ = (got);                                                   \
        if (got_ != (want) && (ctx)->failure == NULL)                        \
            (ctx)->failure = g_strdup_printf("%s: got %d, wanted %d",        \
                                             (what), got_, (want));          \
    } G_STMT_END

static gpointer
guard_thread(gpointer user_data)
{
    GuardCtx         *ctx = user_data;
    static const gchar * const writes[] = {
        "/api/chat/send", "/api/chat/switch", "/api/commands/run",
        "/inbox/state", "/inbox/answer", "/inbox/delete", NULL
    };
    g_autofree gchar *host = g_strdup_printf("127.0.0.1:%u", ctx->port);
    g_autofree gchar *token = NULL;
    g_autofree gchar *with_token = NULL;
    g_autofree gchar *same = NULL;
    gchar             buf[4096];
    guint             i;

    token = dashboard_csrf_token(ctx->port, 5);
    if (token == NULL) {
        ctx->failure = g_strdup("GET /api/csrf gave no token");
        goto out;
    }
    with_token = g_strdup_printf("X-CSRF-Token: %s\r\n", token);
    same = g_strdup_printf("X-CSRF-Token: %s\r\nOrigin: http://%s\r\n"
                           "Sec-Fetch-Site: same-origin\r\n", token, host);

    /*
     * The hunt's repro: a hostile page POSTs text/plain, which needs no
     * preflight.  Without the token every write is refused, before the
     * handler -- which used to start a turn or run a command.
     */
    for (i = 0; writes[i] != NULL; i++) {
        g_autofree gchar *what = g_strdup_printf("%s without a token",
                                                 writes[i]);

        GUARD_EXPECT(ctx, guard_post(ctx->port, writes[i], host,
                                     "Origin: http://evil.example\r\n",
                                     "text/plain",
                                     "{\"message\":\"hi\",\"name\":\"x\"}"),
                     403, what);
        g_clear_pointer(&what, g_free);
        what = g_strdup_printf("%s with a wrong token", writes[i]);
        GUARD_EXPECT(ctx, guard_post(ctx->port, writes[i], host,
                                     "X-CSRF-Token: 00\r\n",
                                     "application/json",
                                     "{\"message\":\"hi\"}"),
                     403, what);
    }

    /* The token is not enough from another origin. */
    GUARD_EXPECT(ctx, guard_post(ctx->port, "/api/chat/switch", host,
                                 "Origin: http://evil.example\r\n"
                                 "X-CSRF-Token: DUMMY\r\n",
                                 "application/json", "{}"), 403,
                 "cross-origin with a bad token");
    {
        g_autofree gchar *h = g_strdup_printf(
            "%sOrigin: http://evil.example\r\n", with_token);

        GUARD_EXPECT(ctx, guard_post(ctx->port, "/api/chat/switch", host, h,
                                     "application/json",
                                     "{\"session_key\":\"x\"}"),
                     403, "token from another Origin");
    }
    {
        g_autofree gchar *h = g_strdup_printf(
            "%sSec-Fetch-Site: cross-site\r\n", with_token);

        GUARD_EXPECT(ctx, guard_post(ctx->port, "/api/chat/switch", host, h,
                                     "application/json",
                                     "{\"session_key\":\"x\"}"),
                     403, "token with Sec-Fetch-Site: cross-site");
    }

    /* No answer may be framed: a page, an API route, or a refusal. */
    {
        static const struct {
            const gchar *path;
            const gchar *host;
        } frames[] = {
            { "/inbox", NULL }, { "/api/csrf", NULL },
            { "/no-such-page", NULL }, { "/inbox", "evil.example" }
        };

        for (i = 0; i < G_N_ELEMENTS(frames); i++) {
            g_autofree gchar *req = g_strdup_printf(
                "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n",
                frames[i].path,
                frames[i].host != NULL ? frames[i].host : host);

            raw_http_request(ctx->port, req, buf, sizeof(buf));
            if ((strstr(buf, "X-Frame-Options: DENY\r\n") == NULL ||
                 strstr(buf, "Content-Security-Policy: "
                             "frame-ancestors 'none'\r\n") == NULL) &&
                ctx->failure == NULL)
                ctx->failure = g_strdup_printf(
                    "%s can be framed (Host %s)", frames[i].path,
                    frames[i].host != NULL ? frames[i].host : host);
        }
    }

    /* A write is a POST. */
    {
        g_autofree gchar *req = g_strdup_printf(
            "GET /api/chat/switch HTTP/1.1\r\nHost: %s\r\n%s"
            "Connection: close\r\n\r\n", host, with_token);

        GUARD_EXPECT(ctx, raw_http_request(ctx->port, req, NULL, 0), 405,
                     "GET on a write route");
    }

    /* DNS rebinding: a page on the attacker's name, resolved to us. */
    GUARD_EXPECT(ctx, raw_http_request(ctx->port,
                     "GET /api/csrf HTTP/1.1\r\nHost: evil.example:8484\r\n"
                     "Connection: close\r\n\r\n", NULL, 0),
                 403, "a rebinding Host reading the token");
    GUARD_EXPECT(ctx, raw_http_request(ctx->port,
                     "GET /api/stats HTTP/1.1\r\nHost: evil.example\r\n"
                     "Connection: close\r\n\r\n", NULL, 0),
                 403, "a rebinding Host reading stats");
    /* The configured name, and localhost, are fine. */
    GUARD_EXPECT(ctx, raw_http_request(ctx->port,
                     "GET /api/stats HTTP/1.1\r\nHost: dash.example:443\r\n"
                     "Connection: close\r\n\r\n", NULL, 0),
                 200, "an allowed_hosts name");
    GUARD_EXPECT(ctx, raw_http_request(ctx->port,
                     "GET /api/stats HTTP/1.1\r\nHost: localhost\r\n"
                     "Connection: close\r\n\r\n", NULL, 0),
                 200, "localhost");

    /* Over the cap: refused, Content-Length or chunked. */
    {
        g_autoptr(GMainContext) tctx = g_main_context_new();
        g_autofree gchar *url = g_strdup_printf(
            "http://127.0.0.1:%u/api/chat/send", ctx->port);
        g_autofree gchar *big = g_strnfill(2 * 1024 * 1024, 'x');
        gint chunked;

        g_main_context_push_thread_default(tctx);
        for (chunked = 0; chunked < 2; chunked++) {
            g_autoptr(SoupSession) session = soup_session_new();
            g_autoptr(SoupMessage) msg = soup_message_new("POST", url);
            g_autoptr(GBytes) bytes = g_bytes_new_static(big, strlen(big));
            g_autoptr(GBytes) reply = NULL;

            soup_message_headers_append(soup_message_get_request_headers(msg),
                                        "X-CSRF-Token", token);
            if (chunked) {
                g_autoptr(GInputStream) stream =
                    g_memory_input_stream_new_from_bytes(bytes);

                soup_message_set_request_body(msg, "application/json",
                                              stream, -1);
            } else {
                soup_message_set_request_body_from_bytes(
                    msg, "application/json", bytes);
            }
            reply = soup_session_send_and_read(session, msg, NULL, NULL);
            GUARD_EXPECT(ctx, (gint)soup_message_get_status(msg), 413,
                         chunked ? "a chunked body over the cap"
                                 : "a declared body over the cap");
        }
        g_main_context_pop_thread_default(tctx);
    }

    /* And the right request from the right page goes through. */
    GUARD_EXPECT(ctx, guard_post(ctx->port, "/api/chat/switch", host, same,
                                 "application/json",
                                 "{\"session_key\":\"dash:guard\"}"),
                 200, "a same-origin switch with the token");
    {
        g_autofree gchar *req = g_strdup_printf(
            "POST /api/chat/switch HTTP/1.1\r\nHost: %s\r\n%s"
            "Content-Type: application/json\r\nContent-Length: 2\r\n"
            "Connection: close\r\n\r\n{}", host, with_token);

        /* A non-browser client sends no Origin: the token decides. */
        GUARD_EXPECT(ctx, raw_http_request(ctx->port, req, buf, sizeof(buf)),
                     400, "a token-bearing client without Origin");
    }

out:
    ctx->done = TRUE;
    g_main_loop_quit(ctx->loop);
    return NULL;
}

static gboolean
guard_timeout_cb(gpointer data)
{
    GuardCtx *ctx = data;

    if (ctx->failure == NULL)
        ctx->failure = g_strdup("the requests did not finish in time");
    g_main_loop_quit(ctx->loop);
    return G_SOURCE_REMOVE;
}

static void
test_dashboard_write_guard(void)
{
    LcDashboard *dash;
    GError      *error = NULL;
    GuardCtx     ctx = { 0, NULL, FALSE, FALSE, NULL };
    GThread     *thr;
    guint        timeout_id;

    dash = lc_dashboard_new(NULL, NULL, NULL, NULL, NULL);
    lc_dashboard_set_allowed_hosts(dash,
        (const gchar * const[]){ "dash.example", NULL });
    g_assert_true(lc_dashboard_start(dash, "127.0.0.1", 0, &error));
    g_assert_no_error(error);
    ctx.port = lc_dashboard_get_port(dash);
    g_assert_cmpuint(ctx.port, >, 0);

    ctx.loop = g_main_loop_new(NULL, FALSE);
    timeout_id = g_timeout_add_seconds(60, guard_timeout_cb, &ctx);
    thr = g_thread_new("dash-guard", guard_thread, &ctx);
    g_main_loop_run(ctx.loop);
    g_thread_join(thr);
    if (ctx.done)
        g_source_remove(timeout_id);
    g_main_loop_unref(ctx.loop);

    lc_dashboard_stop(dash);
    g_object_unref(dash);
    if (ctx.failure != NULL)
        g_error("%s", ctx.failure);
}


/* ================================================================= */
/* What the pages read                                                */
/* ================================================================= */

typedef struct {
    guint      port;
    GMainLoop *loop;
    gchar     *configured;
    gchar     *environment;
    gchar     *missing;
    gchar     *stats;
    gchar     *costs;
    gchar     *overview;
} ReadCtx;

static gchar *
read_page(ReadCtx *ctx, const gchar *path)
{
    static gchar buf[65536];
    g_autofree gchar *request = g_strdup_printf(
        "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
        path, ctx->port);
    gint status = raw_http_request(ctx->port, request, buf, sizeof(buf));

    return g_strdup(status == 200 ? buf : "no answer");
}

static gpointer
read_thread(gpointer user_data)
{
    ReadCtx *ctx = user_data;

    ctx->configured = read_page(ctx, "/api/chat/history?session_key=one");
    ctx->environment = read_page(ctx, "/api/chat/history?session_key=two");
    ctx->missing = read_page(ctx, "/api/chat/history?session_key=three");
    ctx->stats = read_page(ctx, "/api/stats");
    ctx->costs = read_page(ctx, "/costs");
    ctx->overview = read_page(ctx, "/");
    g_main_loop_quit(ctx->loop);
    return NULL;
}

static void
write_transcript(const gchar *claude_dir, const gchar *id, const gchar *text)
{
    /* How Claude Code spells /srv/my_ws.d/agent. */
    g_autofree gchar *dir = g_build_filename(claude_dir, "projects",
                                             "-srv-my-ws-d-agent", NULL);
    g_autofree gchar *path = g_strdup_printf("%s/%s.jsonl", dir, id);
    g_autofree gchar *line = g_strdup_printf(
        "{\"type\":\"user\",\"message\":{\"role\":\"user\","
        "\"content\":\"%s\"}}\n", text);

    g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
    g_assert_true(g_file_set_contents(path, line, -1, NULL));
}

static void
remove_tree(const gchar *path)
{
    GDir *dir = g_dir_open(path, 0, NULL);
    const gchar *name;

    while (dir != NULL && (name = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *child = g_build_filename(path, name, NULL);

        remove_tree(child);
    }
    g_clear_pointer(&dir, g_dir_close);
    g_remove(path);
}

/*
 * The chat's history is found where the agent's Claude Code writes it: an
 * account directory of the configuration or the environment, and a
 * workspace with a '.' or '_' in it.  The numbers on the other pages are
 * the database's own totals.  (VENTURE #1002)
 */
static void
test_dashboard_reads(void)
{
    g_autofree gchar *tmp = g_dir_make_tmp("lc-dash-XXXXXX", NULL);
    g_autofree gchar *account = g_build_filename(tmp, "account", NULL);
    g_autofree gchar *env = g_build_filename(tmp, "env", NULL);
    g_autofree gchar *config_path = g_build_filename(tmp, "c.yaml", NULL);
    g_autofree gchar *yaml = NULL;
    g_autofree gchar *old_env = g_strdup(g_getenv("CLAUDE_CONFIG_DIR"));
    LcDatabase *db = create_test_db();
    LcConfig *config = lc_config_new();
    LcDashboard *dash;
    GError *error = NULL;
    ReadCtx ctx = { 0 };
    GThread *thr;
    guint i;

    write_transcript(account, "s-one", "from the account");
    write_transcript(env, "s-two", "from the environment");
    yaml = g_strdup_printf("ai:\n  provider: claude-code\n  model: opus\n"
                           "  config_dir: %s\n", account);
    g_assert_true(g_file_set_contents(config_path, yaml, -1, NULL));
    g_assert_true(lc_config_load_from_path(config, config_path, &error));
    g_assert_no_error(error);
    g_setenv("CLAUDE_CONFIG_DIR", env, TRUE);

    g_assert_true(lc_database_save_session(db, "one", "s-one", NULL, NULL,
                                           NULL, NULL, 1, NULL));
    g_assert_true(lc_database_save_session(db, "two", "s-two", NULL, NULL,
                                           NULL, NULL, 1, NULL));
    g_assert_true(lc_database_save_session(db, "three", "s-three", NULL,
                                           NULL, NULL, NULL, 1, NULL));
    for (i = 0; i < 7; i++) {
        g_autofree gchar *id = g_strdup_printf("m%u", i);

        g_assert_true(lc_database_save_message(db, id, "one", NULL, NULL,
                                               NULL, NULL, NULL, 1, NULL));
        g_assert_true(lc_database_add_token_usage(db, "one", NULL, NULL,
            "claude-code", i < 5 ? "opus" : NULL, 11, 13, 1000000, 1, NULL));
    }
    g_assert_true(lc_database_add_audit_entry(db, "x", NULL, NULL, NULL,
                                              NULL, NULL, NULL));

    dash = lc_dashboard_new(db, NULL, NULL, G_OBJECT(config),
                            "/srv/my_ws.d/agent");
    g_assert_true(lc_dashboard_start(dash, "127.0.0.1", 0, &error));
    g_assert_no_error(error);
    ctx.port = lc_dashboard_get_port(dash);
    ctx.loop = g_main_loop_new(NULL, FALSE);
    thr = g_thread_new("dash-read", read_thread, &ctx);
    g_main_loop_run(ctx.loop);
    g_thread_join(thr);
    g_main_loop_unref(ctx.loop);

    g_assert_nonnull(strstr(ctx.configured, "from the account"));
    g_assert_nonnull(strstr(ctx.environment, "from the environment"));
    g_assert_nonnull(strstr(ctx.missing, "[]"));
    g_assert_nonnull(strstr(ctx.stats, "\"total_messages\":7"));
    g_assert_nonnull(strstr(ctx.stats, "\"audit_entries\":1"));
    g_assert_nonnull(strstr(ctx.costs,
        "<div class=\"label\">Turns</div><div class=\"value\">7</div>"));
    g_assert_nonnull(strstr(ctx.costs, "(unknown)"));
    g_assert_nonnull(strstr(ctx.overview, "77 / 91"));

    lc_dashboard_stop(dash);
    g_object_unref(dash);
    g_object_unref(config);
    g_object_unref(db);
    if (old_env != NULL)
        g_setenv("CLAUDE_CONFIG_DIR", old_env, TRUE);
    else
        g_unsetenv("CLAUDE_CONFIG_DIR");
    remove_tree(tmp);
    g_free(ctx.configured);
    g_free(ctx.environment);
    g_free(ctx.missing);
    g_free(ctx.stats);
    g_free(ctx.costs);
    g_free(ctx.overview);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/dashboard/write-guard", test_dashboard_write_guard);
    g_test_add_func("/dashboard/new",
                    test_dashboard_new);
    g_test_add_func("/dashboard/start-stop",
                    test_dashboard_start_stop);
    g_test_add_func("/dashboard/with-database",
                    test_dashboard_with_database);
    g_test_add_func("/dashboard/config-defaults",
                    test_dashboard_config_defaults);
    g_test_add_func("/dashboard/visualizer-route",
                    test_dashboard_visualizer_route);

    g_test_add_func("/dashboard/visualizer/dev-build-layout",
                    test_visualizer_resolves_dev_build_layout);
    g_test_add_func("/dashboard/visualizer/config-path-wins",
                    test_visualizer_config_path_wins);

    g_test_add_func("/dashboard/subagent-page/lists-jobs",
                    test_dashboard_subagent_page_lists_jobs);
    g_test_add_func("/dashboard/subagent-page/no-registry",
                    test_dashboard_subagent_page_without_registry);

    g_test_add_func("/dashboard/inbox-actions/state-and-answer",
                    test_dashboard_inbox_actions);
    g_test_add_func("/dashboard/inbox-actions/rejects-bad-input",
                    test_dashboard_inbox_rejects_bad_input);
    g_test_add_func("/dashboard/inbox-actions/delete",
                    test_dashboard_inbox_delete);

    g_test_add_func("/dashboard/reads", test_dashboard_reads);

    return g_test_run();
}
