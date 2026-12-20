/*
 * test-bridge-server-auth.c - The bridge holds a key to its limits and
 *                             counts its connections out (VENTURE #799)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcBridgeServer read the same API keys as the REST API and enforced
 * none of their limits: a key with allowed_ips was accepted from any
 * address, an expired key still worked, and rate_limit was ignored.
 * Its connection counter went up on every accept and down never, so
 * after max_connections bridges in the daemon's life every later one
 * was refused; and a bridge that went away stayed registered as a
 * channel, its tools still offered.
 *
 * A raw WebSocket client stands in for a bridge: the server either
 * registers a channel for it, or closes it with POLICY_VIOLATION.
 */

#include "libreclaw.h"

#include <libsoup/soup.h>
#include <string.h>

typedef struct {
	GMainContext         *ctx;
	LcChannelManager     *mgr;
	LcBridgeToolRegistry *reg;
	LcBridgeServer       *srv;
	guint                 port;
	guint                 registered;
} Fixture;

static void
on_registered(
	LcChannelManager *mgr,
	LcChannel        *channel,
	gpointer          user_data
){
	(void)mgr;
	(void)channel;
	((Fixture *)user_data)->registered++;
}

static Fixture *
fixture_new(
	LcApiKey *key,
	guint     max_connections
){
	Fixture *f = g_new0(Fixture, 1);
	g_autoptr(GPtrArray) keys = g_ptr_array_new_with_free_func(
		(GDestroyNotify)lc_api_key_free);
	g_autoptr(GError) error = NULL;

	f->ctx = g_main_context_new();
	g_main_context_push_thread_default(f->ctx);
	f->mgr = lc_channel_manager_new();
	f->reg = lc_bridge_tool_registry_new();
	f->srv = lc_bridge_server_new(f->mgr, f->reg);
	g_signal_connect(f->mgr, "channel-registered",
	                 G_CALLBACK(on_registered), f);
	g_ptr_array_add(keys, key);
	lc_bridge_server_set_api_keys(f->srv, keys);
	lc_bridge_server_set_max_connections(f->srv, max_connections);
	g_assert_true(lc_bridge_server_start(f->srv, "127.0.0.1", 0, &error));
	g_assert_no_error(error);
	f->port = lc_bridge_server_get_port(f->srv);
	g_assert_cmpuint(f->port, >, 0);
	return f;
}

static void
fixture_free(Fixture *f)
{
	lc_bridge_server_stop(f->srv);
	while (g_main_context_pending(f->ctx))
		g_main_context_iteration(f->ctx, FALSE);
	g_object_unref(f->srv);
	g_object_unref(f->mgr);
	lc_bridge_tool_registry_unref(f->reg);
	while (g_main_context_pending(f->ctx))
		g_main_context_iteration(f->ctx, FALSE);
	g_main_context_pop_thread_default(f->ctx);
	g_main_context_unref(f->ctx);
	g_free(f);
}

static LcApiKey *
bridge_key(
	const gchar *rate_limit,
	const gchar *allowed_ip
){
	const gchar * const scopes[] = { "bridge", NULL };
	const gchar * const ips[] = { allowed_ip, NULL };

	return lc_api_key_new("k", "bridge-secret", (GStrv)scopes, rate_limit,
	                      allowed_ip != NULL ? (GStrv)ips : NULL);
}

static gboolean
watchdog_fired(gpointer data)
{
	g_error("%s did not happen within 20 seconds", (const gchar *)data);
	return G_SOURCE_REMOVE;
}

typedef struct {
	SoupWebsocketConnection *conn;
	GError                  *error;
	gboolean                 connected;  /* the handshake finished */
	gboolean                 closed;
	gushort                  close_code;
} Peer;

static void
on_peer_closed(
	SoupWebsocketConnection *conn,
	gpointer                 user_data
){
	Peer *p = user_data;

	p->closed = TRUE;
	p->close_code = soup_websocket_connection_get_close_code(conn);
}

static void
on_peer_connected(
	GObject      *src,
	GAsyncResult *res,
	gpointer      user_data
){
	Peer *p = user_data;

	p->conn = soup_session_websocket_connect_finish(SOUP_SESSION(src), res,
	                                                &p->error);
	p->connected = TRUE;
	if (p->conn != NULL)
		g_signal_connect(p->conn, "closed", G_CALLBACK(on_peer_closed), p);
	else
		p->closed = TRUE;
}

/*
 * Connects a bridge with the right bearer and waits until the server
 * has either registered a channel for it or closed it.  Returns TRUE if
 * it was registered.
 */
static gboolean
connect_peer(
	Fixture     *f,
	SoupSession *session,
	Peer        *p
){
	g_autofree gchar *url = g_strdup_printf("ws://127.0.0.1:%u/api/v1/bridge",
	                                        f->port);
	g_autoptr(SoupMessage) msg = soup_message_new("GET", url);
	guint before = f->registered;
	GSource *w = g_timeout_source_new_seconds(20);

	g_source_set_callback(w, watchdog_fired,
	                      (gpointer)"a bridge being accepted or refused",
	                      NULL);
	g_source_attach(w, f->ctx);
	soup_message_headers_append(soup_message_get_request_headers(msg),
	                            "Authorization", "Bearer bridge-secret");
	soup_session_websocket_connect_async(session, msg, NULL, NULL,
	                                     G_PRIORITY_DEFAULT, NULL,
	                                     on_peer_connected, p);
	while (f->registered == before && !p->closed)
		g_main_context_iteration(f->ctx, TRUE);
	g_source_destroy(w);
	g_source_unref(w);
	return f->registered > before;
}

static void
peer_clear(
	Fixture *f,
	Peer    *p
){
	if (p->conn != NULL) {
		if (!p->closed)
			soup_websocket_connection_close(p->conn,
			                                SOUP_WEBSOCKET_CLOSE_NORMAL,
			                                NULL);
		while (!p->closed)
			g_main_context_iteration(f->ctx, TRUE);
		g_signal_handlers_disconnect_by_data(p->conn, p);
		g_clear_object(&p->conn);
	}
	g_clear_error(&p->error);
}

/* A key limited to 10.0.0.0/8 is refused from 127.0.0.1; one limited to
 * 127.0.0.0/8 is accepted. */
static void
test_allowed_ips(void)
{
	Fixture *f = fixture_new(bridge_key(NULL, "10.0.0.0/8"), 0);
	g_autoptr(SoupSession) session = soup_session_new();
	Peer p = { 0 };

	g_assert_false(connect_peer(f, session, &p));
	g_assert_cmpuint(p.close_code, ==, SOUP_WEBSOCKET_CLOSE_POLICY_VIOLATION);
	peer_clear(f, &p);
	fixture_free(f);

	f = fixture_new(bridge_key(NULL, "127.0.0.0/8"), 0);
	memset(&p, 0, sizeof(p));
	g_assert_true(connect_peer(f, session, &p));
	peer_clear(f, &p);
	fixture_free(f);
}

/* An expired key is no key. */
static void
test_expired_key(void)
{
	LcApiKey *key = bridge_key(NULL, NULL);
	Fixture *f;
	g_autoptr(SoupSession) session = soup_session_new();
	Peer p = { 0 };

	lc_api_key_set_expires_at(key, 1);
	f = fixture_new(key, 0);
	g_assert_false(connect_peer(f, session, &p));
	peer_clear(f, &p);
	fixture_free(f);
}

/* rate_limit: 2/min lets two bridges in and refuses the third. */
static void
test_rate_limit(void)
{
	Fixture *f = fixture_new(bridge_key("2/min", NULL), 0);
	g_autoptr(SoupSession) session = soup_session_new();
	Peer p[3];
	guint i;

	memset(p, 0, sizeof(p));
	g_assert_true(connect_peer(f, session, &p[0]));
	g_assert_true(connect_peer(f, session, &p[1]));
	g_assert_false(connect_peer(f, session, &p[2]));
	for (i = 0; i < 3; i++)
		peer_clear(f, &p[i]);
	fixture_free(f);
}

static gboolean
no_channels(gpointer data)
{
	Fixture *f = data;
	GList *channels = lc_channel_manager_list_channels(f->mgr);
	gboolean none = channels == NULL;

	g_list_free(channels);
	return none;
}

/*
 * max_connections: 1.  A bridge that leaves is counted out and its
 * channel unregistered, so the next one gets in.  The counter used to
 * stay at 1 for ever.
 */
static void
test_connection_counted_out(void)
{
	Fixture *f = fixture_new(bridge_key(NULL, NULL), 1);
	g_autoptr(SoupSession) session = soup_session_new();
	Peer a = { 0 };
	Peer b = { 0 };
	Peer c = { 0 };
	GSource *w;

	g_assert_true(connect_peer(f, session, &a));
	/* A second one at the same time is over the cap. */
	g_assert_false(connect_peer(f, session, &b));
	peer_clear(f, &b);

	peer_clear(f, &a);
	w = g_timeout_source_new_seconds(20);
	g_source_set_callback(w, watchdog_fired,
	                      (gpointer)"the closed bridge being unregistered",
	                      NULL);
	g_source_attach(w, f->ctx);
	while (!no_channels(f))
		g_main_context_iteration(f->ctx, TRUE);
	g_source_destroy(w);
	g_source_unref(w);

	g_assert_true(connect_peer(f, session, &c));
	peer_clear(f, &c);
	fixture_free(f);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/bridge-server/auth/allowed-ips", test_allowed_ips);
	g_test_add_func("/bridge-server/auth/expired-key", test_expired_key);
	g_test_add_func("/bridge-server/auth/rate-limit", test_rate_limit);
	g_test_add_func("/bridge-server/connection-counted-out",
	                test_connection_counted_out);

	return g_test_run();
}
