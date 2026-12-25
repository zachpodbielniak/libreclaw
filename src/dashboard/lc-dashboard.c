/*
 * lc-dashboard.c - Embedded web dashboard for monitoring and chat
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "lc-dashboard-pages.h"
#include "util/lc-spawn.h"
#include "util/lc-secret.h"

#include <libsoup/soup.h>
#include <json-glib/json-glib.h>
#include <string.h>
#include "util/lc-source.h"

/* ------------------------------------------------------------------ */
/* Private instance structure                                          */
/* ------------------------------------------------------------------ */

struct _LcDashboard {
    /* GObject MUST be first: g_object_new returns a pointer to the
     * instance, and every LC_IS_DASHBOARD / G_OBJECT cast assumes the
     * parent header sits at offset 0. */
    GObject           parent_instance;
    SoupServer       *server;
    LcDashPages      *pages;            /* server-rendered pages (0.24.0) */
    LcDatabase       *database;         /* borrowed */
    LcSessionManager *session_manager;  /* borrowed */
    LcAuditLog       *audit_log;        /* borrowed */
    LcConfig         *config;           /* borrowed */
    gchar            *workspace;        /* owned */
    gchar            *active_session_key; /* owned */
    gchar            *visualizer_path;  /* owned, directory containing visualizer/ */
    gint64            start_time;
    gboolean          running;
    gchar            *csrf_token;       /* owned; minted at start (#762) */
    GStrv             allowed_hosts;    /* owned; extra Host names (#762) */
};

G_DEFINE_FINAL_TYPE(LcDashboard, lc_dashboard, G_TYPE_OBJECT)

/* ------------------------------------------------------------------ */
/* Async callback context structs                                      */
/* ------------------------------------------------------------------ */

/*
 * Every paused request holds its message by reference and answers it
 * only while the client is connected (dash_hold() / dash_release(),
 * VENTURE #803).  They were borrowed -- "held by pause" -- but a pause
 * does not keep a message alive past its connection: a browser tab
 * closed during a long turn, or the dashboard stopped by a reload, left
 * the completion writing into a freed SoupServerMessage.  A database a
 * worker reads is referenced for the same reason.
 */
typedef struct {
    SoupServerMessage  *msg;       /* owned ref, paused */
    gboolean            gone;      /* the client disconnected */
    gchar              *session_key; /* owned */
} DashboardChatData;

typedef struct {
    SoupServerMessage  *msg;       /* owned ref, paused */
    gboolean            gone;
    gchar              *cmd_name;  /* owned */
} DashboardCommandData;

typedef struct {
    SoupServerMessage *msg;        /* owned ref, paused */
    gboolean           gone;
    gchar             *workspace;  /* owned */
    GStrv              claude_dirs; /* owned */
    gchar             *ai_session_id; /* owned */
} DashboardHistoryData;

typedef struct {
    SoupServerMessage *msg;        /* owned ref, paused */
    gboolean           gone;
    LcDatabase        *database;   /* owned ref */
} DashboardSessionsData;

typedef struct {
    SoupServerMessage *msg;        /* owned ref, paused */
    gboolean           gone;
    LcDatabase        *database;   /* owned ref */
    gint               limit;
    gchar             *action_filter; /* owned, may be NULL */
} DashboardAuditData;

/* ------------------------------------------------------------------ */
/* JSON helpers                                                        */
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
    soup_server_message_set_status(msg, status_code, NULL);
    soup_server_message_set_response(msg,
        "application/json",
        SOUP_MEMORY_COPY,
        json_str, strlen(json_str));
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

/* ------------------------------------------------------------------ */
/* Paused requests (VENTURE #803)                                      */
/* ------------------------------------------------------------------ */

static void
on_dash_client_gone(
    SoupServerMessage *msg,
    gpointer           gone
){
    (void)msg;
    *(gboolean *)gone = TRUE;
}

/* Pauses @msg and returns a reference to it; *@gone turns TRUE if the
 * client disconnects before dash_release(). */
static SoupServerMessage *
dash_hold(
    SoupServerMessage *msg,
    gboolean          *gone
){
    *gone = FALSE;
    g_signal_connect(msg, "disconnected", G_CALLBACK(on_dash_client_gone),
                     gone);
    soup_server_message_pause(msg);
    return g_object_ref(msg);
}

static void
dash_answer(
    SoupServerMessage *msg,
    gboolean           gone,
    guint              status,
    const gchar       *json
){
    if (!gone)
        send_json_response(msg, status, json);
}

static void
dash_error(
    SoupServerMessage *msg,
    gboolean           gone,
    guint              status,
    const gchar       *message
){
    if (!gone)
        send_json_error(msg, status, message);
}

/* Unpauses @msg if its client is still there, and drops the reference. */
static void
dash_release(
    SoupServerMessage *msg,
    gboolean          *gone
){
    g_signal_handlers_disconnect_by_data(msg, gone);
    if (!*gone)
        soup_server_message_unpause(msg);
    g_object_unref(msg);
}

/* Parse JSON request body. Caller must unref the returned parser. */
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
/* Request guard (VENTURE #762)                                        */
/*                                                                     */
/* The dashboard has no login, and six of its routes change something  */
/* -- one injects a turn into any session, one runs a configured        */
/* command through a shell.  Loopback was the only fence, and a        */
/* loopback port is reachable by every web page the operator opens: a  */
/* cross-site text/plain POST needs no preflight, and DNS rebinding     */
/* makes a hostile page same-origin with 127.0.0.1.  So:                */
/*                                                                     */
/*  - every request must name the dashboard in Host: an IP literal,    */
/*    "localhost", or a name in dashboard.allowed_hosts.  A rebinding  */
/*    attack needs a DNS name of the attacker's, so it fails here;     */
/*  - only GET, HEAD and POST are read, and no body over               */
/*    DASHBOARD_BODY_MAX is kept (the API server's #704 pattern);      */
/*  - a write must be a POST, same-origin by Origin and Sec-Fetch-Site */
/*    when the browser sends them, and carry the per-process CSRF      */
/*    token -- a form field csrf_token, or an X-CSRF-Token header.     */
/*    The token is in every page's forms and at GET /api/csrf, which   */
/*    only a same-origin page can read.                                 */
/* ------------------------------------------------------------------ */

#define DASHBOARD_BODY_MAX       (1024 * 1024)
#define DASH_BODY_TOO_LARGE_KEY  "lc-dash-body-too-large"
#define DASH_BODY_SEEN_KEY       "lc-dash-body-seen"

/* The host part of a Host header value, lowercased; NULL if malformed. */
static gchar *
host_name_of(const gchar *host)
{
    const gchar *end;

    if (host == NULL || *host == '\0')
        return NULL;
    if (host[0] == '[') {
        end = strchr(host, ']');
        if (end == NULL || (end[1] != '\0' && end[1] != ':'))
            return NULL;
        return g_ascii_strdown(host + 1, end - host - 1);
    }
    end = strchr(host, ':');
    /* More than one colon without brackets is not a Host value. */
    if (end != NULL && strchr(end + 1, ':') != NULL)
        return NULL;
    return g_ascii_strdown(host, end != NULL ? end - host : -1);
}

static gboolean
host_allowed(
    LcDashboard       *self,
    SoupServerMessage *msg
){
    const gchar *host = soup_message_headers_get_one(
        soup_server_message_get_request_headers(msg), "Host");
    g_autofree gchar *name = host_name_of(host);
    guint i;

    if (name == NULL)
        return FALSE;
    if (g_hostname_is_ip_address(name) || g_strcmp0(name, "localhost") == 0)
        return TRUE;
    for (i = 0; self->allowed_hosts != NULL && self->allowed_hosts[i] != NULL;
         i++)
        if (g_ascii_strcasecmp(self->allowed_hosts[i], name) == 0)
            return TRUE;
    return FALSE;
}

/* Whether the browser, if it said anything, said this is same-origin. */
static gboolean
same_origin(SoupServerMessage *msg)
{
    SoupMessageHeaders *hdrs = soup_server_message_get_request_headers(msg);
    const gchar *host   = soup_message_headers_get_one(hdrs, "Host");
    const gchar *origin = soup_message_headers_get_one(hdrs, "Origin");
    const gchar *site   = soup_message_headers_get_one(hdrs, "Sec-Fetch-Site");

    if (site != NULL && g_ascii_strcasecmp(site, "same-origin") != 0 &&
        g_ascii_strcasecmp(site, "none") != 0)
        return FALSE;
    if (origin != NULL) {
        g_autofree gchar *http = NULL;
        g_autofree gchar *https = NULL;

        if (host == NULL)
            return FALSE;
        http  = g_strconcat("http://", host, NULL);
        https = g_strconcat("https://", host, NULL);
        return g_ascii_strcasecmp(origin, http) == 0 ||
               g_ascii_strcasecmp(origin, https) == 0;
    }
    return TRUE;
}

static void
dash_got_chunk(
    SoupServerMessage *msg,
    GBytes            *chunk,
    gpointer           user_data
){
    gsize seen;

    (void)user_data;
    seen = GPOINTER_TO_SIZE(g_object_get_data(G_OBJECT(msg),
                                              DASH_BODY_SEEN_KEY));
    seen += g_bytes_get_size(chunk);
    g_object_set_data(G_OBJECT(msg), DASH_BODY_SEEN_KEY,
                      GSIZE_TO_POINTER(seen));
    if (seen > DASHBOARD_BODY_MAX &&
        g_object_get_data(G_OBJECT(msg), DASH_BODY_TOO_LARGE_KEY) == NULL)
    {
        SoupMessageBody *body = soup_server_message_get_request_body(msg);

        g_object_set_data(G_OBJECT(msg), DASH_BODY_TOO_LARGE_KEY,
                          GINT_TO_POINTER(1));
        soup_message_body_set_accumulate(body, FALSE);
        soup_message_body_truncate(body);
    }
}

/* Before any body is read, for every route. */
static void
dashboard_early(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    LcDashboard *self = LC_DASHBOARD(user_data);
    const gchar *method = soup_server_message_get_method(msg);
    SoupMessageHeaders *hdrs = soup_server_message_get_request_headers(msg);

    (void)server;
    (void)path;
    (void)query;

    /*
     * No page may be put in a frame, by anybody: a click on one that is
     * drawn unseen over another site's button is this page's own, token
     * and all, so the write gate would take it.  Set before the first
     * refusal, so that every answer carries it.
     */
    soup_message_headers_replace(
        soup_server_message_get_response_headers(msg),
        "X-Frame-Options", "DENY");
    soup_message_headers_replace(
        soup_server_message_get_response_headers(msg),
        "Content-Security-Policy", "frame-ancestors 'none'");

    if (!host_allowed(self, msg)) {
        send_json_error(msg, 403, "Host not allowed; add it to "
                                  "dashboard.allowed_hosts");
        return;
    }
    if (method != SOUP_METHOD_GET && method != SOUP_METHOD_HEAD &&
        method != SOUP_METHOD_POST) {
        send_json_error(msg, 405, "Method not allowed");
        return;
    }
    if (soup_message_headers_get_encoding(hdrs) ==
            SOUP_ENCODING_CONTENT_LENGTH &&
        soup_message_headers_get_content_length(hdrs) >
            (goffset)DASHBOARD_BODY_MAX) {
        /* Answered without the body; and none of it kept if it comes. */
        soup_message_body_set_accumulate(
            soup_server_message_get_request_body(msg), FALSE);
        send_json_error(msg, 413, "Request body too large");
        return;
    }
    g_signal_connect(msg, "got-chunk", G_CALLBACK(dash_got_chunk), NULL);
}

/* The CSRF token a write presented: the header, else the form field. */
static gchar *
presented_csrf_token(SoupServerMessage *msg)
{
    SoupMessageHeaders *hdrs = soup_server_message_get_request_headers(msg);
    const gchar *header = soup_message_headers_get_one(hdrs, "X-CSRF-Token");
    const gchar *ctype = soup_message_headers_get_content_type(hdrs, NULL);
    SoupMessageBody *body;
    g_autoptr(GBytes) bytes = NULL;
    g_autofree gchar *text = NULL;
    g_autoptr(GHashTable) form = NULL;
    const gchar *field;

    if (header != NULL)
        return g_strdup(header);
    if (g_strcmp0(ctype, "application/x-www-form-urlencoded") != 0)
        return NULL;
    body = soup_server_message_get_request_body(msg);
    if (body == NULL)
        return NULL;
    bytes = soup_message_body_flatten(body);
    text = g_strndup(g_bytes_get_data(bytes, NULL), g_bytes_get_size(bytes));
    form = soup_form_decode(text);
    field = form != NULL ? g_hash_table_lookup(form, "csrf_token") : NULL;
    return g_strdup(field);
}

/*
 * dashboard_write_allowed:
 *
 * The one gate every route that changes something calls first.
 * Answers and returns %FALSE when the request may not write.
 */
static gboolean
dashboard_write_allowed(
    LcDashboard       *self,
    SoupServerMessage *msg
){
    g_autofree gchar *token = NULL;

    if (soup_server_message_get_method(msg) != SOUP_METHOD_POST) {
        send_json_error(msg, 405, "Method not allowed: use POST");
        return FALSE;
    }
    if (g_object_get_data(G_OBJECT(msg), DASH_BODY_TOO_LARGE_KEY) != NULL) {
        send_json_error(msg, 413, "Request body too large");
        return FALSE;
    }
    if (!same_origin(msg)) {
        send_json_error(msg, 403, "Cross-origin request refused");
        return FALSE;
    }
    token = presented_csrf_token(msg);
    if (token == NULL || self->csrf_token == NULL ||
        !lc_secret_equals(token, self->csrf_token)) {
        send_json_error(msg, 403, "Missing or wrong CSRF token "
                                  "(GET /api/csrf)");
        return FALSE;
    }
    return TRUE;
}

static void
handle_api_csrf(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    LcDashboard *self = LC_DASHBOARD(user_data);
    g_autofree gchar *json = NULL;

    (void)server;
    (void)path;
    (void)query;

    /* No CORS header: only a same-origin page can read this. */
    json = g_strdup_printf("{\"csrf_token\":\"%s\"}", self->csrf_token);
    soup_message_headers_replace(
        soup_server_message_get_response_headers(msg),
        "Cache-Control", "no-store");
    send_json_response(msg, 200, json);
}

/* ------------------------------------------------------------------ */
/* Conversation history from JSONL files                               */
/* ------------------------------------------------------------------ */

/*
 * add_claude_dir:
 *
 * Adds @config_dir, when @type is Claude Code, to where its transcripts
 * are looked for.
 */
static void
add_claude_dir(
    GStrvBuilder *dirs,
    const gchar  *type,
    const gchar  *config_dir
){
    /* An entry without a type is Claude Code's. */
    if (config_dir == NULL ||
        (type != NULL && !g_str_has_prefix(type, "claude")))
        return;

    if (config_dir[0] == '~' &&
        (config_dir[1] == '/' || config_dir[1] == '\0')) {
        g_autofree gchar *path = g_build_filename(g_get_home_dir(),
                                                  config_dir + 1, NULL);

        g_strv_builder_add(dirs, path);
    } else {
        g_strv_builder_add(dirs, config_dir);
    }
}

/*
 * claude_config_dirs:
 *
 * Every directory a Claude Code of this instance may keep its transcripts
 * under, the first choice first: its configured accounts, the one the
 * environment names, and the one it uses when nothing does.
 */
static GStrv
claude_config_dirs(LcDashboard *self)
{
    g_autoptr(GStrvBuilder) dirs = g_strv_builder_new();
    g_autofree gchar *home = NULL;
    const gchar *env = g_getenv("CLAUDE_CONFIG_DIR");
    guint i;

    if (self->config != NULL) {
        GPtrArray *providers = lc_config_get_ai_providers(self->config);
        g_autoptr(GPtrArray) fallbacks =
            lc_config_get_ai_fallbacks(self->config);

        for (i = 0; providers != NULL && i < providers->len; i++) {
            LcProviderConfig *pc = g_ptr_array_index(providers, i);

            add_claude_dir(dirs, lc_provider_config_get_provider_type(pc),
                           lc_provider_config_get_config_dir(pc));
        }
        for (i = 0; fallbacks != NULL && i < fallbacks->len; i++) {
            LcFailoverEntry *entry = g_ptr_array_index(fallbacks, i);

            add_claude_dir(dirs, lc_failover_entry_get_provider(entry),
                           lc_failover_entry_get_config_dir(entry));
        }
    }

    if (env != NULL && env[0] != '\0')
        g_strv_builder_add(dirs, env);
    home = g_build_filename(g_get_home_dir(), ".claude", NULL);
    g_strv_builder_add(dirs, home);

    return g_strv_builder_end(dirs);
}

/*
 * load_conversation_history:
 *
 * The transcript @ai_session_id left in the first of @claude_dirs that has
 * it, as the chat page's JSON.
 */
static gchar *
load_conversation_history(const gchar         *workspace,
                          const gchar * const *claude_dirs,
                          const gchar         *ai_session_id)
{
    g_autofree gchar *encoded_ws = NULL;
    g_autofree gchar *jsonl_name = NULL;
    g_autofree gchar *contents = NULL;
    gchar **lines;
    JsonBuilder *b;
    JsonNode *root;
    gchar *result;
    guint i;

    if (workspace == NULL || ai_session_id == NULL ||
        ai_session_id[0] == '\0')
    {
        return g_strdup("[]");
    }

    /*
     * Claude Code files a project under its path with every '/', '.' and
     * '_' made '-', as ai-glib's session reader also has it.
     */
    encoded_ws = g_canonicalize_filename(workspace, NULL);
    g_strdelimit(encoded_ws, "/._", '-');
    jsonl_name = g_strdup_printf("%s.jsonl", ai_session_id);

    for (i = 0; contents == NULL && claude_dirs[i] != NULL; i++) {
        g_autofree gchar *path = g_build_filename(
            claude_dirs[i], "projects", encoded_ws, jsonl_name, NULL);

        g_file_get_contents(path, &contents, NULL, NULL);
    }
    if (contents == NULL)
        return g_strdup("[]");

    b = json_builder_new();
    json_builder_begin_array(b);

    lines = g_strsplit(contents, "\n", -1);
    for (i = 0; lines[i] != NULL; i++) {
        JsonParser  *lp;
        JsonObject  *obj;
        const gchar *type_str;
        JsonObject  *msg_obj;
        JsonNode    *content_node;

        if (lines[i][0] == '\0')
            continue;

        lp = json_parser_new();
        if (!json_parser_load_from_data(lp, lines[i],
                                         (gssize)strlen(lines[i]),
                                         NULL))
        {
            g_object_unref(lp);
            continue;
        }

        obj = json_node_get_object(json_parser_get_root(lp));
        if (obj == NULL) {
            g_object_unref(lp);
            continue;
        }

        type_str = json_object_get_string_member_with_default(
            obj, "type", "");

        if (g_strcmp0(type_str, "user") != 0 &&
            g_strcmp0(type_str, "assistant") != 0)
        {
            g_object_unref(lp);
            continue;
        }

        if (!json_object_has_member(obj, "message")) {
            g_object_unref(lp);
            continue;
        }

        msg_obj = json_object_get_object_member(obj, "message");
        if (msg_obj == NULL) {
            g_object_unref(lp);
            continue;
        }

        content_node = json_object_get_member(msg_obj, "content");
        if (content_node == NULL) {
            g_object_unref(lp);
            continue;
        }

        /* User message: content is a string (skip tool_result arrays) */
        if (g_strcmp0(type_str, "user") == 0) {
            if (JSON_NODE_HOLDS_VALUE(content_node)) {
                const gchar *text;

                text = json_node_get_string(content_node);
                if (text != NULL && text[0] != '\0') {
                    json_builder_begin_object(b);
                    json_builder_set_member_name(b, "role");
                    json_builder_add_string_value(b, "user");
                    json_builder_set_member_name(b, "content");
                    json_builder_add_string_value(b, text);
                    json_builder_end_object(b);
                }
            }
        }

        /* Assistant message: content is an array of blocks */
        if (g_strcmp0(type_str, "assistant") == 0) {
            if (JSON_NODE_HOLDS_ARRAY(content_node)) {
                JsonArray *blocks;
                GString   *text_buf;
                guint      bi;

                blocks = json_node_get_array(content_node);
                text_buf = g_string_new(NULL);

                for (bi = 0; bi < json_array_get_length(blocks); bi++) {
                    JsonObject  *block;
                    const gchar *btype;

                    block = json_array_get_object_element(blocks, bi);
                    if (block == NULL)
                        continue;

                    btype = json_object_get_string_member_with_default(
                        block, "type", "");
                    if (g_strcmp0(btype, "text") == 0) {
                        const gchar *t;

                        t = json_object_get_string_member_with_default(
                            block, "text", "");
                        if (t[0] != '\0') {
                            if (text_buf->len > 0)
                                g_string_append_c(text_buf, '\n');
                            g_string_append(text_buf, t);
                        }
                    }
                }

                if (text_buf->len > 0) {
                    json_builder_begin_object(b);
                    json_builder_set_member_name(b, "role");
                    json_builder_add_string_value(b, "assistant");
                    json_builder_set_member_name(b, "content");
                    json_builder_add_string_value(b, text_buf->str);
                    json_builder_end_object(b);
                }

                g_string_free(text_buf, TRUE);
            }
        }

        g_object_unref(lp);
    }
    g_strfreev(lines);

    json_builder_end_array(b);
    root = json_builder_get_root(b);
    result = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    return result;
}

/* ------------------------------------------------------------------ */
/* Route handlers: existing monitoring endpoints                       */
/* ------------------------------------------------------------------ */

static void
handle_root(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    LcDashboard *self = LC_DASHBOARD(user_data);

    (void)server;
    (void)path;
    (void)query;

    /*
     * Pages are server-rendered through htmx-glib's router.  Until
     * 0.24.0 this served one static 291-line C string literal, which
     * is why the UI had three tabs and no way to grow.
     */
    /* Every page that changes something is a POST (#762). */
    if (soup_server_message_get_method(msg) != SOUP_METHOD_GET &&
        soup_server_message_get_method(msg) != SOUP_METHOD_HEAD &&
        !dashboard_write_allowed(self, msg))
        return;

    if (self->pages != NULL && lc_dash_pages_dispatch(self->pages, msg))
        return;

    soup_server_message_set_status(msg, 404, NULL);
    soup_server_message_set_response(msg, "text/plain",
                                     SOUP_MEMORY_STATIC,
                                     "Not found", 9);
}

static void
handle_api_stats(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    LcDashboard *self = LC_DASHBOARD(user_data);
    JsonBuilder *b;
    JsonNode    *root;
    g_autofree gchar *json_str = NULL;
    gint64       now;
    guint        active_sessions = 0;
    gint64       total_messages  = 0;
    guint        pending_messages = 0;
    gint64       audit_entries   = 0;

    (void)server;
    (void)path;
    (void)query;

    now = g_get_real_time() / G_USEC_PER_SEC;

    if (self->session_manager != NULL)
        active_sessions = lc_session_manager_get_count(
            self->session_manager);

    if (self->database != NULL)
        lc_database_count_rows(self->database, &total_messages,
                               &audit_entries, NULL);

    b = json_builder_new();
    json_builder_begin_object(b);

    json_builder_set_member_name(b, "active_sessions");
    json_builder_add_int_value(b, (gint64)active_sessions);

    json_builder_set_member_name(b, "total_messages");
    json_builder_add_int_value(b, total_messages);

    json_builder_set_member_name(b, "pending_messages");
    json_builder_add_int_value(b, (gint64)pending_messages);

    json_builder_set_member_name(b, "audit_entries");
    json_builder_add_int_value(b, audit_entries);

    json_builder_set_member_name(b, "uptime_seconds");
    json_builder_add_int_value(b, now - self->start_time);

    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

/*
 * load_sessions_thread:
 * GTaskThreadFunc — runs lc_database_load_sessions() and builds the
 * JSON response on a worker thread so it doesn't block the main loop.
 */
static void
load_sessions_thread(
    GTask        *task,
    gpointer      source_obj,
    gpointer      task_data,
    GCancellable *cancellable
){
    DashboardSessionsData *sd = (DashboardSessionsData *)task_data;
    GPtrArray   *sessions;
    JsonBuilder *b;
    JsonNode    *root;
    gchar       *json_str;

    (void)source_obj;
    (void)cancellable;

    b = json_builder_new();
    json_builder_begin_array(b);

    sessions = lc_database_load_sessions(sd->database, NULL);
    if (sessions != NULL) {
        guint i;

        for (i = 0; i < sessions->len; i++) {
            LcDbSession *s;

            s = (LcDbSession *)g_ptr_array_index(sessions, i);

            json_builder_begin_object(b);

            json_builder_set_member_name(b, "key");
            json_builder_add_string_value(b,
                s->session_key ? s->session_key : "");

            json_builder_set_member_name(b, "sender");
            json_builder_add_string_value(b,
                s->sender ? s->sender : "");

            json_builder_set_member_name(b, "channel");
            json_builder_add_string_value(b,
                s->channel ? s->channel : "");

            json_builder_set_member_name(b, "room");
            json_builder_add_string_value(b,
                s->room ? s->room : "");

            json_builder_set_member_name(b, "status");
            json_builder_add_string_value(b, "active");

            json_builder_set_member_name(b, "created_at");
            json_builder_add_int_value(b, s->created_at);

            json_builder_end_object(b);
        }

        g_ptr_array_unref(sessions);
    }

    json_builder_end_array(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    g_task_return_pointer(task, json_str, g_free);
}

/*
 * load_sessions_done:
 * GAsyncReadyCallback — sends the rendered sessions JSON back on the
 * paused HTTP response and unpauses it.
 */
static void
load_sessions_done(
    GObject      *source_obj,
    GAsyncResult *res,
    gpointer      user_data
){
    DashboardSessionsData *sd = (DashboardSessionsData *)user_data;
    GError *error = NULL;
    gchar  *json_str;

    (void)source_obj;

    json_str = (gchar *)g_task_propagate_pointer(G_TASK(res), &error);
    if (error != NULL) {
        dash_error(sd->msg, sd->gone, 500, error->message);
        g_error_free(error);
    } else {
        dash_answer(sd->msg, sd->gone, 200, json_str);
        g_free(json_str);
    }

    dash_release(sd->msg, &sd->gone);
    g_clear_object(&sd->database);
    g_slice_free(DashboardSessionsData, sd);
}

static void
handle_api_sessions(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    LcDashboard           *self = LC_DASHBOARD(user_data);
    DashboardSessionsData *sd;
    GTask                 *task;

    (void)server;
    (void)path;
    (void)query;

    if (self->database == NULL) {
        send_json_response(msg, 200, "[]");
        return;
    }

    sd = g_slice_new0(DashboardSessionsData);
    sd->msg      = dash_hold(msg, &sd->gone);
    sd->database = g_object_ref(self->database);

    task = g_task_new(NULL, NULL, load_sessions_done, sd);
    g_task_set_task_data(task, sd, NULL); /* freed in done cb */
    g_task_run_in_thread(task, load_sessions_thread);
    g_object_unref(task);
}

/*
 * query_audit_thread:
 * GTaskThreadFunc — runs lc_database_query_audit() and builds the
 * JSON response on a worker thread so it doesn't block the main loop.
 */
static void
query_audit_thread(
    GTask        *task,
    gpointer      source_obj,
    gpointer      task_data,
    GCancellable *cancellable
){
    DashboardAuditData *ad = (DashboardAuditData *)task_data;
    GPtrArray   *entries;
    JsonBuilder *b;
    JsonNode    *root;
    gchar       *json_str;

    (void)source_obj;
    (void)cancellable;

    b = json_builder_new();
    json_builder_begin_array(b);

    entries = lc_database_query_audit(ad->database,
                                      ad->action_filter,
                                      NULL, NULL,
                                      0, ad->limit, NULL);
    if (entries != NULL) {
        guint i;

        for (i = 0; i < entries->len; i++) {
            LcDbAuditEntry *e;

            e = (LcDbAuditEntry *)g_ptr_array_index(entries, i);

            json_builder_begin_object(b);

            json_builder_set_member_name(b, "timestamp");
            json_builder_add_int_value(b, e->timestamp);

            json_builder_set_member_name(b, "action");
            json_builder_add_string_value(b,
                e->action ? e->action : "");

            json_builder_set_member_name(b, "channel");
            json_builder_add_string_value(b,
                e->channel ? e->channel : "");

            json_builder_set_member_name(b, "sender");
            json_builder_add_string_value(b,
                e->sender ? e->sender : "");

            json_builder_set_member_name(b, "details");
            json_builder_add_string_value(b,
                e->detail ? e->detail : "");

            json_builder_end_object(b);
        }

        g_ptr_array_unref(entries);
    }

    json_builder_end_array(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    g_task_return_pointer(task, json_str, g_free);
}

/*
 * query_audit_done:
 * GAsyncReadyCallback — sends the rendered audit JSON back on the
 * paused HTTP response and unpauses it.
 */
static void
query_audit_done(
    GObject      *source_obj,
    GAsyncResult *res,
    gpointer      user_data
){
    DashboardAuditData *ad = (DashboardAuditData *)user_data;
    GError *error = NULL;
    gchar  *json_str;

    (void)source_obj;

    json_str = (gchar *)g_task_propagate_pointer(G_TASK(res), &error);
    if (error != NULL) {
        dash_error(ad->msg, ad->gone, 500, error->message);
        g_error_free(error);
    } else {
        dash_answer(ad->msg, ad->gone, 200, json_str);
        g_free(json_str);
    }

    dash_release(ad->msg, &ad->gone);
    g_clear_object(&ad->database);
    g_free(ad->action_filter);
    g_slice_free(DashboardAuditData, ad);
}

static void
handle_api_audit(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    LcDashboard        *self = LC_DASHBOARD(user_data);
    DashboardAuditData *ad;
    GTask              *task;
    gint                limit = 25;
    const gchar        *action_filter = NULL;

    (void)server;
    (void)path;

    if (self->database == NULL) {
        send_json_response(msg, 200, "[]");
        return;
    }

    if (query != NULL) {
        const gchar *limit_str;
        const gchar *action_str;

        limit_str = (const gchar *)g_hash_table_lookup(query, "limit");
        if (limit_str != NULL) {
            gint64 v = g_ascii_strtoll(limit_str, NULL, 10);
            if (v > 0 && v <= 1000)
                limit = (gint)v;
        }

        action_str = (const gchar *)g_hash_table_lookup(query, "action");
        if (action_str != NULL && action_str[0] != '\0')
            action_filter = action_str;
    }

    ad = g_slice_new0(DashboardAuditData);
    ad->msg           = dash_hold(msg, &ad->gone);
    ad->database      = g_object_ref(self->database);
    ad->limit         = limit;
    ad->action_filter = g_strdup(action_filter);

    task = g_task_new(NULL, NULL, query_audit_done, ad);
    g_task_set_task_data(task, ad, NULL); /* freed in done cb */
    g_task_run_in_thread(task, query_audit_thread);
    g_object_unref(task);
}

/* ------------------------------------------------------------------ */
/* Route handlers: chat endpoints                                      */
/* ------------------------------------------------------------------ */

static void
on_dashboard_chat_finish(GObject      *source,
                         GAsyncResult *result,
                         gpointer      user_data)
{
    DashboardChatData          *data    = (DashboardChatData *)user_data;
    LcSession                  *session = LC_SESSION(source);
    LcOutboundMessage          *outbound = NULL;
    GError                     *error = NULL;
    JsonBuilder                *b;
    JsonNode                   *root;
    g_autofree gchar           *json_str = NULL;

    outbound = lc_session_process_message_finish(session, result, &error);

    b = json_builder_new();
    json_builder_begin_object(b);

    if (outbound != NULL) {
        const gchar *body;
        const gchar *html;

        body = lc_outbound_message_get_body(outbound);
        html = lc_outbound_message_get_html_body(outbound);

        json_builder_set_member_name(b, "response");
        json_builder_add_string_value(b, body ? body : "");

        json_builder_set_member_name(b, "html");
        json_builder_add_string_value(b, html ? html : "");

        json_builder_set_member_name(b, "session_key");
        json_builder_add_string_value(b,
            data->session_key ? data->session_key : "");

        lc_outbound_message_free(outbound);
    } else if (error != NULL) {
        json_builder_set_member_name(b, "error");
        json_builder_add_string_value(b, error->message);
        g_clear_error(&error);
    } else {
        /* Tool-only response -- no text content, not an error */
        json_builder_set_member_name(b, "response");
        json_builder_add_string_value(b, "");
    }

    json_builder_end_object(b);
    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    dash_answer(data->msg, data->gone, 200, json_str);
    dash_release(data->msg, &data->gone);

    g_free(data->session_key);
    g_slice_free(DashboardChatData, data);
}

static void
handle_api_chat_send(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    LcDashboard      *self = LC_DASHBOARD(user_data);
    g_autoptr(JsonParser) parser = NULL;
    JsonObject        *body_obj;
    const gchar       *message_text;
    const gchar       *session_key;
    LcSession         *session;
    LcInboundMessage  *inbound;
    DashboardChatData *data;

    (void)server;
    (void)path;
    (void)query;

    if (!dashboard_write_allowed(self, msg))
        return;

    if (self->session_manager == NULL) {
        send_json_error(msg, 503, "Session manager not available");
        return;
    }

    parser = parse_request_body(msg);
    if (parser == NULL) {
        send_json_error(msg, 400, "Invalid JSON body");
        return;
    }

    body_obj = json_node_get_object(json_parser_get_root(parser));
    message_text = json_object_get_string_member_with_default(
        body_obj, "message", NULL);
    if (message_text == NULL || message_text[0] == '\0') {
        send_json_error(msg, 400, "Missing 'message' field");
        return;
    }

    session_key = json_object_get_string_member_with_default(
        body_obj, "session_key", NULL);
    if (session_key == NULL || session_key[0] == '\0')
        session_key = self->active_session_key;

    session = lc_session_manager_get_or_create(
        self->session_manager, session_key);
    if (session == NULL) {
        send_json_error(msg, 503, "Session limit reached");
        return;
    }

    inbound = lc_inbound_message_new(
        "dashboard", "dashboard-user", "Dashboard User",
        "dashboard", NULL, message_text, 0);

    /* Pause HTTP response until AI finishes */
    data = g_slice_new0(DashboardChatData);
    data->msg         = dash_hold(msg, &data->gone);
    data->session_key = g_strdup(session_key);

    lc_session_process_message_async(session, inbound, NULL,
                                     on_dashboard_chat_finish, data);
    lc_inbound_message_free(inbound);
}

/*
 * load_history_thread:
 * GTaskThreadFunc — reads and parses a JSONL conversation file on a
 * worker thread so large files don't block the main loop.
 */
static void
load_history_thread(
    GTask        *task,
    gpointer      source_obj,
    gpointer      task_data,
    GCancellable *cancellable
){
    DashboardHistoryData *hd = (DashboardHistoryData *)task_data;
    gchar *history;

    (void)source_obj;
    (void)cancellable;

    history = load_conversation_history(
        hd->workspace, (const gchar * const *)hd->claude_dirs,
        hd->ai_session_id);
    g_task_return_pointer(task, history, g_free);
}

/*
 * load_history_done:
 * GAsyncReadyCallback — sends the rendered history JSON back on the
 * paused HTTP response and unpauses it.
 */
static void
load_history_done(
    GObject      *source_obj,
    GAsyncResult *res,
    gpointer      user_data
){
    DashboardHistoryData *hd = (DashboardHistoryData *)user_data;
    GError *error = NULL;
    gchar  *history;

    (void)source_obj;

    history = (gchar *)g_task_propagate_pointer(G_TASK(res), &error);
    if (error != NULL) {
        dash_error(hd->msg, hd->gone, 500, error->message);
        g_error_free(error);
    } else {
        dash_answer(hd->msg, hd->gone, 200, history);
        g_free(history);
    }

    dash_release(hd->msg, &hd->gone);
    g_free(hd->workspace);
    g_strfreev(hd->claude_dirs);
    g_free(hd->ai_session_id);
    g_slice_free(DashboardHistoryData, hd);
}

/*
 * dispatch_history_async:
 * Pauses the HTTP response, dispatches JSONL load to a worker thread.
 */
static void
dispatch_history_async(
    LcDashboard       *self,
    SoupServerMessage *msg,
    const gchar       *ai_session_id
){
    DashboardHistoryData *hd;
    GTask                *task;

    hd = g_slice_new0(DashboardHistoryData);
    hd->msg           = dash_hold(msg, &hd->gone);
    hd->workspace     = g_strdup(self->workspace);
    hd->claude_dirs   = claude_config_dirs(self);
    hd->ai_session_id = g_strdup(ai_session_id);

    task = g_task_new(NULL, NULL, load_history_done, hd);
    g_task_set_task_data(task, hd, NULL); /* freed in done cb */
    g_task_run_in_thread(task, load_history_thread);
    g_object_unref(task);
}

static void
handle_api_chat_history(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    LcDashboard *self = LC_DASHBOARD(user_data);
    const gchar *session_key = NULL;
    const gchar *ai_session_id = NULL;

    (void)server;
    (void)path;

    if (query != NULL)
        session_key = (const gchar *)g_hash_table_lookup(
            query, "session_key");
    if (session_key == NULL || session_key[0] == '\0')
        session_key = self->active_session_key;

    /* Look up ai_session_id from session manager (fast, in-memory) */
    if (self->session_manager != NULL) {
        LcSession *session;

        session = lc_session_manager_get(
            self->session_manager, session_key);
        if (session != NULL)
            ai_session_id = lc_session_get_ai_session_id(session);
    }

    /* Fall back to database if session manager didn't have it */
    if (ai_session_id == NULL && self->database != NULL) {
        GPtrArray *sessions;

        sessions = lc_database_load_sessions(self->database, NULL);
        if (sessions != NULL) {
            guint i;

            for (i = 0; i < sessions->len; i++) {
                LcDbSession *s;

                s = (LcDbSession *)g_ptr_array_index(sessions, i);
                if (g_strcmp0(s->session_key, session_key) == 0) {
                    ai_session_id = s->ai_session_id;
                    break;
                }
            }

            /* Dispatch async before unreffing -- ai_session_id is
             * borrowed from the GPtrArray, but dispatch_history_async
             * copies it via g_strdup. */
            dispatch_history_async(self, msg, ai_session_id);
            g_ptr_array_unref(sessions);
            return;
        }
    }

    /* Common path: ai_session_id found in session manager or NULL */
    dispatch_history_async(self, msg, ai_session_id);
}

/*
 * load_chat_sessions_thread:
 * GTaskThreadFunc — runs lc_database_load_sessions() and builds the
 * chat-sessions JSON (with ai_session_id, prompt_preview) on a worker
 * thread so it doesn't block the main loop.
 */
static void
load_chat_sessions_thread(
    GTask        *task,
    gpointer      source_obj,
    gpointer      task_data,
    GCancellable *cancellable
){
    DashboardSessionsData *sd = (DashboardSessionsData *)task_data;
    GPtrArray   *sessions;
    JsonBuilder *b;
    JsonNode    *root;
    gchar       *json_str;

    (void)source_obj;
    (void)cancellable;

    b = json_builder_new();
    json_builder_begin_array(b);

    sessions = lc_database_load_sessions(sd->database, NULL);
    if (sessions != NULL) {
        guint i;

        for (i = 0; i < sessions->len; i++) {
            LcDbSession *s;

            s = (LcDbSession *)g_ptr_array_index(sessions, i);

            json_builder_begin_object(b);

            json_builder_set_member_name(b, "key");
            json_builder_add_string_value(b,
                s->session_key ? s->session_key : "");

            json_builder_set_member_name(b, "ai_session_id");
            json_builder_add_string_value(b,
                s->ai_session_id ? s->ai_session_id : "");

            json_builder_set_member_name(b, "sender");
            json_builder_add_string_value(b,
                s->sender ? s->sender : "");

            json_builder_set_member_name(b, "channel");
            json_builder_add_string_value(b,
                s->channel ? s->channel : "");

            json_builder_set_member_name(b, "room");
            json_builder_add_string_value(b,
                s->room ? s->room : "");

            json_builder_set_member_name(b, "prompt_preview");
            json_builder_add_string_value(b,
                s->prompt_preview ? s->prompt_preview : "");

            json_builder_set_member_name(b, "created_at");
            json_builder_add_int_value(b, s->created_at);

            json_builder_set_member_name(b, "status");
            json_builder_add_string_value(b, "active");

            json_builder_end_object(b);
        }

        g_ptr_array_unref(sessions);
    }

    /* Also include active_session_key info */
    json_builder_end_array(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    g_task_return_pointer(task, json_str, g_free);
}

/*
 * load_chat_sessions_done:
 * GAsyncReadyCallback — sends the rendered chat-sessions JSON back on
 * the paused HTTP response and unpauses it.
 */
static void
load_chat_sessions_done(
    GObject      *source_obj,
    GAsyncResult *res,
    gpointer      user_data
){
    DashboardSessionsData *sd = (DashboardSessionsData *)user_data;
    GError *error = NULL;
    gchar  *json_str;

    (void)source_obj;

    json_str = (gchar *)g_task_propagate_pointer(G_TASK(res), &error);
    if (error != NULL) {
        dash_error(sd->msg, sd->gone, 500, error->message);
        g_error_free(error);
    } else {
        dash_answer(sd->msg, sd->gone, 200, json_str);
        g_free(json_str);
    }

    dash_release(sd->msg, &sd->gone);
    g_clear_object(&sd->database);
    g_slice_free(DashboardSessionsData, sd);
}

static void
handle_api_chat_sessions(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    LcDashboard           *self = LC_DASHBOARD(user_data);
    DashboardSessionsData *sd;
    GTask                 *task;

    (void)server;
    (void)path;
    (void)query;

    if (self->database == NULL) {
        send_json_response(msg, 200, "[]");
        return;
    }

    sd = g_slice_new0(DashboardSessionsData);
    sd->msg      = dash_hold(msg, &sd->gone);
    sd->database = g_object_ref(self->database);

    task = g_task_new(NULL, NULL, load_chat_sessions_done, sd);
    g_task_set_task_data(task, sd, NULL); /* freed in done cb */
    g_task_run_in_thread(task, load_chat_sessions_thread);
    g_object_unref(task);
}

static void
handle_api_chat_switch(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    LcDashboard       *self = LC_DASHBOARD(user_data);
    g_autoptr(JsonParser) parser = NULL;
    JsonObject        *body_obj;
    const gchar       *new_key;
    JsonBuilder       *b;
    JsonNode          *root;
    g_autofree gchar  *json_str = NULL;

    (void)server;
    (void)path;
    (void)query;

    if (!dashboard_write_allowed(self, msg))
        return;

    parser = parse_request_body(msg);
    if (parser == NULL) {
        send_json_error(msg, 400, "Invalid JSON body");
        return;
    }

    body_obj = json_node_get_object(json_parser_get_root(parser));
    new_key = json_object_get_string_member_with_default(
        body_obj, "session_key", NULL);
    if (new_key == NULL || new_key[0] == '\0') {
        send_json_error(msg, 400, "Missing 'session_key' field");
        return;
    }

    g_free(self->active_session_key);
    self->active_session_key = g_strdup(new_key);

    b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "ok");
    json_builder_add_boolean_value(b, TRUE);
    json_builder_set_member_name(b, "session_key");
    json_builder_add_string_value(b, self->active_session_key);
    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    send_json_response(msg, 200, json_str);
}

/* ------------------------------------------------------------------ */
/* Route handlers: command endpoints                                   */
/* ------------------------------------------------------------------ */

static void
handle_api_commands(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    LcDashboard *self = LC_DASHBOARD(user_data);
    JsonBuilder *b;
    JsonNode    *root;
    g_autofree gchar *json_str = NULL;

    (void)server;
    (void)path;
    (void)query;

    b = json_builder_new();
    json_builder_begin_array(b);

    if (self->config != NULL) {
        GPtrArray *commands;

        commands = lc_config_get_commands(self->config);
        if (commands != NULL) {
            guint i;

            for (i = 0; i < commands->len; i++) {
                LcCommand       *cmd;
                LcCronPayloadKind kind;

                cmd = (LcCommand *)g_ptr_array_index(commands, i);
                kind = lc_command_get_payload_kind(cmd);

                json_builder_begin_object(b);

                json_builder_set_member_name(b, "name");
                json_builder_add_string_value(b,
                    lc_command_get_name(cmd));

                json_builder_set_member_name(b, "description");
                json_builder_add_string_value(b,
                    lc_command_get_description(cmd)
                        ? lc_command_get_description(cmd) : "");

                json_builder_set_member_name(b, "kind");
                json_builder_add_string_value(b,
                    kind == LC_CRON_PAYLOAD_SHELL_COMMAND
                        ? "shell_command" : "ai_prompt");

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

/* The command could not be started (it is started on a worker, #596). */
static void
on_command_shell_spawn_failed(const GError *error,
                              gpointer      user_data)
{
    DashboardCommandData *data = (DashboardCommandData *)user_data;
    g_autofree gchar     *err_msg = NULL;

    err_msg = g_strdup_printf("Failed to spawn: %s", error->message);
    dash_error(data->msg, data->gone, 500, err_msg);
    dash_release(data->msg, &data->gone);

    g_free(data->cmd_name);
    g_slice_free(DashboardCommandData, data);
}

static void
on_command_shell_finish(GObject      *source,
                        GAsyncResult *result,
                        gpointer      user_data)
{
    DashboardCommandData *data = (DashboardCommandData *)user_data;
    GSubprocess          *proc = G_SUBPROCESS(source);
    g_autofree gchar     *stdout_buf = NULL;
    GError               *error = NULL;
    JsonBuilder          *b;
    JsonNode             *root;
    g_autofree gchar     *json_str = NULL;
    gboolean              success;

    g_subprocess_communicate_utf8_finish(proc, result,
                                         &stdout_buf, NULL, &error);

    success = (error == NULL) && g_subprocess_get_successful(proc);

    b = json_builder_new();
    json_builder_begin_object(b);

    json_builder_set_member_name(b, "command");
    json_builder_add_string_value(b, data->cmd_name);

    if (error != NULL) {
        json_builder_set_member_name(b, "error");
        json_builder_add_string_value(b, error->message);
        json_builder_set_member_name(b, "exit_code");
        json_builder_add_int_value(b, -1);
        g_clear_error(&error);
    } else {
        json_builder_set_member_name(b, "output");
        json_builder_add_string_value(b,
            stdout_buf ? g_strstrip(stdout_buf) : "");
        json_builder_set_member_name(b, "exit_code");
        json_builder_add_int_value(b, success ? 0 : 1);
    }

    json_builder_end_object(b);
    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    dash_answer(data->msg, data->gone, 200, json_str);
    dash_release(data->msg, &data->gone);

    g_free(data->cmd_name);
    g_slice_free(DashboardCommandData, data);
}

static void
on_command_ai_finish(GObject      *source,
                     GAsyncResult *result,
                     gpointer      user_data)
{
    DashboardCommandData       *data    = (DashboardCommandData *)user_data;
    LcSession                  *session = LC_SESSION(source);
    LcOutboundMessage          *outbound = NULL;
    GError                     *error = NULL;
    JsonBuilder                *b;
    JsonNode                   *root;
    g_autofree gchar           *json_str = NULL;

    outbound = lc_session_process_message_finish(session, result, &error);

    b = json_builder_new();
    json_builder_begin_object(b);

    json_builder_set_member_name(b, "command");
    json_builder_add_string_value(b, data->cmd_name);

    if (outbound != NULL) {
        const gchar *body;

        body = lc_outbound_message_get_body(outbound);
        json_builder_set_member_name(b, "response");
        json_builder_add_string_value(b, body ? body : "");
        lc_outbound_message_free(outbound);
    } else if (error != NULL) {
        json_builder_set_member_name(b, "error");
        json_builder_add_string_value(b, error->message);
        g_clear_error(&error);
    } else {
        /* Tool-only response -- no text content, not an error */
        json_builder_set_member_name(b, "response");
        json_builder_add_string_value(b, "");
    }

    json_builder_end_object(b);
    root = json_builder_get_root(b);
    json_str = json_node_to_string(root);
    json_node_unref(root);
    g_object_unref(b);

    dash_answer(data->msg, data->gone, 200, json_str);
    dash_release(data->msg, &data->gone);

    g_free(data->cmd_name);
    g_slice_free(DashboardCommandData, data);
}

static void
handle_api_commands_run(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    LcDashboard       *self = LC_DASHBOARD(user_data);
    g_autoptr(JsonParser) parser = NULL;
    JsonObject        *body_obj;
    const gchar       *cmd_name;
    GPtrArray         *commands;
    LcCommand         *found = NULL;
    guint              i;

    (void)server;
    (void)path;
    (void)query;

    if (!dashboard_write_allowed(self, msg))
        return;

    if (self->config == NULL) {
        send_json_error(msg, 503, "Config not available");
        return;
    }

    parser = parse_request_body(msg);
    if (parser == NULL) {
        send_json_error(msg, 400, "Invalid JSON body");
        return;
    }

    body_obj = json_node_get_object(json_parser_get_root(parser));
    cmd_name = json_object_get_string_member_with_default(
        body_obj, "command", NULL);
    if (cmd_name == NULL || cmd_name[0] == '\0') {
        send_json_error(msg, 400, "Missing 'command' field");
        return;
    }

    commands = lc_config_get_commands(self->config);
    if (commands == NULL) {
        send_json_error(msg, 404, "No commands configured");
        return;
    }

    for (i = 0; i < commands->len; i++) {
        LcCommand *cmd;

        cmd = (LcCommand *)g_ptr_array_index(commands, i);
        if (g_strcmp0(lc_command_get_name(cmd), cmd_name) == 0) {
            found = cmd;
            break;
        }
    }

    if (found == NULL) {
        send_json_error(msg, 404, "Unknown command");
        return;
    }

    if (lc_command_get_payload_kind(found) ==
        LC_CRON_PAYLOAD_SHELL_COMMAND)
    {
        DashboardCommandData *data;
        const gchar          *argv[] = { "/bin/sh", "-c", NULL, NULL };

        data = g_slice_new0(DashboardCommandData);
        data->msg       = dash_hold(msg, &data->gone);
        data->cmd_name  = g_strdup(cmd_name);

        /* Forked on a worker, not in the route handler (#596). */
        argv[2] = lc_command_get_payload(found);
        lc_spawn_communicate_utf8_async(
            NULL,
            G_SUBPROCESS_FLAGS_STDOUT_PIPE |
            G_SUBPROCESS_FLAGS_STDERR_MERGE,
            argv, NULL,
            on_command_shell_finish,
            on_command_shell_spawn_failed,
            data);
    } else {
        /* AI prompt command */
        g_autofree gchar  *sess_key = NULL;
        LcSession         *session;
        LcInboundMessage  *inbound;
        DashboardCommandData *data;

        if (self->session_manager == NULL) {
            send_json_error(msg, 503, "Session manager not available");
            return;
        }

        sess_key = g_strdup_printf("command::%s", cmd_name);
        session = lc_session_manager_get_or_create(
            self->session_manager, sess_key);
        if (session == NULL) {
            send_json_error(msg, 503, "Session limit reached");
            return;
        }

        inbound = lc_inbound_message_new(
            "dashboard", "dashboard-user", "Dashboard User",
            "dashboard", NULL, lc_command_get_payload(found), 0);

        data = g_slice_new0(DashboardCommandData);
        data->msg       = dash_hold(msg, &data->gone);
        data->cmd_name  = g_strdup(cmd_name);

        lc_session_process_message_async(session, inbound, NULL,
                                         on_command_ai_finish, data);
        lc_inbound_message_free(inbound);
    }
}

/* ------------------------------------------------------------------ */
/* Visualizer route handlers                                           */
/* ------------------------------------------------------------------ */

/*
 * Serve a file from the filesystem. Sets appropriate Content-Type
 * based on file extension. Returns 404 if file cannot be read.
 */
static void
serve_static_file(SoupServerMessage *msg,
                  const gchar       *file_path,
                  const gchar       *content_type)
{
    g_autofree gchar *contents = NULL;
    gsize             length   = 0;
    GError           *error    = NULL;

    if (!g_file_get_contents(file_path, &contents, &length, &error)) {
        static const gchar err_body[] = "Not found";
        soup_server_message_set_status(msg, 404, NULL);
        soup_server_message_set_response(msg,
            "text/plain",
            SOUP_MEMORY_STATIC,
            err_body, sizeof(err_body) - 1);
        g_clear_error(&error);
        return;
    }

    soup_server_message_set_status(msg, 200, NULL);
    soup_server_message_set_response(msg,
        content_type,
        SOUP_MEMORY_COPY,
        contents, length);
}

/*
 * Map a URL path suffix (e.g. "three.module.js") to a MIME type.
 * Returns "application/octet-stream" for unknown extensions.
 */
static const gchar *
mime_for_path(const gchar *path)
{
    if (g_str_has_suffix(path, ".html"))
        return "text/html; charset=utf-8";
    if (g_str_has_suffix(path, ".js"))
        return "application/javascript";
    if (g_str_has_suffix(path, ".css"))
        return "text/css";
    if (g_str_has_suffix(path, ".json"))
        return "application/json";
    if (g_str_has_suffix(path, ".png"))
        return "image/png";
    if (g_str_has_suffix(path, ".svg"))
        return "image/svg+xml";
    return "application/octet-stream";
}

/*
 * handle_visualizer — serves GET /visualizer (→ index.html) or any
 * static file under /visualizer/ including js/ and js/modules/.
 * Path traversal (.. segments) and null bytes are rejected with 400.
 */
static void
handle_visualizer(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    LcDashboard     *self = LC_DASHBOARD(user_data);
    g_autofree gchar *file_path = NULL;
    const gchar      *content_type;
    const gchar      *method;

    (void)server;
    (void)query;

    method = soup_server_message_get_method(msg);
    if (g_strcmp0(method, "GET") != 0) {
        soup_server_message_set_status(msg, 405, NULL);
        return;
    }

    if (self->visualizer_path == NULL) {
        soup_server_message_set_status(msg, 503, NULL);
        soup_server_message_set_response(msg,
            "text/plain", SOUP_MEMORY_STATIC,
            "Visualizer path not configured", 30);
        return;
    }

    /*
     * Map URL paths:
     *   /visualizer          → <visualizer_path>/index.html
     *   /visualizer/         → <visualizer_path>/index.html
     *   /visualizer/<rel>    → <visualizer_path>/<rel>
     *
     * Reject any path containing ".." to block directory traversal.
     * Also verify the resolved path stays within the visualizer root.
     */
    if (strstr(path, "..") != NULL) {
        soup_server_message_set_status(msg, 400, NULL);
        return;
    }

    /*
     * Redirect the bare path to the directory form rather than serving
     * index.html there.
     *
     * index.html references its assets relatively ("js/main.js"), and a
     * browser resolves those against the *document* URL.  Served at
     * "/visualizer" that yields "/js/main.js", which does not exist —
     * the page loads, every module 404s, and the result is a blank
     * screen with no server-side error to show for it.  At
     * "/visualizer/" the same reference resolves to
     * "/visualizer/js/main.js" and works.
     *
     * Preserve the query string: it carries ?apiPort=, without which
     * the SSE stream would go to the wrong port.
     */
    if (g_strcmp0(path, "/visualizer") == 0) {
        SoupMessageHeaders *hdrs;
        g_autofree gchar   *location = NULL;
        GUri               *uri;
        const gchar        *q = NULL;

        uri = soup_server_message_get_uri(msg);
        if (uri != NULL)
            q = g_uri_get_query(uri);

        location = (q != NULL && q[0] != '\0')
            ? g_strdup_printf("/visualizer/?%s", q)
            : g_strdup("/visualizer/");

        soup_server_message_set_status(msg, 301, NULL);
        hdrs = soup_server_message_get_response_headers(msg);
        soup_message_headers_replace(hdrs, "Location", location);
        return;
    }

    if (g_strcmp0(path, "/visualizer/") == 0) {
        file_path = g_build_filename(self->visualizer_path,
                                     "index.html", NULL);
        content_type = "text/html; charset=utf-8";
    } else if (g_str_has_prefix(path, "/visualizer/")) {
        const gchar *rel = path + strlen("/visualizer/");
        if (rel[0] == '\0') {
            file_path = g_build_filename(self->visualizer_path,
                                         "index.html", NULL);
            content_type = "text/html; charset=utf-8";
        } else {
            file_path = g_build_filename(self->visualizer_path, rel, NULL);
            content_type = mime_for_path(rel);
        }
    } else {
        soup_server_message_set_status(msg, 404, NULL);
        return;
    }

    /* Belt-and-suspenders: ensure the resolved path is still under the
     * visualizer root, even after symlink/normalisation resolution. */
    {
        gchar *real_root = realpath(self->visualizer_path, NULL);
        gchar *real_file = realpath(file_path, NULL);

        if (real_root != NULL && real_file != NULL) {
            gsize root_len = strlen(real_root);
            if (strncmp(real_file, real_root, root_len) != 0 ||
                (real_file[root_len] != '/' &&
                 real_file[root_len] != '\0'))
            {
                free(real_root);
                free(real_file);
                soup_server_message_set_status(msg, 400, NULL);
                return;
            }
        }
        free(real_root);
        free(real_file);
    }

    serve_static_file(msg, file_path, content_type);
}

/* ------------------------------------------------------------------ */
/* GObject lifecycle                                                   */
/* ------------------------------------------------------------------ */

static void
lc_dashboard_dispose(GObject *object)
{
    LcDashboard *self = LC_DASHBOARD(object);

    g_clear_pointer(&self->pages, lc_dash_pages_free);

    lc_dashboard_stop(self);
    g_clear_object(&self->server);

    G_OBJECT_CLASS(lc_dashboard_parent_class)->dispose(object);
}

static void
lc_dashboard_finalize(GObject *object)
{
    LcDashboard *self = LC_DASHBOARD(object);

    g_free(self->workspace);
    g_free(self->active_session_key);
    g_free(self->visualizer_path);
    g_free(self->csrf_token);
    g_strfreev(self->allowed_hosts);

    G_OBJECT_CLASS(lc_dashboard_parent_class)->finalize(object);
}

static void
lc_dashboard_class_init(LcDashboardClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->dispose  = lc_dashboard_dispose;
    object_class->finalize = lc_dashboard_finalize;
}

static void
lc_dashboard_init(LcDashboard *self)
{
    self->server              = NULL;
    self->database            = NULL;
    self->session_manager     = NULL;
    self->audit_log           = NULL;
    self->config              = NULL;
    self->workspace           = NULL;
    self->active_session_key  = NULL;
    self->visualizer_path     = NULL;
    self->start_time          = g_get_real_time() / G_USEC_PER_SEC;
    self->running             = FALSE;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

LcDashboard *
lc_dashboard_new(gpointer     database,
                 gpointer     session_manager,
                 gpointer     audit_log,
                 gpointer     config,
                 const gchar *workspace)
{
    LcDashboard *self;

    self = g_object_new(LC_TYPE_DASHBOARD, NULL);

    if (database != NULL)
        self->database = LC_DATABASE(database);
    if (session_manager != NULL)
        self->session_manager = LC_SESSION_MANAGER(session_manager);
    if (audit_log != NULL)
        self->audit_log = LC_AUDIT_LOG(audit_log);
    if (config != NULL)
        self->config = LC_CONFIG(config);

    self->workspace = g_strdup(workspace);
    if (self->config != NULL)
        self->allowed_hosts = lc_config_get_dashboard_allowed_hosts(
            self->config);
    self->active_session_key = g_strdup(
        "dashboard:local:dashboard-user");

    /*
     * Resolve visualizer path.  Priority order:
     *   1. dashboard.visualizer_path in config.yaml
     *   2. visualizer/ directory relative to the running binary
     *   3. visualizer/ relative to current working directory
     */
    {
        const gchar *cfg_path = NULL;

        if (self->config != NULL)
            cfg_path = lc_config_get_dashboard_visualizer_path(self->config);

        if (cfg_path != NULL && cfg_path[0] != '\0') {
            self->visualizer_path = g_strdup(cfg_path);
        } else {
            g_autofree gchar *exe_path = NULL;
            g_autofree gchar *exe_dir  = NULL;
            g_autofree gchar *cwd      = NULL;
            gchar            *candidates[5];
            gsize             i;

            /*
             * Search plausible locations rather than assuming one.
             *
             * The previous single guess was dirname(exe)/visualizer,
             * which is right for a binary installed next to its assets
             * but wrong for both real layouts: a dev build lives in
             * build/<type>/ (assets two levels up, in the source tree)
             * and an installed build puts them under
             * $PREFIX/share/libreclaw/.  So /visualizer 404'd in every
             * configuration unless dashboard.visualizer_path was set
             * by hand.
             *
             * Paths are relative to the binary so they work under any
             * PREFIX and any DESTDIR.
             */
            exe_path = g_file_read_link("/proc/self/exe", NULL);
            if (exe_path != NULL)
                exe_dir = g_path_get_dirname(exe_path);
            else
                exe_dir = g_get_current_dir();

            cwd = g_get_current_dir();

            /* installed alongside the binary */
            candidates[0] = g_build_filename(exe_dir, "visualizer", NULL);
            /* installed: <prefix>/bin/libreclaw -> <prefix>/share/... */
            candidates[1] = g_build_filename(exe_dir, "..", "share",
                                             "libreclaw", "visualizer",
                                             NULL);
            /* dev build: build/<type>/libreclaw -> <srcroot>/visualizer */
            candidates[2] = g_build_filename(exe_dir, "..", "..",
                                             "visualizer", NULL);
            /* run from the source root */
            candidates[3] = g_build_filename(cwd, "visualizer", NULL);
            candidates[4] = NULL;

            for (i = 0; candidates[i] != NULL; i++) {
                g_autofree gchar *index = NULL;

                index = g_build_filename(candidates[i], "index.html", NULL);
                if (self->visualizer_path == NULL &&
                    g_file_test(index, G_FILE_TEST_EXISTS))
                {
                    self->visualizer_path = g_strdup(candidates[i]);
                }
                g_free(candidates[i]);
            }

            if (self->visualizer_path != NULL) {
                g_info("Visualizer assets: %s", self->visualizer_path);
            } else {
                /* Keep the historical guess so the 404 names a concrete
                 * path an operator can act on. */
                self->visualizer_path = g_build_filename(exe_dir,
                                                         "visualizer",
                                                         NULL);
                g_warning("Visualizer assets not found; /visualizer will "
                          "404. Set dashboard.visualizer_path, or run "
                          "'make install-visualizer'.");
            }
        }
    }

    /* Server-rendered pages (0.24.0).  Subagent and skill manager are
     * attached later by LcApp, since they are built after the
     * dashboard; the pages tolerate NULL for both. */
    self->pages = lc_dash_pages_new(self->database,
                                    self->session_manager,
                                    NULL,
                                    NULL,
                                    NULL,
                                    self->config,
                                    g_get_real_time() / G_USEC_PER_SEC);

    return self;
}

void
lc_dashboard_set_allowed_hosts(LcDashboard         *self,
                               const gchar * const *hosts)
{
    g_return_if_fail(LC_IS_DASHBOARD(self));

    g_strfreev(self->allowed_hosts);
    self->allowed_hosts = g_strdupv((gchar **)hosts);
}

void
lc_dashboard_set_visualizer_path(LcDashboard *self,
                                  const gchar *path)
{
    g_return_if_fail(LC_IS_DASHBOARD(self));

    g_free(self->visualizer_path);
    self->visualizer_path = g_strdup(path);
}

/*
 * dash_route:
 *
 * Registers @callback at @path with dashboard_early() in front of it.
 * libsoup runs the early handler of the *most specific* registered
 * path, not of every prefix, so one early handler at "/" guarded the
 * root page and nothing else; each route needs its own.
 */
/* A route's handler, run inside the app's context (VENTURE #887). */
typedef struct {
    SoupServerCallback  callback;
    LcDashboard        *self;      /* borrowed: the server dies first */
} DashRoute;

static void
dash_route_dispatch(
    SoupServer        *server,
    SoupServerMessage *msg,
    const char        *path,
    GHashTable        *query,
    gpointer           user_data
){
    DashRoute    *route = user_data;
    GMainContext *pushed = lc_source_enter_dispatch_context();

    route->callback(server, msg, path, query, route->self);
    lc_source_leave_dispatch_context(pushed);
}

static void
dash_route(
    LcDashboard          *self,
    const gchar          *path,
    SoupServerCallback    callback
){
    DashRoute *route = g_new0(DashRoute, 1);

    route->callback = callback;
    route->self     = self;
    soup_server_add_early_handler(self->server, path, dashboard_early, self,
                                  NULL);
    soup_server_add_handler(self->server, path, dash_route_dispatch, route,
                            g_free);
}

gboolean
lc_dashboard_start(LcDashboard *self,
                   const gchar *bind_address,
                   guint        port,
                   GError     **error)
{
    g_return_val_if_fail(LC_IS_DASHBOARD(self), FALSE);

    if (self->running) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "Dashboard server is already running");
        return FALSE;
    }

    /* Host, method and body cap for every route, before the body (#762). */
    g_clear_pointer(&self->csrf_token, g_free);
    self->csrf_token = lc_secret_new_hex(32, error);
    if (self->csrf_token == NULL)
        return FALSE;

    self->server = soup_server_new(NULL, NULL);
    dash_route(self, "/api/csrf", handle_api_csrf);
    if (self->pages != NULL)
        lc_dash_pages_set_csrf_token(self->pages, self->csrf_token);

    /* Existing routes */
    dash_route(self, "/", handle_root);
    dash_route(self, "/api/stats", handle_api_stats);
    dash_route(self, "/api/sessions", handle_api_sessions);
    dash_route(self, "/api/audit", handle_api_audit);

    /* Chat routes */
    dash_route(self, "/api/chat/send", handle_api_chat_send);
    dash_route(self, "/api/chat/history", handle_api_chat_history);
    dash_route(self, "/api/chat/sessions", handle_api_chat_sessions);
    dash_route(self, "/api/chat/switch", handle_api_chat_switch);

    /* Command routes */
    dash_route(self, "/api/commands", handle_api_commands);
    dash_route(self, "/api/commands/run", handle_api_commands_run);

    /* Visualizer route — serves visualizer/index.html and vendor files */
    dash_route(self, "/visualizer", handle_visualizer);

    {
        g_autoptr(GSocketAddress) addr = NULL;
        g_autoptr(GInetAddress) inet_addr = NULL;

        inet_addr = g_inet_address_new_from_string(bind_address);
        if (inet_addr == NULL) {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "Invalid bind address: %s", bind_address);
            g_clear_object(&self->server);
            return FALSE;
        }

        addr = g_inet_socket_address_new(inet_addr, (guint16) port);
        if (!soup_server_listen(self->server, addr, 0, error)) {
            g_clear_object(&self->server);
            return FALSE;
        }
    }

    self->running = TRUE;
    g_info("Dashboard listening on %s:%u", bind_address, port);

    return TRUE;
}

void
lc_dashboard_stop(LcDashboard *self)
{
    g_return_if_fail(LC_IS_DASHBOARD(self));

    if (!self->running)
        return;

    if (self->server != NULL)
        soup_server_disconnect(self->server);

    self->running = FALSE;
    g_info("Dashboard stopped");
}

gboolean
lc_dashboard_is_running(LcDashboard *self)
{
    g_return_val_if_fail(LC_IS_DASHBOARD(self), FALSE);
    return self->running;
}

guint
lc_dashboard_get_port(LcDashboard *self)
{
    GSList *uris;
    guint   port = 0;

    g_return_val_if_fail(LC_IS_DASHBOARD(self), 0);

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

void
lc_dashboard_attach_late_subsystems(LcDashboard *self,
                                    gpointer     skill_manager,
                                    gpointer     subagent,
                                    gpointer     message_tracker)
{
    g_return_if_fail(LC_IS_DASHBOARD(self));

    if (self->pages == NULL)
        return;

    lc_dash_pages_set_late_subsystems(self->pages, skill_manager,
                                      subagent, message_tracker);
}
