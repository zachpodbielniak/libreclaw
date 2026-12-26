/*
 * mock-livekit.c - A LiveKit server and its token service, for tests
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Enough of one to join a call and to say who is connected: signalling
 * only, on 127.0.0.1, after matrix-glib's own (tests/test-rtc-livekit.c).
 * Included after mock-homeserver.c by the suites that need it.
 */

#include "matrix-glib-rtc.h"
#include "rtc/matrix-rtc-livekit-private.h"

#include <string.h>

typedef struct {
    SoupServer              *server;
    SoupWebsocketConnection *conn;      /* the agent's, once it is there */
    MockHomeserver          *tokens;
    gchar                   *answer;
    gchar                   *transports;
    gchar                   *own;       /* the agent's identity */
    gboolean                 refuse;    /* no token for anybody */
} MockLivekit;

static void
livekit_send(
    MockLivekit         *lk,
    MatrixRtcLkResponse *response
){
    g_autoptr(GBytes) bytes = matrix_rtc_lk_response_encode(response);

    soup_websocket_connection_send_message(lk->conn,
                                           SOUP_WEBSOCKET_DATA_BINARY, bytes);
}

static MatrixRtcLkParticipant *
livekit_participant(
    const gchar *identity,
    guint        state
){
    MatrixRtcLkParticipant *p = g_new0(MatrixRtcLkParticipant, 1);
    MatrixRtcLkTrack *t = g_new0(MatrixRtcLkTrack, 1);

    p->tracks = g_ptr_array_new_with_free_func(matrix_rtc_lk_track_free);
    p->sid = g_strdup_printf("PA_%s", identity);
    p->identity = g_strdup(identity);
    p->name = g_strdup(identity);
    p->state = state;
    t->sid = g_strdup_printf("TR_%s", identity);
    t->type = MATRIX_RTC_LK_TRACK_AUDIO;
    t->source = MATRIX_RTC_LK_SOURCE_MICROPHONE;
    g_ptr_array_add(p->tracks, t);
    return p;
}

/* @user's @device is connected to the call's server, or is not any more. */
static void
mock_livekit_has(
    MockLivekit *lk,
    const gchar *user,
    const gchar *device,
    gboolean     in
){
    g_autoptr(MatrixRtcLkResponse) update =
        matrix_rtc_lk_response_new(MATRIX_RTC_LK_RESP_UPDATE);
    g_autofree gchar *identity = g_strconcat(user, ":", device, NULL);

    update->participants = g_ptr_array_new_with_free_func(
        matrix_rtc_lk_participant_free);
    g_ptr_array_add(update->participants, livekit_participant(
        identity, in ? 2 : MATRIX_RTC_LK_STATE_DISCONNECTED));
    livekit_send(lk, update);
}

static void
on_livekit_connection(
    SoupServer              *server,
    SoupServerMessage       *msg,
    const char              *path,
    SoupWebsocketConnection *conn,
    gpointer                 user_data
){
    MockLivekit *lk = user_data;
    g_autoptr(MatrixRtcLkResponse) join =
        matrix_rtc_lk_response_new(MATRIX_RTC_LK_RESP_JOIN);

    (void)server;
    (void)msg;
    (void)path;
    g_set_object(&lk->conn, conn);
    join->join = g_new0(MatrixRtcLkJoin, 1);
    join->join->room_sid = g_strdup("RM_1");
    join->join->participant = livekit_participant(lk->own, 1);
    join->join->others = g_ptr_array_new_with_free_func(
        matrix_rtc_lk_participant_free);
    join->join->ice_servers = g_ptr_array_new_with_free_func(
        matrix_rtc_lk_ice_server_free);
    join->join->ping_interval = 60;
    join->join->ping_timeout = 60;
    livekit_send(lk, join);
}

static void
h_livekit_token(
    MockHomeserver    *mock,
    SoupServerMessage *msg,
    const MockRequest *request,
    gpointer           user_data
){
    MockLivekit *lk = user_data;
    const gchar *answer = lk->refuse ? "{}" : lk->answer;

    (void)mock;
    (void)request;
    soup_server_message_set_status(msg, lk->refuse ? 403 : 200, NULL);
    soup_server_message_set_response(msg, "application/json",
                                     SOUP_MEMORY_COPY, answer, strlen(answer));
}

static void
h_livekit_said(
    MockHomeserver    *mock,
    SoupServerMessage *msg,
    const MockRequest *request,
    gpointer           user_data
){
    (void)mock;
    (void)request;
    soup_server_message_set_status(msg, 200, NULL);
    soup_server_message_set_response(msg, "application/json",
                                     SOUP_MEMORY_COPY, user_data,
                                     strlen(user_data));
}

/*
 * @homeserver answers @method @path with @json, which the caller keeps.
 * Its own route, ahead of the others: a suite's homeserver has wide ones
 * (POST /user/...: a filter), and adding to it by the usual functions would
 * change what those say.
 */
static void
livekit_route(
    MockHomeserver *homeserver,
    const gchar    *method,
    const gchar    *path,
    const gchar    *json
){
    MockRoute *route = g_new0(MockRoute, 1);

    route->method = g_strdup(method);
    route->path = g_strdup(path);
    route->handler = h_livekit_said;
    route->handler_data = (gpointer)json;
    g_queue_init(&route->responses);
    g_ptr_array_insert(homeserver->routes, 0, route);
}

/* The server, and on @homeserver what leads @user there in @room.
 * Freed after @homeserver has answered its last request. */
static MockLivekit *
mock_livekit_new(
    MockHomeserver *homeserver,
    const gchar    *room,
    const gchar    *user,
    const gchar    *device
){
    MockLivekit *lk = g_new0(MockLivekit, 1);
    g_autofree gchar *state = g_strdup_printf(
        "/_matrix/client/v3/rooms/%s/state/*", room);
    g_autofree gchar *openid = g_strdup_printf(
        "/_matrix/client/v3/user/%s/openid/request_token", user);
    g_autoptr(GError) error = NULL;
    GSList *uris;

    lk->own = g_strconcat(user, ":", device, NULL);
    lk->tokens = mock_homeserver_new();
    lk->server = soup_server_new(NULL, NULL);
    soup_server_add_websocket_handler(lk->server, "/sfu/rtc", NULL, NULL,
                                      on_livekit_connection, lk, NULL);
    g_assert_true(soup_server_listen_local(lk->server, 0,
                                           SOUP_SERVER_LISTEN_IPV4_ONLY,
                                           &error));
    g_assert_no_error(error);
    uris = soup_server_get_uris(lk->server);
    lk->answer = g_strdup_printf(
        "{\"url\":\"ws://127.0.0.1:%d/sfu\",\"jwt\":\"sfu-jwt\"}",
        g_uri_get_port(uris->data));
    g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
    mock_homeserver_add_handler(lk->tokens, "POST", "/jwt/sfu/get",
                                h_livekit_token, lk);

    lk->transports = g_strdup_printf(
        "{\"transports\":[{\"type\":\"livekit\",\"livekit_service_url\":"
        "\"%s/jwt\"}]}", mock_homeserver_get_url(lk->tokens));
    livekit_route(homeserver, "GET", "/_matrix/client/v1/rtc/transports",
                  lk->transports);
    livekit_route(homeserver, "PUT", state, "{\"event_id\":\"$state\"}");
    livekit_route(homeserver, "POST", openid,
                  "{\"access_token\":\"o\",\"token_type\":\"Bearer\","
                  "\"matrix_server_name\":\"example.org\","
                  "\"expires_in\":60}");
    return lk;
}

static void
mock_livekit_free(MockLivekit *lk)
{
    if (lk->conn != NULL &&
        soup_websocket_connection_get_state(lk->conn) ==
            SOUP_WEBSOCKET_STATE_OPEN)
        soup_websocket_connection_close(lk->conn, SOUP_WEBSOCKET_CLOSE_NORMAL,
                                        NULL);
    g_clear_object(&lk->conn);
    soup_server_disconnect(lk->server);
    g_object_unref(lk->server);
    mock_homeserver_free(lk->tokens);
    g_free(lk->answer);
    g_free(lk->transports);
    g_free(lk->own);
    g_free(lk);
}
