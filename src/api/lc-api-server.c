/*
 * lc-api-server.c - REST API server for programmatic access
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "util/lc-guarded-file.h"
#include "api/lc-api-key-private.h"
#include "api/lc-api-server-private.h"
#include "util/lc-source.h"
#include "util/lc-secret.h"
#include "util/lc-http.h"
#include "session/lc-session-manager-private.h"

#include <libsoup/soup.h>
#include <json-glib/json-glib.h>
#include <yaml-glib.h>
#include <string.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* Scheduled send context                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    LcApiServer *self;         /* borrowed */
    gchar       *channel_id;  /* owned */
    gchar       *room_id;     /* owned, nullable */
    gchar       *body;        /* owned */
    gchar       *thread_id;   /* owned, nullable */
    guint        source_id;   /* for cancellation */
} ScheduledSend;

static void
scheduled_send_free(ScheduledSend *ss)
{
    if (ss == NULL)
        return;
    g_free(ss->channel_id);
    g_free(ss->room_id);
    g_free(ss->body);
    g_free(ss->thread_id);
    g_slice_free(ScheduledSend, ss);
}

/* ------------------------------------------------------------------ */
/* Private instance structure                                          */
/* ------------------------------------------------------------------ */

struct _LcApiServer {
    GObject           parent_instance;
    SoupServer       *server;

    /* borrowed references */
    LcDatabase       *database;
    LcSessionManager *session_manager;
    LcChannelManager *channel_manager;
    LcMessageTracker *message_tracker;
    LcCronScheduler  *cron_scheduler;
    LcAuditLog       *audit_log;
    LcConfig         *config;
    /* Bridge tool registry, nullable; set by lc_api_server_set_bridge_registry
     * before start() so the bridge-tools REST endpoints have something
     * to dispatch against.  Owned (refcounted via boxed type). */
    LcBridgeToolRegistry *bridge_registry;
    /* Subagent registry, nullable; set by lc_api_server_set_subagent
     * before start() so the subagent REST endpoints have a registry to
     * work against.  Borrowed — LcApp owns it. */
    LcSubagent       *subagent;
    /* Skill manager, nullable; borrowed.  Set by
     * lc_api_server_set_skill_manager before start(). */
    LcSkillManager   *skill_manager;
    /* The app's router, nullable; owned.  Says which session a room
     * created through /api/v1/rooms routes to (VENTURE #478). */
    LcRouter         *router;

    GPtrArray        *api_keys;        /* element-type LcApiKey */
    /* Session-minted keys live apart from file-loaded ones so a config
     * reload, which wipes api_keys wholesale, cannot revoke every live
     * session's token as a side effect. */
    GPtrArray        *ephemeral_keys;  /* element-type LcApiKey */
    GHashTable       *aliases;         /* name -> LcApiAlias* (owned copies) */
    LcApiRateLimiter *rate_limiter;    /* per key name (lc-api-key-private.h) */
    GPtrArray        *sse_clients;     /* element-type SoupServerMessage* */
    guint             max_sse_clients; /* open streams allowed (#830) */
    GHashTable       *scheduled_sends; /* id -> ScheduledSend* */
    guint             next_sched_id;

    gint64            start_time;
    gboolean          running;

    /* Metrics counters */
    guint64           total_requests;
    GHashTable       *endpoint_counts; /* path -> guint64 (boxed) */

    /* SSE: signal handler IDs for cleanup */
    gulong            sse_msg_handler_id;

    /* Bind address (owned) — used to gate unauthenticated SSE */
    gboolean          bound_loopback;   /* the address listened on is one */
};

G_DEFINE_FINAL_TYPE(LcApiServer, lc_api_server, G_TYPE_OBJECT)

/* ------------------------------------------------------------------ */
/* JSON helpers (same pattern as lc-dashboard.c)                       */
/* ------------------------------------------------------------------ */

static gchar *
json_node_to_string(JsonNode *node)
{
    JsonGenerator *gen;
    gchar         *str;

    gen = json_generator_new();
    json_generator_set_root(gen, node);
    str = json_generator_to_data(gen, NULL);
    g_object_unref(gen);

    return str;
}

static void
send_json_response(SoupServerMessage *msg,
                   guint              status_code,
                   const gchar       *json_str)
{
    SoupMessageHeaders *hdrs;

    soup_server_message_set_status(msg, status_code, NULL);
    soup_server_message_set_response(msg,
        "application/json",
        SOUP_MEMORY_COPY,
        json_str, strlen(json_str));

    hdrs = soup_server_message_get_response_headers(msg);
    soup_message_headers_replace(hdrs, "Access-Control-Allow-Origin", "*");
}

static void
send_json_error(SoupServerMessage *msg,
                guint              status_code,
                const gchar       *message)
{
    JsonBuilder *b;
    JsonNode    *root;
    g_autofree gchar *json_str = NULL;

    b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "error");
    json_builder_add_string_value(b, message);
    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, status_code, json_str);
}

/* JSON has no "absent string": a NULL member would have to be null,
 * and every consumer here treats "" and absent identically. */
static const gchar *
null_str(const gchar *s)
{
    return s != NULL ? s : "";
}

/*
 * Record a skill activation, best-effort.  A failure to write history
 * must never turn a successful call into an error response -- the run
 * happened either way, and losing the audit row is the lesser problem.
 */
static void
record_skill_run(LcApiServer *self,
                 const gchar *skill_name,
                 const gchar *session_key,
                 const gchar *channel,
                 const gchar *room,
                 const gchar *trigger,
                 const gchar *outcome)
{
    g_autoptr(GError) error = NULL;

    if (self->database == NULL || !lc_database_is_open(self->database))
        return;

    if (!lc_database_add_skill_run(self->database, skill_name, session_key,
                                    channel, room, NULL, trigger, outcome,
                                    NULL, 0, &error))
    {
        g_debug("api: could not record skill run for '%s': %s",
                skill_name, error != NULL ? error->message : "unknown");
    }
}

static void
send_json_ok(SoupServerMessage *msg,
             const gchar       *message)
{
    JsonBuilder *b;
    JsonNode    *root;
    g_autofree gchar *json_str = NULL;

    b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "status");
    json_builder_add_string_value(b, message ? message : "ok");
    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

/* ------------------------------------------------------------------ */
/* Request body caps (VENTURE #704)                                    */
/*                                                                     */
/* Every endpoint parses its JSON body on the main loop, and libsoup   */
/* used to accumulate a request body of any size before a handler saw  */
/* it -- so one large POST was unbounded memory and an unbounded parse */
/* on the daemon's loop.  Only /api/v1/rooms checked a size, and only  */
/* after the whole body had been read.  Now a cap per endpoint is      */
/* applied while the body arrives: a Content-Length over it is answered */
/* 413 from the early handler without reading the body, and a body     */
/* without one (chunked) stops being accumulated the moment it passes  */
/* the cap and is answered 413 by the dispatcher.  What reaches a      */
/* parser is at most the cap, so the parse stays bounded work.         */
/* ------------------------------------------------------------------ */

/* The largest request body /api/v1/rooms reads, in bytes.  Twenty ids,
 * a name and a topic fit many times over. */
#define ROOMS_BODY_MAX (16 * 1024)

/* Every other endpoint: room for a long prompt or a bridge call's
 * arguments, small enough to parse on the loop in a few milliseconds. */
#define API_BODY_MAX (1024 * 1024)

#define BODY_TOO_LARGE_KEY "lc-api-body-too-large"
#define BODY_SEEN_KEY      "lc-api-body-seen"

static gsize
api_body_cap(const gchar *path)
{
    if (g_strcmp0(path, "/api/v1/rooms") == 0)
        return ROOMS_BODY_MAX;
    return API_BODY_MAX;
}

/* A chunk of a body that declared no length: count it, and once past the
 * cap stop keeping any of it. */
static void
on_request_got_chunk(
    SoupServerMessage *msg,
    GBytes            *chunk,
    gpointer           user_data
){
    gsize cap = GPOINTER_TO_SIZE(user_data);
    gsize seen;

    seen = GPOINTER_TO_SIZE(g_object_get_data(G_OBJECT(msg), BODY_SEEN_KEY));
    seen += g_bytes_get_size(chunk);
    g_object_set_data(G_OBJECT(msg), BODY_SEEN_KEY, GSIZE_TO_POINTER(seen));

    if (seen > cap &&
        g_object_get_data(G_OBJECT(msg), BODY_TOO_LARGE_KEY) == NULL)
    {
        SoupMessageBody *body = soup_server_message_get_request_body(msg);

        g_object_set_data(G_OBJECT(msg), BODY_TOO_LARGE_KEY,
                          GINT_TO_POINTER(1));
        soup_message_body_set_accumulate(body, FALSE);
        soup_message_body_truncate(body);
    }
}

static void
handle_api_v1_early(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    SoupMessageHeaders *hdrs;
    gsize               cap;

    (void)server;
    (void)query;
    (void)user_data;

    cap  = api_body_cap(path);
    hdrs = soup_server_message_get_request_headers(msg);

    if (soup_message_headers_get_encoding(hdrs) ==
            SOUP_ENCODING_CONTENT_LENGTH &&
        soup_message_headers_get_content_length(hdrs) > (goffset)cap)
    {
        /* A status set here is answered without reading the body. */
        send_json_error(msg, 413, "Request body too large");
        return;
    }

    g_signal_connect(msg, "got-chunk", G_CALLBACK(on_request_got_chunk),
                     GSIZE_TO_POINTER(cap));
}

/* What the dispatcher asks before any handler parses anything. */
static gboolean
request_body_too_large(
    SoupServerMessage *msg,
    const gchar       *path
){
    SoupMessageBody *body;

    if (g_object_get_data(G_OBJECT(msg), BODY_TOO_LARGE_KEY) != NULL)
        return TRUE;
    body = soup_server_message_get_request_body(msg);
    return body != NULL && (gsize)body->length > api_body_cap(path);
}

static JsonParser *
parse_request_body(SoupServerMessage *msg)
{
    SoupMessageBody *body;
    g_autoptr(GBytes) body_bytes = NULL;
    const char *data;
    gsize       len;
    JsonParser *parser;

    body = soup_server_message_get_request_body(msg);
    if (body == NULL)
        return NULL;

    body_bytes = soup_message_body_flatten(body);
    if (body_bytes == NULL)
        return NULL;

    data = g_bytes_get_data(body_bytes, &len);
    if (data == NULL || len == 0)
        return NULL;

    parser = json_parser_new();
    if (!json_parser_load_from_data(parser, data, (gssize)len, NULL)) {
        g_object_unref(parser);
        return NULL;
    }

    return parser;
}

/* ------------------------------------------------------------------ */
/* Request ID                                                          */
/* ------------------------------------------------------------------ */

/*
 * A correlation id, and deliberately not a random one.
 *
 * This used to be g_uuid_string_random() -- the same global #GRand that
 * minted the server's bearer secrets -- and set_response_request_id()
 * echoes it on the *401* path, before authenticate_request() has run.
 * So an unauthenticated peer could ask a few hundred times, read the
 * generator's output out of the response headers, recover the Mersenne
 * Twister's state and predict the next credential minted.
 *
 * A request id needs to be unique for correlation, not unguessable, so
 * it is a counter behind a per-process prefix drawn once from the
 * kernel.  Nothing about the stream that mints secrets is observable
 * through it, and two processes' logs still do not collide.
 */
static gchar *
get_or_generate_request_id(SoupServerMessage *msg)
{
    static gchar prefix[17];
    static gsize prefix_once = 0;
    /*
     * A gint, because g_atomic_int_add() takes one.  Casting a guint64
     * to gint* to reach it type-puns the pointer and increments half of
     * it -- the wrong half on a big-endian machine.  A 32-bit counter
     * behind a per-process prefix is ample for correlating log lines,
     * and wrapping it costs nothing.
     */
    static gint counter = 0;
    SoupMessageHeaders *hdrs;
    const gchar *rid;

    hdrs = soup_server_message_get_request_headers(msg);
    rid = soup_message_headers_get_one(hdrs, "X-Request-Id");
    if (rid != NULL && rid[0] != '\0')
        return g_strdup(rid);

    if (g_once_init_enter(&prefix_once)) {
        g_autoptr(GError) local = NULL;
        g_autofree gchar *drawn = lc_secret_new_hex(8, &local);

        /*
         * A prefix only distinguishes one process's ids from another's,
         * so falling back to the pid here costs nothing -- it is not
         * standing in for a secret.
         */
        if (drawn != NULL)
            g_strlcpy(prefix, drawn, sizeof prefix);
        else
            g_snprintf(prefix, sizeof prefix, "%08x", (guint)getpid());

        g_once_init_leave(&prefix_once, 1);
    }

    return g_strdup_printf("%s-%08x", prefix,
                           (guint)g_atomic_int_add(&counter, 1));
}

static void
set_response_request_id(SoupServerMessage *msg, const gchar *request_id)
{
    SoupMessageHeaders *hdrs;

    hdrs = soup_server_message_get_response_headers(msg);
    soup_message_headers_replace(hdrs, "X-Request-Id", request_id);
}

/* ------------------------------------------------------------------ */
/* Authentication                                                      */
/* ------------------------------------------------------------------ */

static const LcApiKey *
authenticate_request(LcApiServer       *self,
                     SoupServerMessage  *msg,
                     GHashTable         *query)
{
    SoupMessageHeaders *hdrs;
    const gchar *auth_header;
    const gchar *token = NULL;
    guint i;

    hdrs = soup_server_message_get_request_headers(msg);
    auth_header = soup_message_headers_get_one(hdrs, "Authorization");

    if (auth_header != NULL &&
        g_ascii_strncasecmp(auth_header, "Bearer ", 7) == 0)
    {
        token = auth_header + 7;
    }

    if (token == NULL && query != NULL)
        token = (const gchar *)g_hash_table_lookup(query, "token");

    if (token == NULL || token[0] == '\0')
        return NULL;

    if (self->api_keys != NULL) {
        for (i = 0; i < self->api_keys->len; i++) {
            const LcApiKey *ak;

            ak = (const LcApiKey *)g_ptr_array_index(self->api_keys, i);

            /*
             * Constant time: g_str_equal() stops at the first differing
             * byte, so how long a rejection takes measures how much of
             * the key the caller already has -- enough to recover the
             * rest a byte at a time.
             */
            if (lc_secret_equals(lc_api_key_get_key(ak), token))
                return ak;
        }
    }

    if (self->ephemeral_keys != NULL) {
        for (i = 0; i < self->ephemeral_keys->len; i++) {
            const LcApiKey *ak;

            ak = (const LcApiKey *)g_ptr_array_index(self->ephemeral_keys,
                                                      i);
            if (!lc_secret_equals(lc_api_key_get_key(ak), token))
                continue;
            /* An expired token is not a match.  Treating it as one and
             * relying on the reap loop to remove it would leave a window
             * where a dead session's key still works. */
            if (lc_api_key_is_expired(ak, 0))
                return NULL;
            return ak;
        }
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/* IP allowlist                                                        */
/* ------------------------------------------------------------------ */

static gboolean
check_ip_allowlist(const LcApiKey    *ak,
                   SoupServerMessage *msg)
{
    /* One reading of allowed_ips, shared with the bridge (#799). */
    return lc_api_key_allows_address(
        ak, soup_server_message_get_remote_address(msg));
}

/* ------------------------------------------------------------------ */
/* Rate limiting                                                       */
/* ------------------------------------------------------------------ */

static gboolean
check_rate_limit(LcApiServer *self, const LcApiKey *ak)
{
    return lc_api_rate_limiter_check(self->rate_limiter, ak);
}

/* Answers 429 with the Retry-After the documentation promises. */
static void
send_rate_limited(
    LcApiServer       *self,
    SoupServerMessage *msg,
    const LcApiKey    *ak
){
    g_autofree gchar *seconds = NULL;

    seconds = g_strdup_printf(
        "%u", lc_api_rate_limiter_retry_after(self->rate_limiter, ak));
    soup_message_headers_replace(
        soup_server_message_get_response_headers(msg), "Retry-After",
        seconds);
    send_json_error(msg, 429, "Rate limit exceeded");
}

/* ------------------------------------------------------------------ */
/* Audit logging                                                       */
/* ------------------------------------------------------------------ */

static void
audit_api_request(LcApiServer       *self,
                  const gchar       *key_name,
                  const gchar       *path,
                  const gchar       *method,
                  guint              status_code,
                  const gchar       *request_id)
{
    g_autofree gchar *detail = NULL;

    if (self->audit_log == NULL)
        return;

    detail = g_strdup_printf(
        "%s %s -> %u (key=%s, rid=%s)",
        method, path, status_code,
        key_name ? key_name : "none",
        request_id ? request_id : "none");

    lc_audit_log_record(self->audit_log,
                        "api_request",
                        NULL,       /* channel */
                        NULL,       /* room */
                        key_name,   /* sender (use key name) */
                        NULL,       /* session_key */
                        detail);
}

/* ------------------------------------------------------------------ */
/* Metrics helpers                                                     */
/* ------------------------------------------------------------------ */

static void
increment_endpoint_count(LcApiServer *self, const gchar *path)
{
    gpointer existing;
    guint64  count;

    self->total_requests++;

    existing = g_hash_table_lookup(self->endpoint_counts, path);
    count = existing ? GPOINTER_TO_SIZE(existing) : 0;
    count++;
    g_hash_table_insert(self->endpoint_counts,
                        g_strdup(path),
                        GSIZE_TO_POINTER((gsize)count));
}

/* ------------------------------------------------------------------ */
/* Alias resolution                                                    */
/* ------------------------------------------------------------------ */

static const LcApiAlias *
resolve_alias(LcApiServer *self, const gchar *name)
{
    if (name == NULL || self->aliases == NULL)
        return NULL;
    return (const LcApiAlias *)g_hash_table_lookup(self->aliases, name);
}

/* ------------------------------------------------------------------ */
/* SSE helpers                                                         */
/* ------------------------------------------------------------------ */

static void
on_sse_client_finished(SoupServerMessage *msg, gpointer user_data)
{
    LcApiServer *self = LC_API_SERVER(user_data);

    g_ptr_array_remove(self->sse_clients, msg);
}

/* Bytes appended to a stream and not yet written to its socket. */
#define SSE_PENDING_KEY "lc-api-sse-pending"

static void
on_sse_wrote_data(
    SoupServerMessage *msg,
    guint              n_bytes,
    gpointer           user_data
){
    gsize pending = GPOINTER_TO_SIZE(g_object_get_data(G_OBJECT(msg),
                                                       SSE_PENDING_KEY));

    (void)user_data;
    pending -= MIN(pending, n_bytes);
    g_object_set_data(G_OBJECT(msg), SSE_PENDING_KEY,
                      GSIZE_TO_POINTER(pending));
}

static void
sse_append(
    SoupServerMessage *msg,
    const gchar       *text,
    gsize              length
){
    gsize pending = GPOINTER_TO_SIZE(g_object_get_data(G_OBJECT(msg),
                                                       SSE_PENDING_KEY));

    soup_message_body_append(soup_server_message_get_response_body(msg),
                             SOUP_MEMORY_COPY, text, length);
    g_object_set_data(G_OBJECT(msg), SSE_PENDING_KEY,
                      GSIZE_TO_POINTER(pending + length));
}

/*
 * sse_drop:
 *
 * Ends a stream whose client stopped reading.  Its socket is shut down
 * rather than its response completed: a completed one would still wait to
 * write what is held.  The failed write then finishes the message, which
 * frees it all.
 */
static void
sse_drop(SoupServerMessage *msg)
{
    GSocket *socket = soup_server_message_get_socket(msg);

    if (socket != NULL)
        g_socket_shutdown(socket, TRUE, TRUE, NULL);
}

static void
broadcast_sse_event(LcApiServer *self,
                    const gchar *event_type,
                    const gchar *json_data)
{
    guint i;
    gsize length;
    g_autofree gchar *payload = NULL;

    if (self->sse_clients == NULL || self->sse_clients->len == 0)
        return;

    payload = g_strdup_printf("event: %s\ndata: %s\n\n",
                              event_type, json_data);

    length = strlen(payload);

    /* Downwards: a client may leave the array on the way. */
    for (i = self->sse_clients->len; i-- > 0;) {
        SoupServerMessage *client = g_ptr_array_index(self->sse_clients, i);
        gsize pending = GPOINTER_TO_SIZE(
            g_object_get_data(G_OBJECT(client), SSE_PENDING_KEY));

        /*
         * A client that stays connected and does not read -- a suspended
         * laptop -- was sent every event into memory until its TCP
         * connection died (VENTURE #1002).
         */
        if (pending > LC_API_SSE_MAX_PENDING) {
            g_message("api: an event stream has %" G_GSIZE_FORMAT
                      " unread bytes; closing it", pending);
            g_ptr_array_remove_index(self->sse_clients, i);
            sse_drop(client);
            continue;
        }
        sse_append(client, payload, length);
        soup_server_message_unpause(client);
    }
}

/*
 * lc_api_server_broadcast_event:
 *
 * Public wrapper around broadcast_sse_event so other modules
 * (lc-app, lc-session) can emit visualizer events.
 */
void
lc_api_server_broadcast_event(LcApiServer *self,
                               const gchar *event_type,
                               const gchar *json_data)
{
    g_return_if_fail(LC_IS_API_SERVER(self));
    g_return_if_fail(event_type != NULL);
    g_return_if_fail(json_data != NULL);

    broadcast_sse_event(self, event_type, json_data);
}

/* Callback for channel-manager message-received signal → SSE broadcast */
static void
on_channel_message_for_sse(LcChannelManager  *manager,
                           LcChannel         *channel,
                           LcInboundMessage  *msg,
                           gpointer           user_data)
{
    LcApiServer *self = LC_API_SERVER(user_data);
    JsonBuilder *b;
    JsonNode    *root;
    g_autofree gchar *json_str = NULL;

    (void)manager;

    if (self->sse_clients == NULL || self->sse_clients->len == 0)
        return;

    b = json_builder_new();
    json_builder_begin_object(b);

    json_builder_set_member_name(b, "channel");
    json_builder_add_string_value(b, lc_channel_get_id(channel));
    json_builder_set_member_name(b, "sender");
    json_builder_add_string_value(b,
        lc_inbound_message_get_sender_id(msg));
    json_builder_set_member_name(b, "room");
    json_builder_add_string_value(b,
        lc_inbound_message_get_room_id(msg));
    json_builder_set_member_name(b, "body");
    json_builder_add_string_value(b,
        lc_inbound_message_get_body(msg));
    json_builder_set_member_name(b, "timestamp");
    json_builder_add_int_value(b,
        lc_inbound_message_get_timestamp(msg));

    json_builder_end_object(b);
    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    broadcast_sse_event(self, "message", json_str);
}

/* ------------------------------------------------------------------ */
/* Scheduled send callback                                             */
/* ------------------------------------------------------------------ */

static gboolean
on_scheduled_send_fire(gpointer user_data)
{
    ScheduledSend *ss = (ScheduledSend *)user_data;
    LcChannel     *ch;

    if (ss->self->channel_manager != NULL) {
        ch = lc_channel_manager_get_channel(
            ss->self->channel_manager, ss->channel_id);
        if (ch != NULL) {
            LcOutboundMessage *out;

            out = lc_outbound_message_new(
                ss->channel_id, ss->room_id, NULL,
                ss->body, NULL, ss->thread_id);
            lc_channel_send_message_async(ch, out, NULL, NULL, NULL);
            lc_outbound_message_free(out);
        }
    }

    g_hash_table_remove(ss->self->scheduled_sends,
                        GUINT_TO_POINTER(ss->source_id));
    return G_SOURCE_REMOVE;
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: health / ready (no auth)                         */
/* ------------------------------------------------------------------ */

static void
handle_health(SoupServer        *server,
              SoupServerMessage *msg,
              const char        *path,
              GHashTable        *query,
              gpointer           user_data)
{
    (void)server; (void)path; (void)query; (void)user_data;
    send_json_ok(msg, "ok");
}

static void
handle_ready(SoupServer        *server,
             SoupServerMessage *msg,
             const char        *path,
             GHashTable        *query,
             gpointer           user_data)
{
    LcApiServer *self = LC_API_SERVER(user_data);
    JsonBuilder *b;
    JsonNode    *root;
    g_autofree gchar *json_str = NULL;
    gboolean ready = TRUE;

    (void)server; (void)path; (void)query;

    if (self->channel_manager != NULL) {
        GList *clist, *it;

        clist = lc_channel_manager_list_channels(self->channel_manager);
        for (it = clist; it != NULL; it = it->next) {
            if (!lc_channel_is_connected(LC_CHANNEL(it->data))) {
                ready = FALSE;
                break;
            }
        }
        g_list_free(clist);
    }

    b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "ready");
    json_builder_add_boolean_value(b, ready);
    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, ready ? 200 : 503, json_str);
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: bridge tools (Since 0.21.0)                      */
/*                                                                     */
/* These wrap the bridge tool registry as a REST surface so that an    */
/* out-of-process MCP shim (clients/bridge-mcp) can fetch the live     */
/* tool inventory and dispatch tool calls without needing direct       */
/* access to the in-process LcBridgeToolRegistry.                       */
/*                                                                     */
/* Both endpoints are async on the bridge side (tools/list and         */
/* tools/call round-trip over a WebSocket).  We pause the libsoup3     */
/* message, do the async work, then unpause + send response.           */
/* ------------------------------------------------------------------ */

/* No pointer to the server: an answer can arrive after it was freed, since
 * the call keeps the bridge alive and not the server (VENTURE #1002). */
typedef struct
{
    SoupServerMessage *msg;          /* ref'd: see _new below */
} BridgeReqCtx;

static BridgeReqCtx *
bridge_req_ctx_new(SoupServerMessage *msg)
{
    BridgeReqCtx *ctx = g_new0(BridgeReqCtx, 1);
    ctx->msg = g_object_ref(msg);
    return ctx;
}

static void
bridge_req_ctx_free(gpointer data)
{
    BridgeReqCtx *ctx = data;
    if (ctx == NULL) return;
    g_clear_object(&ctx->msg);
    g_free(ctx);
}

static void
on_bridge_tools_list_done(GObject      *source,
                          GAsyncResult *result,
                          gpointer      user_data)
{
    BridgeReqCtx *ctx   = user_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonBuilder) b = json_builder_new();
    g_autofree gchar *json_str = NULL;
    GList *tools;
    GList *it;

    /* The registry is a boxed type, so the task has no source object, and
     * the finish does not need it. */
    (void) source;
    tools = lc_bridge_tool_registry_list_tools_live_finish(NULL, result,
                                                           &error);
    if (error != NULL)
    {
        send_json_error(ctx->msg, 500, error->message);
        soup_server_message_unpause(ctx->msg);
        bridge_req_ctx_free(ctx);
        return;
    }

    json_builder_begin_object(b);
    json_builder_set_member_name(b, "tools");
    json_builder_begin_array(b);
    for (it = tools; it != NULL; it = it->next)
    {
        LcBridgeToolInfo *info = it->data;
        g_autofree gchar *qname =
            lc_bridge_tool_info_get_qualified_name(info);
        const gchar *desc =
            lc_bridge_tool_info_get_description(info);
        JsonObject *schema =
            lc_bridge_tool_info_get_input_schema(info);

        json_builder_begin_object(b);
        json_builder_set_member_name(b, "name");
        json_builder_add_string_value(b, qname);
        json_builder_set_member_name(b, "bridge_id");
        json_builder_add_string_value(b,
            lc_bridge_tool_info_get_bridge_id(info));
        json_builder_set_member_name(b, "endpoint_id");
        json_builder_add_string_value(b,
            lc_bridge_tool_info_get_endpoint_id(info));
        json_builder_set_member_name(b, "tool_name");
        json_builder_add_string_value(b,
            lc_bridge_tool_info_get_tool_name(info));
        if (desc != NULL)
        {
            json_builder_set_member_name(b, "description");
            json_builder_add_string_value(b, desc);
        }
        if (schema != NULL)
        {
            JsonNode *sn = json_node_new(JSON_NODE_OBJECT);
            json_node_set_object(sn, schema);
            json_builder_set_member_name(b, "input_schema");
            json_builder_add_value(b, sn);
        }
        json_builder_end_object(b);
    }
    json_builder_end_array(b);
    json_builder_end_object(b);

    {
        JsonNode *root = json_builder_get_root(b);
        json_str = json_node_to_string(root);
        json_node_unref(root);
    }
    send_json_response(ctx->msg, 200, json_str);
    soup_server_message_unpause(ctx->msg);

    g_list_free_full(tools, (GDestroyNotify) lc_bridge_tool_info_free);
    bridge_req_ctx_free(ctx);
}

static void
handle_bridge_tools_list(LcApiServer *self, SoupServerMessage *msg)
{
    BridgeReqCtx *ctx;

    if (self->bridge_registry == NULL)
    {
        send_json_error(msg, 503,
                        "Bridge subsystem not enabled (no registry)");
        return;
    }

    soup_server_message_pause(msg);
    ctx = bridge_req_ctx_new(msg);
    lc_bridge_tool_registry_list_tools_live_async(
        self->bridge_registry, NULL, on_bridge_tools_list_done, ctx);
}

static void
on_bridge_tools_call_done(GObject      *source,
                          GAsyncResult *result,
                          gpointer      user_data)
{
    BridgeReqCtx *ctx = user_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonNode) response = NULL;
    g_autofree gchar *json_str = NULL;

    response = lc_bridge_call_mcp_finish(LC_BRIDGE(source), result, &error);
    if (error != NULL || response == NULL)
    {
        send_json_error(ctx->msg, 502,
                        error ? error->message : "no response from bridge");
        soup_server_message_unpause(ctx->msg);
        bridge_req_ctx_free(ctx);
        return;
    }

    json_str = json_node_to_string(response);
    send_json_response(ctx->msg, 200, json_str);
    soup_server_message_unpause(ctx->msg);
    bridge_req_ctx_free(ctx);
}

static void
handle_bridge_tools_call(LcApiServer *self, SoupServerMessage *msg)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonNode    *root;
    JsonObject  *body;
    const gchar *qualified;
    JsonObject  *arguments_obj = NULL;
    g_auto(GStrv) parts = NULL;
    const gchar *bridge_id;
    const gchar *endpoint_id;
    const gchar *tool_name;
    LcBridge    *bridge;
    g_autoptr(JsonNode) request = NULL;
    g_autoptr(JsonBuilder) b = NULL;
    BridgeReqCtx *ctx;

    if (self->bridge_registry == NULL)
    {
        send_json_error(msg, 503,
                        "Bridge subsystem not enabled (no registry)");
        return;
    }

    parser = parse_request_body(msg);
    if (parser == NULL)
    {
        send_json_error(msg, 400, "Invalid or missing JSON body");
        return;
    }
    root = json_parser_get_root(parser);
    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
    {
        send_json_error(msg, 400, "Body must be a JSON object");
        return;
    }
    body = json_node_get_object(root);
    if (!json_object_has_member(body, "name"))
    {
        send_json_error(msg, 400, "Missing 'name' field");
        return;
    }
    qualified = json_object_get_string_member(body, "name");
    if (qualified == NULL || qualified[0] == '\0')
    {
        send_json_error(msg, 400, "'name' must be a non-empty string");
        return;
    }
    if (json_object_has_member(body, "arguments"))
    {
        JsonNode *an = json_object_get_member(body, "arguments");
        if (an != NULL && JSON_NODE_HOLDS_OBJECT(an))
            arguments_obj = json_node_get_object(an);
    }

    /* Split "<bridge>__<endpoint>__<tool>". */
    parts = g_strsplit(qualified, "__", 3);
    if (parts == NULL || g_strv_length(parts) != 3)
    {
        send_json_error(msg, 400,
            "'name' must be qualified as <bridge>__<endpoint>__<tool>");
        return;
    }
    bridge_id   = parts[0];
    endpoint_id = parts[1];
    tool_name   = parts[2];

    bridge = lc_bridge_tool_registry_lookup_route(
        self->bridge_registry, qualified, NULL);
    if (bridge == NULL)
    {
        /* lookup_route only checks the bridge id prefix; verify the
         * exact bridge is connected too. */
        send_json_error(msg, 404,
            "No bridge matches this tool name");
        return;
    }

    /* Build a JSON-RPC tools/call request to forward. */
    b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "jsonrpc");
    json_builder_add_string_value(b, "2.0");
    json_builder_set_member_name(b, "id");
    {
        g_autofree gchar *id_str =
            g_strdup_printf("api-%" G_GINT64_FORMAT, g_get_monotonic_time());
        json_builder_add_string_value(b, id_str);
    }
    json_builder_set_member_name(b, "method");
    json_builder_add_string_value(b, "tools/call");
    json_builder_set_member_name(b, "params");
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "name");
    json_builder_add_string_value(b, tool_name);
    json_builder_set_member_name(b, "arguments");
    if (arguments_obj != NULL)
    {
        JsonNode *an = json_node_new(JSON_NODE_OBJECT);
        json_node_set_object(an, arguments_obj);
        json_builder_add_value(b, an);
    }
    else
    {
        json_builder_begin_object(b);
        json_builder_end_object(b);
    }
    json_builder_end_object(b);
    json_builder_end_object(b);
    request = json_builder_get_root(b);

    soup_server_message_pause(msg);
    ctx = bridge_req_ctx_new(msg);
    lc_bridge_call_mcp_async(bridge, endpoint_id, request, NULL,
                              on_bridge_tools_call_done, ctx);

    /* Suppress -Wunused on the split components we already used. */
    (void) bridge_id;
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: status / stats                                   */
/* ------------------------------------------------------------------ */

static void
handle_status(LcApiServer *self, SoupServerMessage *msg)
{
    JsonBuilder *b;
    JsonNode    *root;
    g_autofree gchar *json_str = NULL;
    gint64 now, uptime;
    guint ch_total = 0, ch_connected = 0, sessions = 0;
    guint inflight = 0;

    now = g_get_real_time() / G_USEC_PER_SEC;
    uptime = now - self->start_time;

    if (self->channel_manager != NULL) {
        GList *cl, *it;
        cl = lc_channel_manager_list_channels(self->channel_manager);
        for (it = cl; it != NULL; it = it->next) {
            ch_total++;
            if (lc_channel_is_connected(LC_CHANNEL(it->data)))
                ch_connected++;
        }
        g_list_free(cl);
    }

    if (self->session_manager != NULL)
        sessions = lc_session_manager_get_count(self->session_manager);

    if (self->message_tracker != NULL)
        inflight = lc_message_tracker_get_count(self->message_tracker);

    b = json_builder_new();
    json_builder_begin_object(b);

    json_builder_set_member_name(b, "uptime_seconds");
    json_builder_add_int_value(b, uptime);
    json_builder_set_member_name(b, "version");
    json_builder_add_string_value(b, LC_GIT_SHA);
    json_builder_set_member_name(b, "sessions");
    json_builder_add_int_value(b, (gint64)sessions);
    json_builder_set_member_name(b, "channels_connected");
    json_builder_add_int_value(b, (gint64)ch_connected);
    json_builder_set_member_name(b, "channels_total");
    json_builder_add_int_value(b, (gint64)ch_total);
    json_builder_set_member_name(b, "messages_inflight");
    json_builder_add_int_value(b, (gint64)inflight);

    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

static void
handle_stats(LcApiServer *self, SoupServerMessage *msg)
{
    JsonBuilder *b;
    JsonNode    *root;
    g_autofree gchar *json_str = NULL;
    gint64  now, uptime;
    guint   sess_idle = 0, sess_proc = 0, sess_err = 0;
    guint   ch_total = 0, ch_connected = 0;
    guint   cron_count = 0, cmd_count = 0, plugin_count = 0;
    const gchar *db_provider = "sqlite";

    now = g_get_real_time() / G_USEC_PER_SEC;
    uptime = now - self->start_time;

    if (self->session_manager != NULL) {
        GList *slist, *it;
        slist = lc_session_manager_list_sessions(self->session_manager);
        for (it = slist; it != NULL; it = it->next) {
            LcSessionState st = lc_session_get_state(LC_SESSION(it->data));
            if (st == LC_SESSION_STATE_IDLE)         sess_idle++;
            else if (st == LC_SESSION_STATE_PROCESSING) sess_proc++;
            else if (st == LC_SESSION_STATE_ERROR)      sess_err++;
        }
        g_list_free(slist);
    }

    if (self->channel_manager != NULL) {
        GList *cl, *it;
        cl = lc_channel_manager_list_channels(self->channel_manager);
        for (it = cl; it != NULL; it = it->next) {
            ch_total++;
            if (lc_channel_is_connected(LC_CHANNEL(it->data)))
                ch_connected++;
        }
        g_list_free(cl);
    }

    if (self->config != NULL) {
        GPtrArray *cj = lc_config_get_cron_jobs(self->config);
        GPtrArray *cd = lc_config_get_commands(self->config);
        const gchar *dbp = lc_config_get_database_provider(self->config);

        if (cj != NULL) cron_count = cj->len;
        if (cd != NULL) cmd_count  = cd->len;
        if (dbp != NULL) db_provider = dbp;
    }

    b = json_builder_new();
    json_builder_begin_object(b);

    json_builder_set_member_name(b, "uptime_seconds");
    json_builder_add_int_value(b, uptime);

    json_builder_set_member_name(b, "sessions");
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "idle");
    json_builder_add_int_value(b, (gint64)sess_idle);
    json_builder_set_member_name(b, "processing");
    json_builder_add_int_value(b, (gint64)sess_proc);
    json_builder_set_member_name(b, "error");
    json_builder_add_int_value(b, (gint64)sess_err);
    json_builder_set_member_name(b, "total");
    json_builder_add_int_value(b, (gint64)(sess_idle + sess_proc + sess_err));
    json_builder_end_object(b);

    json_builder_set_member_name(b, "channels");
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "connected");
    json_builder_add_int_value(b, (gint64)ch_connected);
    json_builder_set_member_name(b, "total");
    json_builder_add_int_value(b, (gint64)ch_total);
    json_builder_end_object(b);

    json_builder_set_member_name(b, "cron_jobs");
    json_builder_add_int_value(b, (gint64)cron_count);
    json_builder_set_member_name(b, "commands");
    json_builder_add_int_value(b, (gint64)cmd_count);
    json_builder_set_member_name(b, "plugins");
    json_builder_add_int_value(b, (gint64)plugin_count);
    json_builder_set_member_name(b, "database_provider");
    json_builder_add_string_value(b, db_provider);
    json_builder_set_member_name(b, "messages_inflight");
    json_builder_add_int_value(b, (gint64)(
        self->message_tracker ?
            lc_message_tracker_get_count(self->message_tracker) : 0));

    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: channels                                         */
/* ------------------------------------------------------------------ */

static void
handle_channels(LcApiServer *self, SoupServerMessage *msg)
{
    JsonBuilder *b;
    JsonNode    *root;
    g_autofree gchar *json_str = NULL;

    b = json_builder_new();
    json_builder_begin_array(b);

    if (self->channel_manager != NULL) {
        GList *cl, *it;
        cl = lc_channel_manager_list_channels(self->channel_manager);
        for (it = cl; it != NULL; it = it->next) {
            LcChannel *ch = LC_CHANNEL(it->data);

            json_builder_begin_object(b);
            json_builder_set_member_name(b, "id");
            json_builder_add_string_value(b, lc_channel_get_id(ch));
            json_builder_set_member_name(b, "display_name");
            json_builder_add_string_value(b,
                lc_channel_get_display_name(ch));
            json_builder_set_member_name(b, "connected");
            json_builder_add_boolean_value(b,
                lc_channel_is_connected(ch));

            if (LC_IS_HEALTH_MONITOR(ch)) {
                LcHealthStatus hs;

                hs = lc_health_monitor_get_status(
                    LC_HEALTH_MONITOR(ch));
                json_builder_set_member_name(b, "health_status");
                json_builder_add_int_value(b, (gint64)hs);
                json_builder_set_member_name(b, "health_message");
                json_builder_add_string_value(b,
                    lc_health_monitor_get_status_message(
                        LC_HEALTH_MONITOR(ch)));
            }

            json_builder_end_object(b);
        }
        g_list_free(cl);
    }

    json_builder_end_array(b);
    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: sessions                                         */
/* ------------------------------------------------------------------ */

/*
 * bound_sees:
 * @bound: (nullable): the session a key is bound to, from
 *   lc_api_key_get_session_key()
 * @session_key: (nullable): the session a record belongs to
 *
 * Whether a key bound to @bound may see a record of @session_key: an
 * unbound key sees everything, a bound one only its own session
 * (VENTURE #884).  Only the inbox honoured the binding, so a key minted
 * for one agent session -- and handed to that session's own CLI in its
 * .mcp.json -- read every other session's messages, audit rows and
 * subagent output.  Every read handler that lists per-session records
 * asks this, and answers an off-session lookup as not found.
 */
static gboolean
bound_sees(
    const gchar *bound,
    const gchar *session_key
){
    return bound == NULL || g_strcmp0(bound, session_key) == 0;
}

static void
handle_sessions_list(LcApiServer *self, SoupServerMessage *msg,
                     const gchar *bound)
{
    JsonBuilder *b;
    JsonNode    *root;
    g_autofree gchar *json_str = NULL;

    b = json_builder_new();
    json_builder_begin_array(b);

    if (self->session_manager != NULL) {
        GList *slist, *it;
        slist = lc_session_manager_list_sessions(self->session_manager);
        for (it = slist; it != NULL; it = it->next) {
            LcSession *s = LC_SESSION(it->data);

            if (!bound_sees(bound, lc_session_get_session_key(s)))
                continue;

            json_builder_begin_object(b);
            json_builder_set_member_name(b, "key");
            json_builder_add_string_value(b,
                lc_session_get_session_key(s));
            json_builder_set_member_name(b, "state");
            json_builder_add_int_value(b,
                (gint64)lc_session_get_state(s));
            json_builder_set_member_name(b, "model");
            json_builder_add_string_value(b,
                lc_session_get_model(s));
            json_builder_set_member_name(b, "queue_length");
            json_builder_add_int_value(b,
                (gint64)lc_session_get_queue_length(s));
            json_builder_set_member_name(b, "last_activity");
            json_builder_add_int_value(b,
                lc_session_get_last_activity(s));
            json_builder_set_member_name(b, "sender");
            json_builder_add_string_value(b,
                lc_session_get_sender(s));
            json_builder_set_member_name(b, "channel");
            json_builder_add_string_value(b,
                lc_session_get_channel(s));
            json_builder_set_member_name(b, "room");
            json_builder_add_string_value(b,
                lc_session_get_room(s));
            json_builder_end_object(b);
        }
        g_list_free(slist);
    }

    json_builder_end_array(b);
    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

static void
handle_sessions_get(LcApiServer *self, SoupServerMessage *msg,
                    const gchar *session_key, const gchar *bound)
{
    LcSession   *s;
    JsonBuilder *b;
    JsonNode    *root;
    g_autofree gchar *json_str = NULL;

    if (self->session_manager == NULL) {
        send_json_error(msg, 404, "Session manager not available");
        return;
    }

    /* off-session is not found, as the inbox answers (#884) */
    s = bound_sees(bound, session_key)
        ? lc_session_manager_get(self->session_manager, session_key)
        : NULL;
    if (s == NULL) {
        send_json_error(msg, 404, "Session not found");
        return;
    }

    b = json_builder_new();
    json_builder_begin_object(b);

    json_builder_set_member_name(b, "key");
    json_builder_add_string_value(b, lc_session_get_session_key(s));
    json_builder_set_member_name(b, "state");
    json_builder_add_int_value(b, (gint64)lc_session_get_state(s));
    json_builder_set_member_name(b, "model");
    json_builder_add_string_value(b, lc_session_get_model(s));
    json_builder_set_member_name(b, "queue_length");
    json_builder_add_int_value(b,
        (gint64)lc_session_get_queue_length(s));
    json_builder_set_member_name(b, "last_activity");
    json_builder_add_int_value(b, lc_session_get_last_activity(s));
    json_builder_set_member_name(b, "sender");
    json_builder_add_string_value(b, lc_session_get_sender(s));
    json_builder_set_member_name(b, "channel");
    json_builder_add_string_value(b, lc_session_get_channel(s));
    json_builder_set_member_name(b, "room");
    json_builder_add_string_value(b, lc_session_get_room(s));
    json_builder_set_member_name(b, "ai_session_id");
    json_builder_add_string_value(b,
        lc_session_get_ai_session_id(s));

    json_builder_end_object(b);
    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

static void
handle_sessions_delete_history(LcApiServer *self,
                               SoupServerMessage *msg,
                               const gchar *session_key)
{
    if (self->session_manager == NULL) {
        send_json_error(msg, 404, "Session manager not available");
        return;
    }

    lc_session_manager_archive_session(self->session_manager,
                                       session_key);
    send_json_ok(msg, "archived");
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: messages                                         */
/* ------------------------------------------------------------------ */

static void
handle_messages(LcApiServer *self, SoupServerMessage *msg,
                const gchar *bound)
{
    JsonBuilder *b;
    JsonNode    *root;
    g_autofree gchar *json_str = NULL;

    b = json_builder_new();
    json_builder_begin_array(b);

    if (self->message_tracker != NULL) {
        GList *mlist, *it;
        mlist = lc_message_tracker_list(self->message_tracker);
        for (it = mlist; it != NULL; it = it->next) {
            LcTrackedMessage *tm = (LcTrackedMessage *)it->data;

            if (!bound_sees(bound, lc_tracked_message_get_session_key(tm)))
                continue;

            json_builder_begin_object(b);
            json_builder_set_member_name(b, "id");
            json_builder_add_string_value(b,
                lc_tracked_message_get_id(tm));
            json_builder_set_member_name(b, "session_key");
            json_builder_add_string_value(b,
                lc_tracked_message_get_session_key(tm));
            json_builder_set_member_name(b, "channel");
            json_builder_add_string_value(b,
                lc_tracked_message_get_channel(tm));
            json_builder_set_member_name(b, "room");
            json_builder_add_string_value(b,
                lc_tracked_message_get_room(tm));
            json_builder_set_member_name(b, "sender");
            json_builder_add_string_value(b,
                lc_tracked_message_get_sender(tm));
            json_builder_set_member_name(b, "body_preview");
            json_builder_add_string_value(b,
                lc_tracked_message_get_body_preview(tm));
            json_builder_set_member_name(b, "received_at");
            json_builder_add_int_value(b,
                lc_tracked_message_get_received_at(tm));
            json_builder_end_object(b);
        }
        g_list_free_full(mlist, (GDestroyNotify)lc_tracked_message_free);
    }

    json_builder_end_array(b);
    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: cron                                             */
/* ------------------------------------------------------------------ */

static void
handle_cron_list(LcApiServer *self, SoupServerMessage *msg)
{
    JsonBuilder *b;
    JsonNode    *root;
    g_autofree gchar *json_str = NULL;

    b = json_builder_new();
    json_builder_begin_array(b);

    if (self->config != NULL) {
        GPtrArray *jobs = lc_config_get_cron_jobs(self->config);
        if (jobs != NULL) {
            guint i;
            for (i = 0; i < jobs->len; i++) {
                const LcCronJob *j;

                j = (const LcCronJob *)g_ptr_array_index(jobs, i);

                json_builder_begin_object(b);
                json_builder_set_member_name(b, "name");
                json_builder_add_string_value(b,
                    lc_cron_job_get_name(j));
                json_builder_set_member_name(b, "enabled");
                json_builder_add_boolean_value(b,
                    lc_cron_job_get_enabled(j));
                json_builder_set_member_name(b, "interval_seconds");
                json_builder_add_int_value(b,
                    (gint64)lc_cron_job_get_interval_seconds(j));

                if (lc_cron_job_get_schedule(j) != NULL) {
                    json_builder_set_member_name(b, "schedule");
                    json_builder_add_string_value(b,
                        lc_cron_job_get_schedule(j));
                }

                json_builder_set_member_name(b, "payload_kind");
                json_builder_add_int_value(b,
                    (gint64)lc_cron_job_get_payload_kind(j));
                json_builder_end_object(b);
            }
        }
    }

    json_builder_end_array(b);
    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

static void
handle_cron_run(LcApiServer *self, SoupServerMessage *msg,
                const gchar *job_name)
{
    GList *jobs;
    GList *it;
    gboolean found = FALSE;

    if (self->cron_scheduler == NULL) {
        send_json_error(msg, 404, "Cron scheduler not available");
        return;
    }

    jobs = lc_cron_scheduler_list_jobs(self->cron_scheduler);
    for (it = jobs; it != NULL; it = it->next) {
        LcCronJob *j = (LcCronJob *)it->data;

        if (g_str_equal(lc_cron_job_get_name(j), job_name)) {
            /* Re-emit the job-triggered signal to fire it */
            g_signal_emit_by_name(self->cron_scheduler,
                                  "job-triggered", j);
            found = TRUE;
            break;
        }
    }
    g_list_free(jobs);

    if (found)
        send_json_ok(msg, "triggered");
    else
        send_json_error(msg, 404, "Cron job not found");
}

/*
 * prometheus_escape_label:
 *
 * Escapes a Prometheus label value per the exposition format: backslash,
 * double quote and newline.  Endpoint paths are derived from request
 * URLs, so they are attacker-influenced and must never be interpolated
 * raw — an unescaped quote would let a caller forge extra labels or
 * whole metric lines in the scrape output.
 *
 * Returns: (transfer full): the escaped value
 */
static gchar *
prometheus_escape_label(const gchar *value)
{
    GString *out;

    if (value == NULL)
        return g_strdup("");

    out = g_string_new(NULL);
    for (; *value != '\0'; value++) {
        switch (*value) {
        case '\\': g_string_append(out, "\\\\"); break;
        case '"':  g_string_append(out, "\\\""); break;
        case '\n': g_string_append(out, "\\n");  break;
        default:   g_string_append_c(out, *value); break;
        }
    }
    return g_string_free(out, FALSE);
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: skills (Since 0.24.0)                            */
/* ------------------------------------------------------------------ */

static const gchar *
skill_payload_kind_string(LcSkillPayloadKind kind)
{
    switch (kind) {
    case LC_SKILL_PAYLOAD_SHELL:     return "shell";
    case LC_SKILL_PAYLOAD_AI_PROMPT: return "ai_prompt";
    case LC_SKILL_PAYLOAD_NONE:      break;
    }
    return "none";
}

/*
 * Aggregates skill_runs into per-skill counts so the listing can show a
 * hit rate without a second round trip.  Returns NULL when there is no
 * database, in which case the caller simply omits the stats.
 */
static GHashTable *
skill_run_counts(LcApiServer *self)
{
    g_autoptr(GPtrArray) runs = NULL;
    GHashTable          *counts;
    guint                i;

    if (self->database == NULL || !lc_database_is_open(self->database))
        return NULL;

    runs = lc_database_query_skill_runs(self->database, NULL, NULL, 0, 0,
                                        NULL);
    if (runs == NULL)
        return NULL;

    counts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    for (i = 0; i < runs->len; i++) {
        LcDbSkillRun *r = g_ptr_array_index(runs, i);
        gpointer      existing;

        if (r->skill_name == NULL)
            continue;

        existing = g_hash_table_lookup(counts, r->skill_name);
        g_hash_table_replace(counts, g_strdup(r->skill_name),
                             GSIZE_TO_POINTER(GPOINTER_TO_SIZE(existing) + 1));
    }

    return counts;
}

static void
handle_skills_list(LcApiServer *self, SoupServerMessage *msg)
{
    g_autoptr(GHashTable) counts = NULL;
    GPtrArray            *skills;
    JsonBuilder          *b;
    JsonNode             *root;
    g_autofree gchar     *json_str = NULL;
    guint                 i;

    if (self->skill_manager == NULL) {
        send_json_error(msg, 503, "Skill manager not available");
        return;
    }

    skills = lc_skill_manager_get_skills(self->skill_manager);
    counts = skill_run_counts(self);

    b = json_builder_new();
    json_builder_begin_array(b);

    for (i = 0; skills != NULL && i < skills->len; i++) {
        const LcSkill *skill = g_ptr_array_index(skills, i);
        GStrv          triggers;

        json_builder_begin_object(b);

        json_builder_set_member_name(b, "name");
        json_builder_add_string_value(b, lc_skill_get_name(skill));

        json_builder_set_member_name(b, "description");
        json_builder_add_string_value(b,
            lc_skill_get_description(skill) != NULL
                ? lc_skill_get_description(skill) : "");

        json_builder_set_member_name(b, "filepath");
        json_builder_add_string_value(b,
            lc_skill_get_filepath(skill) != NULL
                ? lc_skill_get_filepath(skill) : "");

        json_builder_set_member_name(b, "payload_kind");
        json_builder_add_string_value(b,
            skill_payload_kind_string(lc_skill_get_payload_kind(skill)));

        json_builder_set_member_name(b, "executable");
        json_builder_add_boolean_value(b, lc_skill_is_executable(skill));

        json_builder_set_member_name(b, "triggers");
        json_builder_begin_array(b);
        triggers = lc_skill_get_triggers(skill);
        if (triggers != NULL) {
            guint ti;
            for (ti = 0; triggers[ti] != NULL; ti++)
                json_builder_add_string_value(b, triggers[ti]);
        }
        json_builder_end_array(b);

        if (counts != NULL) {
            gpointer c = g_hash_table_lookup(counts,
                                             lc_skill_get_name(skill));
            json_builder_set_member_name(b, "run_count");
            json_builder_add_int_value(b,
                (gint64)GPOINTER_TO_SIZE(c));
        }

        json_builder_end_object(b);
    }

    json_builder_end_array(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

static void
handle_skill_runs(LcApiServer       *self,
                  SoupServerMessage *msg,
                  const gchar       *skill_name,
                  const gchar       *bound)
{
    g_autoptr(GPtrArray) runs = NULL;
    g_autoptr(GError)    error = NULL;
    JsonBuilder         *b;
    JsonNode            *root;
    g_autofree gchar    *json_str = NULL;
    guint                i;

    if (self->database == NULL || !lc_database_is_open(self->database)) {
        send_json_error(msg, 503, "Database not available");
        return;
    }

    runs = lc_database_query_skill_runs(self->database, skill_name, NULL,
                                        0, 200, &error);
    if (runs == NULL) {
        send_json_error(msg, 500,
            error != NULL ? error->message : "Cannot query skill runs");
        return;
    }

    b = json_builder_new();
    json_builder_begin_array(b);

    for (i = 0; i < runs->len; i++) {
        LcDbSkillRun *r = g_ptr_array_index(runs, i);

        if (!bound_sees(bound, r->session_key))
            continue;

        json_builder_begin_object(b);
        json_builder_set_member_name(b, "recorded_at");
        json_builder_add_int_value(b, r->recorded_at);
        json_builder_set_member_name(b, "skill_name");
        json_builder_add_string_value(b,
            r->skill_name != NULL ? r->skill_name : "");
        json_builder_set_member_name(b, "trigger_matched");
        json_builder_add_string_value(b,
            r->trigger_matched != NULL ? r->trigger_matched : "");
        json_builder_set_member_name(b, "outcome");
        json_builder_add_string_value(b,
            r->outcome != NULL ? r->outcome : "");
        json_builder_set_member_name(b, "channel");
        json_builder_add_string_value(b,
            r->channel != NULL ? r->channel : "");
        json_builder_set_member_name(b, "room");
        json_builder_add_string_value(b, r->room != NULL ? r->room : "");
        json_builder_end_object(b);
    }

    json_builder_end_array(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

/* Defined with the subagent handlers below; handle_skill_run needs it
 * to gate shell-payload skills. */
static gboolean subagent_available(LcApiServer *self,
                                   SoupServerMessage *msg);

/* ------------------------------------------------------------------ */
/* Endpoint handlers: whoami (Since 0.25.0)                            */
/* ------------------------------------------------------------------ */

/*
 * A caller cannot otherwise discover what its own key is allowed to do:
 * every other endpoint answers "403" or "here is the data", so probing
 * the surface means deliberately triggering failures.  An MCP server in
 * particular wants this at startup, to advertise only the tools its key
 * can actually use.
 */
static void
handle_whoami(LcApiServer *self, SoupServerMessage *msg,
              const LcApiKey *ak)
{
    JsonBuilder      *b;
    JsonNode         *root;
    g_autofree gchar *json_str = NULL;
    GStrv             scopes;
    gsize             i;

    b = json_builder_new();
    json_builder_begin_object(b);

    json_builder_set_member_name(b, "name");
    json_builder_add_string_value(b, null_str(lc_api_key_get_name(ak)));

    json_builder_set_member_name(b, "scopes");
    json_builder_begin_array(b);
    scopes = lc_api_key_get_scopes(ak);
    for (i = 0; scopes != NULL && scopes[i] != NULL; i++)
        json_builder_add_string_value(b, scopes[i]);
    json_builder_end_array(b);

    /* Capability summary, so a client does not have to reimplement the
     * wildcard rule to know what it can call. */
    json_builder_set_member_name(b, "can");
    json_builder_begin_object(b);
    {
        static const gchar * const checked[] = {
            "read", "send", "broadcast", "inject", "sessions.manage",
            "cron.run", "aliases.manage", "metrics", "admin",
            "bridge.read", "bridge.invoke", "subagent.read",
            "subagent.dispatch", "costs", "skills.run",
            "inbox.read", "inbox.write", "rooms.create", NULL
        };
        gsize c;

        for (c = 0; checked[c] != NULL; c++) {
            json_builder_set_member_name(b, checked[c]);
            json_builder_add_boolean_value(b,
                lc_api_key_has_scope(ak, checked[c]));
        }
    }
    json_builder_end_object(b);

    json_builder_set_member_name(b, "session_key");
    json_builder_add_string_value(b,
        null_str(lc_api_key_get_session_key(ak)));

    json_builder_set_member_name(b, "server_version");
    json_builder_add_string_value(b, LC_GIT_SHA);

    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: audit (Since 0.25.0)                             */
/* ------------------------------------------------------------------ */

static void
handle_audit_query(LcApiServer *self, SoupServerMessage *msg,
                   GHashTable *query, const gchar *bound)
{
    g_autoptr(GPtrArray) rows  = NULL;
    g_autoptr(GError)    error = NULL;
    JsonBuilder         *b;
    JsonNode            *root;
    g_autofree gchar    *json_str = NULL;
    const gchar         *action = NULL, *channel = NULL, *sender = NULL;
    gint64               since = 0;
    gint                 limit = 200;
    guint                i;

    if (self->database == NULL || !lc_database_is_open(self->database)) {
        send_json_error(msg, 503, "Database not available");
        return;
    }

    if (query != NULL) {
        const gchar *v;

        action  = g_hash_table_lookup(query, "action");
        channel = g_hash_table_lookup(query, "channel");
        sender  = g_hash_table_lookup(query, "sender");

        v = g_hash_table_lookup(query, "since");
        if (v != NULL)
            since = g_ascii_strtoll(v, NULL, 10);

        v = g_hash_table_lookup(query, "limit");
        if (v != NULL) {
            limit = (gint)g_ascii_strtoll(v, NULL, 10);
            /* Clamp rather than honour: the audit log is unbounded and
             * an unclamped limit turns one request into a heap spike. */
            if (limit <= 0 || limit > 1000)
                limit = 200;
        }
    }

    rows = lc_database_query_audit(self->database, action, channel, sender,
                                   since, limit, &error);
    if (rows == NULL) {
        send_json_error(msg, 500,
            error != NULL ? error->message : "Cannot query audit log");
        return;
    }

    b = json_builder_new();
    json_builder_begin_array(b);

    for (i = 0; i < rows->len; i++) {
        LcDbAuditEntry *e = g_ptr_array_index(rows, i);

        /* a bound key reads its own session's rows of the page (#884) */
        if (!bound_sees(bound, e->session_key))
            continue;

        json_builder_begin_object(b);
        json_builder_set_member_name(b, "id");
        json_builder_add_int_value(b, e->id);
        json_builder_set_member_name(b, "timestamp");
        json_builder_add_int_value(b, e->timestamp);
        json_builder_set_member_name(b, "action");
        json_builder_add_string_value(b, null_str(e->action));
        json_builder_set_member_name(b, "channel");
        json_builder_add_string_value(b, null_str(e->channel));
        json_builder_set_member_name(b, "room");
        json_builder_add_string_value(b, null_str(e->room));
        json_builder_set_member_name(b, "sender");
        json_builder_add_string_value(b, null_str(e->sender));
        json_builder_set_member_name(b, "session_key");
        json_builder_add_string_value(b, null_str(e->session_key));
        json_builder_set_member_name(b, "detail");
        json_builder_add_string_value(b, null_str(e->detail));
        json_builder_end_object(b);
    }

    json_builder_end_array(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: skill run (Since 0.25.0)                         */
/* ------------------------------------------------------------------ */

/*
 * POST /api/v1/skills/{name}/run
 *
 * The `skills.run` scope has been documented since 0.24.0 but nothing
 * checked it, because nothing could run a skill over REST.  This is that
 * endpoint.
 *
 * A shell-payload skill is arbitrary command execution, so it goes
 * through the subagent -- the same job machinery, the same audit trail,
 * the same reap semantics -- rather than spawning inline off the HTTP
 * thread.  It is additionally gated on `skills.execution.enabled`, which
 * defaults off precisely because anything dropped into the watched
 * skills directory is loaded automatically.
 */
static void
handle_skill_run(LcApiServer *self, SoupServerMessage *msg,
                 const gchar *skill_name)
{
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(GError)     error  = NULL;
    g_autofree gchar     *job_id = NULL;
    g_autofree gchar     *json_str = NULL;
    const LcSkill        *skill;
    LcSkillPayloadKind    kind;
    const gchar          *payload;
    const gchar          *channel = NULL, *room = NULL, *thread = NULL;
    const gchar          *session_key = NULL;
    JsonBuilder          *b;
    JsonNode             *root;

    if (self->skill_manager == NULL) {
        send_json_error(msg, 503, "Skill manager not available");
        return;
    }

    skill = lc_skill_manager_get_skill_by_name(self->skill_manager,
                                               skill_name);
    if (skill == NULL) {
        send_json_error(msg, 404, "Skill not found");
        return;
    }

    if (!lc_skill_is_executable(skill)) {
        send_json_error(msg, 409,
            "Skill declares no executable payload");
        return;
    }

    /* Routing metadata is optional; the body may be absent entirely. */
    parser = parse_request_body(msg);
    if (parser != NULL) {
        JsonNode *rin = json_parser_get_root(parser);

        if (rin != NULL && JSON_NODE_HOLDS_OBJECT(rin)) {
            JsonObject *obj = json_node_get_object(rin);

            channel     = json_object_get_string_member_with_default(
                obj, "channel", NULL);
            room        = json_object_get_string_member_with_default(
                obj, "room", NULL);
            thread      = json_object_get_string_member_with_default(
                obj, "thread", NULL);
            session_key = json_object_get_string_member_with_default(
                obj, "session_key", NULL);
        }
    }

    kind    = lc_skill_get_payload_kind(skill);
    payload = lc_skill_get_payload(skill);

    if (kind == LC_SKILL_PAYLOAD_SHELL) {
        if (self->config == NULL ||
            !lc_config_get_skills_execution_enabled(self->config))
        {
            send_json_error(msg, 403,
                "Shell skill execution is disabled "
                "(set skills.execution.enabled)");
            return;
        }
        if (!subagent_available(self, msg))
            return;

        job_id = lc_subagent_dispatch_full(self->subagent, payload,
                                           skill_name, channel, room,
                                           thread, session_key, &error);
        if (job_id == NULL) {
            send_json_error(msg, 500,
                error != NULL ? error->message : "Dispatch failed");
            record_skill_run(self, skill_name, session_key, channel, room,
                             "api", "run-failed");
            return;
        }
        record_skill_run(self, skill_name, session_key, channel, room,
                         "api", "dispatched");
    } else {
        /* An AI-prompt skill has no side effect to perform here: the
         * caller is the thing holding a model.  Hand back the prompt and
         * record the activation so it shows up in skill history like any
         * other. */
        record_skill_run(self, skill_name, session_key, channel, room,
                         "api", "resolved");
    }

    b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "skill");
    json_builder_add_string_value(b, skill_name);
    json_builder_set_member_name(b, "payload_kind");
    json_builder_add_string_value(b,
        kind == LC_SKILL_PAYLOAD_SHELL ? "shell" : "ai_prompt");
    if (job_id != NULL) {
        json_builder_set_member_name(b, "job_id");
        json_builder_add_string_value(b, job_id);
        json_builder_set_member_name(b, "status");
        json_builder_add_string_value(b, "dispatched");
    } else {
        json_builder_set_member_name(b, "prompt");
        json_builder_add_string_value(b, null_str(payload));
        json_builder_set_member_name(b, "status");
        json_builder_add_string_value(b, "resolved");
    }
    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: inbox (Since 0.25.0)                             */
/* ------------------------------------------------------------------ */

static void
inbox_item_to_json(JsonBuilder *b, const LcDbInboxItem *it)
{
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "id");
    json_builder_add_int_value(b, it->id);
    json_builder_set_member_name(b, "created_at");
    json_builder_add_int_value(b, it->created_at);
    json_builder_set_member_name(b, "updated_at");
    json_builder_add_int_value(b, it->updated_at);
    json_builder_set_member_name(b, "session_key");
    json_builder_add_string_value(b, null_str(it->session_key));
    json_builder_set_member_name(b, "agent");
    json_builder_add_string_value(b, null_str(it->agent));
    json_builder_set_member_name(b, "kind");
    json_builder_add_string_value(b, null_str(it->kind));
    json_builder_set_member_name(b, "title");
    json_builder_add_string_value(b, null_str(it->title));
    json_builder_set_member_name(b, "body");
    json_builder_add_string_value(b, null_str(it->body));
    json_builder_set_member_name(b, "state");
    json_builder_add_string_value(b, null_str(it->state));
    json_builder_set_member_name(b, "priority");
    json_builder_add_string_value(b, null_str(it->priority));
    json_builder_set_member_name(b, "due_at");
    json_builder_add_int_value(b, it->due_at);
    json_builder_set_member_name(b, "links");
    json_builder_add_string_value(b, null_str(it->links));
    json_builder_set_member_name(b, "answered_at");
    json_builder_add_int_value(b, it->answered_at);
    json_builder_set_member_name(b, "answer");
    json_builder_add_string_value(b, null_str(it->answer));
    json_builder_end_object(b);
}

static gboolean
inbox_db_ready(LcApiServer *self, SoupServerMessage *msg)
{
    if (self->database == NULL || !lc_database_is_open(self->database)) {
        send_json_error(msg, 503, "Database not available");
        return FALSE;
    }
    return TRUE;
}

/*
 * Build the "you gave me something that is not in the vocabulary"
 * message.  Listing the accepted values beats "invalid kind", because
 * the caller is usually a model that will otherwise guess again.
 */
static gchar *
inbox_vocab_error(const gchar *field, const gchar * const *vocab)
{
    g_autofree gchar *joined = g_strjoinv(", ", (GStrv)vocab);

    return g_strdup_printf("Invalid %s; expected one of: %s", field, joined);
}

static void
handle_inbox_list(LcApiServer *self, SoupServerMessage *msg,
                  GHashTable *query, const LcApiKey *ak)
{
    g_autoptr(GPtrArray) rows  = NULL;
    g_autoptr(GError)    error = NULL;
    JsonBuilder         *b;
    JsonNode            *root;
    g_autofree gchar    *json_str = NULL;
    const gchar         *state = NULL, *kind = NULL, *session_key = NULL;
    gint64               since = 0;
    gint                 limit = 200;
    guint                i;

    if (!inbox_db_ready(self, msg))
        return;

    if (query != NULL) {
        const gchar *v;

        state       = g_hash_table_lookup(query, "state");
        kind        = g_hash_table_lookup(query, "kind");
        session_key = g_hash_table_lookup(query, "session_key");

        v = g_hash_table_lookup(query, "since");
        if (v != NULL)
            since = g_ascii_strtoll(v, NULL, 10);

        v = g_hash_table_lookup(query, "limit");
        if (v != NULL) {
            limit = (gint)g_ascii_strtoll(v, NULL, 10);
            if (limit <= 0 || limit > 1000)
                limit = 200;
        }
    }

    if (state != NULL && !lc_inbox_state_is_valid(state)) {
        g_autofree gchar *m = inbox_vocab_error("state", lc_inbox_states(NULL));
        send_json_error(msg, 400, m);
        return;
    }
    if (kind != NULL && !lc_inbox_kind_is_valid(kind)) {
        g_autofree gchar *m = inbox_vocab_error("kind", lc_inbox_kinds(NULL));
        send_json_error(msg, 400, m);
        return;
    }

    /* A session-bound key sees only its own items, and cannot widen the
     * filter by passing someone else's session_key. */
    if (lc_api_key_get_session_key(ak) != NULL)
        session_key = lc_api_key_get_session_key(ak);

    rows = lc_database_query_inbox_items(self->database, state, kind,
                                         session_key, since, limit, &error);
    if (rows == NULL) {
        send_json_error(msg, 500,
            error != NULL ? error->message : "Cannot query inbox");
        return;
    }

    b = json_builder_new();
    json_builder_begin_array(b);
    for (i = 0; i < rows->len; i++)
        inbox_item_to_json(b, g_ptr_array_index(rows, i));
    json_builder_end_array(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

static void
handle_inbox_create(LcApiServer *self, SoupServerMessage *msg,
                    const LcApiKey *ak)
{
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(GError)     error  = NULL;
    g_autofree gchar     *json_str = NULL;
    JsonObject           *obj;
    JsonNode             *rin;
    JsonBuilder          *b;
    JsonNode             *root;
    const gchar          *kind, *title, *body, *priority, *links;
    const gchar          *agent, *session_key;
    gint64                due_at;
    gint64                new_id;

    if (!inbox_db_ready(self, msg))
        return;

    parser = parse_request_body(msg);
    if (parser == NULL) {
        send_json_error(msg, 400, "Invalid JSON body");
        return;
    }
    rin = json_parser_get_root(parser);
    if (rin == NULL || !JSON_NODE_HOLDS_OBJECT(rin)) {
        send_json_error(msg, 400, "Body must be a JSON object");
        return;
    }
    obj = json_node_get_object(rin);

    title = json_object_get_string_member_with_default(obj, "title", NULL);
    if (title == NULL || title[0] == '\0') {
        send_json_error(msg, 400, "'title' is required");
        return;
    }

    kind = json_object_get_string_member_with_default(obj, "kind",
                                                      LC_INBOX_KIND_NOTE);
    if (!lc_inbox_kind_is_valid(kind)) {
        g_autofree gchar *m = inbox_vocab_error("kind", lc_inbox_kinds(NULL));
        send_json_error(msg, 400, m);
        return;
    }

    priority = json_object_get_string_member_with_default(
        obj, "priority", LC_INBOX_PRIORITY_NORMAL);
    if (!lc_inbox_priority_is_valid(priority)) {
        g_autofree gchar *m =
            inbox_vocab_error("priority", lc_inbox_priorities(NULL));
        send_json_error(msg, 400, m);
        return;
    }

    body   = json_object_get_string_member_with_default(obj, "body", NULL);
    links  = json_object_get_string_member_with_default(obj, "links", NULL);
    agent  = json_object_get_string_member_with_default(obj, "agent", NULL);
    due_at = json_object_get_int_member_with_default(obj, "due_at", 0);

    /* A session-bound key stamps its own session and cannot claim
     * another's; an operator key may say who it is filing on behalf of. */
    session_key = lc_api_key_get_session_key(ak);
    if (session_key == NULL)
        session_key = json_object_get_string_member_with_default(
            obj, "session_key", NULL);
    if (agent == NULL)
        agent = lc_api_key_get_name(ak);

    new_id = lc_database_add_inbox_item(self->database, session_key, agent,
                                        kind, title, body, priority,
                                        due_at, links, 0, &error);
    if (new_id <= 0) {
        send_json_error(msg, 500,
            error != NULL ? error->message : "Cannot file inbox item");
        return;
    }

    b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "id");
    json_builder_add_int_value(b, new_id);
    json_builder_set_member_name(b, "state");
    json_builder_add_string_value(b, LC_INBOX_STATE_NEW);
    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 201, json_str);
}

static void
handle_inbox_get(LcApiServer *self, SoupServerMessage *msg,
                 gint64 id, const LcApiKey *ak)
{
    g_autoptr(GError) error = NULL;
    LcDbInboxItem    *item;
    JsonBuilder      *b;
    JsonNode         *root;
    g_autofree gchar *json_str = NULL;
    const gchar      *bound;

    if (!inbox_db_ready(self, msg))
        return;

    item = lc_database_get_inbox_item(self->database, id, &error);
    if (item == NULL) {
        if (error != NULL)
            send_json_error(msg, 500, error->message);
        else
            send_json_error(msg, 404, "Inbox item not found");
        return;
    }

    /* Cross-session reads answer 404, not 403: confirming an id exists
     * is itself a leak when the caller is scoped to one session. */
    bound = lc_api_key_get_session_key(ak);
    if (bound != NULL && g_strcmp0(bound, item->session_key) != 0) {
        lc_db_inbox_item_free(item);
        send_json_error(msg, 404, "Inbox item not found");
        return;
    }

    b = json_builder_new();
    inbox_item_to_json(b, item);
    lc_db_inbox_item_free(item);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

static void
handle_inbox_update(LcApiServer *self, SoupServerMessage *msg,
                    gint64 id, const LcApiKey *ak)
{
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(GError)     error  = NULL;
    JsonObject           *obj;
    JsonNode             *rin;
    LcDbInboxItem        *existing;
    const gchar          *state, *answer;
    const gchar          *bound;
    gint64                answered_at;

    if (!inbox_db_ready(self, msg))
        return;

    parser = parse_request_body(msg);
    if (parser == NULL) {
        send_json_error(msg, 400, "Invalid JSON body");
        return;
    }
    rin = json_parser_get_root(parser);
    if (rin == NULL || !JSON_NODE_HOLDS_OBJECT(rin)) {
        send_json_error(msg, 400, "Body must be a JSON object");
        return;
    }
    obj = json_node_get_object(rin);

    state  = json_object_get_string_member_with_default(obj, "state", NULL);
    answer = json_object_get_string_member_with_default(obj, "answer", NULL);
    answered_at = json_object_get_int_member_with_default(obj,
                                                          "answered_at", 0);

    if (state == NULL && answer == NULL) {
        send_json_error(msg, 400,
            "At least one of 'state' or 'answer' is required");
        return;
    }
    if (state != NULL && !lc_inbox_state_is_valid(state)) {
        g_autofree gchar *m = inbox_vocab_error("state", lc_inbox_states(NULL));
        send_json_error(msg, 400, m);
        return;
    }

    /* Read first so a session-bound key cannot mutate another session's
     * item, and so a missing id is a 404 rather than a 500. */
    existing = lc_database_get_inbox_item(self->database, id, &error);
    if (existing == NULL) {
        if (error != NULL)
            send_json_error(msg, 500, error->message);
        else
            send_json_error(msg, 404, "Inbox item not found");
        return;
    }
    bound = lc_api_key_get_session_key(ak);
    if (bound != NULL && g_strcmp0(bound, existing->session_key) != 0) {
        lc_db_inbox_item_free(existing);
        send_json_error(msg, 404, "Inbox item not found");
        return;
    }
    lc_db_inbox_item_free(existing);

    if (!lc_database_update_inbox_item(self->database, id, state, answer,
                                       answered_at, &error))
    {
        send_json_error(msg, 500,
            error != NULL ? error->message : "Cannot update inbox item");
        return;
    }

    send_json_ok(msg, "updated");
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: costs (Since 0.24.0)                             */
/* ------------------------------------------------------------------ */

/*
 * Aggregation key for GET /api/v1/costs?group_by=...
 *
 * Grouping happens here rather than in SQL because the two backends
 * would need separate date arithmetic ("strftime" vs "to_timestamp"),
 * and the row counts involved are small enough that it does not pay for
 * the divergence.
 */
typedef struct {
    gint64 input_tokens;
    gint64 output_tokens;
    gint64 cost_usd_micros;
    gint64 requests;
} CostBucket;

static CostBucket *
cost_bucket_for(GHashTable *buckets, const gchar *key)
{
    CostBucket *b = g_hash_table_lookup(buckets, key);

    if (b == NULL) {
        /* Freed by the table's g_free value-destroy, so allocate with
         * g_new0 rather than the slice allocator. */
        b = g_new0(CostBucket, 1);
        g_hash_table_insert(buckets, g_strdup(key), b);
    }
    return b;
}

/* Local-day bucket label, so "today" matches the budget's day boundary. */
static gchar *
cost_day_label(gint64 epoch_secs)
{
    g_autoptr(GDateTime) dt = NULL;

    dt = g_date_time_new_from_unix_local(epoch_secs);
    if (dt == NULL)
        return g_strdup("unknown");

    return g_date_time_format(dt, "%Y-%m-%d");
}

static void
handle_costs(LcApiServer *self, SoupServerMessage *msg, GHashTable *query)
{
    g_autoptr(GPtrArray)  rows = NULL;
    g_autoptr(GError)     error = NULL;
    g_autoptr(GHashTable) buckets = NULL;
    JsonBuilder          *b;
    JsonNode             *root;
    g_autofree gchar     *json_str = NULL;
    const gchar          *group_by = NULL;
    const gchar          *since_str = NULL;
    gint64                since = 0;
    gint64                total_in = 0, total_out = 0, total_cost = 0;
    guint                 i;
    GHashTableIter        iter;
    gpointer              k, v;

    if (self->database == NULL || !lc_database_is_open(self->database)) {
        send_json_error(msg, 503, "Database not available");
        return;
    }

    if (query != NULL) {
        group_by  = g_hash_table_lookup(query, "group_by");
        since_str = g_hash_table_lookup(query, "since");
    }
    if (group_by == NULL)
        group_by = "model";

    if (since_str != NULL) {
        gchar *end = NULL;
        since = g_ascii_strtoll(since_str, &end, 10);
        if (end == since_str || since < 0) {
            send_json_error(msg, 400,
                "'since' must be a Unix timestamp in seconds");
            return;
        }
    }

    if (!g_str_equal(group_by, "model")    &&
        !g_str_equal(group_by, "provider") &&
        !g_str_equal(group_by, "room")     &&
        !g_str_equal(group_by, "day"))
    {
        send_json_error(msg, 400,
            "'group_by' must be one of: model, provider, room, day");
        return;
    }

    rows = lc_database_query_token_usage(self->database, NULL, NULL,
                                         since, 0, &error);
    if (rows == NULL) {
        send_json_error(msg, 500,
            error != NULL ? error->message : "Cannot query usage");
        return;
    }

    buckets = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                    (GDestroyNotify)g_free);

    for (i = 0; i < rows->len; i++) {
        LcDbTokenUsage   *r = g_ptr_array_index(rows, i);
        g_autofree gchar *key = NULL;
        CostBucket       *bucket;

        if (g_str_equal(group_by, "model")) {
            key = g_strdup(r->model != NULL ? r->model : "(unknown)");
        } else if (g_str_equal(group_by, "provider")) {
            key = g_strdup(r->provider != NULL ? r->provider : "(unknown)");
        } else if (g_str_equal(group_by, "room")) {
            key = g_strdup_printf("%s/%s",
                                  r->channel != NULL ? r->channel : "(unknown)",
                                  r->room != NULL ? r->room : "*");
        } else {
            key = cost_day_label(r->recorded_at);
        }

        bucket = cost_bucket_for(buckets, key);
        bucket->input_tokens    += r->input_tokens;
        bucket->output_tokens   += r->output_tokens;
        bucket->cost_usd_micros += r->cost_usd_micros;
        bucket->requests        += 1;

        total_in   += r->input_tokens;
        total_out  += r->output_tokens;
        total_cost += r->cost_usd_micros;
    }

    b = json_builder_new();
    json_builder_begin_object(b);

    json_builder_set_member_name(b, "group_by");
    json_builder_add_string_value(b, group_by);
    json_builder_set_member_name(b, "since");
    json_builder_add_int_value(b, since);

    json_builder_set_member_name(b, "totals");
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "requests");
    json_builder_add_int_value(b, (gint64)rows->len);
    json_builder_set_member_name(b, "input_tokens");
    json_builder_add_int_value(b, total_in);
    json_builder_set_member_name(b, "output_tokens");
    json_builder_add_int_value(b, total_out);
    json_builder_set_member_name(b, "cost_usd_micros");
    json_builder_add_int_value(b, total_cost);
    json_builder_set_member_name(b, "cost_usd");
    json_builder_add_double_value(b, (gdouble)total_cost / 1e6);
    json_builder_end_object(b);

    json_builder_set_member_name(b, "groups");
    json_builder_begin_array(b);

    g_hash_table_iter_init(&iter, buckets);
    while (g_hash_table_iter_next(&iter, &k, &v)) {
        CostBucket *bucket = v;

        json_builder_begin_object(b);
        json_builder_set_member_name(b, "key");
        json_builder_add_string_value(b, (const gchar *)k);
        json_builder_set_member_name(b, "requests");
        json_builder_add_int_value(b, bucket->requests);
        json_builder_set_member_name(b, "input_tokens");
        json_builder_add_int_value(b, bucket->input_tokens);
        json_builder_set_member_name(b, "output_tokens");
        json_builder_add_int_value(b, bucket->output_tokens);
        json_builder_set_member_name(b, "cost_usd_micros");
        json_builder_add_int_value(b, bucket->cost_usd_micros);
        json_builder_set_member_name(b, "cost_usd");
        json_builder_add_double_value(b,
            (gdouble)bucket->cost_usd_micros / 1e6);
        json_builder_end_object(b);
    }

    json_builder_end_array(b);
    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: subagent (Since 0.24.0)                          */
/* ------------------------------------------------------------------ */

/*
 * subagent_available:
 *
 * Both "no registry attached" and "registry attached but the feature is
 * off in config" are 503s: in either case the endpoint cannot do its
 * job, and the distinction is an operator concern the message carries.
 */
static gboolean
subagent_available(LcApiServer *self, SoupServerMessage *msg)
{
    if (self->subagent == NULL) {
        send_json_error(msg, 503, "Subagent registry not available");
        return FALSE;
    }
    if (!lc_subagent_is_enabled(self->subagent)) {
        send_json_error(msg, 503,
            "Subagent is disabled (set ai.subagent.enabled: true)");
        return FALSE;
    }
    return TRUE;
}

static void
subagent_add_job_object(JsonBuilder *b, LcSubagentJob *job)
{
    json_builder_begin_object(b);

    json_builder_set_member_name(b, "id");
    json_builder_add_string_value(b, lc_subagent_job_get_id(job));
    json_builder_set_member_name(b, "status");
    json_builder_add_string_value(b,
        lc_subagent_status_to_string(lc_subagent_job_get_status(job)));
    json_builder_set_member_name(b, "command");
    json_builder_add_string_value(b, lc_subagent_job_get_command(job));
    json_builder_set_member_name(b, "started_at");
    json_builder_add_int_value(b, lc_subagent_job_get_started_at(job));
    json_builder_set_member_name(b, "exit_code");
    json_builder_add_int_value(b,
        (gint64)lc_subagent_job_get_exit_code(job));

    if (lc_subagent_job_get_label(job) != NULL) {
        json_builder_set_member_name(b, "label");
        json_builder_add_string_value(b, lc_subagent_job_get_label(job));
    }
    if (lc_subagent_job_get_origin_channel(job) != NULL) {
        json_builder_set_member_name(b, "origin_channel");
        json_builder_add_string_value(b,
            lc_subagent_job_get_origin_channel(job));
    }
    if (lc_subagent_job_get_origin_room(job) != NULL) {
        json_builder_set_member_name(b, "origin_room");
        json_builder_add_string_value(b,
            lc_subagent_job_get_origin_room(job));
    }
    if (lc_subagent_job_get_session_key(job) != NULL) {
        json_builder_set_member_name(b, "session_key");
        json_builder_add_string_value(b,
            lc_subagent_job_get_session_key(job));
    }

    json_builder_end_object(b);
}

static void
handle_subagent_list(LcApiServer *self, SoupServerMessage *msg,
                     const gchar *bound)
{
    g_autoptr(GPtrArray) jobs = NULL;
    g_autoptr(GError)    error = NULL;
    JsonBuilder         *b;
    JsonNode            *root;
    g_autofree gchar    *json_str = NULL;
    guint                i;

    if (!subagent_available(self, msg))
        return;

    jobs = lc_subagent_list_jobs(self->subagent, &error);
    if (jobs == NULL) {
        send_json_error(msg, 500,
            error != NULL ? error->message : "Cannot list jobs");
        return;
    }

    b = json_builder_new();
    json_builder_begin_array(b);
    for (i = 0; i < jobs->len; i++) {
        LcSubagentJob *job = g_ptr_array_index(jobs, i);

        if (bound_sees(bound, lc_subagent_job_get_session_key(job)))
            subagent_add_job_object(b, job);
    }
    json_builder_end_array(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

static void
handle_subagent_get(LcApiServer       *self,
                    SoupServerMessage *msg,
                    const gchar       *job_id,
                    const gchar       *bound)
{
    g_autoptr(LcSubagentJob) job = NULL;
    g_autoptr(GError)        error = NULL;
    g_autofree gchar        *output = NULL;
    JsonBuilder             *b;
    JsonNode                *root;
    g_autofree gchar        *json_str = NULL;

    if (!subagent_available(self, msg))
        return;

    job = lc_subagent_get_job(self->subagent, job_id, &error);
    if (job == NULL) {
        send_json_error(msg, 404,
            error != NULL ? error->message : "Unknown job");
        return;
    }
    /* another session's job, and its output, is not found (#884) */
    if (!bound_sees(bound, lc_subagent_job_get_session_key(job))) {
        send_json_error(msg, 404, "Unknown job");
        return;
    }

    /* Output is best-effort: a job can exist with an unreadable .out if
     * it was reaped between the two calls. */
    output = lc_subagent_result(self->subagent, job_id, NULL);

    b = json_builder_new();
    subagent_add_job_object(b, job);
    root = json_builder_get_root(b);
    g_object_unref(b);

    /* Splice the output in alongside the shared job fields. */
    if (JSON_NODE_HOLDS_OBJECT(root)) {
        JsonObject *obj = json_node_get_object(root);
        json_object_set_string_member(obj, "output",
                                      output != NULL ? output : "");
    }

    json_str = json_node_to_string(root);
    json_node_unref(root);

    send_json_response(msg, 200, json_str);
}

static void
handle_subagent_dispatch(LcApiServer *self, SoupServerMessage *msg)
{
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(GError)     error = NULL;
    g_autofree gchar     *job_id = NULL;
    JsonObject           *obj;
    JsonNode             *root_in;
    const gchar          *command;
    const gchar          *prompt = NULL;
    const gchar          *model = NULL;
    gboolean              ephemeral = FALSE;
    const gchar          *label = NULL;
    const gchar          *channel = NULL;
    const gchar          *room = NULL;
    const gchar          *thread = NULL;
    const gchar          *session_key = NULL;
    JsonBuilder          *b;
    JsonNode             *root;
    g_autofree gchar     *json_str = NULL;

    if (!subagent_available(self, msg))
        return;

    parser = parse_request_body(msg);
    if (parser == NULL) {
        send_json_error(msg, 400, "Invalid JSON body");
        return;
    }
    root_in = json_parser_get_root(parser);
    if (root_in == NULL || !JSON_NODE_HOLDS_OBJECT(root_in)) {
        send_json_error(msg, 400, "Body must be a JSON object");
        return;
    }
    obj = json_node_get_object(root_in);

    command = json_object_get_string_member_with_default(obj, "command",
                                                         NULL);
    prompt  = json_object_get_string_member_with_default(obj, "prompt",
                                                         NULL);
    model   = json_object_get_string_member_with_default(obj, "model",
                                                         NULL);
    ephemeral = json_object_get_boolean_member_with_default(obj,
                                                            "ephemeral",
                                                            FALSE);

    /*
     * Exactly one of command/prompt.  Accepting both and picking a
     * winner would mean a caller that sent the wrong field silently got
     * the other one executed -- and one of them is a raw shell string.
     */
    if (command != NULL && command[0] == '\0') command = NULL;
    if (prompt  != NULL && prompt[0]  == '\0') prompt  = NULL;

    if (command == NULL && prompt == NULL) {
        send_json_error(msg, 400, "'command' or 'prompt' is required");
        return;
    }
    if (command != NULL && prompt != NULL) {
        send_json_error(msg, 400,
            "'command' and 'prompt' are mutually exclusive");
        return;
    }
    if (model != NULL && command != NULL) {
        send_json_error(msg, 400, "'model' applies only to 'prompt'");
        return;
    }

    label       = json_object_get_string_member_with_default(obj, "label",
                                                             NULL);
    channel     = json_object_get_string_member_with_default(obj, "channel",
                                                             NULL);
    room        = json_object_get_string_member_with_default(obj, "room",
                                                             NULL);
    thread      = json_object_get_string_member_with_default(obj, "thread",
                                                             NULL);
    session_key = json_object_get_string_member_with_default(obj,
                                                             "session_key",
                                                             NULL);

    if (prompt != NULL) {
        job_id = lc_subagent_dispatch_prompt(self->subagent, prompt, model,
                                             label, channel, room, thread,
                                             session_key, ephemeral,
                                             &error);
    } else {
        job_id = lc_subagent_dispatch_full(self->subagent, command, label,
                                           channel, room, thread,
                                           session_key, &error);
    }
    if (job_id == NULL) {
        /* At capacity is a client-visible resource condition, not a
         * server fault: 500 told callers the daemon was broken. */
        gint code = g_error_matches(error, LC_SUBAGENT_ERROR,
                                    LC_SUBAGENT_ERROR_LIMIT) ? 429 : 500;

        send_json_error(msg, code,
            error != NULL ? error->message : "Dispatch failed");
        return;
    }

    b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "id");
    json_builder_add_string_value(b, job_id);
    json_builder_set_member_name(b, "status");
    json_builder_add_string_value(b, "running");
    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 202, json_str);
}

static void
handle_subagent_reap(LcApiServer *self, SoupServerMessage *msg)
{
    g_autoptr(GError) error = NULL;
    JsonBuilder      *b;
    JsonNode         *root;
    g_autofree gchar *json_str = NULL;
    guint             reaped = 0;

    if (!subagent_available(self, msg))
        return;

    /* Config-driven, so job_ttl_seconds: 0 means never reap rather than
     * reap everything.  Callers wanting the latter say so explicitly. */
    if (!lc_subagent_reap_expired(self->subagent, &reaped, &error)) {
        send_json_error(msg, 500,
            error != NULL ? error->message : "Reap failed");
        return;
    }

    b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "reaped");
    json_builder_add_int_value(b, (gint64)reaped);
    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: aliases                                          */
/* ------------------------------------------------------------------ */

static void
handle_aliases_list(LcApiServer *self, SoupServerMessage *msg)
{
    JsonBuilder *b;
    JsonNode    *root;
    g_autofree gchar *json_str = NULL;
    GHashTableIter iter;
    gpointer key, value;

    b = json_builder_new();
    json_builder_begin_array(b);

    if (self->aliases != NULL) {
        g_hash_table_iter_init(&iter, self->aliases);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            const LcApiAlias *a = (const LcApiAlias *)value;

            json_builder_begin_object(b);
            json_builder_set_member_name(b, "name");
            json_builder_add_string_value(b, lc_api_alias_get_name(a));
            json_builder_set_member_name(b, "channel");
            json_builder_add_string_value(b,
                lc_api_alias_get_channel(a));

            if (lc_api_alias_get_room(a) != NULL) {
                json_builder_set_member_name(b, "room");
                json_builder_add_string_value(b,
                    lc_api_alias_get_room(a));
            }

            json_builder_end_object(b);
        }
    }

    json_builder_end_array(b);
    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

static void
handle_aliases_get(LcApiServer *self, SoupServerMessage *msg,
                   const gchar *name)
{
    const LcApiAlias *a;
    JsonBuilder *b;
    JsonNode    *root;
    g_autofree gchar *json_str = NULL;

    a = resolve_alias(self, name);
    if (a == NULL) {
        send_json_error(msg, 404, "Alias not found");
        return;
    }

    b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "name");
    json_builder_add_string_value(b, lc_api_alias_get_name(a));
    json_builder_set_member_name(b, "channel");
    json_builder_add_string_value(b, lc_api_alias_get_channel(a));
    if (lc_api_alias_get_room(a) != NULL) {
        json_builder_set_member_name(b, "room");
        json_builder_add_string_value(b, lc_api_alias_get_room(a));
    }
    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

static void
handle_aliases_create(LcApiServer *self, SoupServerMessage *msg)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *obj;
    const gchar *name, *channel, *room;
    LcApiAlias *alias;

    parser = parse_request_body(msg);
    if (parser == NULL) {
        send_json_error(msg, 400, "Invalid JSON body");
        return;
    }

    obj = json_node_get_object(json_parser_get_root(parser));
    name    = json_object_get_string_member_with_default(obj, "name", NULL);
    channel = json_object_get_string_member_with_default(obj, "channel", NULL);
    room    = json_object_get_string_member_with_default(obj, "room", NULL);

    if (name == NULL || channel == NULL) {
        send_json_error(msg, 400, "Missing required fields: name, channel");
        return;
    }

    if (g_hash_table_contains(self->aliases, name)) {
        send_json_error(msg, 409, "Alias already exists");
        return;
    }

    alias = lc_api_alias_new(name, channel, room);
    g_hash_table_insert(self->aliases, g_strdup(name), alias);

    send_json_ok(msg, "created");
}

static void
handle_aliases_update(LcApiServer *self, SoupServerMessage *msg,
                      const gchar *name)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *obj;
    const gchar *channel, *room;
    LcApiAlias *alias;

    if (!g_hash_table_contains(self->aliases, name)) {
        send_json_error(msg, 404, "Alias not found");
        return;
    }

    parser = parse_request_body(msg);
    if (parser == NULL) {
        send_json_error(msg, 400, "Invalid JSON body");
        return;
    }

    obj = json_node_get_object(json_parser_get_root(parser));
    channel = json_object_get_string_member_with_default(obj, "channel", NULL);
    room    = json_object_get_string_member_with_default(obj, "room", NULL);

    if (channel == NULL) {
        send_json_error(msg, 400, "Missing required field: channel");
        return;
    }

    alias = lc_api_alias_new(name, channel, room);
    g_hash_table_replace(self->aliases, g_strdup(name), alias);

    send_json_ok(msg, "updated");
}

static void
handle_aliases_delete(LcApiServer *self, SoupServerMessage *msg,
                      const gchar *name)
{
    if (!g_hash_table_remove(self->aliases, name))
        send_json_error(msg, 404, "Alias not found");
    else
        send_json_ok(msg, "deleted");
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: send / broadcast                                 */
/* ------------------------------------------------------------------ */

static void
handle_send(LcApiServer *self, SoupServerMessage *msg)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *obj;
    const gchar *alias_name, *channel_id, *room_id, *body;
    const gchar *thread_id, *send_at_str;
    LcChannel   *ch;

    parser = parse_request_body(msg);
    if (parser == NULL) {
        send_json_error(msg, 400, "Invalid JSON body");
        return;
    }

    obj = json_node_get_object(json_parser_get_root(parser));
    alias_name = json_object_get_string_member_with_default(
        obj, "alias", NULL);
    channel_id = json_object_get_string_member_with_default(
        obj, "channel", NULL);
    room_id    = json_object_get_string_member_with_default(
        obj, "room", NULL);
    body       = json_object_get_string_member_with_default(
        obj, "message", NULL);
    thread_id  = json_object_get_string_member_with_default(
        obj, "thread", NULL);
    send_at_str = json_object_get_string_member_with_default(
        obj, "send_at", NULL);

    if (body == NULL) {
        send_json_error(msg, 400, "Missing required field: message");
        return;
    }

    /* Resolve alias to channel+room */
    if (alias_name != NULL) {
        const LcApiAlias *a = resolve_alias(self, alias_name);
        if (a == NULL) {
            send_json_error(msg, 404, "Alias not found");
            return;
        }
        channel_id = lc_api_alias_get_channel(a);
        room_id    = lc_api_alias_get_room(a);
    }

    if (channel_id == NULL) {
        send_json_error(msg, 400,
            "Must specify alias or channel");
        return;
    }

    if (self->channel_manager == NULL) {
        send_json_error(msg, 503, "Channel manager not available");
        return;
    }

    ch = lc_channel_manager_get_channel(
        self->channel_manager, channel_id);
    if (ch == NULL) {
        send_json_error(msg, 404, "Channel not found");
        return;
    }

    /* Scheduled send? */
    if (send_at_str != NULL) {
        g_autoptr(GDateTime) send_at = NULL;
        g_autoptr(GDateTime) now_dt  = NULL;
        GTimeSpan delta;
        ScheduledSend *ss;

        send_at = g_date_time_new_from_iso8601(send_at_str, NULL);
        if (send_at == NULL) {
            send_json_error(msg, 400,
                "Invalid send_at format (use ISO 8601)");
            return;
        }

        now_dt = g_date_time_new_now_utc();
        delta  = g_date_time_difference(send_at, now_dt);

        if (delta <= 0) {
            send_json_error(msg, 400, "send_at must be in the future");
            return;
        }

        ss = g_slice_new0(ScheduledSend);
        ss->self       = self;
        ss->channel_id = g_strdup(channel_id);
        ss->room_id    = g_strdup(room_id);
        ss->body       = g_strdup(body);
        ss->thread_id  = g_strdup(thread_id);
        ss->source_id  = lc_timeout_add_seconds(
            (guint)(delta / G_USEC_PER_SEC),
            on_scheduled_send_fire, ss);

        g_hash_table_insert(self->scheduled_sends,
                            GUINT_TO_POINTER(ss->source_id), ss);

        send_json_ok(msg, "scheduled");
        return;
    }

    /* Immediate send */
    {
        LcOutboundMessage *out;

        out = lc_outbound_message_new(
            channel_id, room_id, NULL, body, NULL, thread_id);
        lc_channel_send_message_async(ch, out, NULL, NULL, NULL);
        lc_outbound_message_free(out);
    }

    send_json_ok(msg, "sent");
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: rooms (VENTURE #478)                              */
/*                                                                      */
/* POST /api/v1/rooms creates a Matrix room or direct chat and invites  */
/* people to it.  The scope check is in the dispatcher; everything here */
/* is validation (all of it before anything is sent), the channel call, */
/* and the answer.  The body is parsed on the main loop, as every       */
/* endpoint's is, but bounded first (ROOMS_BODY_MAX) so the parse is a  */
/* few hundred bytes of work, never a large one.                        */
/* ------------------------------------------------------------------ */

typedef struct {
    LcApiServer       *server;       /* ref */
    SoupServerMessage *msg;          /* ref, paused */
    gchar             *channel_id;
    GStrv              invitees;
    gchar             *caller_session;  /* the key's bound session, or NULL */
} RoomsCtx;

static void
rooms_ctx_free(RoomsCtx *ctx)
{
    g_clear_object(&ctx->server);
    g_clear_object(&ctx->msg);
    g_free(ctx->channel_id);
    g_strfreev(ctx->invitees);
    g_free(ctx->caller_session);
    g_free(ctx);
}

/* The HTTP status a failed room creation answers with. */
static guint
rooms_error_status(const GError *error)
{
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT))
        return 400;
    if (g_error_matches(error, LC_ERROR, LC_ERROR_UNSUPPORTED))
        return 501;
    if (g_error_matches(error, LC_ERROR, LC_ERROR_CHANNEL_CONNECTION))
        return 503;
    return 502;
}

/*
 * The sessions messages in @room_id will reach, by the app's router and
 * nothing else: one per invitee in sender_room mode, one for the room in
 * room mode, the channel's one in agent mode.  Duplicates dropped, order
 * kept.  No router (an embedding host that never set one): empty.
 */
static GPtrArray *
rooms_session_keys(
    LcApiServer         *self,
    const gchar         *channel_id,
    const gchar         *room_id,
    const gchar * const *invitees
){
    GPtrArray *keys = g_ptr_array_new_with_free_func(g_free);
    guint i;

    if (self->router == NULL)
        return keys;

    for (i = 0; invitees != NULL && invitees[i] != NULL; i++) {
        LcInboundMessage *probe;
        gchar *key;
        guint j;
        gboolean seen = FALSE;

        probe = lc_inbound_message_new(channel_id, invitees[i], NULL,
                                       room_id, NULL, "", 0);
        key = lc_router_resolve_session_key(self->router, probe);
        lc_inbound_message_free(probe);
        for (j = 0; j < keys->len && !seen; j++)
            seen = g_strcmp0(g_ptr_array_index(keys, j), key) == 0;
        if (seen)
            g_free(key);
        else
            g_ptr_array_add(keys, key);
    }
    return keys;
}

static void
on_rooms_created(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    RoomsCtx *ctx = user_data;
    g_autoptr(GError) error = NULL;
    g_auto(GStrv) warnings = NULL;
    g_autofree gchar *room_id = NULL;
    g_autoptr(JsonBuilder) b = NULL;
    g_autoptr(JsonNode) root = NULL;
    g_autoptr(GPtrArray) keys = NULL;
    g_autofree gchar *json_str = NULL;
    gboolean caller_routed = FALSE;
    guint i;

    room_id = lc_matrix_backend_create_room_finish(LC_MATRIX_BACKEND(source),
                                                   result, &warnings,
                                                   &error);
    if (room_id == NULL) {
        send_json_error(ctx->msg, rooms_error_status(error), error->message);
        soup_server_message_unpause(ctx->msg);
        rooms_ctx_free(ctx);
        return;
    }

    keys = rooms_session_keys(ctx->server, ctx->channel_id, room_id,
                              (const gchar * const *)ctx->invitees);

    b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "room_id");
    json_builder_add_string_value(b, room_id);
    json_builder_set_member_name(b, "channel");
    json_builder_add_string_value(b, ctx->channel_id);
    json_builder_set_member_name(b, "session_keys");
    json_builder_begin_array(b);
    for (i = 0; i < keys->len; i++) {
        const gchar *key = g_ptr_array_index(keys, i);

        json_builder_add_string_value(b, key);
        if (g_strcmp0(key, ctx->caller_session) == 0)
            caller_routed = TRUE;
    }
    json_builder_end_array(b);
    if (ctx->caller_session != NULL) {
        json_builder_set_member_name(b, "caller_session_key");
        json_builder_add_string_value(b, ctx->caller_session);
        json_builder_set_member_name(b, "routes_to_caller");
        json_builder_add_boolean_value(b, caller_routed);
    }
    json_builder_set_member_name(b, "warnings");
    json_builder_begin_array(b);
    for (i = 0; warnings != NULL && warnings[i] != NULL; i++)
        json_builder_add_string_value(b, warnings[i]);
    json_builder_end_array(b);
    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    send_json_response(ctx->msg, 200, json_str);
    soup_server_message_unpause(ctx->msg);
    rooms_ctx_free(ctx);
}

/* A member that must be a string when present; NULL when absent or null. */
static gboolean
rooms_member_string(
    JsonObject   *obj,
    const gchar  *name,
    const gchar **out,
    GError      **error
){
    JsonNode *node = json_object_get_member(obj, name);

    *out = NULL;
    if (node == NULL || JSON_NODE_HOLDS_NULL(node))
        return TRUE;
    if (!JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_STRING)
    {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "%s: must be a string", name);
        return FALSE;
    }
    *out = json_node_get_string(node);
    return TRUE;
}

/* A member that must be a boolean when present; @fallback when absent. */
static gboolean
rooms_member_bool(
    JsonObject  *obj,
    const gchar *name,
    gboolean     fallback,
    gboolean    *out,
    GError     **error
){
    JsonNode *node = json_object_get_member(obj, name);

    *out = fallback;
    if (node == NULL)
        return TRUE;
    if (!JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_BOOLEAN)
    {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "%s: must be true or false", name);
        return FALSE;
    }
    *out = json_node_get_boolean(node);
    return TRUE;
}

/*
 * rooms_request_from_json:
 *
 * The request a body describes, every member checked: no member it does
 * not know (a misspelt "encrypted" must not quietly mean the default),
 * no wrong type, and the request's own rules (lc_matrix_backend_room_request_new()
 * and its setters).  %G_IO_ERROR_INVALID_ARGUMENT naming the member
 * otherwise.
 */
static LcMatrixBackendRoomRequest *
rooms_request_from_json(
    JsonObject   *obj,
    const gchar **out_channel,
    GError      **error
){
    static const gchar * const known[] = {
        "channel", "invitees", "name", "topic", "encrypted", "is_direct",
        "parent_space", NULL
    };
    g_autoptr(LcMatrixBackendRoomRequest) request = NULL;
    g_autoptr(GList) members = NULL;
    g_autofree const gchar **ids = NULL;
    JsonNode *node;
    JsonArray *list;
    const gchar *text;
    gboolean flag;
    GList *l;
    guint n;
    guint i;

    members = json_object_get_members(obj);
    for (l = members; l != NULL; l = l->next) {
        if (!g_strv_contains(known, l->data)) {
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "unknown member '%s'", (const gchar *)l->data);
            return NULL;
        }
    }

    if (!rooms_member_string(obj, "channel", out_channel, error))
        return NULL;

    /* invitees: an array of strings, its length capped before it is
     * copied anywhere. */
    node = json_object_get_member(obj, "invitees");
    if (node == NULL || !JSON_NODE_HOLDS_ARRAY(node)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "invitees: an array of Matrix user ids is "
                            "required");
        return NULL;
    }
    list = json_node_get_array(node);
    n = json_array_get_length(list);
    if (n > LC_MATRIX_ROOM_MAX_INVITEES) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "invitees: at most %d people may be invited at once",
                    LC_MATRIX_ROOM_MAX_INVITEES);
        return NULL;
    }
    ids = g_new0(const gchar *, n + 1);
    for (i = 0; i < n; i++) {
        JsonNode *element = json_array_get_element(list, i);

        if (!JSON_NODE_HOLDS_VALUE(element) ||
            json_node_get_value_type(element) != G_TYPE_STRING)
        {
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "invitees[%u]: must be a string", i);
            return NULL;
        }
        ids[i] = json_node_get_string(element);
    }
    request = lc_matrix_backend_room_request_new(ids, error);
    if (request == NULL)
        return NULL;

    if (!rooms_member_string(obj, "name", &text, error) ||
        !lc_matrix_backend_room_request_set_name(request, text, error))
        return NULL;
    if (!rooms_member_string(obj, "topic", &text, error) ||
        !lc_matrix_backend_room_request_set_topic(request, text, error))
        return NULL;
    if (!rooms_member_string(obj, "parent_space", &text, error) ||
        !lc_matrix_backend_room_request_set_parent_space(request, text, error))
        return NULL;

    /* Encrypted unless the caller says false in so many words. */
    if (!rooms_member_bool(obj, "encrypted", TRUE, &flag, error))
        return NULL;
    lc_matrix_backend_room_request_set_encrypted(request, flag);
    if (!rooms_member_bool(obj, "is_direct", FALSE, &flag, error))
        return NULL;
    if (flag && n != 1) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "is_direct: a direct chat has exactly one "
                            "invitee");
        return NULL;
    }
    lc_matrix_backend_room_request_set_direct(request, flag);

    return g_steal_pointer(&request);
}

static void
handle_rooms_create(
    LcApiServer       *self,
    SoupServerMessage *msg,
    const LcApiKey    *ak
){
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(LcMatrixBackendRoomRequest) request = NULL;
    g_autoptr(GError) error = NULL;
    JsonNode *root;
    const gchar *channel_id = NULL;
    LcChannel *ch;
    RoomsCtx *ctx;

    /* Bounded by ROOMS_BODY_MAX before this runs: request_body_too_large()
     * in the dispatcher (#704). */
    parser = parse_request_body(msg);
    root = parser != NULL ? json_parser_get_root(parser) : NULL;
    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
        send_json_error(msg, 400, "Invalid JSON body: an object is required");
        return;
    }

    request = rooms_request_from_json(json_node_get_object(root), &channel_id,
                                      &error);
    if (request == NULL) {
        send_json_error(msg, 400, error->message);
        return;
    }
    if (channel_id == NULL)
        channel_id = "matrix";

    if (self->channel_manager == NULL) {
        send_json_error(msg, 503, "Channel manager not available");
        return;
    }
    ch = lc_channel_manager_get_channel(self->channel_manager, channel_id);
    if (ch == NULL) {
        send_json_error(msg, 404, "Channel not found");
        return;
    }
    if (!LC_IS_MATRIX_BACKEND(ch)) {
        send_json_error(msg, 501, "This channel cannot create rooms");
        return;
    }

    ctx = g_new0(RoomsCtx, 1);
    ctx->server = g_object_ref(self);
    ctx->msg = g_object_ref(msg);
    ctx->channel_id = g_strdup(channel_id);
    ctx->invitees = g_strdupv(
        (GStrv)lc_matrix_backend_room_request_get_invitees(request));
    ctx->caller_session = g_strdup(lc_api_key_get_session_key(ak));

    {
        /* The channel id came from the body: only printable ASCII
         * reaches the log, every other byte (control characters, C1
         * and bidi sequences included) is shown as '?'. */
        g_autofree gchar *shown = g_strdup(channel_id);
        guchar *p;

        for (p = (guchar *)shown; *p != '\0'; p++)
            if (*p < 0x20 || *p > 0x7e)
                *p = '?';
        g_message("api: key '%s' creates a room on '%s' inviting %u",
                  lc_api_key_get_name(ak), shown,
                  g_strv_length(ctx->invitees));
    }

    soup_server_message_pause(msg);
    lc_matrix_backend_create_room_async(LC_MATRIX_BACKEND(ch), request, NULL,
                                        on_rooms_created, ctx);
}

static void
handle_broadcast(LcApiServer *self, SoupServerMessage *msg)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *obj;
    JsonArray  *aliases_arr;
    const gchar *body;
    guint i, sent = 0;

    parser = parse_request_body(msg);
    if (parser == NULL) {
        send_json_error(msg, 400, "Invalid JSON body");
        return;
    }

    obj = json_node_get_object(json_parser_get_root(parser));
    body = json_object_get_string_member_with_default(
        obj, "message", NULL);

    if (body == NULL) {
        send_json_error(msg, 400, "Missing required field: message");
        return;
    }

    if (!json_object_has_member(obj, "aliases")) {
        send_json_error(msg, 400, "Missing required field: aliases");
        return;
    }

    aliases_arr = json_object_get_array_member(obj, "aliases");
    if (aliases_arr == NULL || json_array_get_length(aliases_arr) == 0) {
        send_json_error(msg, 400, "aliases must be a non-empty array");
        return;
    }

    for (i = 0; i < json_array_get_length(aliases_arr); i++) {
        const gchar      *aname;
        const LcApiAlias *a;
        LcChannel        *ch;

        aname = json_array_get_string_element(aliases_arr, i);
        if (aname == NULL)
            continue;

        a = resolve_alias(self, aname);
        if (a == NULL)
            continue;

        if (self->channel_manager == NULL)
            continue;

        ch = lc_channel_manager_get_channel(
            self->channel_manager, lc_api_alias_get_channel(a));
        if (ch != NULL) {
            LcOutboundMessage *out;

            out = lc_outbound_message_new(
                lc_api_alias_get_channel(a),
                lc_api_alias_get_room(a),
                NULL, body, NULL, NULL);
            lc_channel_send_message_async(ch, out, NULL, NULL, NULL);
            lc_outbound_message_free(out);
            sent++;
        }
    }

    {
        JsonBuilder *b;
        JsonNode    *root;
        g_autofree gchar *json_str = NULL;

        b = json_builder_new();
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "status");
        json_builder_add_string_value(b, "sent");
        json_builder_set_member_name(b, "count");
        json_builder_add_int_value(b, (gint64)sent);
        json_builder_end_object(b);

        root = json_builder_get_root(b);
        json_str = json_node_to_string(root);
        json_node_unref(root);
        g_object_unref(b);

        send_json_response(msg, 200, json_str);
    }
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: inject                                           */
/* ------------------------------------------------------------------ */

/*
 * What an inject's turn needs when it ends -- which can be minutes
 * later, after a stop, a reload or the client hanging up (VENTURE
 * #803).  Both used to be borrowed: a server stopped or reloaded during
 * a long turn left on_inject_finished() reading a freed LcApiServer for
 * its channel manager, and a client that went away left it answering a
 * SoupServerMessage its connection had already freed.  The server is a
 * weak reference (a turn must not keep a stopped server alive) and the
 * message a strong one, answered only while its connection is up.
 */
typedef struct {
    GWeakRef           self;           /* LcApiServer */
    SoupServerMessage  *msg;           /* owned ref, paused; NULL in fire-and-forget mode */
    gboolean            gone;          /* the client disconnected */
    gchar              *reply_channel; /* owned, nullable */
    gchar              *reply_room;    /* owned, nullable */
} InjectFinishData;

static void
on_inject_client_gone(
    SoupServerMessage *msg,
    gpointer           user_data
){
    InjectFinishData *ifd = user_data;

    (void)msg;
    ifd->gone = TRUE;
}

static void
inject_finish_data_free(InjectFinishData *ifd)
{
    if (ifd->msg != NULL) {
        g_signal_handlers_disconnect_by_data(ifd->msg, ifd);
        g_object_unref(ifd->msg);
    }
    g_weak_ref_clear(&ifd->self);
    g_free(ifd->reply_channel);
    g_free(ifd->reply_room);
    g_slice_free(InjectFinishData, ifd);
}

static void
on_inject_finished(GObject      *source,
                   GAsyncResult *result,
                   gpointer      user_data)
{
    InjectFinishData *ifd = (InjectFinishData *)user_data;
    LcSession        *session = LC_SESSION(source);
    g_autoptr(GError) error = NULL;
    g_autoptr(LcApiServer) self = g_weak_ref_get(&ifd->self);
    LcOutboundMessage *response;
    SoupServerMessage *reply_msg;

    response = lc_session_process_message_finish(session, result, &error);

    /* Answer only a client that is still there, of a server still up. */
    reply_msg = (ifd->msg != NULL && !ifd->gone && self != NULL &&
                 self->running) ? ifd->msg : NULL;

    if (response != NULL) {
        /* If reply routing is specified, send there */
        if (ifd->reply_channel != NULL && self != NULL &&
            self->channel_manager != NULL) {
            LcChannel *ch;

            ch = lc_channel_manager_get_channel(
                self->channel_manager, ifd->reply_channel);
            if (ch != NULL) {
                LcOutboundMessage *routed;

                routed = lc_outbound_message_new(
                    ifd->reply_channel, ifd->reply_room, NULL,
                    lc_outbound_message_get_body(response),
                    NULL, NULL);
                lc_channel_send_message_async(ch, routed,
                                               NULL, NULL, NULL);
                lc_outbound_message_free(routed);
            }
        }

        /* Return the AI response in the HTTP response (sync mode only) */
        if (reply_msg != NULL) {
            JsonBuilder *b;
            JsonNode    *root;
            g_autofree gchar *json_str = NULL;

            b = json_builder_new();
            json_builder_begin_object(b);
            json_builder_set_member_name(b, "status");
            json_builder_add_string_value(b, "completed");
            json_builder_set_member_name(b, "response");
            json_builder_add_string_value(b,
                lc_outbound_message_get_body(response));
            json_builder_end_object(b);

            root = json_builder_get_root(b);
            json_str = json_node_to_string(root);
            json_node_unref(root);
            g_object_unref(b);

            send_json_response(reply_msg, 200, json_str);
        }

        lc_outbound_message_free(response);
    } else if (reply_msg != NULL) {
        send_json_error(reply_msg, 500,
            error ? error->message : "AI processing failed");
    }

    if (reply_msg != NULL)
        soup_server_message_unpause(reply_msg);

    inject_finish_data_free(ifd);
}

static void
handle_inject(LcApiServer *self, SoupServerMessage *msg,
              const gchar *key_name)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonObject  *obj;
    const gchar *alias_name, *channel_id, *room_id;
    const gchar *body, *sender;
    const gchar *reply_alias_name;
    LcSession   *session;
    LcInboundMessage *imsg;
    g_autofree gchar *session_key = NULL;
    g_autofree gchar *effective_sender = NULL;
    InjectFinishData *ifd;

    parser = parse_request_body(msg);
    if (parser == NULL) {
        send_json_error(msg, 400, "Invalid JSON body");
        return;
    }

    obj = json_node_get_object(json_parser_get_root(parser));
    alias_name = json_object_get_string_member_with_default(
        obj, "alias", NULL);
    channel_id = json_object_get_string_member_with_default(
        obj, "channel", NULL);
    room_id    = json_object_get_string_member_with_default(
        obj, "room", NULL);
    body       = json_object_get_string_member_with_default(
        obj, "message", NULL);
    sender     = json_object_get_string_member_with_default(
        obj, "sender", NULL);
    reply_alias_name = json_object_get_string_member_with_default(
        obj, "reply_alias", NULL);

    if (body == NULL) {
        send_json_error(msg, 400, "Missing required field: message");
        return;
    }

    /* Resolve alias */
    if (alias_name != NULL) {
        const LcApiAlias *a = resolve_alias(self, alias_name);
        if (a == NULL) {
            send_json_error(msg, 404, "Alias not found");
            return;
        }
        channel_id = lc_api_alias_get_channel(a);
        room_id    = lc_api_alias_get_room(a);
    }

    if (channel_id == NULL) {
        send_json_error(msg, 400,
            "Must specify alias or channel");
        return;
    }

    if (self->session_manager == NULL) {
        send_json_error(msg, 503, "Session manager not available");
        return;
    }

    effective_sender = g_strdup_printf("api:%s",
        sender ? sender : key_name);

    /* Build session key using the channel+room pattern */
    session_key = g_strdup_printf("%s:%s",
        channel_id, room_id ? room_id : "");

    if (lc_session_manager_is_loading(self->session_manager)) {
        send_json_error(msg, 503,
                        "Still reading the stored sessions; try again");
        return;
    }

    session = lc_session_manager_get_or_create(
        self->session_manager, session_key);
    if (session == NULL) {
        send_json_error(msg, 503, "Could not create session");
        return;
    }

    imsg = lc_inbound_message_new(
        channel_id, effective_sender, effective_sender,
        room_id, NULL, body, g_get_real_time() / G_USEC_PER_SEC);

    ifd = g_slice_new0(InjectFinishData);
    g_weak_ref_init(&ifd->self, self);

    if (reply_alias_name != NULL) {
        /* Fire-and-forget mode: resolve alias, return 202 immediately,
         * and let AI work finish in the background. */
        const LcApiAlias *ra = resolve_alias(self, reply_alias_name);
        if (ra == NULL) {
            lc_inbound_message_free(imsg);
            inject_finish_data_free(ifd);
            send_json_error(msg, 404, "reply_alias not found");
            return;
        }
        ifd->reply_channel = g_strdup(lc_api_alias_get_channel(ra));
        ifd->reply_room    = g_strdup(lc_api_alias_get_room(ra));
        ifd->msg           = NULL; /* do not touch HTTP msg in callback */

        send_json_response(msg, 202, "{\"status\":\"accepted\"}");
    } else {
        /* Synchronous mode: pause HTTP response, return AI reply inline. */
        ifd->msg = g_object_ref(msg);
        g_signal_connect(msg, "disconnected",
                         G_CALLBACK(on_inject_client_gone), ifd);
        soup_server_message_pause(msg);
    }

    lc_session_process_message_async(
        session, imsg, NULL, on_inject_finished, ifd);
    lc_inbound_message_free(imsg);
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: metrics (Prometheus text format)                  */
/* ------------------------------------------------------------------ */

static void
handle_metrics(LcApiServer *self, SoupServerMessage *msg)
{
    GString *out;
    gint64   uptime;
    guint    sessions = 0, inflight = 0;
    guint    ch_connected = 0, ch_total = 0;
    SoupMessageHeaders *hdrs;

    uptime = (g_get_real_time() / G_USEC_PER_SEC) - self->start_time;

    if (self->session_manager)
        sessions = lc_session_manager_get_count(self->session_manager);
    if (self->message_tracker)
        inflight = lc_message_tracker_get_count(self->message_tracker);
    if (self->channel_manager) {
        GList *cl, *it;
        cl = lc_channel_manager_list_channels(self->channel_manager);
        for (it = cl; it != NULL; it = it->next) {
            ch_total++;
            if (lc_channel_is_connected(LC_CHANNEL(it->data)))
                ch_connected++;
        }
        g_list_free(cl);
    }

    out = g_string_new(NULL);

    g_string_append(out,
        "# HELP libreclaw_uptime_seconds Process uptime in seconds\n"
        "# TYPE libreclaw_uptime_seconds counter\n");
    g_string_append_printf(out,
        "libreclaw_uptime_seconds %"G_GINT64_FORMAT"\n", uptime);

    g_string_append(out,
        "# HELP libreclaw_sessions_active Number of active sessions\n"
        "# TYPE libreclaw_sessions_active gauge\n");
    g_string_append_printf(out,
        "libreclaw_sessions_active %u\n", sessions);

    g_string_append(out,
        "# HELP libreclaw_messages_inflight In-flight messages\n"
        "# TYPE libreclaw_messages_inflight gauge\n");
    g_string_append_printf(out,
        "libreclaw_messages_inflight %u\n", inflight);

    g_string_append(out,
        "# HELP libreclaw_channels_connected Connected channels\n"
        "# TYPE libreclaw_channels_connected gauge\n");
    g_string_append_printf(out,
        "libreclaw_channels_connected %u\n", ch_connected);

    g_string_append(out,
        "# HELP libreclaw_channels_total Total registered channels\n"
        "# TYPE libreclaw_channels_total gauge\n");
    g_string_append_printf(out,
        "libreclaw_channels_total %u\n", ch_total);

    g_string_append(out,
        "# HELP libreclaw_api_requests_total Total API requests\n"
        "# TYPE libreclaw_api_requests_total counter\n");
    g_string_append_printf(out,
        "libreclaw_api_requests_total %"G_GUINT64_FORMAT"\n",
        self->total_requests);

    /* Per-endpoint counters: collected by increment_endpoint_count()
     * since the API server was written, but never exported until now. */
    if (self->endpoint_counts != NULL &&
        g_hash_table_size(self->endpoint_counts) > 0)
    {
        GHashTableIter iter;
        gpointer       k, v;

        g_string_append(out,
            "# HELP libreclaw_api_endpoint_requests_total "
            "API requests per endpoint\n"
            "# TYPE libreclaw_api_endpoint_requests_total counter\n");

        g_hash_table_iter_init(&iter, self->endpoint_counts);
        while (g_hash_table_iter_next(&iter, &k, &v)) {
            g_autofree gchar *escaped = NULL;

            /* Counts are stored boxed in the pointer itself by
             * increment_endpoint_count(), not as a pointer to a value. */
            escaped = prometheus_escape_label((const gchar *)k);
            g_string_append_printf(out,
                "libreclaw_api_endpoint_requests_total{endpoint=\"%s\"} "
                "%"G_GUINT64_FORMAT"\n",
                escaped, (guint64)GPOINTER_TO_SIZE(v));
        }
    }

    /* Token and cost totals, so spend is scrapeable rather than only
     * queryable through GET /api/v1/costs. */
    if (self->database != NULL && lc_database_is_open(self->database)) {
        g_autoptr(GPtrArray) rows = NULL;

        rows = lc_database_sum_token_usage(self->database, NULL);
        if (rows != NULL) {
            gint64 in_tok = 0, out_tok = 0, cost = 0, turns = 0;
            guint  ri;

            for (ri = 0; ri < rows->len; ri++) {
                LcDbTokenUsage *r = g_ptr_array_index(rows, ri);
                in_tok += r->input_tokens;
                out_tok += r->output_tokens;
                cost += r->cost_usd_micros;
                turns += r->id;     /* how many this row adds up */
            }

            g_string_append(out,
                "# HELP libreclaw_tokens_input_total Input tokens consumed\n"
                "# TYPE libreclaw_tokens_input_total counter\n");
            g_string_append_printf(out,
                "libreclaw_tokens_input_total %"G_GINT64_FORMAT"\n", in_tok);

            g_string_append(out,
                "# HELP libreclaw_tokens_output_total Output tokens produced\n"
                "# TYPE libreclaw_tokens_output_total counter\n");
            g_string_append_printf(out,
                "libreclaw_tokens_output_total %"G_GINT64_FORMAT"\n", out_tok);

            g_string_append(out,
                "# HELP libreclaw_cost_usd_micros_total "
                "Cumulative cost in millionths of a US dollar\n"
                "# TYPE libreclaw_cost_usd_micros_total counter\n");
            g_string_append_printf(out,
                "libreclaw_cost_usd_micros_total %"G_GINT64_FORMAT"\n", cost);

            g_string_append(out,
                "# HELP libreclaw_ai_turns_total AI turns with reported usage\n"
                "# TYPE libreclaw_ai_turns_total counter\n");
            g_string_append_printf(out,
                "libreclaw_ai_turns_total %"G_GINT64_FORMAT"\n", turns);
        }
    }

    soup_server_message_set_status(msg, 200, NULL);
    hdrs = soup_server_message_get_response_headers(msg);
    soup_message_headers_replace(hdrs,
        "Access-Control-Allow-Origin", "*");
    soup_server_message_set_response(msg,
        "text/plain; version=0.0.4; charset=utf-8",
        SOUP_MEMORY_COPY,
        out->str, out->len);
    g_string_free(out, TRUE);
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: config reload                                    */
/* ------------------------------------------------------------------ */

static void
handle_reload(LcApiServer *self, SoupServerMessage *msg)
{
    GError *err = NULL;

    if (self->config == NULL) {
        send_json_error(msg, 503, "Config not available");
        return;
    }

    if (!lc_config_reload(self->config, &err)) {
        g_autofree gchar *emsg = g_strdup(err->message);
        g_error_free(err);
        send_json_error(msg, 500, emsg);
        return;
    }

    send_json_ok(msg, "reloaded");
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: typing                                           */
/* ------------------------------------------------------------------ */

static void
handle_typing(LcApiServer *self, SoupServerMessage *msg,
              const gchar *alias_name)
{
    const LcApiAlias *a;
    LcChannel *ch;
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *obj;
    gboolean typing;

    a = resolve_alias(self, alias_name);
    if (a == NULL) {
        send_json_error(msg, 404, "Alias not found");
        return;
    }

    parser = parse_request_body(msg);
    if (parser == NULL) {
        send_json_error(msg, 400, "Invalid JSON body");
        return;
    }

    obj = json_node_get_object(json_parser_get_root(parser));
    typing = json_object_get_boolean_member_with_default(
        obj, "typing", TRUE);

    if (self->channel_manager == NULL) {
        send_json_error(msg, 503, "Channel manager not available");
        return;
    }

    ch = lc_channel_manager_get_channel(
        self->channel_manager, lc_api_alias_get_channel(a));
    if (ch == NULL) {
        send_json_error(msg, 404, "Channel not found");
        return;
    }

    lc_channel_set_typing(ch, lc_api_alias_get_room(a), typing);
    send_json_ok(msg, typing ? "typing" : "stopped");
}

/* ------------------------------------------------------------------ */
/* Endpoint handlers: SSE events stream                                */
/* ------------------------------------------------------------------ */

/*
 * handle_events:
 * @allow_origin: the Access-Control-Allow-Origin to send: the request's
 *   own Origin when it was admitted by being local, "*" for a caller
 *   that presented a key, %NULL for none
 */
static void
handle_events(
    LcApiServer       *self,
    SoupServerMessage *msg,
    const gchar       *allow_origin
){
    SoupMessageHeaders *hdrs;

    soup_server_message_set_status(msg, 200, NULL);
    hdrs = soup_server_message_get_response_headers(msg);
    soup_message_headers_replace(hdrs, "Content-Type",
        "text/event-stream");
    soup_message_headers_replace(hdrs, "Cache-Control", "no-cache");
    soup_message_headers_replace(hdrs, "Connection", "keep-alive");
    if (allow_origin != NULL) {
        soup_message_headers_replace(hdrs,
            "Access-Control-Allow-Origin", allow_origin);
        soup_message_headers_replace(hdrs, "Vary", "Origin");
    }
    /*
     * A stream, not a body: chunked, so libsoup does not take the body
     * at hand as the whole response, and not accumulated, so a client
     * that stays connected for days does not hold every event it was
     * sent (VENTURE #830).
     */
    soup_message_headers_set_encoding(hdrs, SOUP_ENCODING_CHUNKED);
    soup_message_body_set_accumulate(soup_server_message_get_response_body(msg),
                                     FALSE);

    /* Send initial heartbeat */
    {
        const gchar *hello = "event: connected\ndata: {}\n\n";

        g_signal_connect(msg, "wrote-body-data",
                         G_CALLBACK(on_sse_wrote_data), NULL);
        sse_append(msg, hello, strlen(hello));
    }

    /* Keep connection open; track for broadcast */
    g_ptr_array_add(self->sse_clients, msg);
    g_signal_connect(msg, "finished",
                     G_CALLBACK(on_sse_client_finished), self);
    /*
     * Not paused: a chunked response that has written what it holds
     * waits for the next chunk by itself, and broadcast_sse_event()
     * unpauses it when one is appended.  Paused here, libsoup wrote
     * nothing -- not even the headers -- until the first broadcast, so
     * an EventSource saw no "connected" and a client waiting for the
     * headers before it did anything waited for ever.
     */
}

/*
 * path_between:
 *
 * The part of @sub between @prefix and @suffix, or %NULL when nothing
 * lies between them (VENTURE #830).  "channels/typing" has the prefix
 * "channels/" and the suffix "/typing" overlapping in one slash, and
 * strlen(sub) - 9 - 7 wrapped to SIZE_MAX: g_strndup() was asked for
 * the whole address space.  "cron/run", "skills/runs" and "skills/run"
 * did the same.  An empty name is no name.
 */
static gchar *
path_between(
    const gchar *sub,
    const gchar *prefix,
    const gchar *suffix
){
    gsize len = strlen(sub);
    gsize plen = strlen(prefix);
    gsize slen = strlen(suffix);

    if (len <= plen + slen ||
        !g_str_has_prefix(sub, prefix) || !g_str_has_suffix(sub, suffix))
        return NULL;
    return g_strndup(sub + plen, len - plen - slen);
}

/*
 * origin_is_local:
 *
 * Whether the Origin @origin names this machine: http(s) and a host that
 * is "localhost" or a loopback address.  "null", another scheme, or any
 * other host is not.  A DNS name that resolves to 127.0.0.1 is not
 * local by this test, which is the point: that is DNS rebinding.
 */
static gboolean
origin_is_local(const gchar *origin)
{
    g_autoptr(GUri) uri = NULL;
    g_autoptr(GInetAddress) addr = NULL;
    const gchar *scheme;
    const gchar *host;

    uri = g_uri_parse(origin, G_URI_FLAGS_NONE, NULL);
    if (uri == NULL)
        return FALSE;
    scheme = g_uri_get_scheme(uri);
    host = g_uri_get_host(uri);
    if (host == NULL ||
        (g_strcmp0(scheme, "http") != 0 && g_strcmp0(scheme, "https") != 0))
        return FALSE;
    if (g_ascii_strcasecmp(host, "localhost") == 0)
        return TRUE;
    addr = g_inet_address_new_from_string(host);
    return addr != NULL && g_inet_address_get_is_loopback(addr);
}

/* ------------------------------------------------------------------ */
/* Main API v1 dispatcher                                              */
/* ------------------------------------------------------------------ */

static void
handle_api_v1_dispatch(SoupServer        *server,
                       SoupServerMessage *msg,
                       const char        *path,
                       GHashTable        *query,
                       gpointer           user_data);

/*
 * A SoupServer handler runs from a socket source on the app's context
 * with nothing pushed, so what the request starts (a turn's GTask, an
 * lc_ timer) would report to the global default under an embedded host
 * on its own context (VENTURE #887).  The handler runs inside that
 * context instead.
 */
static void
handle_api_v1(SoupServer        *server,
              SoupServerMessage *msg,
              const char        *path,
              GHashTable        *query,
              gpointer           user_data)
{
    GMainContext *pushed = lc_source_enter_dispatch_context();

    handle_api_v1_dispatch(server, msg, path, query, user_data);
    lc_source_leave_dispatch_context(pushed);
}

static void
handle_api_v1_dispatch(SoupServer        *server,
                       SoupServerMessage *msg,
                       const char        *path,
                       GHashTable        *query,
                       gpointer           user_data)
{
    LcApiServer    *self = LC_API_SERVER(user_data);
    const gchar    *method;
    const gchar    *sub;         /* path after "/api/v1/" */
    const LcApiKey *ak;
    g_autofree gchar *request_id = NULL;

    (void)server;

    method = soup_server_message_get_method(msg);
    request_id = get_or_generate_request_id(msg);

    /* Strip prefix */
    if (g_str_has_prefix(path, "/api/v1/"))
        sub = path + 8;
    else
        sub = path;

    /* Past its cap, a body is answered here and never parsed (#704) */
    if (request_body_too_large(msg, path)) {
        send_json_error(msg, 413, "Request body too large");
        set_response_request_id(msg, request_id);
        return;
    }

    /* CORS preflight */
    if (g_str_equal(method, "OPTIONS")) {
        SoupMessageHeaders *hdrs;

        soup_server_message_set_status(msg, 204, NULL);
        hdrs = soup_server_message_get_response_headers(msg);
        soup_message_headers_replace(hdrs,
            "Access-Control-Allow-Origin", "*");
        soup_message_headers_replace(hdrs,
            "Access-Control-Allow-Methods",
            "GET, POST, PUT, DELETE, OPTIONS");
        soup_message_headers_replace(hdrs,
            "Access-Control-Allow-Headers",
            "Authorization, Content-Type, X-Request-Id");
        set_response_request_id(msg, request_id);
        return;
    }

    /*
     * GET /api/v1/events (SSE stream).
     * When bound to a loopback address, allow unauthenticated access
     * (EventSource cannot send custom headers).  On non-localhost binds,
     * require a valid API token via ?token= query parameter.
     */
    if (g_str_equal(method, "GET") && g_str_equal(sub, "events")) {
        const gchar *sse_user = "anonymous";
        const gchar *origin = soup_message_headers_get_one(
            soup_server_message_get_request_headers(msg), "Origin");
        const gchar *allow_origin = NULL;
        const LcApiKey *sse_ak;

        /*
         * A key opens the stream from anywhere, any page included: the
         * caller holds the credential.  Without one, a loopback bind
         * opens it only to a caller that is not a web page elsewhere
         * (VENTURE #830): no Origin (curl, a local program), or an
         * Origin on this machine -- the dashboard's visualizer.  It
         * used to answer every page with Access-Control-Allow-Origin:
         * *, so any site the operator visited could read every message
         * the agent received, as it arrived.
         */
        sse_ak = authenticate_request(self, msg, query);
        if (sse_ak != NULL) {
            sse_user = lc_api_key_get_name(sse_ak);

            /*
             * The key's own limits hold here as on every other route
             * (VENTURE #885): this branch returned before the allowlist
             * and the rate limiter, so a key confined to one address
             * opened the stream from any.
             */
            if (!check_ip_allowlist(sse_ak, msg)) {
                send_json_error(msg, 403, "IP not in allowlist");
                set_response_request_id(msg, request_id);
                increment_endpoint_count(self, sub);
                audit_api_request(self, sse_user, sub, method, 403,
                                  request_id);
                return;
            }
            if (!check_rate_limit(self, sse_ak)) {
                send_rate_limited(self, msg, sse_ak);
                set_response_request_id(msg, request_id);
                increment_endpoint_count(self, sub);
                audit_api_request(self, sse_user, sub, method, 429,
                                  request_id);
                return;
            }

            /*
             * The stream carries every session's events and cannot be
             * cut to one, so a key bound to a session is refused it
             * (VENTURE #884), as it is every other session's records.
             */
            if (lc_api_key_get_session_key(sse_ak) != NULL) {
                send_json_error(msg, 403,
                    "A session-bound key cannot open the event stream");
                set_response_request_id(msg, request_id);
                increment_endpoint_count(self, sub);
                audit_api_request(self, sse_user, sub, method, 403,
                                  request_id);
                return;
            }
            allow_origin = "*";
        } else if (!self->bound_loopback) {
            send_json_error(msg, 401,
                "SSE requires ?token= on non-localhost binds");
            set_response_request_id(msg, request_id);
            audit_api_request(self, NULL, sub, method, 401, request_id);
            return;
        } else if (!lc_http_host_is_literal(soup_message_headers_get_one(
                       soup_server_message_get_request_headers(msg),
                       "Host"))) {
            /* A page elsewhere whose name now resolves here: same-origin
             * to its browser, so a GET of its carries no Origin. */
            send_json_error(msg, 403,
                "SSE without a key is for a Host that is localhost or an IP "
                "address; pass ?token=");
            set_response_request_id(msg, request_id);
            audit_api_request(self, NULL, sub, method, 403, request_id);
            return;
        } else if (origin != NULL) {
            if (!origin_is_local(origin)) {
                send_json_error(msg, 403,
                    "SSE without a key is for pages on this machine; "
                    "pass ?token=");
                set_response_request_id(msg, request_id);
                audit_api_request(self, NULL, sub, method, 403, request_id);
                return;
            }
            allow_origin = origin;
        }

        /* A bounded number of open streams (#830): each holds a
         * connection and gets every event. */
        if (self->sse_clients->len >= self->max_sse_clients) {
            send_json_error(msg, 503, "Too many event streams open");
            set_response_request_id(msg, request_id);
            audit_api_request(self, sse_user, sub, method, 503, request_id);
            return;
        }

        handle_events(self, msg, allow_origin);
        audit_api_request(self, sse_user, sub, method, 200, request_id);
        return;
    }

    /* Authenticate */
    ak = authenticate_request(self, msg, query);
    if (ak == NULL) {
        send_json_error(msg, 401, "Invalid or missing API key");
        set_response_request_id(msg, request_id);
        increment_endpoint_count(self, sub);
        audit_api_request(self, NULL, sub, method, 401, request_id);
        return;
    }

    /* IP allowlist */
    if (!check_ip_allowlist(ak, msg)) {
        send_json_error(msg, 403, "IP not in allowlist");
        set_response_request_id(msg, request_id);
        increment_endpoint_count(self, sub);
        audit_api_request(self, lc_api_key_get_name(ak),
                          sub, method, 403, request_id);
        return;
    }

    /* Rate limit */
    if (!check_rate_limit(self, ak)) {
        send_rate_limited(self, msg, ak);
        set_response_request_id(msg, request_id);
        increment_endpoint_count(self, sub);
        audit_api_request(self, lc_api_key_get_name(ak),
                          sub, method, 429, request_id);
        return;
    }

    increment_endpoint_count(self, sub);

    /* Route to handlers */

    /* GET /api/v1/bridge/tools  (Since 0.21.0) */
    if (g_str_equal(method, "GET") && g_str_equal(sub, "bridge/tools")) {
        if (!lc_api_key_has_scope(ak, "bridge.read")
            && !lc_api_key_has_scope(ak, "read"))
        {
            send_json_error(msg, 403,
                            "Scope 'bridge.read' or 'read' required");
            goto done;
        }
        handle_bridge_tools_list(self, msg);
        goto done;
    }

    /* POST /api/v1/bridge/tools/call  (Since 0.21.0) */
    if (g_str_equal(method, "POST") && g_str_equal(sub, "bridge/tools/call")) {
        if (!lc_api_key_has_scope(ak, "bridge.invoke")) {
            send_json_error(msg, 403, "Scope 'bridge.invoke' required");
            goto done;
        }
        handle_bridge_tools_call(self, msg);
        goto done;
    }

    /* GET /api/v1/status */
    if (g_str_equal(method, "GET") && g_str_equal(sub, "status")) {
        if (!lc_api_key_has_scope(ak, "read")) {
            send_json_error(msg, 403, "Scope 'read' required");
            goto done;
        }
        handle_status(self, msg);
        goto done;
    }

    /* GET /api/v1/stats */
    if (g_str_equal(method, "GET") && g_str_equal(sub, "stats")) {
        if (!lc_api_key_has_scope(ak, "read")) {
            send_json_error(msg, 403, "Scope 'read' required");
            goto done;
        }
        handle_stats(self, msg);
        goto done;
    }

    /* GET /api/v1/channels */
    if (g_str_equal(method, "GET") && g_str_equal(sub, "channels")) {
        if (!lc_api_key_has_scope(ak, "read")) {
            send_json_error(msg, 403, "Scope 'read' required");
            goto done;
        }
        handle_channels(self, msg);
        goto done;
    }

    /* GET /api/v1/sessions */
    if (g_str_equal(method, "GET") && g_str_equal(sub, "sessions")) {
        if (!lc_api_key_has_scope(ak, "read")) {
            send_json_error(msg, 403, "Scope 'read' required");
            goto done;
        }
        handle_sessions_list(self, msg, lc_api_key_get_session_key(ak));
        goto done;
    }

    /* GET /api/v1/sessions/{key} or DELETE /api/v1/sessions/{key}/history */
    if (g_str_has_prefix(sub, "sessions/")) {
        const gchar *rest = sub + 9;  /* after "sessions/" */

        if (g_str_equal(method, "GET") &&
            !g_str_has_suffix(rest, "/history"))
        {
            if (!lc_api_key_has_scope(ak, "read")) {
                send_json_error(msg, 403, "Scope 'read' required");
                goto done;
            }
            handle_sessions_get(self, msg, rest,
                                lc_api_key_get_session_key(ak));
            goto done;
        }

        if (g_str_equal(method, "DELETE") &&
            g_str_has_suffix(rest, "/history"))
        {
            g_autofree gchar *skey = NULL;
            gsize len;

            if (!lc_api_key_has_scope(ak, "sessions.manage")) {
                send_json_error(msg, 403,
                    "Scope 'sessions.manage' required");
                goto done;
            }

            len = strlen(rest) - 8;  /* strip "/history" */
            skey = g_strndup(rest, len);
            /* a bound key archives its own session only (#884) */
            if (!bound_sees(lc_api_key_get_session_key(ak), skey)) {
                send_json_error(msg, 404, "Session not found");
                goto done;
            }
            handle_sessions_delete_history(self, msg, skey);
            goto done;
        }
    }

    /* GET /api/v1/messages */
    if (g_str_equal(method, "GET") && g_str_equal(sub, "messages")) {
        if (!lc_api_key_has_scope(ak, "read")) {
            send_json_error(msg, 403, "Scope 'read' required");
            goto done;
        }
        handle_messages(self, msg, lc_api_key_get_session_key(ak));
        goto done;
    }

    /* GET /api/v1/cron */
    if (g_str_equal(method, "GET") && g_str_equal(sub, "cron")) {
        if (!lc_api_key_has_scope(ak, "read")) {
            send_json_error(msg, 403, "Scope 'read' required");
            goto done;
        }
        handle_cron_list(self, msg);
        goto done;
    }

    /* POST /api/v1/cron/{name}/run */
    if (g_str_equal(method, "POST") &&
        g_str_has_prefix(sub, "cron/") &&
        g_str_has_suffix(sub, "/run"))
    {
        g_autofree gchar *jname = NULL;

        if (!lc_api_key_has_scope(ak, "cron.run")) {
            send_json_error(msg, 403,
                "Scope 'cron.run' required");
            goto done;
        }

        /* Extract job name from "cron/{name}/run" */
        jname = path_between(sub, "cron/", "/run");
        if (jname == NULL) {
            send_json_error(msg, 404, "Endpoint not found");
            goto done;
        }
        handle_cron_run(self, msg, jname);
        goto done;
    }

    /* GET /api/v1/skills */
    if (g_str_equal(method, "GET") && g_str_equal(sub, "skills")) {
        if (!lc_api_key_has_scope(ak, "read")) {
            send_json_error(msg, 403, "Scope 'read' required");
            goto done;
        }
        handle_skills_list(self, msg);
        goto done;
    }

    /* GET /api/v1/skills/{name}/runs */
    if (g_str_equal(method, "GET") &&
        g_str_has_prefix(sub, "skills/") &&
        g_str_has_suffix(sub, "/runs"))
    {
        g_autofree gchar *sname = NULL;

        if (!lc_api_key_has_scope(ak, "read")) {
            send_json_error(msg, 403, "Scope 'read' required");
            goto done;
        }

        /* strip "skills/" and "/runs" */
        sname = path_between(sub, "skills/", "/runs");
        if (sname == NULL) {
            send_json_error(msg, 404, "Endpoint not found");
            goto done;
        }
        handle_skill_runs(self, msg, sname,
                          lc_api_key_get_session_key(ak));
        goto done;
    }

    /* POST /api/v1/skills/{name}/run */
    if (g_str_equal(method, "POST") &&
        g_str_has_prefix(sub, "skills/") &&
        g_str_has_suffix(sub, "/run"))
    {
        g_autofree gchar *sname = NULL;

        if (!lc_api_key_has_scope(ak, "skills.run")) {
            send_json_error(msg, 403, "Scope 'skills.run' required");
            goto done;
        }

        /* strip "skills/" and "/run" */
        sname = path_between(sub, "skills/", "/run");
        if (sname == NULL) {
            send_json_error(msg, 404, "Endpoint not found");
            goto done;
        }
        handle_skill_run(self, msg, sname);
        goto done;
    }

    /* GET /api/v1/whoami */
    if (g_str_equal(method, "GET") && g_str_equal(sub, "whoami")) {
        /* Deliberately no scope check: a key is always allowed to ask
         * what it is.  Withholding that just makes clients probe. */
        handle_whoami(self, msg, ak);
        goto done;
    }

    /* GET /api/v1/audit */
    if (g_str_equal(method, "GET") && g_str_equal(sub, "audit")) {
        if (!lc_api_key_has_scope(ak, "admin")
            && !lc_api_key_has_scope(ak, "read"))
        {
            send_json_error(msg, 403, "Scope 'read' or 'admin' required");
            goto done;
        }
        handle_audit_query(self, msg, query,
                           lc_api_key_get_session_key(ak));
        goto done;
    }

    /* GET/POST /api/v1/inbox */
    if (g_str_equal(sub, "inbox")) {
        if (g_str_equal(method, "GET")) {
            if (!lc_api_key_has_scope(ak, "inbox.read")
                && !lc_api_key_has_scope(ak, "read"))
            {
                send_json_error(msg, 403, "Scope 'inbox.read' required");
                goto done;
            }
            handle_inbox_list(self, msg, query, ak);
            goto done;
        }
        if (g_str_equal(method, "POST")) {
            if (!lc_api_key_has_scope(ak, "inbox.write")) {
                send_json_error(msg, 403, "Scope 'inbox.write' required");
                goto done;
            }
            handle_inbox_create(self, msg, ak);
            goto done;
        }
    }

    /* GET/PATCH /api/v1/inbox/{id} */
    if (g_str_has_prefix(sub, "inbox/")) {
        const gchar *id_str = sub + 6;
        gchar       *endptr = NULL;
        gint64       item_id;

        item_id = g_ascii_strtoll(id_str, &endptr, 10);
        /* Require the whole segment to be the number: "inbox/3/x" and
         * "inbox/abc" are both not-found, never id 3 and never id 0. */
        if (id_str[0] == '\0' || endptr == NULL || *endptr != '\0'
            || item_id <= 0)
        {
            send_json_error(msg, 404, "Invalid inbox item id");
            goto done;
        }

        if (g_str_equal(method, "GET")) {
            if (!lc_api_key_has_scope(ak, "inbox.read")
                && !lc_api_key_has_scope(ak, "read"))
            {
                send_json_error(msg, 403, "Scope 'inbox.read' required");
                goto done;
            }
            handle_inbox_get(self, msg, item_id, ak);
            goto done;
        }
        if (g_str_equal(method, "PATCH")) {
            if (!lc_api_key_has_scope(ak, "inbox.write")) {
                send_json_error(msg, 403, "Scope 'inbox.write' required");
                goto done;
            }
            handle_inbox_update(self, msg, item_id, ak);
            goto done;
        }
    }

    /* GET /api/v1/costs */
    if (g_str_equal(method, "GET") && g_str_equal(sub, "costs")) {
        if (!lc_api_key_has_scope(ak, "costs")) {
            send_json_error(msg, 403, "Scope 'costs' required");
            goto done;
        }
        handle_costs(self, msg, query);
        goto done;
    }

    /* GET /api/v1/subagent */
    if (g_str_equal(method, "GET") && g_str_equal(sub, "subagent")) {
        if (!lc_api_key_has_scope(ak, "subagent.read")) {
            send_json_error(msg, 403, "Scope 'subagent.read' required");
            goto done;
        }
        handle_subagent_list(self, msg, lc_api_key_get_session_key(ak));
        goto done;
    }

    /* POST /api/v1/subagent — dispatch a new job */
    if (g_str_equal(method, "POST") && g_str_equal(sub, "subagent")) {
        if (!lc_api_key_has_scope(ak, "subagent.dispatch")) {
            send_json_error(msg, 403,
                "Scope 'subagent.dispatch' required");
            goto done;
        }
        handle_subagent_dispatch(self, msg);
        goto done;
    }

    /* POST /api/v1/subagent/reap */
    if (g_str_equal(method, "POST") && g_str_equal(sub, "subagent/reap")) {
        if (!lc_api_key_has_scope(ak, "subagent.dispatch")) {
            send_json_error(msg, 403,
                "Scope 'subagent.dispatch' required");
            goto done;
        }
        handle_subagent_reap(self, msg);
        goto done;
    }

    /* GET /api/v1/subagent/{id} — must come after the /reap route so
     * "reap" is never mistaken for a job id. */
    if (g_str_equal(method, "GET") &&
        g_str_has_prefix(sub, "subagent/"))
    {
        if (!lc_api_key_has_scope(ak, "subagent.read")) {
            send_json_error(msg, 403, "Scope 'subagent.read' required");
            goto done;
        }
        handle_subagent_get(self, msg, sub + 9,  /* strip "subagent/" */
                            lc_api_key_get_session_key(ak));
        goto done;
    }

    /* GET /api/v1/aliases */
    if (g_str_equal(method, "GET") && g_str_equal(sub, "aliases")) {
        if (!lc_api_key_has_scope(ak, "read")) {
            send_json_error(msg, 403, "Scope 'read' required");
            goto done;
        }
        handle_aliases_list(self, msg);
        goto done;
    }

    /* POST /api/v1/aliases */
    if (g_str_equal(method, "POST") && g_str_equal(sub, "aliases")) {
        if (!lc_api_key_has_scope(ak, "aliases.manage")) {
            send_json_error(msg, 403,
                "Scope 'aliases.manage' required");
            goto done;
        }
        handle_aliases_create(self, msg);
        goto done;
    }

    /* GET/PUT/DELETE /api/v1/aliases/{name} */
    if (g_str_has_prefix(sub, "aliases/")) {
        const gchar *aname = sub + 8;

        if (g_str_equal(method, "GET")) {
            if (!lc_api_key_has_scope(ak, "read")) {
                send_json_error(msg, 403, "Scope 'read' required");
                goto done;
            }
            handle_aliases_get(self, msg, aname);
            goto done;
        }

        if (g_str_equal(method, "PUT")) {
            if (!lc_api_key_has_scope(ak, "aliases.manage")) {
                send_json_error(msg, 403,
                    "Scope 'aliases.manage' required");
                goto done;
            }
            handle_aliases_update(self, msg, aname);
            goto done;
        }

        if (g_str_equal(method, "DELETE")) {
            if (!lc_api_key_has_scope(ak, "aliases.manage")) {
                send_json_error(msg, 403,
                    "Scope 'aliases.manage' required");
                goto done;
            }
            handle_aliases_delete(self, msg, aname);
            goto done;
        }
    }

    /* POST /api/v1/send */
    if (g_str_equal(method, "POST") && g_str_equal(sub, "send")) {
        if (!lc_api_key_has_scope(ak, "send")) {
            send_json_error(msg, 403, "Scope 'send' required");
            goto done;
        }
        handle_send(self, msg);
        goto done;
    }

    /* POST /api/v1/rooms (VENTURE #478) -- an outward action of its own:
     * 'send' does not imply it, and only an explicit grant (or '*') does. */
    if (g_str_equal(method, "POST") && g_str_equal(sub, "rooms")) {
        if (!lc_api_key_has_scope(ak, "rooms.create")) {
            send_json_error(msg, 403, "Scope 'rooms.create' required");
            goto done;
        }
        handle_rooms_create(self, msg, ak);
        goto done;
    }

    /* POST /api/v1/broadcast */
    if (g_str_equal(method, "POST") && g_str_equal(sub, "broadcast")) {
        if (!lc_api_key_has_scope(ak, "broadcast")) {
            send_json_error(msg, 403, "Scope 'broadcast' required");
            goto done;
        }
        handle_broadcast(self, msg);
        goto done;
    }

    /* POST /api/v1/inject */
    if (g_str_equal(method, "POST") && g_str_equal(sub, "inject")) {
        if (!lc_api_key_has_scope(ak, "inject")) {
            send_json_error(msg, 403, "Scope 'inject' required");
            goto done;
        }
        handle_inject(self, msg, lc_api_key_get_name(ak));
        /* Note: response is deferred (paused) */
        set_response_request_id(msg, request_id);
        audit_api_request(self, lc_api_key_get_name(ak),
                          sub, method, 200, request_id);
        return;   /* skip done: label — inject handles its own response */
    }

    /* GET /api/v1/metrics */
    if (g_str_equal(method, "GET") && g_str_equal(sub, "metrics")) {
        if (!lc_api_key_has_scope(ak, "metrics")) {
            send_json_error(msg, 403, "Scope 'metrics' required");
            goto done;
        }
        handle_metrics(self, msg);
        goto done;
    }

    /* POST /api/v1/reload */
    if (g_str_equal(method, "POST") && g_str_equal(sub, "reload")) {
        if (!lc_api_key_has_scope(ak, "admin")) {
            send_json_error(msg, 403, "Scope 'admin' required");
            goto done;
        }
        handle_reload(self, msg);
        goto done;
    }

    /* POST /api/v1/channels/{alias}/typing */
    if (g_str_equal(method, "POST") &&
        g_str_has_prefix(sub, "channels/") &&
        g_str_has_suffix(sub, "/typing"))
    {
        g_autofree gchar *aname = NULL;

        if (!lc_api_key_has_scope(ak, "send")) {
            send_json_error(msg, 403, "Scope 'send' required");
            goto done;
        }

        aname = path_between(sub, "channels/", "/typing");
        if (aname == NULL) {
            send_json_error(msg, 404, "Endpoint not found");
            goto done;
        }
        handle_typing(self, msg, aname);
        goto done;
    }

    /* 404 */
    send_json_error(msg, 404, "Endpoint not found");

done:
    set_response_request_id(msg, request_id);
    audit_api_request(self, lc_api_key_get_name(ak),
                      sub, method, 0, request_id);
}

/* ------------------------------------------------------------------ */
/* YAML credential loading                                             */
/* ------------------------------------------------------------------ */

gboolean
lc_api_server_load_credentials(LcApiServer *self,
                                const gchar *path,
                                GError     **error)
{
    g_autoptr(YamlParser)   parser   = NULL;
    g_autoptr(YamlDocument) document = NULL;
    YamlNode     *root_node;
    YamlMapping  *root_map;
    YamlSequence *keys_seq;
    guint         i, n;
    g_autofree gchar *expanded = NULL;

    g_return_val_if_fail(LC_IS_API_SERVER(self), FALSE);
    g_return_val_if_fail(path != NULL, FALSE);

    /* Expand ~ */
    if (path[0] == '~' && (path[1] == '/' || path[1] == '\0')) {
        expanded = g_build_filename(g_get_home_dir(), path + 2, NULL);
        path = expanded;
    }

    parser = yaml_parser_new();
    if (!lc_guarded_yaml_load(parser, path, error))
        return FALSE;

    document = yaml_parser_dup_document(parser, 0);
    if (document == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "API credentials file is empty or invalid");
        return FALSE;
    }

    root_node = yaml_document_get_root(document);
    if (root_node == NULL ||
        yaml_node_get_node_type(root_node) != YAML_NODE_MAPPING)
    {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "API credentials file has no root mapping");
        return FALSE;
    }

    root_map = yaml_node_get_mapping(root_node);
    keys_seq = yaml_mapping_get_sequence_member(root_map, "keys");
    if (keys_seq == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "API credentials file has no 'keys' sequence");
        return FALSE;
    }

    /* Clear existing file-loaded keys.  Ephemeral session keys are a
     * separate array and deliberately survive a reload -- they belong to
     * sessions that are still running and did not ask to be logged out. */
    g_ptr_array_set_size(self->api_keys, 0);

    n = yaml_sequence_get_length(keys_seq);
    for (i = 0; i < n; i++) {
        YamlMapping *entry;
        const gchar *name, *key, *rate_limit;
        GStrv        scopes = NULL;
        GStrv        allowed_ips = NULL;
        LcApiKey    *ak;

        entry = yaml_sequence_get_mapping_element(keys_seq, i);
        if (entry == NULL)
            continue;

        name = yaml_mapping_get_string_member(entry, "name");
        key  = yaml_mapping_get_string_member(entry, "key");
        if (name == NULL || key == NULL) {
            g_warning("API credentials: skipping entry %u "
                      "(missing name/key)", i);
            continue;
        }

        rate_limit = yaml_mapping_get_string_member(entry, "rate_limit");

        /* Parse scopes array */
        {
            YamlSequence *scope_seq;

            scope_seq = yaml_mapping_get_sequence_member(entry, "scopes");
            if (scope_seq != NULL) {
                guint j, slen;
                slen = yaml_sequence_get_length(scope_seq);
                scopes = g_new0(gchar *, slen + 1);
                for (j = 0; j < slen; j++) {
                    scopes[j] = g_strdup(
                        yaml_sequence_get_string_element(scope_seq, j));
                }
            }
        }

        /* Parse allowed_ips array */
        {
            YamlSequence *ip_seq;

            ip_seq = yaml_mapping_get_sequence_member(entry,
                                                       "allowed_ips");
            if (ip_seq != NULL) {
                guint j, ilen;
                ilen = yaml_sequence_get_length(ip_seq);
                allowed_ips = g_new0(gchar *, ilen + 1);
                for (j = 0; j < ilen; j++) {
                    allowed_ips[j] = g_strdup(
                        yaml_sequence_get_string_element(ip_seq, j));
                }
            }
        }

        if (scopes == NULL) {
            /* Default to read-only if no scopes specified */
            scopes = g_new0(gchar *, 2);
            scopes[0] = g_strdup("read");
        }

        ak = lc_api_key_new(name, key, scopes, rate_limit, allowed_ips);
        lc_api_key_warn_rate_limit(ak, path);
        g_ptr_array_add(self->api_keys, ak);

        g_strfreev(scopes);
        g_strfreev(allowed_ips);
    }

    g_info("Loaded %u API key(s) from %s", self->api_keys->len, path);
    return TRUE;
}

void
lc_api_server_set_bridge_registry(LcApiServer          *self,
                                  LcBridgeToolRegistry *registry)
{
    g_return_if_fail(LC_IS_API_SERVER(self));

    g_clear_pointer(&self->bridge_registry, lc_bridge_tool_registry_unref);
    if (registry != NULL)
        self->bridge_registry = lc_bridge_tool_registry_ref(registry);
}

void
lc_api_server_set_subagent(LcApiServer *self,
                           LcSubagent  *subagent)
{
    g_return_if_fail(LC_IS_API_SERVER(self));

    self->subagent = subagent;
}

/* ------------------------------------------------------------------ */
/* Ephemeral session keys (Since 0.25.0)                               */
/* ------------------------------------------------------------------ */

void
lc_api_server_add_key(LcApiServer *self, const LcApiKey *key)
{
    guint i;

    g_return_if_fail(LC_IS_API_SERVER(self));
    g_return_if_fail(key != NULL);

    /* Replace by name rather than appending, so re-minting a session's
     * token on a model swap does not leave the previous one valid. */
    for (i = 0; i < self->ephemeral_keys->len; i++) {
        const LcApiKey *ex = g_ptr_array_index(self->ephemeral_keys, i);

        if (g_strcmp0(lc_api_key_get_name(ex), lc_api_key_get_name(key))
            == 0)
        {
            g_ptr_array_remove_index(self->ephemeral_keys, i);
            break;
        }
    }

    g_ptr_array_add(self->ephemeral_keys, lc_api_key_copy(key));
}

gboolean
lc_api_server_remove_key(LcApiServer *self, const gchar *name)
{
    guint i;

    g_return_val_if_fail(LC_IS_API_SERVER(self), FALSE);
    g_return_val_if_fail(name != NULL, FALSE);

    for (i = 0; i < self->ephemeral_keys->len; i++) {
        const LcApiKey *ak = g_ptr_array_index(self->ephemeral_keys, i);

        if (g_strcmp0(lc_api_key_get_name(ak), name) == 0) {
            g_ptr_array_remove_index(self->ephemeral_keys, i);
            return TRUE;
        }
    }

    return FALSE;
}

guint
lc_api_server_prune_expired_keys(LcApiServer *self)
{
    guint removed = 0;
    guint i = 0;

    g_return_val_if_fail(LC_IS_API_SERVER(self), 0);

    while (i < self->ephemeral_keys->len) {
        const LcApiKey *ak = g_ptr_array_index(self->ephemeral_keys, i);

        if (lc_api_key_is_expired(ak, 0)) {
            g_ptr_array_remove_index(self->ephemeral_keys, i);
            removed++;
            continue;   /* do not advance: indices shifted down */
        }
        i++;
    }

    return removed;
}

guint
lc_api_server_get_ephemeral_key_count(LcApiServer *self)
{
    g_return_val_if_fail(LC_IS_API_SERVER(self), 0);
    return self->ephemeral_keys->len;
}

LcApiKey *
lc_api_server_mint_session_key(LcApiServer         *self,
                               const gchar         *session_key,
                               const gchar * const *scopes,
                               gint64               ttl_seconds)
{
    g_autofree gchar *secret = NULL;
    g_autofree gchar *name   = NULL;
    g_autoptr(LcApiKey) ak   = NULL;
    static const gchar * const default_scopes[] = {
        "read", "inbox.read", "inbox.write", "subagent.read", NULL
    };

    g_return_val_if_fail(LC_IS_API_SERVER(self), NULL);
    g_return_val_if_fail(session_key != NULL, NULL);

    /*
     * The credential is freshly random, never the session key.  Session
     * keys look like `matrix:!room:server:@user` -- everyone in the room
     * knows one, and agents quote their own context into chat
     * constantly.  Deriving the secret from it would make the secret
     * public by construction.
     *
     * From the kernel, not from g_uuid_string_random(), which is a pure
     * function of GLib's global #GRand: a Mersenne Twister whose state
     * is recoverable from a few hundred consecutive outputs.  This
     * server handed that stream out for free -- get_or_generate_request_id()
     * drew from the same generator and set_response_request_id() echoed
     * it on the *401* path, before authentication -- so a peer that
     * could reach the port could harvest the stream unauthenticated and
     * then predict the next key minted.
     *
     * A failure here returns NULL rather than falling back.  A secret
     * that quietly comes from somewhere weaker is the bug this replaces,
     * reported as success.
     */
    name = g_strdup_printf("session:%s", session_key);

    {
        g_autoptr(GError) local = NULL;

        secret = lc_secret_new_hex(32, &local);

        if (secret == NULL) {
            g_warning("api: cannot mint a session credential: %s",
                      local != NULL ? local->message : "unknown");
            return NULL;
        }
    }

    ak = lc_api_key_new(name, secret,
                        (GStrv)(scopes != NULL ? scopes : default_scopes),
                        NULL, NULL);
    if (ak == NULL)
        return NULL;

    lc_api_key_set_session_key(ak, session_key);
    if (ttl_seconds > 0)
        lc_api_key_set_expires_at(ak,
            (g_get_real_time() / G_USEC_PER_SEC) + ttl_seconds);

    lc_api_server_add_key(self, ak);

    return g_steal_pointer(&ak);
}

void
lc_api_server_set_skill_manager(LcApiServer    *self,
                                LcSkillManager *skills)
{
    g_return_if_fail(LC_IS_API_SERVER(self));

    self->skill_manager = skills;
}

void
lc_api_server_set_router(LcApiServer *self,
                         LcRouter    *router)
{
    g_return_if_fail(LC_IS_API_SERVER(self));
    g_return_if_fail(router == NULL || LC_IS_ROUTER(router));

    if (router != NULL)
        g_object_ref(router);
    g_clear_object(&self->router);
    self->router = router;
}

/* ------------------------------------------------------------------ */
/* Public: set_aliases                                                 */
/* ------------------------------------------------------------------ */

void
lc_api_server_set_aliases(LcApiServer *self,
                          GPtrArray   *aliases)
{
    guint i;

    g_return_if_fail(LC_IS_API_SERVER(self));

    g_hash_table_remove_all(self->aliases);

    if (aliases == NULL)
        return;

    for (i = 0; i < aliases->len; i++) {
        const LcApiAlias *src;

        src = (const LcApiAlias *)g_ptr_array_index(aliases, i);
        g_hash_table_insert(
            self->aliases,
            g_strdup(lc_api_alias_get_name(src)),
            lc_api_alias_copy(src));
    }
}

/* ------------------------------------------------------------------ */
/* GObject lifecycle                                                   */
/* ------------------------------------------------------------------ */

static void
lc_api_server_dispose(GObject *object)
{
    LcApiServer *self = LC_API_SERVER(object);

    lc_api_server_stop(self);

    g_clear_pointer(&self->api_keys, g_ptr_array_unref);
    g_clear_pointer(&self->ephemeral_keys, g_ptr_array_unref);
    g_clear_pointer(&self->aliases, g_hash_table_unref);
    g_clear_pointer(&self->rate_limiter, lc_api_rate_limiter_free);
    g_clear_pointer(&self->sse_clients, g_ptr_array_unref);
    g_clear_pointer(&self->scheduled_sends, g_hash_table_unref);
    g_clear_pointer(&self->endpoint_counts, g_hash_table_unref);
    g_clear_pointer(&self->bridge_registry, lc_bridge_tool_registry_unref);
    g_clear_object(&self->router);

    G_OBJECT_CLASS(lc_api_server_parent_class)->dispose(object);
}

static void
lc_api_server_init(LcApiServer *self)
{
    self->api_keys = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_api_key_free);
    self->ephemeral_keys = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_api_key_free);
    self->aliases = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free,
        (GDestroyNotify)lc_api_alias_free);
    self->rate_limiter = lc_api_rate_limiter_new();
    self->sse_clients = g_ptr_array_new();
    self->max_sse_clients = LC_API_SSE_MAX_CLIENTS;
    self->scheduled_sends = g_hash_table_new_full(
        g_direct_hash, g_direct_equal, NULL,
        (GDestroyNotify)scheduled_send_free);
    self->endpoint_counts = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, NULL);
    self->start_time = g_get_real_time() / G_USEC_PER_SEC;
}

static void
lc_api_server_class_init(LcApiServerClass *klass)
{
    G_OBJECT_CLASS(klass)->dispose = lc_api_server_dispose;
}

LcApiServer *
lc_api_server_new(
    gpointer     database,
    gpointer     session_manager,
    gpointer     channel_manager,
    gpointer     message_tracker,
    gpointer     cron_scheduler,
    gpointer     audit_log,
    gpointer     config
){
    LcApiServer *self;

    self = g_object_new(LC_TYPE_API_SERVER, NULL);
    self->database        = database;
    self->session_manager = session_manager;
    self->channel_manager = channel_manager;
    self->message_tracker = message_tracker;
    self->cron_scheduler  = cron_scheduler;
    self->audit_log       = audit_log;
    self->config          = config;

    return self;
}

gboolean
lc_api_server_start(LcApiServer *self,
                    const gchar *bind_address,
                    guint        port,
                    GError     **error)
{
    GInetAddress   *addr;
    GSocketAddress *sockaddr;
    g_autofree gchar *text = NULL;
    gboolean        ok;

    g_return_val_if_fail(LC_IS_API_SERVER(self), FALSE);
    g_return_val_if_fail(!self->running, FALSE);

    addr = lc_http_bind_address_new(bind_address, error);
    if (addr == NULL)
        return FALSE;
    text = g_inet_address_to_string(addr);
    self->bound_loopback = g_inet_address_get_is_loopback(addr);

    self->server = soup_server_new(NULL, NULL);

    /* Register handlers */
    soup_server_add_handler(self->server, "/health",
                            handle_health, self, NULL);
    soup_server_add_handler(self->server, "/ready",
                            handle_ready, self, NULL);
    soup_server_add_handler(self->server, "/api/v1/",
                            handle_api_v1, self, NULL);
    soup_server_add_early_handler(self->server, "/api/v1/",
                                  handle_api_v1_early, self, NULL);

    /* Listen */
    sockaddr = g_inet_socket_address_new(addr, (guint16)port);
    g_object_unref(addr);

    ok = soup_server_listen(self->server, sockaddr, 0, error);
    g_object_unref(sockaddr);

    if (!ok) {
        g_clear_object(&self->server);
        return FALSE;
    }

    /* Hook up SSE message broadcast if channel manager is available */
    if (self->channel_manager != NULL) {
        self->sse_msg_handler_id = g_signal_connect(
            self->channel_manager, "message-received",
            G_CALLBACK(on_channel_message_for_sse), self);
    }

    self->running = TRUE;
    g_info("API server listening on %s:%u", text, port);

    return TRUE;
}

void
lc_api_server_stop(LcApiServer *self)
{
    g_return_if_fail(LC_IS_API_SERVER(self));

    if (!self->running)
        return;

    /* Disconnect SSE signal */
    if (self->channel_manager != NULL &&
        self->sse_msg_handler_id != 0)
    {
        g_signal_handler_disconnect(self->channel_manager,
                                    self->sse_msg_handler_id);
        self->sse_msg_handler_id = 0;
    }

    /* Close SSE connections */
    if (self->sse_clients != NULL)
        g_ptr_array_set_size(self->sse_clients, 0);

    /* Cancel scheduled sends */
    if (self->scheduled_sends != NULL) {
        GHashTableIter iter;
        gpointer key, value;

        g_hash_table_iter_init(&iter, self->scheduled_sends);
        while (g_hash_table_iter_next(&iter, &key, &value)) {
            lc_source_remove(GPOINTER_TO_UINT(key));
        }
        g_hash_table_remove_all(self->scheduled_sends);
    }

    if (self->server != NULL) {
        soup_server_disconnect(self->server);
        g_clear_object(&self->server);
    }

    self->running = FALSE;
}

gboolean
lc_api_server_is_running(LcApiServer *self)
{
    g_return_val_if_fail(LC_IS_API_SERVER(self), FALSE);
    return self->running;
}

guint
lc_api_server_get_port(LcApiServer *self)
{
    GSList *uris;
    guint   port = 0;

    g_return_val_if_fail(LC_IS_API_SERVER(self), 0);

    if (self->server == NULL)
        return 0;

    uris = soup_server_get_uris(self->server);
    if (uris != NULL) {
        GUri *uri = (GUri *)uris->data;
        gint raw_port = g_uri_get_port(uri);
        if (raw_port > 0)
            port = (guint)raw_port;
        g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
    }

    return port;
}

/*
 * lc_api_server_test_set_max_sse_clients:
 *
 * See lc-api-server-private.h.
 */
void
lc_api_server_test_set_max_sse_clients(
    LcApiServer *self,
    guint        max_clients
){
    g_return_if_fail(LC_IS_API_SERVER(self));
    self->max_sse_clients = max_clients;
}

gpointer
lc_api_server_test_get_server(LcApiServer *self)
{
    g_return_val_if_fail(LC_IS_API_SERVER(self), NULL);
    return self->server;
}
