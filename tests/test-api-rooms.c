/*
 * test-api-rooms.c - Creating a Matrix room through the REST API
 *                    (VENTURE #478)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Built in every configuration.  Three layers:
 *
 *   1. LcMatrixBackendRoomRequest: what a room request may hold (ids, the
 *      invitee cap, name/topic/space rules) and its defaults -- above
 *      all that a room is encrypted unless asked otherwise.
 *   2. lc_matrix_backend_create_room_async() on the libsoup channel,
 *      which cannot create rooms and says so.
 *   3. POST /api/v1/rooms on a live LcApiServer, against a fake Matrix
 *      channel that records what it is asked: the rooms.create gate
 *      (no other scope, and no default session key, gets through),
 *      validation before anything reaches the channel, error mapping,
 *      and the session keys the router gives the new room.
 *
 * The matrix-glib channel's side -- the requests on the wire against a
 * homeserver -- is in tests/matrix/test-matrix-glib-channel.c.
 */

#include "libreclaw.h"

#include <libsoup/soup.h>
#include <json-glib/json-glib.h>
#include <glib/gstdio.h>
#include <string.h>

/* ========================================================================= */
/* A fake Matrix channel                                                     */
/* ========================================================================= */

#define FAKE_ROOM "!new:example.org"

#define FAKE_TYPE_ROOM_CHANNEL (fake_room_channel_get_type())
G_DECLARE_FINAL_TYPE(FakeRoomChannel, fake_room_channel, FAKE, ROOM_CHANNEL,
                     GObject)

struct _FakeRoomChannel
{
    GObject              parent_instance;
    const gchar         *id;             /* the channel id ("matrix") */
    guint                calls;          /* create_room requests seen */
    LcMatrixBackendRoomRequest *last;           /* the last one */
    GError              *fail_with;      /* answer with this, if set */
    GStrv                warnings;       /* answer with these, if set */
};

static void fake_channel_iface_init(LcChannelInterface *iface);
static void fake_backend_iface_init(LcMatrixBackendInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(
    FakeRoomChannel, fake_room_channel, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, fake_channel_iface_init)
    G_IMPLEMENT_INTERFACE(LC_TYPE_MATRIX_BACKEND, fake_backend_iface_init))

static const gchar *
fake_get_id(LcChannel *channel)
{
    return FAKE_ROOM_CHANNEL(channel)->id;
}

static const gchar *
fake_get_display_name(LcChannel *channel)
{
    (void)channel;
    return "Fake Matrix";
}

static gboolean
fake_is_connected(LcChannel *channel)
{
    (void)channel;
    return TRUE;
}

static void
fake_channel_iface_init(LcChannelInterface *iface)
{
    iface->get_id           = fake_get_id;
    iface->get_display_name = fake_get_display_name;
    iface->is_connected     = fake_is_connected;
}

/* Answers from an idle, as a real channel answers after a round trip,
 * so the API's paused message is really paused. */
static gboolean
fake_answer(gpointer user_data)
{
    GTask *task = user_data;
    FakeRoomChannel *self = g_task_get_source_object(task);

    if (self->fail_with != NULL)
        g_task_return_error(task, g_error_copy(self->fail_with));
    else
        g_task_return_pointer(task, g_strdup(FAKE_ROOM), g_free);
    g_object_unref(task);
    return G_SOURCE_REMOVE;
}

static void
fake_create_room_async(
    LcMatrixBackend     *backend,
    LcMatrixBackendRoomRequest *request,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    FakeRoomChannel *self = FAKE_ROOM_CHANNEL(backend);
    GTask *task;

    self->calls++;
    g_clear_pointer(&self->last, lc_matrix_backend_room_request_unref);
    self->last = lc_matrix_backend_room_request_ref(request);

    task = g_task_new(self, cancellable, callback, user_data);
    {
        /* On the caller's context, which the fixture pumps. */
        GSource *idle = g_idle_source_new();

        g_source_set_callback(idle, fake_answer, task, NULL);
        g_source_attach(idle, g_main_context_get_thread_default());
        g_source_unref(idle);
    }
}

static gchar *
fake_create_room_finish(
    LcMatrixBackend  *backend,
    GAsyncResult     *result,
    GStrv            *out_warnings,
    GError          **error
){
    FakeRoomChannel *self = FAKE_ROOM_CHANNEL(backend);
    gchar *room_id;

    room_id = g_task_propagate_pointer(G_TASK(result), error);
    if (out_warnings != NULL)
        *out_warnings = room_id != NULL && self->warnings != NULL
            ? g_strdupv(self->warnings) : NULL;
    return room_id;
}

static void
fake_backend_iface_init(LcMatrixBackendInterface *iface)
{
    iface->create_room_async  = fake_create_room_async;
    iface->create_room_finish = fake_create_room_finish;
}

static void
fake_room_channel_finalize(GObject *object)
{
    FakeRoomChannel *self = FAKE_ROOM_CHANNEL(object);

    g_clear_pointer(&self->last, lc_matrix_backend_room_request_unref);
    g_clear_error(&self->fail_with);
    g_strfreev(self->warnings);
    G_OBJECT_CLASS(fake_room_channel_parent_class)->finalize(object);
}

static void
fake_room_channel_class_init(FakeRoomChannelClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = fake_room_channel_finalize;
}

static void
fake_room_channel_init(FakeRoomChannel *self)
{
    self->id = "matrix";
}

/* ========================================================================= */
/* 1. LcMatrixBackendRoomRequest                                              */
/* ========================================================================= */

static void
test_user_ids(void)
{
    static const gchar * const good[] = {
        "@alice:example.org",
        "@a:b",
        "@alice:example.org:8448",
        "@alice:1.2.3.4",
        "@alice:[::1]",
        "@alice:[2001:db8::1]:8448",
        "@_bridge.x=y/z+w-1:matrix.example-host.org",
        NULL
    };
    static const gchar * const bad[] = {
        "",
        "alice:example.org",           /* no sigil */
        "@:example.org",               /* empty localpart */
        "@alice",                      /* no server */
        "@alice:",                     /* empty server */
        "@al ice:example.org",         /* space */
        "@alice:exa mple.org",
        "@alice:example..org",         /* empty label */
        "@alice:example.org:",         /* empty port */
        "@alice:example.org:99999",    /* port out of range */
        "@alice:example.org:0",
        "@alice:example.org:8a",
        "@alice:[::1",                 /* unclosed literal */
        "@alice:[zz::1]",
        "@alice:ex_ample.org",
        "#alice:example.org",          /* an alias, not a user */
        "!room:example.org",
        "@\xc3\xa9:example.org",       /* non-ASCII localpart */
        NULL
    };
    g_autofree gchar *long_id = NULL;
    guint i;

    for (i = 0; good[i] != NULL; i++) {
        g_test_message("good: %s", good[i]);
        g_assert_true(lc_matrix_backend_user_id_is_valid(good[i]));
    }
    for (i = 0; bad[i] != NULL; i++) {
        g_test_message("bad: %s", bad[i]);
        g_assert_false(lc_matrix_backend_user_id_is_valid(bad[i]));
    }
    g_assert_false(lc_matrix_backend_user_id_is_valid(NULL));

    /* 256 bytes is one more than the spec allows; 255 is fine. */
    {
        g_autofree gchar *local = g_strnfill(243, 'a');

        long_id = g_strdup_printf("@%s:example.org", local);
        g_assert_cmpuint(strlen(long_id), ==, 256);
        g_assert_false(lc_matrix_backend_user_id_is_valid(long_id));
        g_free(long_id);
        local[242] = '\0';
        long_id = g_strdup_printf("@%s:example.org", local);
        g_assert_cmpuint(strlen(long_id), ==, 255);
        g_assert_true(lc_matrix_backend_user_id_is_valid(long_id));
    }

    g_assert_true(lc_matrix_backend_room_id_is_valid("!abc:example.org"));
    g_assert_true(lc_matrix_backend_room_id_is_valid("!abcdefGHIJ012"));
    g_assert_false(lc_matrix_backend_room_id_is_valid("!"));
    g_assert_false(lc_matrix_backend_room_id_is_valid("!a b:example.org"));
    g_assert_false(lc_matrix_backend_room_id_is_valid("#a:example.org"));
    g_assert_false(lc_matrix_backend_room_id_is_valid(NULL));
}

/* Between one and LC_MATRIX_ROOM_MAX_INVITEES, valid, none twice. */
static void
test_invitee_cap(void)
{
    g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(LcMatrixBackendRoomRequest) request = NULL;
    g_autoptr(GError) error = NULL;
    static const gchar * const none[] = { NULL };
    static const gchar * const twice[] = {
        "@a:example.org", "@b:example.org", "@a:example.org", NULL
    };
    static const gchar * const invalid[] = {
        "@a:example.org", "not-an-id", NULL
    };
    guint i;

    for (i = 0; i < LC_MATRIX_ROOM_MAX_INVITEES; i++)
        g_ptr_array_add(ids, g_strdup_printf("@user%u:example.org", i));
    g_ptr_array_add(ids, NULL);

    /* Exactly the cap: accepted. */
    request = lc_matrix_backend_room_request_new((const gchar * const *)ids->pdata,
                                         &error);
    g_assert_no_error(error);
    g_assert_nonnull(request);
    g_assert_cmpuint(g_strv_length((GStrv)lc_matrix_backend_room_request_get_invitees(
                         request)), ==, LC_MATRIX_ROOM_MAX_INVITEES);
    g_clear_pointer(&request, lc_matrix_backend_room_request_unref);

    /* One more: refused, naming the cap. */
    g_ptr_array_index(ids, LC_MATRIX_ROOM_MAX_INVITEES) =
        g_strdup("@one-more:example.org");
    g_ptr_array_add(ids, NULL);
    request = lc_matrix_backend_room_request_new((const gchar * const *)ids->pdata,
                                         &error);
    g_assert_null(request);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_assert_nonnull(strstr(error->message, "at most 20"));
    g_clear_error(&error);

    request = lc_matrix_backend_room_request_new(none, &error);
    g_assert_null(request);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_clear_error(&error);

    request = lc_matrix_backend_room_request_new(NULL, &error);
    g_assert_null(request);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_clear_error(&error);

    request = lc_matrix_backend_room_request_new(twice, &error);
    g_assert_null(request);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_assert_nonnull(strstr(error->message, "invitees[2]"));
    g_clear_error(&error);

    request = lc_matrix_backend_room_request_new(invalid, &error);
    g_assert_null(request);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_assert_nonnull(strstr(error->message, "invitees[1]"));
}

/* Encrypted, not direct, unnamed, in no space -- until said otherwise. */
static void
test_request_defaults(void)
{
    static const gchar * const one[] = { "@alice:example.org", NULL };
    g_autoptr(LcMatrixBackendRoomRequest) request = NULL;
    g_autoptr(GError) error = NULL;

    request = lc_matrix_backend_room_request_new(one, &error);
    g_assert_no_error(error);
    g_assert_true(lc_matrix_backend_room_request_get_encrypted(request));
    g_assert_false(lc_matrix_backend_room_request_get_direct(request));
    g_assert_null(lc_matrix_backend_room_request_get_name(request));
    g_assert_null(lc_matrix_backend_room_request_get_topic(request));
    g_assert_null(lc_matrix_backend_room_request_get_parent_space(request));

    lc_matrix_backend_room_request_set_encrypted(request, FALSE);
    g_assert_false(lc_matrix_backend_room_request_get_encrypted(request));
    lc_matrix_backend_room_request_set_direct(request, TRUE);
    g_assert_true(lc_matrix_backend_room_request_get_direct(request));
}

static void
test_request_text(void)
{
    static const gchar * const one[] = { "@alice:example.org", NULL };
    g_autoptr(LcMatrixBackendRoomRequest) request = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *long_name = g_strnfill(LC_MATRIX_ROOM_MAX_NAME_LEN + 1,
                                             'n');
    g_autofree gchar *long_topic = g_strnfill(LC_MATRIX_ROOM_MAX_TOPIC_LEN + 1,
                                              't');

    request = lc_matrix_backend_room_request_new(one, &error);
    g_assert_no_error(error);

    g_assert_true(lc_matrix_backend_room_request_set_name(request, "Grill \xf0\x9f\x94\xa5",
                                                  &error));
    g_assert_no_error(error);
    g_assert_cmpstr(lc_matrix_backend_room_request_get_name(request), ==,
                    "Grill \xf0\x9f\x94\xa5");

    /* Refused, and the earlier value kept. */
    g_assert_false(lc_matrix_backend_room_request_set_name(request, "a\nb", &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_clear_error(&error);
    g_assert_false(lc_matrix_backend_room_request_set_name(request, "", &error));
    g_clear_error(&error);
    g_assert_false(lc_matrix_backend_room_request_set_name(request, long_name, &error));
    g_clear_error(&error);
    g_assert_false(lc_matrix_backend_room_request_set_name(request, "bad \xff", &error));
    g_clear_error(&error);
    {
        /* Text that shows as something else: bidi overrides and
         * isolates, zero-width characters. */
        static const gchar * const deceptive[] = {
            "Ops\xe2\x80\xae" "gnp.exe",    /* U+202E RLO */
            "Ops\xe2\x80\xaa",              /* U+202A LRE */
            "a\xe2\x81\xa6" "b",            /* U+2066 LRI */
            "a\xe2\x81\xa9" "b",            /* U+2069 PDI */
            "a\xe2\x80\x8b" "b",            /* U+200B ZWSP */
            "a\xe2\x80\x8f" "b",            /* U+200F RLM */
            "\xef\xbb\xbf" "a",             /* U+FEFF BOM */
            NULL
        };
        guint d;

        for (d = 0; deceptive[d] != NULL; d++) {
            g_assert_false(lc_matrix_backend_room_request_set_name(
                               request, deceptive[d], &error));
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
            g_clear_error(&error);
            g_assert_false(lc_matrix_backend_room_request_set_topic(
                               request, deceptive[d], &error));
            g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
            g_clear_error(&error);
        }
        /* Their neighbours are fine (U+2010 hyphen, U+2070 superscript). */
        g_assert_true(lc_matrix_backend_room_request_set_topic(
                          request, "a\xe2\x80\x90" "b\xe2\x81\xb0", &error));
        g_assert_no_error(error);
    }
    g_assert_cmpstr(lc_matrix_backend_room_request_get_name(request), ==,
                    "Grill \xf0\x9f\x94\xa5");

    /* A topic may have lines; not escapes or overlong text. */
    g_assert_true(lc_matrix_backend_room_request_set_topic(request, "one\n\ttwo",
                                                   &error));
    g_assert_no_error(error);
    g_assert_false(lc_matrix_backend_room_request_set_topic(request, "\x1b[31m",
                                                    &error));
    g_clear_error(&error);
    g_assert_false(lc_matrix_backend_room_request_set_topic(request, long_topic,
                                                    &error));
    g_clear_error(&error);
    g_assert_cmpstr(lc_matrix_backend_room_request_get_topic(request), ==,
                    "one\n\ttwo");

    g_assert_true(lc_matrix_backend_room_request_set_parent_space(
                      request, "!space:example.org", &error));
    g_assert_no_error(error);
    g_assert_false(lc_matrix_backend_room_request_set_parent_space(
                       request, "#space:example.org", &error));
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT);
    g_clear_error(&error);
    g_assert_cmpstr(lc_matrix_backend_room_request_get_parent_space(request), ==,
                    "!space:example.org");

    /* NULL clears. */
    g_assert_true(lc_matrix_backend_room_request_set_name(request, NULL, &error));
    g_assert_null(lc_matrix_backend_room_request_get_name(request));
}

/* ========================================================================= */
/* 2. The libsoup channel                                                    */
/* ========================================================================= */

static void
on_async_result(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GAsyncResult **out = user_data;

    (void)source;
    *out = g_object_ref(result);
}

static void
test_libsoup_unsupported(void)
{
    static const gchar yaml[] =
        "agent:\n"
        "  name: rooms-test\n"
        "ai:\n"
        "  model: sonnet\n"
        "channels:\n"
        "  matrix:\n"
        "    enabled: true\n"
        "    homeserver: https://matrix.example.org\n"
        "    user_id: \"@bot:example.org\"\n"
        "    access_token: secret\n";
    static const gchar * const one[] = { "@alice:example.org", NULL };
    g_autoptr(LcConfig) config = lc_config_new();
    g_autoptr(LcChannel) channel = NULL;
    g_autoptr(LcMatrixBackendRoomRequest) request = NULL;
    g_autoptr(GAsyncResult) result = NULL;
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) warnings = NULL;
    g_autofree gchar *dir = g_dir_make_tmp("lc-rooms-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "c.yaml", NULL);
    gchar *room_id;

    g_assert_true(g_file_set_contents(path, yaml, -1, &error));
    g_assert_true(lc_config_load_from_path(config, path, &error));
    g_assert_no_error(error);
    channel = lc_matrix_backend_create(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(LC_IS_MATRIX_CHANNEL(channel));

    request = lc_matrix_backend_room_request_new(one, &error);
    lc_matrix_backend_create_room_async(LC_MATRIX_BACKEND(channel), request,
                                        NULL, on_async_result, &result);
    while (result == NULL)
        g_main_context_iteration(NULL, TRUE);
    room_id = lc_matrix_backend_create_room_finish(LC_MATRIX_BACKEND(channel),
                                                   result, &warnings, &error);
    g_assert_null(room_id);
    g_assert_null(warnings);
    g_assert_error(error, LC_ERROR, LC_ERROR_UNSUPPORTED);

    g_unlink(path);
    g_rmdir(dir);
}

/* ========================================================================= */
/* 3. POST /api/v1/rooms                                                     */
/* ========================================================================= */

static const gchar CREDS[] =
    "keys:\n"
    "  - name: creator\n"
    "    key: creatorsecret\n"
    "    scopes: [rooms.create]\n"
    "  - name: sender\n"
    "    key: sendersecret\n"
    "    scopes: [read, send, broadcast, inject, admin]\n"
    "  - name: star\n"
    "    key: starsecret\n"
    "    scopes: ['*']\n";

typedef struct {
    GMainContext     *mctx;
    LcApiServer      *srv;
    LcChannelManager *channels;
    FakeRoomChannel  *fake;
    guint             port;
} Fixture;

static Fixture *
fixture_setup(LcRoutingMode mode)
{
    Fixture *f = g_new0(Fixture, 1);
    g_autoptr(GError) error = NULL;
    g_autoptr(LcRouter) router = NULL;
    g_autoptr(LcChannel) local = NULL;
    g_autofree gchar *cred_path = NULL;

    f->mctx = g_main_context_new();
    g_main_context_push_thread_default(f->mctx);

    f->channels = lc_channel_manager_new();
    f->fake = g_object_new(FAKE_TYPE_ROOM_CHANNEL, NULL);
    g_assert_true(lc_channel_manager_register(f->channels,
                                              LC_CHANNEL(f->fake)));
    local = LC_CHANNEL(lc_local_channel_new());
    g_assert_true(lc_channel_manager_register(f->channels, local));

    f->srv = lc_api_server_new(NULL, NULL, f->channels, NULL, NULL, NULL,
                               NULL);
    router = lc_router_new(mode);
    lc_api_server_set_router(f->srv, router);

    cred_path = g_build_filename(g_get_tmp_dir(), "lc-api-rooms-creds.yaml",
                                 NULL);
    g_assert_true(g_file_set_contents(cred_path, CREDS, -1, &error));
    g_assert_true(lc_api_server_load_credentials(f->srv, cred_path, &error));
    g_assert_no_error(error);
    g_unlink(cred_path);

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
    g_clear_object(&f->channels);
    g_clear_object(&f->fake);
    g_main_context_pop_thread_default(f->mctx);
    g_main_context_unref(f->mctx);
    g_free(f);
}

typedef struct {
    guint       status;
    JsonParser *parser;
    JsonObject *obj;      /* the answer's object, or NULL */
} Resp;

typedef struct {
    GBytes  *body;
    GError  *error;
    gboolean done;
} AsyncHttp;

static void
on_http_done(
    GObject      *src,
    GAsyncResult *res,
    gpointer      ud
){
    AsyncHttp *a = ud;

    a->body = soup_session_send_and_read_finish(SOUP_SESSION(src), res,
                                                &a->error);
    a->done = TRUE;
}

/* POST /api/v1/rooms with @body as @bearer (NULL: no header). */
static Resp
post_rooms(
    Fixture     *f,
    const gchar *bearer,
    const gchar *body
){
    Resp out = { 0, NULL, NULL };
    g_autoptr(SoupSession) session = soup_session_new();
    g_autoptr(SoupMessage) msg = NULL;
    g_autofree gchar *url = NULL;
    AsyncHttp a = { NULL, NULL, FALSE };
    gint64 deadline = g_get_monotonic_time() + 8 * G_USEC_PER_SEC;
    gsize len = 0;
    const gchar *data;

    url = g_strdup_printf("http://127.0.0.1:%u/api/v1/rooms", f->port);
    msg = soup_message_new("POST", url);
    if (bearer != NULL) {
        g_autofree gchar *line = g_strdup_printf("Bearer %s", bearer);

        soup_message_headers_append(soup_message_get_request_headers(msg),
                                    "Authorization", line);
    }
    {
        g_autoptr(GBytes) b = g_bytes_new(body, strlen(body));

        soup_message_set_request_body_from_bytes(msg, "application/json", b);
    }

    soup_session_send_and_read_async(session, msg, G_PRIORITY_DEFAULT, NULL,
                                     on_http_done, &a);
    while (!a.done && g_get_monotonic_time() < deadline)
        g_main_context_iteration(f->mctx, TRUE);
    g_assert_true(a.done);
    g_assert_no_error(a.error);

    out.status = soup_message_get_status(msg);
    out.parser = json_parser_new();
    data = g_bytes_get_data(a.body, &len);
    if (len > 0 &&
        json_parser_load_from_data(out.parser, data, (gssize)len, NULL) &&
        JSON_NODE_HOLDS_OBJECT(json_parser_get_root(out.parser)))
        out.obj = json_node_get_object(json_parser_get_root(out.parser));
    g_bytes_unref(a.body);
    return out;
}

static void
resp_clear(Resp *r)
{
    g_clear_object(&r->parser);
    r->obj = NULL;
}

/* The answer's "error" text, or "". */
static const gchar *
resp_error(Resp *r)
{
    if (r->obj == NULL)
        return "";
    return json_object_get_string_member_with_default(r->obj, "error", "");
}

#define ONE_INVITEE "{\"invitees\":[\"@alice:example.org\"]}"

/*
 * Only rooms.create (or '*') opens the endpoint.  A key with every
 * other outward scope -- send, broadcast, inject, even admin -- is
 * refused, and so is no key; nothing reaches the channel.
 */
static void
test_rest_scope_required(void)
{
    Fixture *f = fixture_setup(LC_ROUTING_MODE_SENDER_ROOM);
    Resp r;

    r = post_rooms(f, NULL, ONE_INVITEE);
    g_assert_cmpuint(r.status, ==, 401);
    resp_clear(&r);

    r = post_rooms(f, "sendersecret", ONE_INVITEE);
    g_assert_cmpuint(r.status, ==, 403);
    g_assert_nonnull(strstr(resp_error(&r), "rooms.create"));
    resp_clear(&r);

    r = post_rooms(f, "wrongsecret", ONE_INVITEE);
    g_assert_cmpuint(r.status, ==, 401);
    resp_clear(&r);

    g_assert_cmpuint(f->fake->calls, ==, 0);

    /* The wildcard is every scope, this one included. */
    r = post_rooms(f, "starsecret", ONE_INVITEE);
    g_assert_cmpuint(r.status, ==, 200);
    resp_clear(&r);
    g_assert_cmpuint(f->fake->calls, ==, 1);

    fixture_teardown(f);
}

/*
 * A per-session key (mcp.session_provisioning) gets the default scopes
 * unless the operator names others, and those do not include
 * rooms.create: a session cannot invite anyone out of the box.
 */
static void
test_rest_session_key_default_refused(void)
{
    Fixture *f = fixture_setup(LC_ROUTING_MODE_AGENT);
    g_autoptr(LcApiKey) minted = NULL;
    Resp r;

    minted = lc_api_server_mint_session_key(f->srv, "matrix:agent", NULL, 0);
    g_assert_nonnull(minted);
    r = post_rooms(f, lc_api_key_get_key(minted), ONE_INVITEE);
    g_assert_cmpuint(r.status, ==, 403);
    resp_clear(&r);
    g_assert_cmpuint(f->fake->calls, ==, 0);

    fixture_teardown(f);
}

/* Every bad body is a 400 naming the problem, and reaches no channel. */
static void
test_rest_validation(void)
{
    static const struct {
        const gchar *body;
        const gchar *says;
    } cases[] = {
        { "[]",                                         "object" },
        { "not json",                                   "object" },
        { "{}",                                         "invitees" },
        { "{\"invitees\":\"@alice:example.org\"}",      "invitees" },
        { "{\"invitees\":[]}",                          "invitees" },
        { "{\"invitees\":[42]}",                        "invitees[0]" },
        { "{\"invitees\":[\"alice\"]}",                 "invitees[0]" },
        { "{\"invitees\":[\"@a:x.org\",\"@a:x.org\"]}", "twice" },
        { "{\"invitees\":[\"@a:x.org\"],\"encrypt\":false}",
                                                        "unknown member" },
        { "{\"invitees\":[\"@a:x.org\"],\"encrypted\":\"false\"}",
                                                        "encrypted" },
        { "{\"invitees\":[\"@a:x.org\"],\"is_direct\":1}", "is_direct" },
        { "{\"invitees\":[\"@a:x.org\"],\"name\":7}",   "name" },
        { "{\"invitees\":[\"@a:x.org\"],\"name\":\"a\\u0007b\"}", "name" },
        { "{\"invitees\":[\"@a:x.org\"],\"parent_space\":\"#s:x.org\"}",
                                                        "parent_space" },
        { "{\"invitees\":[\"@a:x.org\"],\"channel\":[]}", "channel" },
        { "{\"invitees\":[\"@a:x.org\",\"@b:x.org\"],\"is_direct\":true}",
                                                        "exactly one" },
        { "{\"invitees\":[\"@a:x.org\"],\"name\":\"a\\u202eb\"}", "name" },
        { "{\"invitees\":[\"@a:x.org\"],\"topic\":\"a\\u200bb\"}", "topic" },
    };
    Fixture *f = fixture_setup(LC_ROUTING_MODE_SENDER_ROOM);
    g_autoptr(GString) many = g_string_new("{\"invitees\":[");
    g_autoptr(GString) huge = g_string_new("{\"invitees\":[\"@a:x.org\"],"
                                           "\"topic\":\"");
    guint i;
    Resp r;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_test_message("body: %s", cases[i].body);
        r = post_rooms(f, "creatorsecret", cases[i].body);
        g_assert_cmpuint(r.status, ==, 400);
        g_assert_nonnull(strstr(resp_error(&r), cases[i].says));
        resp_clear(&r);
    }

    /* One over the cap. */
    for (i = 0; i <= LC_MATRIX_ROOM_MAX_INVITEES; i++)
        g_string_append_printf(many, "%s\"@u%u:example.org\"",
                               i > 0 ? "," : "", i);
    g_string_append(many, "]}");
    r = post_rooms(f, "creatorsecret", many->str);
    g_assert_cmpuint(r.status, ==, 400);
    g_assert_nonnull(strstr(resp_error(&r), "at most 20"));
    resp_clear(&r);

    /* A body too big to be a room request is not parsed at all. */
    for (i = 0; i < 20000; i++)
        g_string_append_c(huge, 'x');
    g_string_append(huge, "\"}");
    r = post_rooms(f, "creatorsecret", huge->str);
    g_assert_cmpuint(r.status, ==, 413);
    resp_clear(&r);

    g_assert_cmpuint(f->fake->calls, ==, 0);
    fixture_teardown(f);
}

static void
test_rest_channel(void)
{
    Fixture *f = fixture_setup(LC_ROUTING_MODE_SENDER_ROOM);
    Resp r;

    r = post_rooms(f, "creatorsecret",
                   "{\"invitees\":[\"@a:x.org\"],\"channel\":\"nope\"}");
    g_assert_cmpuint(r.status, ==, 404);
    resp_clear(&r);

    /* A channel that is not a Matrix one cannot. */
    r = post_rooms(f, "creatorsecret",
                   "{\"invitees\":[\"@a:x.org\"],\"channel\":\"local\"}");
    g_assert_cmpuint(r.status, ==, 501);
    resp_clear(&r);

    g_assert_cmpuint(f->fake->calls, ==, 0);
    fixture_teardown(f);
}

/*
 * The success path: the channel is asked for an encrypted room unless
 * the body says encrypted=false, everything else is passed as given,
 * and the answer carries the room id and the session the router gives
 * each invitee in it.
 */
static void
test_rest_create(void)
{
    Fixture *f = fixture_setup(LC_ROUTING_MODE_SENDER_ROOM);
    LcMatrixBackendRoomRequest *seen;
    JsonArray *keys;
    Resp r;

    r = post_rooms(f, "creatorsecret",
                   "{\"invitees\":[\"@alice:example.org\","
                   "\"@bob:example.org\"],\"name\":\"Grill\"}");
    g_assert_cmpuint(r.status, ==, 200);
    g_assert_cmpstr(json_object_get_string_member(r.obj, "room_id"), ==,
                    FAKE_ROOM);
    g_assert_cmpstr(json_object_get_string_member(r.obj, "channel"), ==,
                    "matrix");
    keys = json_object_get_array_member(r.obj, "session_keys");
    g_assert_cmpuint(json_array_get_length(keys), ==, 2);
    g_assert_cmpstr(json_array_get_string_element(keys, 0), ==,
                    "matrix:" FAKE_ROOM ":@alice:example.org");
    g_assert_cmpstr(json_array_get_string_element(keys, 1), ==,
                    "matrix:" FAKE_ROOM ":@bob:example.org");
    g_assert_cmpuint(json_array_get_length(json_object_get_array_member(
                         r.obj, "warnings")), ==, 0);
    /* An operator key is bound to no session. */
    g_assert_false(json_object_has_member(r.obj, "caller_session_key"));
    resp_clear(&r);

    g_assert_cmpuint(f->fake->calls, ==, 1);
    seen = f->fake->last;
    g_assert_true(lc_matrix_backend_room_request_get_encrypted(seen));
    g_assert_false(lc_matrix_backend_room_request_get_direct(seen));
    g_assert_cmpstr(lc_matrix_backend_room_request_get_name(seen), ==, "Grill");
    g_assert_cmpuint(g_strv_length((GStrv)lc_matrix_backend_room_request_get_invitees(
                         seen)), ==, 2);

    /* Plaintext only when asked in so many words; the rest passes. */
    r = post_rooms(f, "creatorsecret",
                   "{\"invitees\":[\"@alice:example.org\"],"
                   "\"encrypted\":false,\"is_direct\":true,"
                   "\"topic\":\"t\",\"parent_space\":\"!sp:example.org\","
                   "\"name\":null}");
    g_assert_cmpuint(r.status, ==, 200);
    resp_clear(&r);
    seen = f->fake->last;
    g_assert_false(lc_matrix_backend_room_request_get_encrypted(seen));
    g_assert_true(lc_matrix_backend_room_request_get_direct(seen));
    g_assert_cmpstr(lc_matrix_backend_room_request_get_topic(seen), ==, "t");
    g_assert_cmpstr(lc_matrix_backend_room_request_get_parent_space(seen), ==,
                    "!sp:example.org");
    g_assert_null(lc_matrix_backend_room_request_get_name(seen));

    /* encrypted: true is the same as leaving it out. */
    r = post_rooms(f, "creatorsecret",
                   "{\"invitees\":[\"@alice:example.org\"],"
                   "\"encrypted\":true}");
    g_assert_cmpuint(r.status, ==, 200);
    resp_clear(&r);
    g_assert_true(lc_matrix_backend_room_request_get_encrypted(f->fake->last));

    fixture_teardown(f);
}

/*
 * A session-bound key learns whether the new room routes back to its own
 * session: in agent mode every room of the channel is one session, in
 * room mode the new room is a session of its own.
 */
static void
test_rest_routes_to_caller(void)
{
    static const gchar * const scopes[] = { "rooms.create", NULL };
    Fixture *f;
    g_autoptr(LcApiKey) minted = NULL;
    JsonArray *keys;
    Resp r;

    f = fixture_setup(LC_ROUTING_MODE_AGENT);
    minted = lc_api_server_mint_session_key(f->srv, "matrix:agent", scopes, 0);
    r = post_rooms(f, lc_api_key_get_key(minted),
                   "{\"invitees\":[\"@alice:example.org\","
                   "\"@bob:example.org\"]}");
    g_assert_cmpuint(r.status, ==, 200);
    keys = json_object_get_array_member(r.obj, "session_keys");
    g_assert_cmpuint(json_array_get_length(keys), ==, 1);
    g_assert_cmpstr(json_array_get_string_element(keys, 0), ==,
                    "matrix:agent");
    g_assert_cmpstr(json_object_get_string_member(r.obj,
                                                  "caller_session_key"), ==,
                    "matrix:agent");
    g_assert_true(json_object_get_boolean_member(r.obj, "routes_to_caller"));
    resp_clear(&r);
    g_clear_pointer(&minted, lc_api_key_free);
    fixture_teardown(f);

    f = fixture_setup(LC_ROUTING_MODE_ROOM);
    minted = lc_api_server_mint_session_key(f->srv, "matrix:!old:example.org",
                                            scopes, 0);
    r = post_rooms(f, lc_api_key_get_key(minted),
                   "{\"invitees\":[\"@alice:example.org\","
                   "\"@bob:example.org\"]}");
    g_assert_cmpuint(r.status, ==, 200);
    keys = json_object_get_array_member(r.obj, "session_keys");
    g_assert_cmpuint(json_array_get_length(keys), ==, 1);
    g_assert_cmpstr(json_array_get_string_element(keys, 0), ==,
                    "matrix:" FAKE_ROOM);
    g_assert_false(json_object_get_boolean_member(r.obj, "routes_to_caller"));
    resp_clear(&r);
    fixture_teardown(f);
}

/* The channel's errors become the right statuses; its warnings pass. */
static void
test_rest_channel_errors(void)
{
    /* The first is a G_IO_ERROR, the rest LC_ERROR. */
    static const struct {
        gint   code;
        guint  status;
    } cases[] = {
        { G_IO_ERROR_INVALID_ARGUMENT,   400 },
        { LC_ERROR_UNSUPPORTED,          501 },
        { LC_ERROR_CHANNEL_CONNECTION,   503 },
        { LC_ERROR_CHANNEL_SEND,         502 },
    };
    Fixture *f = fixture_setup(LC_ROUTING_MODE_SENDER_ROOM);
    static const gchar * const warnings[] = { "m.direct: no", NULL };
    guint i;
    Resp r;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        GQuark domain = i == 0 ? G_IO_ERROR : LC_ERROR;

        g_clear_error(&f->fake->fail_with);
        f->fake->fail_with = g_error_new(domain, cases[i].code, "case %u", i);
        r = post_rooms(f, "creatorsecret", ONE_INVITEE);
        g_assert_cmpuint(r.status, ==, cases[i].status);
        g_assert_cmpstr(resp_error(&r), ==,
                        f->fake->fail_with->message);
        resp_clear(&r);
    }

    g_clear_error(&f->fake->fail_with);
    f->fake->warnings = g_strdupv((GStrv)warnings);
    r = post_rooms(f, "creatorsecret", ONE_INVITEE);
    g_assert_cmpuint(r.status, ==, 200);
    g_assert_cmpstr(json_array_get_string_element(
                        json_object_get_array_member(r.obj, "warnings"), 0),
                    ==, "m.direct: no");
    resp_clear(&r);

    fixture_teardown(f);
}

/* whoami lists the scope, so a caller can ask before trying. */
static void
test_rest_whoami_lists_scope(void)
{
    Fixture *f = fixture_setup(LC_ROUTING_MODE_SENDER_ROOM);
    g_autoptr(SoupSession) session = soup_session_new();
    g_autoptr(SoupMessage) msg = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *url = NULL;
    AsyncHttp a = { NULL, NULL, FALSE };
    JsonObject *can;
    gsize len = 0;
    const gchar *data;

    url = g_strdup_printf("http://127.0.0.1:%u/api/v1/whoami", f->port);
    msg = soup_message_new("GET", url);
    soup_message_headers_append(soup_message_get_request_headers(msg),
                                "Authorization", "Bearer creatorsecret");
    soup_session_send_and_read_async(session, msg, G_PRIORITY_DEFAULT, NULL,
                                     on_http_done, &a);
    while (!a.done)
        g_main_context_iteration(f->mctx, TRUE);
    g_assert_no_error(a.error);
    data = g_bytes_get_data(a.body, &len);
    g_assert_true(json_parser_load_from_data(parser, data, (gssize)len, NULL));
    g_bytes_unref(a.body);
    can = json_object_get_object_member(
        json_node_get_object(json_parser_get_root(parser)), "can");
    g_assert_true(json_object_get_boolean_member(can, "rooms.create"));
    g_assert_false(json_object_get_boolean_member(can, "send"));

    fixture_teardown(f);
}

/* Collects the domain's messages. */
static void
on_log(
    const gchar    *domain,
    GLogLevelFlags  level,
    const gchar    *message,
    gpointer        user_data
){
    (void)domain;
    (void)level;
    g_ptr_array_add(user_data, g_strdup(message));
}

/*
 * The channel id in the request is logged, and comes from the body: no
 * control character from it reaches the log, only '?'.
 */
static void
test_rest_log_hygiene(void)
{
    Fixture *f = fixture_setup(LC_ROUTING_MODE_SENDER_ROOM);
    g_autoptr(FakeRoomChannel) odd = g_object_new(FAKE_TYPE_ROOM_CHANNEL,
                                                  NULL);
    g_autoptr(GPtrArray) lines = g_ptr_array_new_with_free_func(g_free);
    gboolean seen = FALSE;
    guint handler;
    guint i;
    Resp r;

    odd->id = "evil\x1b[2J\nFAKE: line";
    g_assert_true(lc_channel_manager_register(f->channels, LC_CHANNEL(odd)));
    handler = g_log_set_handler("LibreClaw", G_LOG_LEVEL_MESSAGE, on_log,
                                lines);
    r = post_rooms(f, "creatorsecret",
                   "{\"invitees\":[\"@a:x.org\"],"
                   "\"channel\":\"evil\\u001b[2J\\nFAKE: line\"}");
    g_log_remove_handler("LibreClaw", handler);
    g_assert_cmpuint(r.status, ==, 200);
    resp_clear(&r);
    g_assert_cmpuint(odd->calls, ==, 1);

    for (i = 0; i < lines->len; i++) {
        const gchar *line = g_ptr_array_index(lines, i);
        const gchar *p;

        if (strstr(line, "creates a room") == NULL)
            continue;
        seen = TRUE;
        g_assert_nonnull(strstr(line, "evil?[2J?FAKE: line"));
        for (p = line; *p != '\0'; p++)
            g_assert_false(g_ascii_iscntrl(*p));
    }
    g_assert_true(seen);
    fixture_teardown(f);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/api-rooms/request/user-ids", test_user_ids);
    g_test_add_func("/api-rooms/request/invitee-cap", test_invitee_cap);
    g_test_add_func("/api-rooms/request/defaults-encrypted",
                    test_request_defaults);
    g_test_add_func("/api-rooms/request/text", test_request_text);
    g_test_add_func("/api-rooms/backend/libsoup-unsupported",
                    test_libsoup_unsupported);
    g_test_add_func("/api-rooms/rest/scope-required",
                    test_rest_scope_required);
    g_test_add_func("/api-rooms/rest/session-key-default-refused",
                    test_rest_session_key_default_refused);
    g_test_add_func("/api-rooms/rest/validation", test_rest_validation);
    g_test_add_func("/api-rooms/rest/channel", test_rest_channel);
    g_test_add_func("/api-rooms/rest/create", test_rest_create);
    g_test_add_func("/api-rooms/rest/routes-to-caller",
                    test_rest_routes_to_caller);
    g_test_add_func("/api-rooms/rest/channel-errors",
                    test_rest_channel_errors);
    g_test_add_func("/api-rooms/rest/whoami-lists-scope",
                    test_rest_whoami_lists_scope);
    g_test_add_func("/api-rooms/rest/log-hygiene", test_rest_log_hygiene);

    return g_test_run();
}
