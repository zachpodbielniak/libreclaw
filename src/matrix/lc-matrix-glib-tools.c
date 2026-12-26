/*
 * lc-matrix-glib-tools.c - The matrix-glib channel acting on its
 *                          account's behalf (#LcMatrixTools)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * VENTURE #735.  The agent's own libreclaw process owns the matrix-glib
 * client, its store and its crypto keys, so whatever an agent does in
 * Matrix beyond answering a message -- send somewhere else, list its
 * rooms, read back a room, fetch or post a file, react -- is done here,
 * asked for over the clawtilla link (`matrix.tool`, docs/bridge.org).  A
 * second client on the daemon would be another device with none of the
 * keys, and could read nothing in an encrypted room.
 *
 * What is allowed is decided by the daemon before it asks: which rooms,
 * whether at all, rehearsal, the record of what was sent.  This file
 * decides only what it must to be safe on its own: no file outside the
 * request's `root` (lc_matrix_tools_resolve_*() and _write_file(), on a
 * worker), sizes bounded before they are held, a user id answered only
 * with a direct chat that exists unless the request allows making one,
 * and nothing in an answer or a log that came from a credential.
 *
 * Every step returns to the channel's main context at once.  The network
 * is matrix-glib's asynchronous API; every file read and write, every
 * media encryption and decryption (AES-CTR and SHA-256 over the whole
 * file -- matrix-glib's own *_encrypted_async() do that on the calling
 * thread) and every MIME sniff runs on a worker with copied inputs.  The
 * test seam lc_matrix_glib_channel_test_set_tool_io_hook() is called at
 * the top of each worker, so a test can hold one and watch the loop.
 */

#include "matrix/lc-matrix-glib-channel.h"
#include "matrix/lc-matrix-glib-channel-private.h"
#include "util/lc-source.h"

#include <cmark.h>
#include <stdlib.h>
#include <string.h>

/* How long an event may take to be accepted by the homeserver. */
#define ECHO_WAIT_MS        (120000)

/* How long a direct chat made for a send may take to reach the client
 * encrypted. */
#define DM_WAIT_MS          (30000)

/* The most pages a history asks the homeserver for. */
#define HISTORY_PAGES_MAX   (3)

/* The longest reaction key, in bytes. */
#define REACTION_KEY_MAX    (64)

static void (*tool_io_hook)(const gchar *what) = NULL;

void
lc_matrix_glib_channel_test_set_tool_io_hook(void (*hook)(const gchar *what))
{
    tool_io_hook = hook;
}

/* ========================================================================= */
/* One call                                                                  */
/* ========================================================================= */

typedef struct _ToolCall ToolCall;
typedef void (*ToolStep)(ToolCall *call);

struct _ToolCall {
    LcMatrixGlibChannel *self;       /* ref */
    GTask               *task;       /* the caller's; completed once */
    JsonObject          *request;    /* ref */
    gchar               *action;

    /* The room, once resolved, and what runs next. */
    MatrixRoom          *room;       /* ref */
    ToolStep             after_room;
    gboolean             created_dm;
    MatrixClient        *client;     /* ref, while waiting on its signals */
    gchar               *dm_user;
    gchar               *dm_id;
    gulong               room_added_id;
    gulong               encrypted_id;
    guint                dm_timeout;  /* lc_source token */

    /* An event on its way, and what runs once it is accepted. */
    MatrixEvent         *echo;       /* ref */
    gulong               echo_handler;
    guint                echo_timeout; /* lc_source token */
    ToolStep             after_sent;
    gchar               *sent_id;

    /* send, react */
    gchar               *body;
    gboolean             markdown;
    gchar               *reply_to;
    gchar               *thread_root;
    GPtrArray           *mentions;   /* user ids */
    gchar               *event_id;
    gchar               *key;

    /* history */
    guint                limit;
    gint64               since;
    guint                pages;
    gboolean             partial;

    /* media */
    gchar               *root;
    gchar               *path;
    gchar               *name;
    gchar               *mime;
    gchar               *caption;
    gchar               *url;        /* mxc:// */
    guint64              max_bytes;
    gboolean             overwrite;
    GBytes              *data;       /* the plaintext */
    GBytes              *wire;       /* what crosses the network */
    MatrixEncryptedFile *file;       /* an encrypted attachment's */
    gchar               *written;
};

static void
tool_call_stop_waits(ToolCall *call)
{
    if (call->echo != NULL && call->echo_handler != 0)
        g_signal_handler_disconnect(call->echo, call->echo_handler);
    call->echo_handler = 0;
    g_clear_object(&call->echo);
    if (call->echo_timeout != 0)
        lc_source_remove(call->echo_timeout);
    call->echo_timeout = 0;

    if (call->client != NULL && call->room_added_id != 0)
        g_signal_handler_disconnect(call->client, call->room_added_id);
    call->room_added_id = 0;
    if (call->room != NULL && call->encrypted_id != 0)
        g_signal_handler_disconnect(call->room, call->encrypted_id);
    call->encrypted_id = 0;
    if (call->dm_timeout != 0)
        lc_source_remove(call->dm_timeout);
    call->dm_timeout = 0;
    g_clear_object(&call->client);
}

static void
tool_call_free(ToolCall *call)
{
    tool_call_stop_waits(call);
    g_clear_object(&call->task);
    g_clear_object(&call->self);
    g_clear_pointer(&call->request, json_object_unref);
    g_free(call->action);
    g_clear_object(&call->room);
    g_free(call->dm_user);
    g_free(call->dm_id);
    g_free(call->sent_id);
    g_free(call->body);
    g_free(call->reply_to);
    g_free(call->thread_root);
    g_clear_pointer(&call->mentions, g_ptr_array_unref);
    g_free(call->event_id);
    g_free(call->key);
    g_free(call->root);
    g_free(call->path);
    g_free(call->name);
    g_free(call->mime);
    g_free(call->caption);
    g_free(call->url);
    g_clear_pointer(&call->data, g_bytes_unref);
    g_clear_pointer(&call->wire, g_bytes_unref);
    g_clear_pointer(&call->file, matrix_encrypted_file_unref);
    g_free(call->written);
    g_free(call);
}

/* Completes the call with @answer (transfer full) and frees it. */
static void
tool_call_return(
    ToolCall   *call,
    JsonObject *answer
){
    tool_call_stop_waits(call);
    g_task_return_pointer(call->task, answer,
                          (GDestroyNotify)json_object_unref);
    tool_call_free(call);
}

/* Completes the call with @error (transfer full) and frees it. */
static void
tool_call_fail(
    ToolCall *call,
    GError   *error
){
    tool_call_stop_waits(call);
    g_info("matrix-glib: matrix tool %s refused: %s (%s)", call->action,
           lc_matrix_tools_error_reason(error), error->message);
    g_task_return_error(call->task, error);
    tool_call_free(call);
}

static void G_GNUC_PRINTF(3, 4)
tool_call_failf(
    ToolCall           *call,
    LcMatrixToolsError  code,
    const gchar        *format,
    ...
){
    va_list args;
    gchar *message;

    va_start(args, format);
    message = g_strdup_vprintf(format, args);
    va_end(args);
    tool_call_fail(call, g_error_new_literal(LC_MATRIX_TOOLS_ERROR, code,
                                             message));
    g_free(message);
}

/*
 * A homeserver's or matrix-glib's words, for an error: escaped, because
 * they may carry another party's text (a room name, a server's error
 * body) on its way to a log and to a person's screen.
 */
static gchar *
outside_words(const GError *error)
{
    return lc_verification_escape(error != NULL ? error->message
                                                : "unknown error");
}

/*
 * The client, or NULL after failing the call as not connected.  A
 * client whose first sync has not finished knows no rooms yet: an
 * answer from it would say "no such room" or list nothing, which reads
 * as a fact about the account, so it is not_connected until then.  Seen
 * with the real executable under ASan: `rooms` answered an empty list
 * between the connect and the first sync.
 *
 * The sync *state* cannot say so (VENTURE #842).  matrix-glib's v2
 * provider reports SYNCING the moment it starts, before it has read its
 * stored position, and only then drops to INITIAL when there was none;
 * BACKOFF after a failed first sync is not INITIAL either.  So the old
 * test of the state passed in that window, and under load (the store
 * read waits for a busy thread) `rooms` answered an empty list again.
 * The committed token is the fact: it is set from the store when the
 * rooms were loaded from it, or by the first batch once its rooms are
 * in, and by nothing else.  The channel always syncs with v2
 * (connect_step_client()); another provider is judged by its state.
 */
static MatrixClient *
tool_call_client(ToolCall *call)
{
    MatrixClient *client = lc_matrix_glib_channel_get_client(call->self);
    MatrixSyncProvider *provider;
    MatrixSyncState state;

    if (client == NULL) {
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_NOT_CONNECTED,
                        "the Matrix channel is not connected");
        return NULL;
    }
    state = matrix_client_get_sync_state(client);
    provider = matrix_client_get_sync_provider(client);
    if (state == MATRIX_SYNC_STATE_STOPPED ||
        state == MATRIX_SYNC_STATE_INITIAL ||
        (MATRIX_IS_SYNC_V2(provider) &&
         matrix_sync_v2_get_since(MATRIX_SYNC_V2(provider)) == NULL)) {
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_NOT_CONNECTED,
                        "the Matrix channel has not finished its first "
                        "sync");
        return NULL;
    }
    return client;
}

/* ========================================================================= */
/* Reading the request                                                       */
/* ========================================================================= */

/*
 * Each reader takes a member of the request.  A member of the wrong type
 * is refused (never read as absent): a daemon that sent `"limit": "5"`
 * has a bug worth hearing about, not a default.
 */
static gboolean
req_string(
    JsonObject   *request,
    const gchar  *name,
    gboolean      required,
    const gchar **out,
    GError      **error
){
    JsonNode *node;

    *out = NULL;
    if (!json_object_has_member(request, name) ||
        JSON_NODE_HOLDS_NULL(json_object_get_member(request, name))) {
        if (required)
            g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                        LC_MATRIX_TOOLS_ERROR_INVALID, "%s is required", name);
        return !required;
    }
    node = json_object_get_member(request, name);
    if (!JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_STRING ||
        !g_utf8_validate(json_node_get_string(node), -1, NULL)) {
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_INVALID, "%s must be a string",
                    name);
        return FALSE;
    }
    *out = json_node_get_string(node);
    if (required && (*out)[0] == '\0') {
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_INVALID, "%s is empty", name);
        return FALSE;
    }
    return TRUE;
}

static gboolean
req_bool(
    JsonObject  *request,
    const gchar *name,
    gboolean    *out,
    GError     **error
){
    JsonNode *node;

    *out = FALSE;
    if (!json_object_has_member(request, name))
        return TRUE;
    node = json_object_get_member(request, name);
    if (!JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_BOOLEAN) {
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_INVALID, "%s must be a boolean",
                    name);
        return FALSE;
    }
    *out = json_node_get_boolean(node);
    return TRUE;
}

/* An integer in [@min, @max], or @fallback when absent. */
static gboolean
req_int(
    JsonObject  *request,
    const gchar *name,
    gint64       min,
    gint64       max,
    gint64       fallback,
    gint64      *out,
    GError     **error
){
    JsonNode *node;
    gint64 value;

    *out = fallback;
    if (!json_object_has_member(request, name))
        return TRUE;
    node = json_object_get_member(request, name);
    if (!JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_INT64) {
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_INVALID, "%s must be an integer",
                    name);
        return FALSE;
    }
    value = json_node_get_int(node);
    if (value < min || value > max) {
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_INVALID,
                    "%s must be between %" G_GINT64_FORMAT " and %"
                    G_GINT64_FORMAT, name, min, max);
        return FALSE;
    }
    *out = value;
    return TRUE;
}

/* An optional event id: `$` and matrix-glib's own rule. */
static gboolean
req_event_id(
    JsonObject   *request,
    const gchar  *name,
    gboolean      required,
    gchar       **out,
    GError      **error
){
    const gchar *value;

    if (!req_string(request, name, required, &value, error))
        return FALSE;
    if (value == NULL)
        return TRUE;
    if (!matrix_id_is_valid_event_id(value)) {
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_INVALID,
                    "%s is not a Matrix event id", name);
        return FALSE;
    }
    *out = g_strdup(value);
    return TRUE;
}

/* `max_bytes`: 1 .. LC_MATRIX_TOOLS_LIMIT_MAX_BYTES, default 50 MiB. */
static gboolean
req_max_bytes(
    JsonObject *request,
    guint64    *out,
    GError    **error
){
    gint64 value;

    if (!req_int(request, "max_bytes", 1,
                 (gint64)LC_MATRIX_TOOLS_LIMIT_MAX_BYTES,
                 (gint64)LC_MATRIX_TOOLS_DEFAULT_MAX_BYTES, &value, error))
        return FALSE;
    *out = (guint64)value;
    return TRUE;
}

/* `reply_to` and `thread_root`, the two a send and an upload take. */
static gboolean
req_relation(
    ToolCall *call,
    GError  **error
){
    return req_event_id(call->request, "reply_to", FALSE, &call->reply_to,
                        error) &&
           req_event_id(call->request, "thread_root", FALSE,
                        &call->thread_root, error);
}

/* ========================================================================= */
/* Which room                                                                */
/* ========================================================================= */

/* @room_id as a room the account has joined, or fails the call. */
static gboolean
room_take_joined(
    ToolCall    *call,
    const gchar *room_id
){
    MatrixClient *client = lc_matrix_glib_channel_get_client(call->self);
    MatrixRoom *room;

    room = client != NULL ? matrix_client_get_room(client, room_id) : NULL;
    if (room == NULL) {
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_UNKNOWN_ROOM,
                        "this account knows no room %s", room_id);
        return FALSE;
    }
    if (matrix_room_get_membership(room) != MATRIX_MEMBERSHIP_JOIN) {
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_NOT_JOINED,
                        "this account has not joined %s", room_id);
        return FALSE;
    }
    g_clear_object(&call->room);
    call->room = g_object_ref(room);
    return TRUE;
}

/*
 * joined_dm:
 *
 * A joined room that is a direct chat with @user_id although m.direct
 * does not say so (VENTURE #738): the agent's own member event marks it
 * direct (lc_matrix_glib_channel_room_says_direct()) and its only two
 * joined members are the agent and @user_id.  An encrypted one is
 * preferred.  This is how a direct chat the agent joined on an invite
 * is found when its m.direct entry was never written -- an older
 * libreclaw, a write that failed, another client that overwrote it.
 * No I/O.
 */
static MatrixRoom *
joined_dm(
    MatrixClient *client,
    const gchar  *user_id
){
    GListModel *rooms = matrix_client_get_rooms(client);
    const gchar *own = matrix_client_get_user_id(client);
    MatrixRoom *plain = NULL;
    guint n = g_list_model_get_n_items(rooms);
    guint i;

    for (i = 0; i < n; i++) {
        g_autoptr(MatrixRoom) room = g_list_model_get_item(rooms, i);
        MatrixRoomMember *partner;

        if (matrix_room_get_membership(room) != MATRIX_MEMBERSHIP_JOIN ||
            matrix_room_get_joined_member_count(room) != 2)
            continue;
        partner = matrix_room_get_member(room, user_id);
        if (partner == NULL ||
            matrix_room_member_get_membership(partner) !=
                MATRIX_MEMBERSHIP_JOIN ||
            !lc_matrix_glib_channel_room_says_direct(room, own))
            continue;
        /* The client holds the room; the pointer outlives this ref. */
        if (matrix_room_is_encrypted(room))
            return matrix_client_get_room(client,
                                          matrix_room_get_room_id(room));
        if (plain == NULL)
            plain = matrix_client_get_room(client,
                                           matrix_room_get_room_id(room));
    }
    return plain;
}

/*
 * lc_matrix_tools_existing_dm:
 *
 * A joined direct chat with @user_id from the account's own m.direct,
 * preferring an encrypted one; failing that, a joined room that is one
 * by its member events (joined_dm()); NULL when there is none.  No I/O.
 */
MatrixRoom *
lc_matrix_tools_existing_dm(
    MatrixClient *client,
    const gchar  *user_id
){
    g_auto(GStrv) ids = matrix_client_get_direct_rooms(client, user_id);
    MatrixRoom *plain = NULL;
    guint i;

    for (i = 0; ids != NULL && ids[i] != NULL; i++) {
        MatrixRoom *room = matrix_client_get_room(client, ids[i]);

        if (room == NULL ||
            matrix_room_get_membership(room) != MATRIX_MEMBERSHIP_JOIN)
            continue;
        if (matrix_room_is_encrypted(room))
            return room;
        if (plain == NULL)
            plain = room;
    }
    return plain != NULL ? plain : joined_dm(client, user_id);
}

/* The direct chat made for this call is here and encrypted: go on. */
static void
dm_arrived(
    ToolCall   *call,
    MatrixRoom *room
){
    ToolStep next = call->after_room;

    tool_call_stop_waits(call);
    g_clear_object(&call->room);
    call->room = g_object_ref(room);
    call->created_dm = TRUE;
    next(call);
}

static void
on_dm_encrypted(
    GObject    *object,
    GParamSpec *pspec,
    gpointer    user_data
){
    (void)pspec;
    if (matrix_room_is_encrypted(MATRIX_ROOM(object)))
        dm_arrived(user_data, MATRIX_ROOM(object));
}

/* The room is known; it must be encrypted before anything is sent. */
static void
dm_known(
    ToolCall   *call,
    MatrixRoom *room
){
    if (matrix_room_is_encrypted(room)) {
        dm_arrived(call, room);
        return;
    }
    if (call->room_added_id != 0)
        g_signal_handler_disconnect(call->client, call->room_added_id);
    call->room_added_id = 0;
    g_clear_object(&call->room);
    call->room = g_object_ref(room);
    call->encrypted_id = g_signal_connect(room, "notify::encrypted",
                                          G_CALLBACK(on_dm_encrypted), call);
}

static void
on_dm_room_added(
    MatrixClient *client,
    MatrixRoom   *room,
    gpointer      user_data
){
    ToolCall *call = user_data;

    (void)client;
    if (g_strcmp0(matrix_room_get_room_id(room), call->dm_id) == 0)
        dm_known(call, room);
}

static gboolean
on_dm_timeout(gpointer user_data)
{
    ToolCall *call = user_data;

    call->dm_timeout = 0;
    tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_FAILED,
                    "the direct chat made with %s never reached the client "
                    "encrypted; nothing was sent", call->dm_user);
    return G_SOURCE_REMOVE;
}

static void
on_dm_created(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    ToolCall *call = user_data;
    g_autoptr(GError) error = NULL;
    MatrixRoom *room;

    call->dm_id = matrix_client_create_dm_finish(MATRIX_CLIENT(source), result,
                                                 &error);
    if (call->dm_id == NULL) {
        g_autofree gchar *why = outside_words(error);

        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_FAILED,
                        "could not make a direct chat with %s: %s",
                        call->dm_user, why);
        return;
    }

    /* Waits for the room to arrive, encrypted, within DM_WAIT_MS. */
    call->client = g_object_ref(MATRIX_CLIENT(source));
    call->dm_timeout = lc_timeout_add(DM_WAIT_MS, on_dm_timeout, call);
    room = matrix_client_get_room(call->client, call->dm_id);
    if (room != NULL) {
        dm_known(call, room);
        return;
    }
    call->room_added_id = g_signal_connect(call->client, "room-added",
                                           G_CALLBACK(on_dm_room_added), call);
}

static void
on_alias_resolved(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    ToolCall *call = user_data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *room_id = NULL;

    room_id = matrix_client_resolve_alias_finish(MATRIX_CLIENT(source),
                                                 result, NULL, &error);
    if (room_id == NULL) {
        g_autofree gchar *why = outside_words(error);

        if (g_error_matches(error, MATRIX_SERVER_ERROR,
                            MATRIX_SERVER_ERROR_NOT_FOUND))
            tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_UNKNOWN_ROOM,
                            "no room has the alias %s", call->dm_user);
        else
            tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_FAILED,
                            "could not resolve %s: %s", call->dm_user, why);
        return;
    }
    if (room_take_joined(call, room_id))
        call->after_room(call);
}

/*
 * resolve_room:
 * @target: a room id (`!`), an alias (`#`) or a user id (`@`)
 * @allow_create: whether a user with no direct chat may be given one
 * @next: what runs once call->room is set
 *
 * A room id must be a room the account has joined; an alias is looked
 * up among the joined rooms' canonical aliases first and at the
 * homeserver after; a user id is answered with an existing direct chat
 * (m.direct), and only with @allow_create with a new encrypted one,
 * which must reach the client encrypted before anything is sent into it.
 * A direct chat m.direct does not list is found by its member events
 * (joined_dm()).
 */
static void
resolve_room(
    ToolCall    *call,
    const gchar *target,
    gboolean     allow_create,
    ToolStep     next
){
    MatrixClient *client = tool_call_client(call);

    if (client == NULL)
        return;
    call->after_room = next;

    if (target == NULL || target[0] == '\0') {
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_INVALID,
                        "room is required");
        return;
    }

    if (target[0] == '!') {
        if (!lc_matrix_backend_room_id_is_valid(target)) {
            tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_INVALID,
                            "room is not a Matrix room id");
            return;
        }
        if (room_take_joined(call, target))
            next(call);
        return;
    }

    if (target[0] == '#') {
        GListModel *rooms;
        guint i;
        guint n;

        if (!matrix_id_is_valid_room_alias(target)) {
            tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_INVALID,
                            "room is not a Matrix room alias");
            return;
        }
        rooms = matrix_client_get_rooms(client);
        n = g_list_model_get_n_items(rooms);
        for (i = 0; i < n; i++) {
            g_autoptr(MatrixRoom) room = g_list_model_get_item(rooms, i);

            if (g_strcmp0(matrix_room_get_canonical_alias(room), target) == 0 &&
                matrix_room_get_membership(room) == MATRIX_MEMBERSHIP_JOIN) {
                call->room = g_object_ref(room);
                next(call);
                return;
            }
        }
        call->dm_user = g_strdup(target);   /* named in the errors */
        matrix_client_resolve_alias_async(client, target,
                                          g_task_get_cancellable(call->task),
                                          on_alias_resolved, call);
        return;
    }

    if (target[0] == '@') {
        MatrixRoom *dm;

        if (!lc_matrix_backend_user_id_is_valid(target)) {
            tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_INVALID,
                            "room is not a Matrix user id");
            return;
        }
        if (g_strcmp0(target, matrix_client_get_user_id(client)) == 0) {
            tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_INVALID,
                            "%s is this account; it has no direct chat "
                            "with itself", target);
            return;
        }
        dm = lc_matrix_tools_existing_dm(client, target);
        if (dm != NULL) {
            call->room = g_object_ref(dm);
            next(call);
            return;
        }
        if (!allow_create) {
            tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_NO_DM,
                            "there is no direct chat with %s, and the "
                            "request did not allow making one", target);
            return;
        }
        call->dm_user = g_strdup(target);
        matrix_client_create_dm_async(client, target, TRUE,
                                      g_task_get_cancellable(call->task),
                                      on_dm_created, call);
        return;
    }

    tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_INVALID,
                    "room must be a room id (!), an alias (#) or a user "
                    "id (@)");
}

/* ========================================================================= */
/* Sending one event and waiting for the homeserver                          */
/* ========================================================================= */

static void
on_echo_state(
    GObject    *object,
    GParamSpec *pspec,
    gpointer    user_data
){
    ToolCall *call = user_data;
    MatrixEvent *echo = MATRIX_EVENT(object);
    MatrixSendState state;
    ToolStep next;

    (void)pspec;
    state = matrix_event_get_send_state(echo);
    if (state == MATRIX_SEND_STATE_FAILED ||
        state == MATRIX_SEND_STATE_CANCELLED) {
        g_autofree gchar *why = NULL;
        const GError *error = matrix_event_get_send_error(echo);

        why = error != NULL ? outside_words(error) : g_strdup("cancelled");
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_FAILED,
                        "the homeserver did not take it: %s", why);
        return;
    }
    if (state != MATRIX_SEND_STATE_SENT)
        return;

    g_free(call->sent_id);
    call->sent_id = g_strdup(matrix_event_get_event_id(echo));
    next = call->after_sent;
    tool_call_stop_waits(call);
    next(call);
}

static gboolean
on_echo_timeout(gpointer user_data)
{
    ToolCall *call = user_data;

    call->echo_timeout = 0;
    tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_FAILED,
                    "the homeserver did not confirm it within %u s",
                    ECHO_WAIT_MS / 1000);
    return G_SOURCE_REMOVE;
}

/* Waits for @echo (transfer full) to be SENT, then runs @next. */
static void
send_and_wait(
    ToolCall    *call,
    MatrixEvent *echo,
    ToolStep     next
){
    call->echo = echo;
    call->after_sent = next;
    call->echo_handler = g_signal_connect(echo, "notify::send-state",
                                          G_CALLBACK(on_echo_state), call);
    call->echo_timeout = lc_timeout_add(ECHO_WAIT_MS, on_echo_timeout, call);
    /* A queue that sent at once has settled already. */
    on_echo_state(G_OBJECT(echo), NULL, call);
}

/* The m.relates_to for a send or an upload, or NULL. */
static JsonObject *
relation_for(ToolCall *call)
{
    JsonObject *relates;
    JsonObject *reply;

    if (call->thread_root != NULL) {
        /* In a thread: the root, and m.in_reply_to as a fallback for
         * clients without threads -- a real reply when one was named. */
        relates = json_object_new();
        reply = json_object_new();
        json_object_set_string_member(relates, "rel_type", "m.thread");
        json_object_set_string_member(relates, "event_id", call->thread_root);
        json_object_set_boolean_member(relates, "is_falling_back",
                                       call->reply_to == NULL);
        json_object_set_string_member(reply, "event_id",
                                      call->reply_to != NULL
                                          ? call->reply_to
                                          : call->thread_root);
        json_object_set_object_member(relates, "m.in_reply_to", reply);
        return relates;
    }
    if (call->reply_to != NULL) {
        relates = json_object_new();
        reply = json_object_new();
        json_object_set_string_member(reply, "event_id", call->reply_to);
        json_object_set_object_member(relates, "m.in_reply_to", reply);
        return relates;
    }
    return NULL;
}

/* The answer members every sending action shares. */
static JsonObject *
sent_answer(ToolCall *call)
{
    JsonObject *answer = json_object_new();

    json_object_set_string_member(answer, "room_id",
                                  matrix_room_get_room_id(call->room));
    json_object_set_string_member(answer, "event_id", call->sent_id);
    json_object_set_boolean_member(answer, "encrypted",
                                   matrix_room_is_encrypted(call->room));
    if (call->created_dm)
        json_object_set_boolean_member(answer, "created_dm", TRUE);
    return answer;
}

/* ========================================================================= */
/* send                                                                      */
/* ========================================================================= */

static void
send_sent(ToolCall *call)
{
    lc_matrix_glib_channel_remember_sent(call->self, call->sent_id,
                                         call->body);
    tool_call_return(call, sent_answer(call));
}

/*
 * send_go:
 *
 * m.text with the body as written, and -- unless `format: plain` -- the
 * body rendered from markdown as org.matrix.custom.html.  cmark runs in
 * its safe mode: raw HTML the agent wrote is dropped, never passed on,
 * so a message cannot carry markup the reader did not see in the body.
 * m.mentions is always present and names exactly the users the request
 * names: an intentional mention, so words in the body ping nobody.
 */
static void
send_go(ToolCall *call)
{
    g_autoptr(JsonObject) content = json_object_new();
    g_autoptr(GError) error = NULL;
    JsonObject *mentions = json_object_new();
    JsonArray *ids = json_array_new();
    JsonObject *relates;
    MatrixEvent *echo;
    guint i;

    json_object_set_string_member(content, "msgtype", "m.text");
    json_object_set_string_member(content, "body", call->body);
    if (call->markdown) {
        gchar *html = cmark_markdown_to_html(call->body, strlen(call->body),
                                             CMARK_OPT_DEFAULT);
        g_autofree gchar *trimmed = g_strdup(html != NULL ? html : "");

        free(html);
        g_strchomp(trimmed);
        if (trimmed[0] != '\0') {
            json_object_set_string_member(content, "format",
                                          "org.matrix.custom.html");
            json_object_set_string_member(content, "formatted_body", trimmed);
        }
    }
    for (i = 0; call->mentions != NULL && i < call->mentions->len; i++)
        json_array_add_string_element(ids,
                                      g_ptr_array_index(call->mentions, i));
    json_object_set_array_member(mentions, "user_ids", ids);
    json_object_set_object_member(content, "m.mentions", mentions);

    relates = relation_for(call);
    if (relates != NULL)
        json_object_set_object_member(content, "m.relates_to", relates);

    /* A body within LC_MATRIX_TOOLS_MAX_BODY_BYTES can be too large with
     * its HTML beside it, more so once encrypted: the words go first. */
    if (matrix_room_measure_event(call->room, "m.room.message", content) >
        MATRIX_EVENT_MAX_SIZE) {
        json_object_remove_member(content, "format");
        json_object_remove_member(content, "formatted_body");
    }

    echo = matrix_room_send_event(call->room, "m.room.message", content,
                                  &error);
    if (echo == NULL) {
        g_autofree gchar *why = outside_words(error);

        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_FAILED,
                        "the send was refused: %s", why);
        return;
    }
    send_and_wait(call, echo, send_sent);
}

static void
tool_send(ToolCall *call)
{
    GError *error = NULL;
    const gchar *room;
    const gchar *body;
    const gchar *format;
    gboolean create_dm;
    JsonNode *node;

    if (!req_string(call->request, "room", TRUE, &room, &error) ||
        !req_string(call->request, "body", TRUE, &body, &error) ||
        !req_string(call->request, "format", FALSE, &format, &error) ||
        !req_bool(call->request, "create_dm", &create_dm, &error) ||
        !req_relation(call, &error)) {
        tool_call_fail(call, error);
        return;
    }
    if (strlen(body) > LC_MATRIX_TOOLS_MAX_BODY_BYTES) {
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_INVALID,
                        "body is over %u bytes",
                        LC_MATRIX_TOOLS_MAX_BODY_BYTES);
        return;
    }
    if (format != NULL && !g_str_equal(format, "markdown") &&
        !g_str_equal(format, "plain")) {
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_INVALID,
                        "format must be markdown or plain");
        return;
    }
    call->markdown = format == NULL || g_str_equal(format, "markdown");
    call->body = g_strdup(body);

    /* mentions: user ids, at most LC_MATRIX_TOOLS_MAX_MENTIONS. */
    call->mentions = g_ptr_array_new_with_free_func(g_free);
    if (json_object_has_member(call->request, "mentions")) {
        JsonArray *list;
        guint i;

        node = json_object_get_member(call->request, "mentions");
        if (!JSON_NODE_HOLDS_ARRAY(node)) {
            tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_INVALID,
                            "mentions must be an array of user ids");
            return;
        }
        list = json_node_get_array(node);
        if (json_array_get_length(list) > LC_MATRIX_TOOLS_MAX_MENTIONS) {
            tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_INVALID,
                            "at most %u mentions",
                            LC_MATRIX_TOOLS_MAX_MENTIONS);
            return;
        }
        for (i = 0; i < json_array_get_length(list); i++) {
            JsonNode *el = json_array_get_element(list, i);
            const gchar *uid;

            if (!JSON_NODE_HOLDS_VALUE(el) ||
                json_node_get_value_type(el) != G_TYPE_STRING ||
                !lc_matrix_backend_user_id_is_valid(
                    (uid = json_node_get_string(el)))) {
                tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_INVALID,
                                "mentions must be an array of user ids");
                return;
            }
            g_ptr_array_add(call->mentions, g_strdup(uid));
        }
    }

    resolve_room(call, room, create_dm, send_go);
}

/* ========================================================================= */
/* react                                                                     */
/* ========================================================================= */

static void
react_sent(ToolCall *call)
{
    JsonObject *answer = sent_answer(call);

    json_object_set_string_member(answer, "reacted_to", call->event_id);
    json_object_set_string_member(answer, "key", call->key);
    tool_call_return(call, answer);
}

static void
react_go(ToolCall *call)
{
    g_autoptr(GError) error = NULL;
    MatrixEvent *echo;

    echo = matrix_room_send_reaction(call->room, call->event_id, call->key,
                                     &error);
    if (echo == NULL) {
        g_autofree gchar *why = outside_words(error);

        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_FAILED,
                        "the reaction was refused: %s", why);
        return;
    }
    send_and_wait(call, echo, react_sent);
}

static void
tool_react(ToolCall *call)
{
    GError *error = NULL;
    const gchar *room;
    const gchar *key;
    const gchar *p;

    if (!req_string(call->request, "room", TRUE, &room, &error) ||
        !req_event_id(call->request, "event_id", TRUE, &call->event_id,
                      &error) ||
        !req_string(call->request, "key", TRUE, &key, &error)) {
        tool_call_fail(call, error);
        return;
    }
    /* One emoji or a short word: no control characters, nothing long. */
    if (strlen(key) > REACTION_KEY_MAX) {
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_INVALID,
                        "key is over %u bytes", REACTION_KEY_MAX);
        return;
    }
    for (p = key; *p != '\0'; p = g_utf8_next_char(p)) {
        if (g_unichar_iscntrl(g_utf8_get_char(p))) {
            tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_INVALID,
                            "key has a control character");
            return;
        }
    }
    call->key = g_strdup(key);
    resolve_room(call, room, FALSE, react_go);
}

/* ========================================================================= */
/* rooms                                                                     */
/* ========================================================================= */

/* room id -> the user m.direct files it under. */
static GHashTable *
dm_partners(MatrixClient *client)
{
    GHashTable *partners = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                 g_free, g_free);
    JsonObject *direct = matrix_client_get_account_data(client, "m.direct");
    GList *users;
    GList *l;

    if (direct == NULL)
        return partners;
    users = json_object_get_members(direct);
    for (l = users; l != NULL; l = l->next) {
        JsonNode *node = json_object_get_member(direct, l->data);
        JsonArray *ids;
        guint i;

        if (!JSON_NODE_HOLDS_ARRAY(node))
            continue;
        ids = json_node_get_array(node);
        for (i = 0; i < json_array_get_length(ids); i++) {
            JsonNode *el = json_array_get_element(ids, i);

            if (JSON_NODE_HOLDS_VALUE(el) &&
                json_node_get_value_type(el) == G_TYPE_STRING &&
                !g_hash_table_contains(partners, json_node_get_string(el)))
                g_hash_table_insert(partners,
                                    g_strdup(json_node_get_string(el)),
                                    g_strdup(l->data));
        }
    }
    g_list_free(users);
    return partners;
}

/* Every joined room, from what the client holds: no I/O. */
static void
tool_rooms(ToolCall *call)
{
    MatrixClient *client = tool_call_client(call);
    g_autoptr(GHashTable) partners = NULL;
    JsonObject *answer;
    JsonArray *list;
    GListModel *rooms;
    gboolean truncated = FALSE;
    guint i;
    guint n;

    if (client == NULL)
        return;

    partners = dm_partners(client);
    list = json_array_new();
    rooms = matrix_client_get_rooms(client);
    n = g_list_model_get_n_items(rooms);
    for (i = 0; i < n; i++) {
        g_autoptr(MatrixRoom) room = g_list_model_get_item(rooms, i);
        JsonObject *entry;
        const gchar *partner;
        const gchar *alias;

        if (matrix_room_get_membership(room) != MATRIX_MEMBERSHIP_JOIN)
            continue;
        if (json_array_get_length(list) >= LC_MATRIX_TOOLS_ROOMS_MAX) {
            truncated = TRUE;
            break;
        }
        entry = json_object_new();
        json_object_set_string_member(entry, "room_id",
                                      matrix_room_get_room_id(room));
        json_object_set_string_member(entry, "name",
                                      matrix_room_get_display_name(room));
        alias = matrix_room_get_canonical_alias(room);
        if (alias != NULL)
            json_object_set_string_member(entry, "alias", alias);
        json_object_set_boolean_member(entry, "encrypted",
                                       matrix_room_is_encrypted(room));
        json_object_set_int_member(entry, "members",
                                   matrix_room_get_joined_member_count(room));
        partner = g_hash_table_lookup(partners,
                                      matrix_room_get_room_id(room));
        json_object_set_boolean_member(entry, "direct",
                                       partner != NULL ||
                                       matrix_room_is_direct(room));
        if (partner != NULL)
            json_object_set_string_member(entry, "dm_partner", partner);
        json_array_add_object_element(list, entry);
    }

    answer = json_object_new();
    json_object_set_array_member(answer, "rooms", list);
    if (truncated)
        json_object_set_boolean_member(answer, "truncated", TRUE);
    tool_call_return(call, answer);
}

/* ========================================================================= */
/* history                                                                   */
/* ========================================================================= */

/* The attachment a readable message carries, or NULL. */
static JsonObject *
attachment_of(
    const gchar *type,
    JsonObject  *content
){
    g_autoptr(MatrixMediaInfo) info = NULL;
    JsonObject *att;
    const gchar *msgtype;
    const gchar *name;

    msgtype = json_object_get_string_member_with_default(content, "msgtype",
                                                         NULL);
    if (g_strcmp0(type, "m.sticker") != 0 &&
        g_strcmp0(msgtype, "m.image") != 0 &&
        g_strcmp0(msgtype, "m.file") != 0 &&
        g_strcmp0(msgtype, "m.audio") != 0 &&
        g_strcmp0(msgtype, "m.video") != 0)
        return NULL;
    info = matrix_media_info_new_from_content(content, NULL);
    if (info == NULL)
        return NULL;

    att = json_object_new();
    name = matrix_media_info_get_filename(info);
    if (name == NULL)
        name = json_object_get_string_member_with_default(content, "body",
                                                          NULL);
    if (name != NULL)
        json_object_set_string_member(att, "name", name);
    if (matrix_media_info_get_mimetype(info) != NULL)
        json_object_set_string_member(att, "mime",
                                      matrix_media_info_get_mimetype(info));
    if (matrix_media_info_get_size(info) > 0)
        json_object_set_int_member(att, "size",
                                   matrix_media_info_get_size(info));
    if (matrix_media_info_get_url(info) != NULL)
        json_object_set_string_member(att, "url",
                                      matrix_media_info_get_url(info));
    json_object_set_boolean_member(att, "encrypted",
                                   matrix_media_info_is_encrypted(info));
    return att;
}

/* @body cut at LC_MATRIX_TOOLS_HISTORY_BODY_MAX bytes, on a character. */
static gchar *
history_body(
    const gchar *body,
    gboolean    *cut
){
    const gchar *end;

    *cut = FALSE;
    if (strlen(body) <= LC_MATRIX_TOOLS_HISTORY_BODY_MAX)
        return g_strdup(body);
    end = g_utf8_find_prev_char(body, body + LC_MATRIX_TOOLS_HISTORY_BODY_MAX
                                          + 1);
    *cut = TRUE;
    return g_strndup(body, (gsize)(end - body));
}

/*
 * One message as history shows it, or NULL for an event that is not a
 * message (state, reactions, redactions, a send still in flight).
 */
static JsonObject *
history_item(
    ToolCall    *call,
    MatrixEvent *event
){
    MatrixEvent *readable;
    JsonObject *item;
    JsonObject *content;
    JsonObject *relates = NULL;
    JsonObject *att;
    const gchar *type;
    const gchar *body;
    gboolean encrypted;

    if (matrix_event_is_state(event) || matrix_event_is_redacted(event))
        return NULL;
    if (matrix_event_is_local_echo(event) &&
        matrix_event_get_send_state(event) != MATRIX_SEND_STATE_SENT)
        return NULL;
    encrypted = MATRIX_IS_ENCRYPTED_EVENT(event);
    readable = lc_matrix_glib_channel_event_readable(event);
    type = matrix_event_get_event_type(readable != NULL ? readable : event);
    if (readable != NULL && g_strcmp0(type, "m.room.message") != 0 &&
        g_strcmp0(type, "m.sticker") != 0)
        return NULL;
    if (readable == NULL && !encrypted)
        return NULL;

    item = json_object_new();
    json_object_set_string_member(item, "event_id",
                                  matrix_event_get_event_id(event));
    json_object_set_string_member(item, "sender",
                                  matrix_event_get_sender(event));
    json_object_set_int_member(item, "ts",
                               matrix_event_get_origin_server_ts(event));
    json_object_set_boolean_member(item, "encrypted", encrypted);
    json_object_set_boolean_member(item, "verified",
        lc_matrix_glib_channel_event_verified(call->self, call->room, event));
    if (readable == NULL) {
        /* Listed, so a gap is visible, but nothing of it is readable. */
        json_object_set_boolean_member(item, "decrypted", FALSE);
        return item;
    }
    if (encrypted)
        json_object_set_boolean_member(item, "decrypted", TRUE);
    json_object_set_string_member(item, "type", type);

    content = matrix_event_get_content(readable);
    if (content == NULL)
        return item;
    if (json_object_has_member(content, "msgtype"))
        json_object_set_string_member(
            item, "msgtype",
            json_object_get_string_member_with_default(content, "msgtype",
                                                       ""));
    body = json_object_get_string_member_with_default(content, "body", NULL);
    if (body != NULL) {
        gboolean cut;
        g_autofree gchar *kept = history_body(body, &cut);

        json_object_set_string_member(item, "body", kept);
        if (cut)
            json_object_set_boolean_member(item, "body_truncated", TRUE);
    }

    if (json_object_has_member(content, "m.relates_to") &&
        JSON_NODE_HOLDS_OBJECT(json_object_get_member(content,
                                                      "m.relates_to")))
        relates = json_object_get_object_member(content, "m.relates_to");
    if (relates != NULL) {
        gboolean falling_back = FALSE;
        JsonNode *fb;

        if (g_strcmp0(json_object_get_string_member_with_default(
                          relates, "rel_type", NULL), "m.thread") == 0) {
            const gchar *root = json_object_get_string_member_with_default(
                relates, "event_id", NULL);

            if (root != NULL)
                json_object_set_string_member(item, "thread_root", root);
            fb = json_object_get_member(relates, "is_falling_back");
            falling_back = fb != NULL && JSON_NODE_HOLDS_VALUE(fb) &&
                           json_node_get_value_type(fb) == G_TYPE_BOOLEAN &&
                           json_node_get_boolean(fb);
        }
        if (!falling_back && json_object_has_member(relates,
                                                    "m.in_reply_to") &&
            JSON_NODE_HOLDS_OBJECT(json_object_get_member(relates,
                                                          "m.in_reply_to"))) {
            const gchar *to = json_object_get_string_member_with_default(
                json_object_get_object_member(relates, "m.in_reply_to"),
                "event_id", NULL);

            if (to != NULL)
                json_object_set_string_member(item, "reply_to", to);
        }
    }

    att = attachment_of(type, content);
    if (att != NULL) {
        JsonArray *list = json_array_new();

        json_array_add_object_element(list, att);
        json_object_set_array_member(item, "attachments", list);
    }
    return item;
}

static void history_collect(ToolCall *call);

static void
on_history_page(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    ToolCall *call = user_data;
    g_autoptr(GError) error = NULL;

    if (!matrix_timeline_paginate_backwards_finish(MATRIX_TIMELINE(source),
                                                   result, &error)) {
        g_autofree gchar *why = outside_words(error);

        /* What the client holds is still an answer; say it is short. */
        g_debug("matrix-glib: history of %s: an older page failed: %s",
                matrix_room_get_room_id(call->room), why);
        call->partial = TRUE;
        call->pages = HISTORY_PAGES_MAX;
    }
    history_collect(call);
}

/*
 * history_collect:
 *
 * The newest messages the timeline holds, back to `since`, at most
 * `limit`; when it holds fewer and can page back, one more page from
 * the homeserver (HISTORY_PAGES_MAX at most), then again.  Answered
 * oldest first.
 */
static void
history_collect(ToolCall *call)
{
    MatrixTimeline *timeline = matrix_room_get_timeline(call->room);
    GListModel *model = G_LIST_MODEL(timeline);
    g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(
        (GDestroyNotify)json_object_unref);
    gboolean reached_since = FALSE;
    JsonObject *answer;
    JsonArray *list;
    guint n;
    guint i;

    n = g_list_model_get_n_items(model);
    for (i = n; i > 0 && items->len < call->limit; i--) {
        g_autoptr(MatrixEvent) event = g_list_model_get_item(model, i - 1);
        JsonObject *item;

        if (call->since > 0 &&
            matrix_event_get_origin_server_ts(event) < call->since) {
            reached_since = TRUE;
            break;
        }
        item = history_item(call, event);
        if (item != NULL)
            g_ptr_array_add(items, item);
    }

    if (items->len < call->limit && !reached_since &&
        call->pages < HISTORY_PAGES_MAX &&
        matrix_timeline_can_paginate_backwards(timeline)) {
        call->pages++;
        matrix_timeline_paginate_backwards_async(
            timeline, MIN(MATRIX_TIMELINE_MAX_PAGINATION_LIMIT,
                          call->limit * 2),
            g_task_get_cancellable(call->task), on_history_page, call);
        return;
    }

    list = json_array_new();
    for (i = items->len; i > 0; i--)
        json_array_add_object_element(
            list, json_object_ref(g_ptr_array_index(items, i - 1)));
    answer = json_object_new();
    json_object_set_string_member(answer, "room_id",
                                  matrix_room_get_room_id(call->room));
    json_object_set_boolean_member(answer, "encrypted",
                                   matrix_room_is_encrypted(call->room));
    json_object_set_array_member(answer, "messages", list);
    if (call->partial)
        json_object_set_boolean_member(answer, "partial", TRUE);
    tool_call_return(call, answer);
}

static void
tool_history(ToolCall *call)
{
    GError *error = NULL;
    const gchar *room;
    gint64 limit;
    gint64 since;

    if (!req_string(call->request, "room", TRUE, &room, &error) ||
        !req_int(call->request, "limit", 1, LC_MATRIX_TOOLS_HISTORY_MAX,
                 LC_MATRIX_TOOLS_HISTORY_DEFAULT, &limit, &error) ||
        !req_int(call->request, "since", 0, G_MAXINT64, 0, &since, &error)) {
        tool_call_fail(call, error);
        return;
    }
    call->limit = (guint)limit;
    call->since = since;
    resolve_room(call, room, FALSE, history_collect);
}

/* ========================================================================= */
/* Workers: files and media crypto, off the main loop                        */
/* ========================================================================= */

/*
 * What a worker is given and gives back.  Copies and references only:
 * a worker never touches the channel, the client or the call.
 */
typedef struct {
    gchar               *root;
    gchar               *path;
    gchar               *name;      /* in: a request's name, or the file's */
    gchar               *mime;      /* in: what the event says; out: sniffed */
    guint64              max_bytes;
    gboolean             overwrite;
    GBytes              *data;      /* in: download; out: upload plaintext */
    MatrixEncryptedFile *file;      /* in (download) or out (upload) */
    GBytes              *wire;      /* out: what an upload sends */
    gchar               *written;   /* out: download's path */
} FileJob;

static void
file_job_free(gpointer data)
{
    FileJob *job = data;

    g_free(job->root);
    g_free(job->path);
    g_free(job->name);
    g_free(job->mime);
    g_clear_pointer(&job->data, g_bytes_unref);
    g_clear_pointer(&job->file, matrix_encrypted_file_unref);
    g_clear_pointer(&job->wire, g_bytes_unref);
    g_free(job->written);
    g_free(job);
}

static void
io_hook(const gchar *what)
{
    if (tool_io_hook != NULL)
        tool_io_hook(what);
}

/* A MIME type for @data: the content first, the name as a hint. */
static gchar *
sniff_mime(
    const gchar *name,
    GBytes      *data
){
    g_autofree gchar *type = NULL;
    gsize length = 0;
    const guchar *bytes = g_bytes_get_data(data, &length);
    gchar *mime;

    type = g_content_type_guess(name, bytes, MIN(length, (gsize)4096), NULL);
    mime = type != NULL ? g_content_type_get_mime_type(type) : NULL;
    return mime != NULL ? mime : g_strdup("application/octet-stream");
}

/* Worker: a download's root and path are acceptable before anything is
 * fetched. */
static void
worker_check_target(
    GTask        *task,
    gpointer      source,
    gpointer      task_data,
    GCancellable *cancellable
){
    FileJob *job = task_data;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *name = NULL;
    GError *error = NULL;

    (void)source;
    (void)cancellable;
    io_hook("check");
    if (!lc_matrix_tools_resolve_target(job->root, job->path, "attachment",
                                        &dir, &name, &error))
        g_task_return_error(task, error);
    else
        g_task_return_boolean(task, TRUE);
}

/* Worker: decrypts a download when it is ciphertext, checks its size,
 * names its type, and writes it inside the root. */
static void
worker_write(
    GTask        *task,
    gpointer      source,
    gpointer      task_data,
    GCancellable *cancellable
){
    FileJob *job = task_data;
    g_autoptr(GBytes) plain = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *name = NULL;
    GError *error = NULL;

    (void)source;
    (void)cancellable;
    io_hook("write");

    if (job->file != NULL) {
        g_autoptr(GError) why = NULL;

        plain = matrix_encrypted_file_decrypt(job->file, job->data, &why);
        if (plain == NULL) {
            g_autofree gchar *words = outside_words(why);

            g_task_return_new_error(task, LC_MATRIX_TOOLS_ERROR,
                                    LC_MATRIX_TOOLS_ERROR_FAILED,
                                    "the attachment did not decrypt: %s",
                                    words);
            return;
        }
    } else {
        plain = g_bytes_ref(job->data);
    }
    if ((guint64)g_bytes_get_size(plain) > job->max_bytes) {
        g_task_return_new_error(task, LC_MATRIX_TOOLS_ERROR,
                                LC_MATRIX_TOOLS_ERROR_TOO_LARGE,
                                "the media is %" G_GSIZE_FORMAT " bytes, over "
                                "the cap of %" G_GUINT64_FORMAT,
                                g_bytes_get_size(plain), job->max_bytes);
        return;
    }
    if (job->mime == NULL ||
        g_str_equal(job->mime, "application/octet-stream")) {
        g_free(job->mime);
        job->mime = sniff_mime(job->name, plain);
    }

    if (!lc_matrix_tools_resolve_target(job->root, job->path, job->name,
                                        &dir, &name, &error)) {
        g_task_return_error(task, error);
        return;
    }
    job->written = lc_matrix_tools_write_file(job->root, dir, name, plain,
                                              job->overwrite, &error);
    if (job->written == NULL) {
        g_task_return_error(task, error);
        return;
    }
    g_clear_pointer(&job->data, g_bytes_unref);
    job->data = g_steal_pointer(&plain);
    g_task_return_boolean(task, TRUE);
}

/* Worker: an upload's file, read inside the root, bounded, typed. */
static void
worker_read(
    GTask        *task,
    gpointer      source,
    gpointer      task_data,
    GCancellable *cancellable
){
    FileJob *job = task_data;
    g_autofree gchar *canonical = NULL;
    GError *error = NULL;

    (void)source;
    (void)cancellable;
    io_hook("read");

    canonical = lc_matrix_tools_resolve_source(job->root, job->path, &error);
    if (canonical == NULL) {
        g_task_return_error(task, error);
        return;
    }
    job->data = lc_matrix_tools_read_file(canonical, job->max_bytes, &error);
    if (job->data == NULL) {
        g_task_return_error(task, error);
        return;
    }
    if (job->name == NULL) {
        g_autofree gchar *base = g_path_get_basename(canonical);

        job->name = lc_matrix_tools_sanitize_filename(base);
    }
    job->mime = sniff_mime(job->name, job->data);
    g_task_return_boolean(task, TRUE);
}

/* Worker: an encrypted room's attachment, encrypted. */
static void
worker_encrypt(
    GTask        *task,
    gpointer      source,
    gpointer      task_data,
    GCancellable *cancellable
){
    FileJob *job = task_data;
    g_autoptr(GError) why = NULL;

    (void)source;
    (void)cancellable;
    io_hook("encrypt");

    job->file = matrix_encrypted_file_encrypt(job->data, &job->wire, &why);
    if (job->file == NULL) {
        g_autofree gchar *words = outside_words(why);

        g_task_return_new_error(task, LC_MATRIX_TOOLS_ERROR,
                                LC_MATRIX_TOOLS_ERROR_FAILED,
                                "the attachment did not encrypt: %s", words);
        return;
    }
    g_task_return_boolean(task, TRUE);
}

/*
 * lc_matrix_tools_encrypt_async:
 *
 * See lc-matrix-glib-channel-private.h.  The tools' own worker, for the
 * channel's reply path (VENTURE #812).
 */
void
lc_matrix_tools_encrypt_async(
    GBytes              *data,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    FileJob *job = g_new0(FileJob, 1);
    GTask *task = g_task_new(NULL, NULL, callback, user_data);

    job->data = g_bytes_ref(data);
    g_task_set_source_tag(task, lc_matrix_tools_encrypt_async);
    g_task_set_task_data(task, job, file_job_free);
    g_task_run_in_thread(task, worker_encrypt);
    g_object_unref(task);
}

gboolean
lc_matrix_tools_encrypt_finish(
    GAsyncResult         *result,
    MatrixEncryptedFile **file,
    GBytes              **wire,
    GError              **error
){
    FileJob *job;

    g_return_val_if_fail(g_task_is_valid(result, NULL), FALSE);
    if (!g_task_propagate_boolean(G_TASK(result), error))
        return FALSE;
    job = g_task_get_task_data(G_TASK(result));
    *file = g_steal_pointer(&job->file);
    *wire = g_steal_pointer(&job->wire);
    return TRUE;
}

/* Runs @worker on @job (transfer full); @done gets the call. */
static void
run_worker(
    ToolCall           *call,
    FileJob            *job,
    GTaskThreadFunc     worker,
    GAsyncReadyCallback done
){
    GTask *task = g_task_new(NULL, NULL, done, call);

    g_task_set_task_data(task, job, file_job_free);
    g_task_run_in_thread(task, worker);
    g_object_unref(task);
}

/* The worker's error, or NULL; its job either way. */
static FileJob *
worker_finish(
    GAsyncResult  *result,
    GError       **error
){
    g_task_propagate_boolean(G_TASK(result), error);
    return g_task_get_task_data(G_TASK(result));
}

/* matrix-glib's error for a media request, as one of ours. */
static void
fail_media(
    ToolCall    *call,
    const gchar *what,
    GError      *error
){
    g_autofree gchar *why = outside_words(error);

    if (g_error_matches(error, MATRIX_ERROR, MATRIX_ERROR_TOO_LARGE) ||
        g_error_matches(error, MATRIX_SERVER_ERROR,
                        MATRIX_SERVER_ERROR_TOO_LARGE))
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_TOO_LARGE, "%s: %s",
                        what, why);
    else if (g_error_matches(error, MATRIX_SERVER_ERROR,
                             MATRIX_SERVER_ERROR_NOT_FOUND))
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_NOT_FOUND, "%s: %s",
                        what, why);
    else
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_FAILED, "%s: %s", what,
                        why);
}

/* ========================================================================= */
/* media_download                                                            */
/* ========================================================================= */

static void
on_download_written(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    ToolCall *call = user_data;
    GError *error = NULL;
    FileJob *job;
    JsonObject *answer;

    (void)source;
    job = worker_finish(result, &error);
    if (error != NULL) {
        tool_call_fail(call, error);
        return;
    }

    answer = json_object_new();
    json_object_set_string_member(answer, "path", job->written);
    json_object_set_string_member(answer, "mime", job->mime);
    json_object_set_int_member(answer, "size",
                               (gint64)g_bytes_get_size(job->data));
    json_object_set_string_member(answer, "url", call->url);
    json_object_set_boolean_member(answer, "encrypted", call->file != NULL);
    if (call->name != NULL)
        json_object_set_string_member(answer, "name", call->name);
    tool_call_return(call, answer);
}

static void
on_downloaded(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    ToolCall *call = user_data;
    GError *error = NULL;
    GBytes *bytes;
    FileJob *job;

    bytes = matrix_media_manager_download_full_finish(
        MATRIX_MEDIA_MANAGER(source), result, &error);
    if (bytes == NULL) {
        fail_media(call, "the download failed", error);
        g_error_free(error);
        return;
    }
    /* The transport already stopped at the cap (VENTURE #737); this is
     * the backstop for a cache hit or a dep that did not.  AES-CTR keeps
     * the length: ciphertext over the cap is plaintext over it, refused
     * before a worker holds a second copy. */
    if ((guint64)g_bytes_get_size(bytes) > call->max_bytes) {
        gsize size = g_bytes_get_size(bytes);

        g_bytes_unref(bytes);
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_TOO_LARGE,
                        "the media is %" G_GSIZE_FORMAT " bytes, over the "
                        "cap of %" G_GUINT64_FORMAT, size, call->max_bytes);
        return;
    }

    job = g_new0(FileJob, 1);
    job->root = g_strdup(call->root);
    job->path = g_strdup(call->path);
    job->name = g_strdup(call->name);
    job->mime = g_strdup(call->mime);
    job->max_bytes = call->max_bytes;
    job->overwrite = call->overwrite;
    job->data = bytes;
    job->file = call->file != NULL ? matrix_encrypted_file_ref(call->file)
                                   : NULL;
    run_worker(call, job, worker_write, on_download_written);
}

/* The media is known: fetch it (ciphertext when it is encrypted, which
 * a worker decrypts; matrix-glib's own path would decrypt on the loop),
 * limited to the request's max_bytes.  The limit goes to the transport,
 * which stops reading once the body passes it: checked only after the
 * download, a homeserver whose body outgrew its declared size was read
 * up to the client-wide cap -- 100 MiB -- before it was refused
 * (VENTURE #737).  The ciphertext is as long as the plaintext, so the
 * one limit holds for both. */
static void
download_go(ToolCall *call)
{
    MatrixClient *client = tool_call_client(call);
    MatrixMediaManager *media;

    if (client == NULL)
        return;
    media = matrix_client_get_media_manager(client);
    matrix_media_manager_download_full_async(media, call->url,
                                             call->max_bytes,
                                             g_task_get_cancellable(
                                                 call->task),
                                             on_downloaded, call);
}

/* The media an event carries, recorded on the call; or fails it. */
static void
download_from_event(
    ToolCall    *call,
    MatrixEvent *event
){
    g_autoptr(MatrixMediaInfo) info = NULL;
    g_autoptr(GError) error = NULL;
    MatrixEvent *readable;
    JsonObject *content;
    const gchar *type;
    const gchar *name;
    gint64 size;

    readable = lc_matrix_glib_channel_event_readable(event);
    if (readable == NULL) {
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_NOT_FOUND,
                        "%s has not been decrypted", call->event_id);
        return;
    }
    type = matrix_event_get_event_type(readable);
    content = matrix_event_get_content(readable);
    if (content == NULL || (g_strcmp0(type, "m.room.message") != 0 &&
                            g_strcmp0(type, "m.sticker") != 0) ||
        (info = matrix_media_info_new_from_content(content, &error)) == NULL) {
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_NOT_FOUND,
                        "%s carries no media", call->event_id);
        return;
    }

    size = matrix_media_info_get_size(info);
    if (size > 0 && (guint64)size > call->max_bytes) {
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_TOO_LARGE,
                        "the media is %" G_GINT64_FORMAT " bytes, over the "
                        "cap of %" G_GUINT64_FORMAT, size, call->max_bytes);
        return;
    }

    name = matrix_media_info_get_filename(info);
    if (name == NULL)
        name = json_object_get_string_member_with_default(content, "body",
                                                          NULL);
    call->name = lc_matrix_tools_sanitize_filename(name);
    call->mime = g_strdup(matrix_media_info_get_mimetype(info));

    if (matrix_media_info_is_encrypted(info)) {
        call->file = matrix_encrypted_file_new_from_json(
            matrix_media_info_get_encrypted_file(info), &error);
        if (call->file == NULL) {
            g_autofree gchar *why = outside_words(error);

            tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_FAILED,
                            "the encrypted attachment is malformed: %s", why);
            return;
        }
        call->url = g_strdup(matrix_encrypted_file_get_url(call->file));
    } else {
        call->url = g_strdup(matrix_media_info_get_url(info));
    }
    if (call->url == NULL) {
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_NOT_FOUND,
                        "%s carries no media URL", call->event_id);
        return;
    }
    download_go(call);
}

static void
on_download_context(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    ToolCall *call = user_data;
    g_autoptr(GListModel) events = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(MatrixEvent) event = NULL;
    guint position = 0;

    events = matrix_room_get_event_context_finish(MATRIX_ROOM(source), result,
                                                  &position, NULL, NULL,
                                                  &error);
    if (events == NULL || position >= g_list_model_get_n_items(events)) {
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_NOT_FOUND,
                        "no event %s in %s", call->event_id,
                        matrix_room_get_room_id(call->room));
        return;
    }
    event = g_list_model_get_item(events, position);
    download_from_event(call, event);
}

/* The room is known: the event from its timeline, else from /context. */
static void
download_find_event(ToolCall *call)
{
    MatrixEvent *event;

    event = matrix_timeline_lookup_event(matrix_room_get_timeline(call->room),
                                         call->event_id);
    if (event != NULL) {
        download_from_event(call, event);
        return;
    }
    matrix_room_get_event_context_async(call->room, call->event_id, 0,
                                        g_task_get_cancellable(call->task),
                                        on_download_context, call);
}

static void
on_download_checked(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    ToolCall *call = user_data;
    GError *error = NULL;
    const gchar *room;

    (void)source;
    worker_finish(result, &error);
    if (error != NULL) {
        tool_call_fail(call, error);
        return;
    }

    if (call->url != NULL) {
        download_go(call);
        return;
    }
    req_string(call->request, "room", FALSE, &room, NULL);
    resolve_room(call, room, FALSE, download_find_event);
}

static void
tool_media_download(ToolCall *call)
{
    GError *error = NULL;
    const gchar *root;
    const gchar *path;
    const gchar *mxc;
    const gchar *room;
    FileJob *job;

    if (!req_string(call->request, "root", TRUE, &root, &error) ||
        !req_string(call->request, "path", FALSE, &path, &error) ||
        !req_string(call->request, "mxc", FALSE, &mxc, &error) ||
        !req_string(call->request, "room", FALSE, &room, &error) ||
        !req_event_id(call->request, "event_id", FALSE, &call->event_id,
                      &error) ||
        !req_bool(call->request, "overwrite", &call->overwrite, &error) ||
        !req_max_bytes(call->request, &call->max_bytes, &error)) {
        tool_call_fail(call, error);
        return;
    }

    /* An mxc URI alone, or an event in a room -- which alone can carry
     * an encrypted file's key. */
    if ((mxc != NULL) == (call->event_id != NULL)) {
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_INVALID,
                        "name either mxc, or event_id with room");
        return;
    }
    if (call->event_id != NULL && room == NULL) {
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_INVALID,
                        "event_id needs the room it is in");
        return;
    }
    if (mxc != NULL) {
        if (!g_str_has_prefix(mxc, "mxc://") || strchr(mxc + 6, '/') == NULL ||
            strlen(mxc) > 255) {
            tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_INVALID,
                            "mxc is not an mxc:// URI");
            return;
        }
        call->url = g_strdup(mxc);
    }

    call->root = g_strdup(root);
    call->path = g_strdup(path);
    job = g_new0(FileJob, 1);
    job->root = g_strdup(root);
    job->path = g_strdup(path);
    run_worker(call, job, worker_check_target, on_download_checked);
}

/* ========================================================================= */
/* media_upload                                                              */
/* ========================================================================= */

static void
upload_sent(ToolCall *call)
{
    JsonObject *answer = sent_answer(call);

    json_object_set_string_member(answer, "url", call->url);
    json_object_set_string_member(answer, "name", call->name);
    json_object_set_string_member(answer, "mime", call->mime);
    json_object_set_int_member(answer, "size",
                               (gint64)g_bytes_get_size(call->data));
    json_object_set_string_member(answer, "msgtype",
                                  lc_matrix_tools_msgtype_for_mime(call->mime));
    tool_call_return(call, answer);
}

/* The media is up: its event, in the room as the room is. */
static void
upload_post(ToolCall *call)
{
    g_autoptr(JsonObject) content = json_object_new();
    g_autoptr(GError) error = NULL;
    JsonObject *info = json_object_new();
    JsonObject *relates;
    MatrixEvent *echo;

    json_object_set_string_member(content, "msgtype",
                                  lc_matrix_tools_msgtype_for_mime(call->mime));
    /* A caption is the body, the name then goes in `filename` (the
     * spec's media caption); without one the body is the name. */
    if (call->caption != NULL) {
        json_object_set_string_member(content, "body", call->caption);
        json_object_set_string_member(content, "filename", call->name);
    } else {
        json_object_set_string_member(content, "body", call->name);
    }
    if (call->file != NULL)
        json_object_set_object_member(content, "file",
                                      matrix_encrypted_file_to_json(call->file));
    else
        json_object_set_string_member(content, "url", call->url);
    json_object_set_string_member(info, "mimetype", call->mime);
    json_object_set_int_member(info, "size",
                               (gint64)g_bytes_get_size(call->data));
    json_object_set_object_member(content, "info", info);
    relates = relation_for(call);
    if (relates != NULL)
        json_object_set_object_member(content, "m.relates_to", relates);

    echo = matrix_room_send_event(call->room, "m.room.message", content,
                                  &error);
    if (echo == NULL) {
        g_autofree gchar *why = outside_words(error);

        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_FAILED,
                        "the media event was refused: %s", why);
        return;
    }
    send_and_wait(call, echo, upload_sent);
}

static void
on_uploaded(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    ToolCall *call = user_data;
    GError *error = NULL;

    call->url = matrix_media_manager_upload_finish(MATRIX_MEDIA_MANAGER(source),
                                                   result, &error);
    if (call->url == NULL) {
        fail_media(call, "the upload failed", error);
        g_error_free(error);
        return;
    }
    if (call->file != NULL &&
        !matrix_encrypted_file_set_url(call->file, call->url, &error)) {
        fail_media(call, "the upload's URL was refused", error);
        g_error_free(error);
        return;
    }
    upload_post(call);
}

/* The bytes for the wire are ready: up they go. */
static void
upload_send_bytes(ToolCall *call)
{
    MatrixClient *client = tool_call_client(call);

    if (client == NULL)
        return;
    /* Ciphertext carries no name and no type: both are inside `file`'s
     * event, which only the room's members can read. */
    matrix_media_manager_upload_async(
        matrix_client_get_media_manager(client), call->wire,
        call->file != NULL ? "application/octet-stream" : call->mime,
        call->file != NULL ? NULL : call->name,
        g_task_get_cancellable(call->task), on_uploaded, call);
}

static void
on_upload_encrypted(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    ToolCall *call = user_data;
    GError *error = NULL;
    FileJob *job;

    (void)source;
    job = worker_finish(result, &error);
    if (error != NULL) {
        tool_call_fail(call, error);
        return;
    }
    call->file = g_steal_pointer(&job->file);
    call->wire = g_steal_pointer(&job->wire);
    upload_send_bytes(call);
}

/* The room is known: encrypt on a worker when it is encrypted. */
static void
upload_go(ToolCall *call)
{
    FileJob *job;

    if (!matrix_room_is_encrypted(call->room)) {
        call->wire = g_bytes_ref(call->data);
        upload_send_bytes(call);
        return;
    }
    job = g_new0(FileJob, 1);
    job->data = g_bytes_ref(call->data);
    run_worker(call, job, worker_encrypt, on_upload_encrypted);
}

static void
on_upload_read(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    ToolCall *call = user_data;
    GError *error = NULL;
    const gchar *room;
    gboolean create_dm;
    FileJob *job;

    (void)source;
    job = worker_finish(result, &error);
    if (error != NULL) {
        tool_call_fail(call, error);
        return;
    }
    call->data = g_steal_pointer(&job->data);
    g_free(call->name);
    call->name = g_steal_pointer(&job->name);
    call->mime = g_steal_pointer(&job->mime);

    /* After the file: a direct chat is not made for a file refused. */
    req_string(call->request, "room", FALSE, &room, NULL);
    req_bool(call->request, "create_dm", &create_dm, NULL);
    resolve_room(call, room, create_dm, upload_go);
}

static void
tool_media_upload(ToolCall *call)
{
    GError *error = NULL;
    const gchar *room;
    const gchar *root;
    const gchar *path;
    const gchar *caption;
    const gchar *name;
    gboolean create_dm;
    FileJob *job;

    if (!req_string(call->request, "room", TRUE, &room, &error) ||
        !req_string(call->request, "root", TRUE, &root, &error) ||
        !req_string(call->request, "path", TRUE, &path, &error) ||
        !req_string(call->request, "caption", FALSE, &caption, &error) ||
        !req_string(call->request, "name", FALSE, &name, &error) ||
        !req_bool(call->request, "create_dm", &create_dm, &error) ||
        !req_max_bytes(call->request, &call->max_bytes, &error) ||
        !req_relation(call, &error)) {
        tool_call_fail(call, error);
        return;
    }
    if (caption != NULL && strlen(caption) > LC_MATRIX_TOOLS_MAX_BODY_BYTES) {
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_INVALID,
                        "caption is over %u bytes",
                        LC_MATRIX_TOOLS_MAX_BODY_BYTES);
        return;
    }
    if (caption != NULL && caption[0] != '\0')
        call->caption = g_strdup(caption);

    job = g_new0(FileJob, 1);
    job->root = g_strdup(root);
    job->path = g_strdup(path);
    job->name = (name != NULL && name[0] != '\0')
                    ? lc_matrix_tools_sanitize_filename(name) : NULL;
    job->max_bytes = call->max_bytes;
    run_worker(call, job, worker_read, on_upload_read);
}

/* ========================================================================= */
/* The interface                                                             */
/* ========================================================================= */

static void
tools_call_async(
    LcMatrixTools      *tools,
    JsonObject         *request,
    GCancellable       *cancellable,
    GAsyncReadyCallback callback,
    gpointer            user_data
){
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(tools);
    ToolCall *call;

    call = g_new0(ToolCall, 1);
    call->self = g_object_ref(self);
    call->task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(call->task, tools_call_async);
    call->request = json_object_ref(request);
    call->action = g_strdup(json_object_get_string_member(request, "action"));

    if (lc_matrix_glib_channel_get_client(self) == NULL) {
        tool_call_failf(call, LC_MATRIX_TOOLS_ERROR_NOT_CONNECTED,
                        "the Matrix channel is not connected");
        return;
    }

    if (g_str_equal(call->action, "send"))
        tool_send(call);
    else if (g_str_equal(call->action, "rooms"))
        tool_rooms(call);
    else if (g_str_equal(call->action, "history"))
        tool_history(call);
    else if (g_str_equal(call->action, "media_download"))
        tool_media_download(call);
    else if (g_str_equal(call->action, "media_upload"))
        tool_media_upload(call);
    else
        tool_react(call);
}

static JsonObject *
tools_call_finish(
    LcMatrixTools *tools,
    GAsyncResult  *result,
    GError       **error
){
    g_return_val_if_fail(g_task_is_valid(result, tools), NULL);
    return g_task_propagate_pointer(G_TASK(result), error);
}

void
lc_matrix_glib_channel_tools_iface_init(LcMatrixToolsInterface *iface)
{
    iface->call_async  = tools_call_async;
    iface->call_finish = tools_call_finish;
}
