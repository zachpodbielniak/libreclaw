/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-api-body-cap.c - A request body past its endpoint's cap is
 * answered 413 and never parsed (VENTURE #704)
 *
 * Every endpoint parses its JSON body on the daemon's main loop, and
 * libsoup accumulated a body of any size before the handler ran; only
 * /api/v1/rooms checked a size, after the fact.  Now a body declared
 * past its cap (Content-Length) is answered from the early handler, and
 * one that declares no length (chunked) stops being kept once it passes
 * the cap and is answered 413 too.  A body under the cap still reaches
 * its handler.
 */

#include "libreclaw.h"

#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <string.h>

static const gchar CREDS[] =
    "keys:\n"
    "  - name: sender\n"
    "    key: sendersecret\n"
    "    scopes: [read, send]\n";

typedef struct {
    GMainContext *mctx;
    LcApiServer  *srv;
    guint         port;
} Fixture;

static Fixture *
fixture_setup(void)
{
    Fixture *f = g_new0(Fixture, 1);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("lc-bodycap-XXXXXX", NULL);
    g_autofree gchar *cred_path = g_build_filename(dir, "creds.yaml", NULL);

    f->mctx = g_main_context_new();
    g_main_context_push_thread_default(f->mctx);

    f->srv = lc_api_server_new(NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    g_assert_true(g_file_set_contents(cred_path, CREDS, -1, &error));
    g_assert_true(lc_api_server_load_credentials(f->srv, cred_path, &error));
    g_assert_no_error(error);
    g_unlink(cred_path);
    g_rmdir(dir);

    g_assert_true(lc_api_server_start(f->srv, "127.0.0.1", 0, &error));
    g_assert_no_error(error);
    f->port = lc_api_server_get_port(f->srv);
    return f;
}

static void
fixture_teardown(Fixture *f)
{
    lc_api_server_stop(f->srv);
    while (g_main_context_pending(f->mctx))
        g_main_context_iteration(f->mctx, FALSE);
    g_clear_object(&f->srv);
    g_main_context_pop_thread_default(f->mctx);
    g_main_context_unref(f->mctx);
    g_free(f);
}

typedef struct {
    GBytes  *body;
    GError  *error;
    gboolean done;
} AsyncHttp;

static void
on_http_done(GObject *src, GAsyncResult *res, gpointer ud)
{
    AsyncHttp *a = ud;

    a->body = soup_session_send_and_read_finish(SOUP_SESSION(src), res,
                                                &a->error);
    a->done = TRUE;
}

/*
 * POSTs @len bytes of a JSON string to @path; @chunked sends it as a
 * stream of unknown length.  Returns the status, 0 when the server
 * closed the connection without one.
 */
static guint
post_body(
    Fixture     *f,
    const gchar *path,
    gsize        len,
    gboolean     chunked
){
    g_autoptr(SoupSession) session = soup_session_new();
    g_autoptr(SoupMessage) msg = NULL;
    g_autofree gchar *url = NULL;
    g_autoptr(GString) json = g_string_sized_new(len + 32);
    AsyncHttp a = { NULL, NULL, FALSE };
    gint64 deadline = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;
    GBytes *bytes;

    g_string_append(json, "{\"channel\":\"local\",\"message\":\"");
    while (json->len + 2 < len)
        g_string_append_c(json, 'x');
    g_string_append(json, "\"}");

    url = g_strdup_printf("http://127.0.0.1:%u%s", f->port, path);
    msg = soup_message_new("POST", url);
    soup_message_headers_append(soup_message_get_request_headers(msg),
                                "Authorization", "Bearer sendersecret");
    bytes = g_bytes_new(json->str, json->len);
    if (chunked) {
        g_autoptr(GInputStream) stream =
            g_memory_input_stream_new_from_bytes(bytes);

        soup_message_set_request_body(msg, "application/json", stream, -1);
    } else {
        soup_message_set_request_body_from_bytes(msg, "application/json",
                                                 bytes);
    }
    g_bytes_unref(bytes);

    soup_session_send_and_read_async(session, msg, G_PRIORITY_DEFAULT, NULL,
                                     on_http_done, &a);
    while (!a.done && g_get_monotonic_time() < deadline)
        g_main_context_iteration(f->mctx, TRUE);
    g_assert_true(a.done);
    g_clear_pointer(&a.body, g_bytes_unref);
    /* A server may answer 413 and close while the body is still being
     * written; the status is what was answered, if anything. */
    g_clear_error(&a.error);
    return soup_message_get_status(msg);
}

static void
test_content_length_over_cap(void)
{
    Fixture *f = fixture_setup();

    g_assert_cmpuint(post_body(f, "/api/v1/send", 2 * 1024 * 1024, FALSE),
                     ==, 413);
    /* /rooms has a smaller cap of its own. */
    g_assert_cmpuint(post_body(f, "/api/v1/rooms", 20 * 1024, FALSE),
                     ==, 413);
    fixture_teardown(f);
}

static void
test_chunked_over_cap(void)
{
    Fixture *f = fixture_setup();

    g_assert_cmpuint(post_body(f, "/api/v1/send", 2 * 1024 * 1024, TRUE),
                     ==, 413);
    fixture_teardown(f);
}

/* Under the cap the handler runs: whatever it answers, it is not 413. */
static void
test_under_cap_reaches_handler(void)
{
    Fixture *f = fixture_setup();
    guint    status;

    status = post_body(f, "/api/v1/send", 64 * 1024, FALSE);
    g_assert_cmpuint(status, !=, 413);
    g_assert_cmpuint(status, !=, 0);
    status = post_body(f, "/api/v1/send", 64 * 1024, TRUE);
    g_assert_cmpuint(status, !=, 413);
    g_assert_cmpuint(status, !=, 0);
    fixture_teardown(f);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/api-body-cap/content-length",
                    test_content_length_over_cap);
    g_test_add_func("/api-body-cap/chunked", test_chunked_over_cap);
    g_test_add_func("/api-body-cap/under-cap",
                    test_under_cap_reaches_handler);

    return g_test_run();
}
