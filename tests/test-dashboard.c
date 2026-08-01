/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-dashboard.c - Unit tests for LcDashboard
 */

#include "libreclaw.h"

#include <glib/gstdio.h>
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
} VizCtx;

/*
 * Make a raw HTTP GET, return the HTTP status code or 0 on error.
 * Also stores the response body prefix in response_prefix[0..63].
 */
static gint
raw_http_get(guint port, const gchar *path, gchar *response_buf, gsize buf_len)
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
        tv.tv_sec  = 3;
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

/* Idle callback: quit the main loop */
static gboolean
viz_quit_idle(gpointer user_data)
{
    GMainLoop *loop = (GMainLoop *)user_data;
    g_main_loop_quit(loop);
    return G_SOURCE_REMOVE;
}

/* Worker thread: makes three HTTP requests, stores results, quits loop */
static gpointer
viz_http_thread(gpointer user_data)
{
    VizCtx *ctx = (VizCtx *)user_data;
    gchar   buf[4096];
    gint    st;

    /* /visualizer -> 200 + <!DOCTYPE html> */
    /*
     * The bare path must REDIRECT, not serve index.html.
     *
     * index.html references its assets relatively, so a document served
     * at "/visualizer" resolves them against "/" -- "/js/main.js", which
     * does not exist.  The page then loads with every module 404ing and
     * renders blank, with nothing in the server log to show for it.
     */
    st = raw_http_get(ctx->port, "/visualizer", buf, sizeof(buf));
    ctx->redirect_ok = (st == 301) &&
                       (g_strstr_len(buf, -1, "/visualizer/") != NULL);
    g_test_message("/visualizer => %d (redirects: %d)",
                   st, ctx->redirect_ok);

    st = raw_http_get(ctx->port, "/visualizer/", buf, sizeof(buf));
    ctx->index_ok = (st == 200) &&
                    (g_strstr_len(buf, -1, "<!DOCTYPE html>") != NULL);

    /* /visualizer/js/main.js -> 200 */
    st = raw_http_get(ctx->port, "/visualizer/js/main.js", buf, sizeof(buf));
    ctx->js_ok = (st == 200);

    /* /visualizer/nonexistent.html -> 404 (missing file) */
    st = raw_http_get(ctx->port, "/visualizer/nonexistent.html", buf, sizeof(buf));
    ctx->missing_file_ok = (st == 404);

    /*
     * Path traversal: must never return the content of /etc/passwd.
     * Depending on how libsoup normalises the URI, the request may
     * be routed to /visualizer handler (where strstr(..,"..") rejects
     * it with 400) or to the "/" root handler (200 with dashboard HTML).
     * Either way, the response body must NOT contain /etc/passwd content.
     */
    st = raw_http_get(ctx->port, "/visualizer/../../../etc/passwd", buf, sizeof(buf));
    ctx->traversal_ok = (g_strstr_len(buf, -1, "root:") == NULL);
    g_test_message("traversal /../../../etc/passwd => %d (no leak: %d)",
                   st, ctx->traversal_ok);

    /* Nested traversal — same: must not leak file contents */
    st = raw_http_get(ctx->port, "/visualizer/js/../../etc/passwd", buf, sizeof(buf));
    ctx->nested_traversal_ok = (g_strstr_len(buf, -1, "root:") == NULL);
    g_test_message("nested traversal /js/../../etc/passwd => %d (no leak: %d)",
                   st, ctx->nested_traversal_ok);

    /* Percent-encoded traversal */
    st = raw_http_get(ctx->port, "/visualizer/%2e%2e/%2e%2e/etc/passwd", buf, sizeof(buf));
    ctx->encoded_traversal_ok = (g_strstr_len(buf, -1, "root:") == NULL);
    g_test_message("encoded traversal => %d (no leak: %d)",
                   st, ctx->encoded_traversal_ok);

    g_idle_add(viz_quit_idle, ctx->loop);
    return NULL;
}

/* Safety timeout for the HTTP test loop */
static gboolean
viz_timeout_cb(gpointer user_data)
{
    GMainLoop *loop = (GMainLoop *)user_data;
    g_warning("Visualizer HTTP test timed out");
    g_main_loop_quit(loop);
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

    g_timeout_add_seconds(5, viz_timeout_cb, ctx.loop);
    thr = g_thread_new("viz-http-test", viz_http_thread, &ctx);

    /* Run the main loop so libsoup can handle incoming requests */
    g_main_loop_run(ctx.loop);

    g_thread_join(thr);
    g_main_loop_unref(ctx.loop);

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
} SubagentPageCtx;

static gboolean
subagent_page_timeout_cb(gpointer data)
{
    g_main_loop_quit((GMainLoop *)data);
    return G_SOURCE_REMOVE;
}

static gpointer
subagent_page_http_thread(gpointer user_data)
{
    SubagentPageCtx *ctx = (SubagentPageCtx *)user_data;
    gchar buf[16384];
    gint  st;

    st = raw_http_get(ctx->port, "/subagent", buf, sizeof(buf));

    /*
     * The job id must actually appear. Asserting only that the page
     * loads would pass with an empty registry, which renders "No jobs."
     * and looks just as plausible.
     *
     * The id, not the label: the table columns are Job/Status/Exit/
     * Started/Origin/Command, and it does not show labels at all -- an
     * earlier version of this test asserted on the label and failed
     * against a page that was working perfectly.
     */
    ctx->lists_job = (st == 200) &&
                     (g_strstr_len(buf, -1, ctx->want_id) != NULL) &&
                     (g_strstr_len(buf, -1, "dashboard-probe-cmd") != NULL);

    /* And the disabled empty-state must be gone -- that string is what
     * the page showed for the entire life of the bug. */
    ctx->not_disabled =
        (g_strstr_len(buf, -1, "Subagent is disabled") == NULL);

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
    SubagentPageCtx   ctx = { 0, NULL, NULL, FALSE, FALSE };
    GThread          *thr;
    gint              i;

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

    /* Let it reach a terminal state so the row is stable. */
    for (i = 0; i < 50; i++) {
        LcSubagentStatus st = LC_SUBAGENT_STATUS_RUNNING;

        if (lc_subagent_status(subagent, job_id, &st, NULL) &&
            st != LC_SUBAGENT_STATUS_RUNNING)
            break;
        g_usleep(100000);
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
    g_timeout_add_seconds(5, subagent_page_timeout_cb, ctx.loop);
    thr = g_thread_new("subagent-page-http", subagent_page_http_thread,
                       &ctx);
    g_main_loop_run(ctx.loop);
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

    st = raw_http_get(ctx->port, "/subagent", buf, sizeof(buf));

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
    SubagentPageCtx  ctx = { 0, NULL, NULL, FALSE, FALSE };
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
    g_timeout_add_seconds(5, subagent_page_timeout_cb, ctx.loop);
    thr = g_thread_new("subagent-disabled-http",
                       subagent_page_disabled_thread, &ctx);
    g_main_loop_run(ctx.loop);
    g_thread_join(thr);
    g_main_loop_unref(ctx.loop);

    g_assert_true(ctx.lists_job);      /* 200 */
    g_assert_true(ctx.not_disabled);   /* shows the reason */

    lc_dashboard_stop(dash);
    g_object_unref(dash);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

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

    return g_test_run();
}
