/*
 * lc-matrix-glib-channel.c - The Matrix channel on matrix-glib
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * VENTURE #472.  The same channel as lc-matrix-channel.c -- same config
 * keys, same filters, same messages handed on -- with matrix-glib doing
 * the protocol: /sync, the send queue and its retries, media, and end to
 * end encryption.  It lives beside the libsoup channel until it reaches
 * parity; LcApp picks one through lc_matrix_backend_create().
 *
 * Built only into the libreclaw executable (MATRIX_GLIB=1), never into
 * liblc: see lc-matrix-backend.c and docs/design/sqlcipher-sqlite.org.
 *
 * Threads and contexts.  The channel belongs to the thread-default main
 * context it was created on (an agent's context in an embedding host,
 * the default one in the libreclaw executable).  matrix-glib is built on
 * that same context (matrix_http_new_with_context(), the #471 rule), so
 * its requests and signals arrive there, and every source the channel
 * adds goes through lc_timeout_add()/lc_idle_add(), which attach to it.
 * Nothing here reads a file, a socket or a database on that context: the
 * access-token file is read on a worker, attachment files are loaded and
 * written with GIO's asynchronous calls or on a worker, and matrix-glib
 * keeps its store on its own thread.  The agent's crypto state
 * (lc-matrix-crypto-state.c, #473) is opened on a worker, and the
 * channel never calls a MatrixStore or MatrixSecretStore function
 * itself: matrix-glib's store calls are synchronous, so only
 * matrix-glib, on its store thread, makes them.  The state object is
 * dropped after the client, so its last store reference -- the one
 * whose release closes SQLCipher -- is let go on its close worker.
 *
 * How a message reaches LcApp:
 *
 *   1. A room's MatrixTimeline appends an event (items-changed with
 *      nothing removed, at the end).  The event is held in `batch`.
 *   2. The sync provider's ::synced ends the batch.  The initial sync's
 *      events are history and are dropped, as the libsoup channel does;
 *      every other batch's go to their room's queue, in order.
 *   3. A room hands on the event at the head of its queue once nothing
 *      is pending on it: its room key (an encrypted event that has not
 *      decrypted yet), then the replied-to event, then an attachment's
 *      download.  The filters -- own messages, m.notice, empty bodies,
 *      bots past their allowance, require_mention -- run on the head, on
 *      the decrypted event, so they see what a person would.  Before
 *      them, who sent it (#589, event_trust()): in an encrypted room a
 *      plaintext event, or one whose key does not authenticate its
 *      sender, is dropped; one from an unverified device is dropped, or
 *      under `encryption_accept: unverified` handed on untrusted.
 *   4. ::message-received, one per event: one turn per message.  The
 *      channel never raises typing; LcApp does that when it drains the
 *      message into a turn (AGENTS.md).
 *
 * Invites, knocks and room upgrades (VENTURE #478) are decided once a
 * batch is applied, from the rooms it touched: see that section.
 */

#include "matrix/lc-matrix-glib-channel.h"
#include "util/lc-guarded-file.h"
#include "matrix/lc-matrix-glib-channel-private.h"
#include "channel/lc-mention-pill-private.h"
#include "matrix/lc-matrix-crypto-state.h"
#include "util/lc-source.h"
#include "util/lc-text-split.h"
#include "util/lc-text-transform.h"

#include <matrix-glib-rtc.h>
#include <yaml-glib.h>
#include <cmark.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* How long one typing notice lasts at the homeserver. */
#define TYPING_TIMEOUT_MS          (30000)

/* An event whose room key has not arrived holds its room this long. */
#define DECRYPT_WAIT_MS_DEFAULT    (60000)

/* Bounds on the maps that remember events, so a long run cannot grow
 * them for ever.  Forgetting an old entry only loses an old reaction. */
#define EVENT_MAP_MAX              (4096)
#define OWN_EXCERPT_CHARS          (120)

/* The most events one room may hold back while its head waits. */
#define ROOM_QUEUE_MAX             (512)

#define DEFAULT_MAX_BOT_REPLIES    (3)
#define DEFAULT_REPLY_CONTEXT      (500)
#define DEFAULT_UPLOAD_DEADLINE_S  (120)

static guint decrypt_wait_ms = DECRYPT_WAIT_MS_DEFAULT;

/* How long a created room may take to reach the client (#478). */
#define CREATE_ROOM_LINK_WAIT_MS   (30000)
static guint create_wait_ms = CREATE_ROOM_LINK_WAIT_MS;

/* The bound on created_rooms and refused_rooms: EVENT_MAP_MAX, as part A
 * bounds its maps; a test lowers it. */
static guint room_map_max = EVENT_MAP_MAX;

/* A connect that failed is tried again after this long, doubled each
 * time up to the bound (VENTURE #1000). */
#define CONNECT_RETRY_MS           (5000)
#define CONNECT_RETRY_MAX_MS       (300000)
static guint connect_retry_ms = CONNECT_RETRY_MS;

/* A send matrix-glib gave up on after its own tries (about 15 s), for a
 * reason that may pass, is tried again this many times, this long apart.
 * That is for our own homeserver, restarting or overloaded; for a member's
 * that is silent matrix-glib waits itself, a few seconds. */
#define SEND_RETRIES               (3)
#define SEND_RETRY_MS              (30000)
static guint send_retry_ms = SEND_RETRY_MS;
/* What one such retry takes, with the tries matrix-glib makes in it, and
 * what all of them do.  A reply that waited behind one that failed that
 * way has used up as much of it as it waited: a room's replies fail a few
 * minutes after they were written, not a few minutes each, in turn.  One
 * that has nothing left gets a single round all the same, because the
 * one before may have failed for what is in it; only behind such a round
 * that failed the same way is a reply not tried at all. */
#define SEND_ROUND_MS              ((gint64)send_retry_ms * 3 / 2)
#define SEND_BUDGET_MS             (SEND_RETRIES * SEND_ROUND_MS)
/* Replies waiting for their turn, per room; the oldest goes first. */
#define SEND_WAITING_MAX           (50)

/* An event the server calls too large although it is within the spec's
 * limit is made half as long, this often, and never shorter than this. */
#define SEND_MAX_SHRINKS           (3)
#define SEND_MIN_EVENT_BYTES       (4096)

/* A gap in a room's timeline is read back in pages (VENTURE #1001). */
#define GAP_PAGE_EVENTS            (50)
#define GAP_MAX_PAGES              (4)
#define GAP_MAX_FAILURES           (2)

static void connect_retry_later(LcMatrixGlibChannel *self,
                                const GError *error);
static gboolean is_own_join(LcMatrixGlibChannel *self, MatrixEvent *event);
static void lc_matrix_glib_channel_iface_init(LcChannelInterface *iface);
static void lc_matrix_glib_channel_backend_init(LcMatrixBackendInterface *iface);
static void lc_matrix_glib_channel_verifier_init(LcDeviceVerifierInterface *iface);
static void verify_attach(LcMatrixGlibChannel *self);
static void refused_save(LcMatrixGlibChannel *self);
static void verify_detach(LcMatrixGlibChannel *self, const gchar *reason);
static const gchar *upgrade_root(LcMatrixGlibChannel *self,
                                 const gchar *room_id);
static const gchar *upgrade_final(LcMatrixGlibChannel *self,
                                  const gchar *room_id);
static void membership_note_room(LcMatrixGlibChannel *self,
                                 const gchar *room_id, gboolean knocks);
static void membership_work(LcMatrixGlibChannel *self);
static void drop_before_own_join(LcMatrixGlibChannel *self,
                                 GPtrArray *items);

typedef struct _InItem InItem;
typedef struct _SendJob SendJob;

static gboolean send_is_retried(LcMatrixGlibChannel *self,
                                MatrixEvent *echo);

struct _LcMatrixGlibChannel
{
    GObject              parent_instance;

    /* Configuration */
    gchar               *homeserver;
    gchar               *user_id;
    gchar               *access_token;
    gchar               *access_token_file;
    gchar               *device_id;
    gboolean             require_mention;
    gboolean             thread_sessions;  /* a thread keys its own session */
    GStrv                rooms;
    GStrv                allowed_without_mention;
    GStrv                bot_users;
    guint                max_bot_replies;
    gsize                reply_context_limit;
    guint                http_timeout_s;
    guint                upload_deadline_s;
    LcAttachmentsConfig *attachments_config;
    gboolean             encryption;
    MatrixCryptoPolicy  *policy;          /* who gets our room keys */
    gboolean             accept_unverified; /* encryption_accept */
    /* encryption_verify_allow_plaintext: whether a verification message
     * no Olm or Megolm session ties to a device may move a flow. */
    gboolean             verify_allow_plaintext;
    /* The spec's server-default push rules: what a mention is judged by
     * (push_rules_mention()), never the account's own (#591). */
    MatrixPushRules     *mention_rules;
    gchar               *state_dir;
    gchar               *agent_id;

    /* The context the channel and its client belong to. */
    GMainContext        *context;

    /* Runtime */
    LcChannelState       state;
    gboolean             connecting;
    guint                connect_gen;      /* bumped by every disconnect */
    guint                retry_id;         /* lc_source token: connect again */
    guint                retry_delay_ms;   /* the next wait; 0: the first */
    MatrixClient        *client;
    MatrixCryptoMachine *machine;
    MatrixSyncProvider  *provider;
    /* The agent's opened crypto state (#473): owns the store and the
     * secret store the client uses, so it lives as long as the client
     * and is released after it. */
    LcMatrixCryptoState *crypto_state;
    GCancellable        *device_name_cancellable;
    gulong               synced_id;
    gulong               room_added_id;
    gulong               room_removed_id;
    gulong               sync_state_id;
    gulong               session_invalid_id;
    gulong               send_failed_id;

    /* room id -> RoomWatch */
    GHashTable          *watches;

    /* Events appended since the last ::synced: InItem, in order. */
    GPtrArray           *batch;

    /* room id -> GQueue of InItem (see the top of the file). */
    GHashTable          *rooms_queued;
    GCancellable        *inbound_cancellable;
    guint                inbound_epoch;

    /* Rooms this channel created (VENTURE #478): room id -> the set of
     * people invited.  Heard even when channels.matrix.rooms does not
     * list them, but only from those people, and never trusted on a
     * plaintext event (room_hearing(), created_room_trust()). */
    GHashTable          *created_rooms;
    /* Rooms this channel created and refused (asked for encryption and
     * not encrypted, or never confirmed): never heard, whatever
     * channels.matrix.rooms says, even when it is empty.  Bounded at
     * EVENT_MAP_MAX (room_map_max) like part A's maps, but never emptied:
     * forgetting a refusal would let the room be heard again, so once it
     * is full (counting the creations in flight, rooms_creating) no new
     * room is created.  created_rooms is emptied at the bound instead:
     * forgetting a created room only narrows what is heard. */
    GHashTable          *refused_rooms;
    guint                rooms_creating;
    /* Where refused_rooms is kept across restarts (VENTURE #478):
     * <state_dir>/agents/<id>/matrix/refused-rooms.json, NULL without a
     * state directory.  Written and read on a worker; one write in
     * flight, and a refusal made meanwhile writes again after it. */
    gchar               *refused_path;
    gboolean             refused_saving;
    gboolean             refused_dirty;

    /* room id -> GUINT: bot messages in a row answered (admit_sender). */
    GHashTable          *bot_runs;

    /* event id -> excerpt of a message this channel sent. */
    GHashTable          *own_messages;
    /* event id -> GHashTable set of "key\x1fsender" last seen on it. */
    GHashTable          *reaction_seen;
    /* event id of a message handed on -> its m.thread root (#723).  The
     * reply names the event it answers, never the thread, so the send
     * finds the thread here. */
    GHashTable          *thread_roots;

    /* Sends not finished yet: SendJob. */
    GList               *sends;
    guint64              send_serial;      /* the last text's SendJob.turn */
    gboolean             failing_sends;    /* fail_sends() runs */

    /* Device verification (VENTURE #595): flow id -> VerifyFlow. */
    GHashTable          *flows;
    /* Flows that ended with the peer's plaintext refused: id -> hint, so
     * a late decision on one says why (bounded, oldest dropped). */
    GHashTable          *refused_ended;
    GQueue               refused_order;
    guint64              flow_serial;      /* opening order */
    gulong               verify_request_id;
    guint                flow_purge_id;    /* lc_source token */
    gboolean             bootstrapping;    /* one bootstrap at a time */

    /* Invites and knocks (VENTURE #478).  accept_invites_from: user ids
     * and server names whose invites are joined and whose knocks are
     * answered.  A decision is made, and logged, once: room id (or
     * "room\x1fuser" for a knock) -> DECIDED_*. */
    GStrv                accept_from;
    GHashTable          *invite_seen;
    GHashTable          *knock_seen;
    /* What the last batch touched, decided when it ends (::synced):
     * rooms to look at, rooms whose knocks to scan, "room\x1fuser". */
    GHashTable          *pending_rooms;
    GHashTable          *knock_rooms;
    GHashTable          *pending_knocks;
    /* Rooms the agent asked to join and has not seen its join in yet:
     * the batch that brings the join drops the history before it. */
    GHashTable          *joining;
    /* Invites joined whose is_direct is still to be read (VENTURE #738):
     * room id -> the inviter.  Decided, and the room recorded in
     * m.direct, once the batch that brings the agent's own join ends
     * (direct_consider()).  Kept across a reconnect: a join the server
     * took before the connection dropped is seen in the next sync. */
    GHashTable          *direct_pending;

    /* Room upgrades (VENTURE #478): old room id <-> replacement, for the
     * upgrades the agent followed; the replaced rooms whose replacement
     * it tried to join (once per process). */
    GHashTable          *successor;
    GHashTable          *predecessor;
    GHashTable          *upgrade_tried;
    /* Replaced rooms whose link was refused (an encrypted room replaced
     * by a plaintext one), so it is said once. */
    GHashTable          *upgrade_refused;
};

G_DEFINE_FINAL_TYPE_WITH_CODE(
    LcMatrixGlibChannel, lc_matrix_glib_channel, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, lc_matrix_glib_channel_iface_init)
    G_IMPLEMENT_INTERFACE(LC_TYPE_MATRIX_BACKEND,
                          lc_matrix_glib_channel_backend_init)
    G_IMPLEMENT_INTERFACE(LC_TYPE_DEVICE_VERIFIER,
                          lc_matrix_glib_channel_verifier_init)
    G_IMPLEMENT_INTERFACE(LC_TYPE_MATRIX_TOOLS,
                          lc_matrix_glib_channel_tools_iface_init)
    G_IMPLEMENT_INTERFACE(LC_TYPE_CALL_CARRIER,
                          lc_matrix_glib_channel_carrier_iface_init))

/* ========================================================================= */
/* Text helpers                                                              */
/*                                                                           */
/* The same rules as lc-matrix-channel.c, which keeps them static.  They are */
/* copied rather than shared because that channel is removed at parity; at  */
/* that point these are the only copy.                                       */
/* ========================================================================= */

/* "@name:server" -> "name", or NULL. */
static gchar *
mxid_localpart(const gchar *user_id)
{
    const gchar *start;
    const gchar *colon;

    if (user_id == NULL || user_id[0] != '@')
        return NULL;

    start = user_id + 1;
    colon = strchr(start, ':');
    if (colon == NULL || colon == start)
        return NULL;

    return g_strndup(start, (gsize)(colon - start));
}

/*
 * strip_reply_fallback:
 *
 * A pointer into @body past a legacy reply fallback ("> " lines and the
 * blank line after them), or @body itself when there is none or nothing
 * would be left.
 */
static const gchar *
strip_reply_fallback(const gchar *body)
{
    const gchar *p;

    if (body == NULL || body[0] != '>')
        return body;

    p = body;
    while (*p == '>') {
        const gchar *nl = strchr(p, '\n');

        if (nl == NULL)
            return body;
        p = nl + 1;
    }

    if (*p == '\n')
        p++;
    if (*p == '\0')
        return body;

    return p;
}

/* Whether @body names @user_id in full or as "@localpart". */
static gboolean
body_contains_mention(
    const gchar *user_id,
    const gchar *body
){
    g_autofree gchar *localpart = NULL;
    g_autofree gchar *at_name = NULL;

    if (body == NULL || user_id == NULL)
        return FALSE;

    if (strstr(body, user_id) != NULL)
        return TRUE;

    localpart = mxid_localpart(user_id);
    if (localpart == NULL)
        return FALSE;

    at_name = g_strdup_printf("@%s", localpart);
    return strstr(body, at_name) != NULL;
}

/*
 * has_visible_text:
 *
 * Whether @body has anything but whitespace and zero-width characters.
 * Two bots that echo empty replies with m.mentions otherwise wake each
 * other for ever.
 */
static gboolean
has_visible_text(const gchar *body)
{
    const gchar *p;

    for (p = body; p != NULL && *p != '\0'; p = g_utf8_next_char(p)) {
        gunichar ch = g_utf8_get_char(p);

        if (!g_unichar_isspace(ch) &&
            ch != 0x200B && ch != 0x200C && ch != 0x200D &&
            ch != 0x200E && ch != 0x200F && ch != 0x2060 && ch != 0xFEFF)
            return TRUE;
    }

    return FALSE;
}

/*
 * mention_token_in_body:
 *
 * Finds "@token" (or @token itself when it starts with '@') in the
 * lowercased @lower_body, ending at a non-alphanumeric character.  With
 * @space_is_end FALSE a following space does not end it: a localpart
 * followed by a space may be the start of somebody's display name.
 */
static gboolean
mention_token_in_body(
    const gchar *lower_body,
    const gchar *token,
    gboolean     space_is_end
){
    g_autofree gchar *pattern = NULL;
    g_autofree gchar *lower_pat = NULL;
    const gchar *pos;
    gsize len;

    if (lower_body == NULL || token == NULL || token[0] == '\0')
        return FALSE;

    pattern = token[0] == '@' ? g_strdup(token) : g_strdup_printf("@%s", token);
    lower_pat = g_utf8_strdown(pattern, -1);
    len = strlen(lower_pat);

    for (pos = lower_body; (pos = strstr(pos, lower_pat)) != NULL; pos++) {
        gchar next_ch = pos[len];

        if (!space_is_end && g_ascii_isspace(next_ch))
            continue;
        if (next_ch == '\0' || !g_ascii_isalnum(next_ch)) {
            return TRUE;
        }
    }

    return FALSE;
}

/* Display name, localpart or full id of one user in @lower_body. */
static gboolean
user_mentioned_in(
    const gchar *lower_body,
    const gchar *user_id,
    const gchar *display_name
){
    g_autofree gchar *localpart = NULL;

    if (display_name != NULL && display_name[0] != '\0' &&
        mention_token_in_body(lower_body, display_name, TRUE))
        return TRUE;

    localpart = mxid_localpart(user_id);
    if (localpart != NULL &&
        mention_token_in_body(lower_body, localpart, FALSE))
        return TRUE;

    return user_id != NULL &&
           mention_token_in_body(lower_body, user_id, TRUE);
}

/*
 * sanitize_filename:
 *
 * The basename of @raw with path separators, control characters and
 * characters awkward on a filesystem made '_', ".." broken up, and
 * @fallback_ext appended when there is no extension.  Never NULL.
 */
static gchar *
sanitize_filename(
    const gchar *raw,
    const gchar *fallback,
    const gchar *fallback_ext
){
    g_autofree gchar *base = NULL;
    GString *sb;
    const gchar *p;
    gsize i;

    if (raw == NULL || raw[0] == '\0')
        raw = fallback;

    base = g_path_get_basename(raw);
    sb = g_string_new(NULL);
    for (p = base; *p != '\0'; p++) {
        guchar c = (guchar)*p;

        if (c < 0x20 || c == 0x7f || strchr("/\\:*?\"<>|", c) != NULL)
            g_string_append_c(sb, '_');
        else
            g_string_append_c(sb, (gchar)c);
    }

    for (i = 1; i < sb->len; i++) {
        if (sb->str[i - 1] == '.' && sb->str[i] == '.')
            sb->str[i] = '_';
    }

    if (sb->len == 0 || strcmp(sb->str, ".") == 0)
        g_string_assign(sb, fallback);

    if (fallback_ext != NULL && strchr(sb->str, '.') == NULL)
        g_string_append(sb, fallback_ext);

    return g_string_free(sb, FALSE);
}

static const gchar *
extension_for_mime(const gchar *mime)
{
    static const gchar *const table[] = {
        "image/png", ".png",   "image/jpeg", ".jpg",  "image/gif", ".gif",
        "image/webp", ".webp", "audio/mpeg", ".mp3",  "audio/ogg", ".ogg",
        "audio/wav", ".wav",   "video/mp4", ".mp4",   "video/webm", ".webm",
        "application/pdf", ".pdf", "text/plain", ".txt", NULL
    };
    guint i;

    for (i = 0; mime != NULL && table[i] != NULL; i += 2) {
        if (strcmp(table[i], mime) == 0)
            return table[i + 1];
    }

    return NULL;
}

/* m.image & co. as an LcAttachmentKind, or -1 for anything else. */
static gint
msgtype_to_attachment_kind(const gchar *msgtype)
{
    if (g_strcmp0(msgtype, "m.image") == 0 ||
        g_strcmp0(msgtype, "m.sticker") == 0)
        return LC_ATTACHMENT_KIND_IMAGE;
    if (g_strcmp0(msgtype, "m.audio") == 0)
        return LC_ATTACHMENT_KIND_AUDIO;
    if (g_strcmp0(msgtype, "m.video") == 0)
        return LC_ATTACHMENT_KIND_VIDEO;
    if (g_strcmp0(msgtype, "m.file") == 0)
        return LC_ATTACHMENT_KIND_FILE;
    return -1;
}

static const gchar *
attachment_kind_to_msgtype(LcAttachmentKind kind)
{
    switch (kind) {
    case LC_ATTACHMENT_KIND_AUDIO: return "m.audio";
    case LC_ATTACHMENT_KIND_IMAGE: return "m.image";
    case LC_ATTACHMENT_KIND_VIDEO: return "m.video";
    case LC_ATTACHMENT_KIND_FILE:
    default:                       return "m.file";
    }
}

/* Whether @list (NULL-terminated, nullable) holds @item. */
static gboolean
strv_has(
    GStrv        list,
    const gchar *item
){
    return list != NULL && item != NULL &&
           g_strv_contains((const gchar *const *)list, item);
}

/*
 * RoomHearing:
 * @HEARD_NO: not heard: channels.matrix.rooms lists other rooms, or the
 *   agent created the room and refused it (refused_rooms)
 * @HEARD_LISTED: heard as any room is: the list is empty or names it
 * @HEARD_CREATED: heard only because this channel created it (VENTURE
 *   #478): only its invitees are heard there, and a plaintext sender
 *   there is never trusted (created_room_trust())
 */
typedef enum {
    HEARD_NO = 0,
    HEARD_LISTED,
    HEARD_CREATED
} RoomHearing;

/*
 * room_hearing:
 *
 * Whether messages in @room_id reach the agent, and on what terms: every
 * room when channels.matrix.rooms lists none, else the listed rooms (and
 * a room that replaced a listed one) and, on narrower terms, the rooms
 * this channel created itself -- an agent that makes a room to talk to
 * people in it has to hear their answers, but creating it must not widen
 * who may command the agent.  A room the agent created and refused is
 * never heard, whatever else is true.
 */
static RoomHearing
room_hearing(
    LcMatrixGlibChannel *self,
    const gchar         *room_id
){
    const gchar *root;

    /* A room the agent made and refused is never heard (#478). */
    if (room_id != NULL && g_hash_table_contains(self->refused_rooms, room_id))
        return HEARD_NO;
    if (self->rooms == NULL || self->rooms[0] == NULL)
        return HEARD_LISTED;
    if (strv_has(self->rooms, room_id))
        return HEARD_LISTED;

    /* A room that replaced a listed one (#478) is heard as the room it
     * replaced, on the same terms. */
    root = room_id != NULL ? upgrade_root(self, room_id) : NULL;
    if (root != NULL && strv_has(self->rooms, root))
        return HEARD_LISTED;

    /* Created-room terms only when neither the room nor its root is
     * listed (both were checked above).  A room that replaced a created
     * room is not itself a created room: its root is not listed and it
     * is not in created_rooms, so it is not heard.  Following the
     * upgrade must not carry the created room's narrower terms -- or its
     * invitee set, which says nothing about who the new room lets in --
     * into a room the agent did not make. */
    if (room_id != NULL && g_hash_table_contains(self->created_rooms, room_id))
        return HEARD_CREATED;
    return HEARD_NO;
}

/* Empties a bounded map before it would pass EVENT_MAP_MAX. */
static void
map_bound(GHashTable *map)
{
    if (g_hash_table_size(map) >= EVENT_MAP_MAX)
        g_hash_table_remove_all(map);
}

/*
 * room_names:
 *
 * user id -> raw display name for every member @room knows.  No I/O.
 */
static GHashTable *
room_names(MatrixRoom *room)
{
    GHashTable *names;
    GListModel *members;
    guint i;
    guint n;

    names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    if (room == NULL)
        return names;

    members = matrix_room_get_members(room);
    n = g_list_model_get_n_items(members);
    for (i = 0; i < n; i++) {
        g_autoptr(MatrixRoomMember) member = g_list_model_get_item(members, i);
        const gchar *name = matrix_room_member_get_raw_display_name(member);

        g_hash_table_replace(names,
                             g_strdup(matrix_room_member_get_user_id(member)),
                             g_strdup(name != NULL ? name : ""));
    }

    return names;
}

/* The display name of @user_id in @room, or @user_id. */
static const gchar *
member_name(
    MatrixRoom  *room,
    const gchar *user_id
){
    MatrixRoomMember *member;
    const gchar *name;

    member = room != NULL ? matrix_room_get_member(room, user_id) : NULL;
    name = member != NULL ? matrix_room_member_get_raw_display_name(member)
                          : NULL;
    return name != NULL && name[0] != '\0' ? name : user_id;
}

/* ========================================================================= */
/* Bots answering bots                                                       */
/* ========================================================================= */

/*
 * admit_sender:
 *
 * Whether a message from @sender may start a turn as far as two bots
 * answering each other goes: a room answers at most max_bot_replies of
 * the `bot_users` messages in a row, and anybody else speaking starts
 * the count again.  Counted only when @count (the message got past
 * every other filter), the same rule as the libsoup channel.
 */
static gboolean
admit_sender(
    LcMatrixGlibChannel *self,
    const gchar         *room_id,
    const gchar         *sender,
    gboolean             count
){
    guint run;

    if (!strv_has(self->bot_users, sender)) {
        g_hash_table_remove(self->bot_runs, room_id);
        return TRUE;
    }

    if (self->max_bot_replies == 0)
        return TRUE;

    run = GPOINTER_TO_UINT(g_hash_table_lookup(self->bot_runs, room_id));
    if (run >= self->max_bot_replies) {
        if (count && run == self->max_bot_replies) {
            g_message("matrix-glib: not answering %s in %s: %u of its "
                      "messages in a row have been answered and nobody "
                      "else has spoken (max_bot_replies)",
                      sender, room_id, run);
            g_hash_table_replace(self->bot_runs, g_strdup(room_id),
                                 GUINT_TO_POINTER(run + 1));
        }
        return FALSE;
    }

    if (count)
        g_hash_table_replace(self->bot_runs, g_strdup(room_id),
                             GUINT_TO_POINTER(run + 1));
    return TRUE;
}

/* ========================================================================= */
/* Inbound queue                                                             */
/* ========================================================================= */

typedef enum {
    IN_NEW = 0,     /* not looked at yet */
    IN_READY        /* filtered in; waiting only for its pending steps */
} InStage;

struct _InItem {
    LcMatrixGlibChannel *self;        /* borrowed: a stop drops the item */
    gchar               *room_id;
    MatrixEvent         *event;       /* ref: the event as received */
    InStage              stage;
    guint                pending;     /* steps the head waits for */
    guint                flights;     /* callbacks that still hold it */
    gboolean             dropped;     /* stopped: free, never deliver */

    /* Waiting for a room key (head only). */
    gulong               decrypt_id;
    guint                decrypt_timer;
    gboolean             decrypt_gave_up;

    /* Decided by the filter. */
    gchar               *sender;
    gchar               *sender_name;
    gboolean             trusted;     /* the sender is authenticated */
    gchar               *body;
    gboolean             use_reply_to;
    gchar               *thread_root; /* m.thread root, or NULL (#723) */
    gint64               ts;
    gchar               *reply_context;

    /* An attachment, when attachments are on. */
    gboolean             media_attach;
    gint                 media_kind;
    gchar               *media_filename;
    gchar               *media_mime;
    gchar               *media_url;
    gchar               *media_path;
    gint64               media_size;
};

static void room_drain(LcMatrixGlibChannel *self, const gchar *room_id);

static InItem *
in_item_new(
    LcMatrixGlibChannel *self,
    const gchar         *room_id,
    MatrixEvent         *event
){
    InItem *item;

    item = g_new0(InItem, 1);
    item->self    = self;
    item->room_id = g_strdup(room_id);
    item->event   = g_object_ref(event);
    return item;
}

/* Stops waiting for a room key; no callback is left behind. */
static void
in_item_stop_decrypt_wait(InItem *item)
{
    if (item->decrypt_id != 0) {
        g_signal_handler_disconnect(item->event, item->decrypt_id);
        item->decrypt_id = 0;
    }
    if (item->decrypt_timer != 0) {
        lc_source_remove(item->decrypt_timer);
        item->decrypt_timer = 0;
    }
}

static void in_item_free(InItem *item);

/* How many items in_item_drop() freed: the test seam's count. */
static guint in_items_dropped_freed;

/*
 * in_item_drop:
 *
 * Takes @item out of service: freed now, or by the last step still in
 * flight.  A key wait counts as a flight (wait_for_key()), and stopping
 * it removes the very callbacks that would have counted it out -- so
 * the wait's flight is counted out here.  It was not (VENTURE #830): a
 * head dropped while it waited for its room key (the room over
 * ROOM_QUEUE_MAX, or a stop) was marked dropped with a flight that
 * could never land, and leaked with its event.
 */
static void
in_item_drop(InItem *item)
{
    if (item->decrypt_id != 0 || item->decrypt_timer != 0) {
        in_item_stop_decrypt_wait(item);
        if (item->flights > 0)
            item->flights--;
        if (item->pending > 0)
            item->pending--;
    }
    if (item->flights > 0) {
        item->dropped = TRUE;
        return;
    }
    in_items_dropped_freed++;
    in_item_free(item);
}

/*
 * lc_matrix_glib_channel_test_dropped_freed:
 *
 * See lc-matrix-glib-channel-private.h.
 */
guint
lc_matrix_glib_channel_test_dropped_freed(void)
{
    return in_items_dropped_freed;
}

static void
in_item_free(InItem *item)
{
    if (item == NULL)
        return;

    in_item_stop_decrypt_wait(item);
    g_clear_object(&item->event);
    g_free(item->room_id);
    g_free(item->sender);
    g_free(item->sender_name);
    g_free(item->body);
    g_free(item->reply_context);
    g_free(item->thread_root);
    g_free(item->media_filename);
    g_free(item->media_mime);
    g_free(item->media_url);
    g_free(item->media_path);
    g_free(item);
}

/*
 * in_flight_done:
 *
 * One asynchronous step that held @item finished.  A dropped item is
 * freed by the last of them, touching nothing else; otherwise its room
 * is drained, which hands it on once nothing is pending.
 */
static void
in_flight_done(InItem *item)
{
    g_autoptr(LcMatrixGlibChannel) self = NULL;
    g_autofree gchar *room = NULL;

    if (item->flights > 0)
        item->flights--;

    if (item->dropped) {
        if (item->flights == 0)
            in_item_free(item);
        return;
    }

    if (item->pending > 0)
        item->pending--;

    self = g_object_ref(item->self);
    room = g_strdup(item->room_id);
    room_drain(self, room);
}

/*
 * queue_push:
 *
 * Appends @item to its room's queue.  A room that has fallen this far
 * behind drops its oldest waiting event (with a warning) rather than
 * hold every later one for ever.
 */
static void
queue_push(
    LcMatrixGlibChannel *self,
    InItem              *item
){
    GQueue *queue;

    queue = g_hash_table_lookup(self->rooms_queued, item->room_id);
    if (queue == NULL) {
        queue = g_queue_new();
        g_hash_table_insert(self->rooms_queued, g_strdup(item->room_id),
                            queue);
    }

    if (g_queue_get_length(queue) >= ROOM_QUEUE_MAX) {
        InItem *old = g_queue_pop_head(queue);

        g_warning("matrix-glib: %s has %u events waiting; dropping %s",
                  item->room_id, ROOM_QUEUE_MAX,
                  matrix_event_get_event_id(old->event));
        in_item_drop(old);
    }

    g_queue_push_tail(queue, item);
}

/*
 * inbound_drop_all:
 *
 * Stop.  Every queued event is dropped without being handed on; a step
 * still in flight finds its item dropped and frees it.
 */
static void
inbound_drop_all(LcMatrixGlibChannel *self)
{
    GHashTableIter iter;
    gpointer value;
    guint i;

    self->inbound_epoch++;

    if (self->inbound_cancellable != NULL)
        g_cancellable_cancel(self->inbound_cancellable);
    g_clear_object(&self->inbound_cancellable);
    self->inbound_cancellable = g_cancellable_new();

    g_hash_table_iter_init(&iter, self->rooms_queued);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        InItem *item;

        while ((item = g_queue_pop_head(value)) != NULL) {
            in_item_drop(item);
        }
        g_queue_free(value);
        g_hash_table_iter_remove(&iter);
    }

    for (i = 0; i < self->batch->len; i++)
        in_item_free(g_ptr_array_index(self->batch, i));
    g_ptr_array_set_size(self->batch, 0);
}

/* ------------------------------------------------------------------------- */
/* Room keys                                                                 */
/* ------------------------------------------------------------------------- */

/* The event a reader sees: the decrypted one, or the event itself. */
static MatrixEvent *
readable_event(MatrixEvent *event)
{
    if (MATRIX_IS_ENCRYPTED_EVENT(event))
        return matrix_encrypted_event_get_decrypted(
            MATRIX_ENCRYPTED_EVENT(event));
    return event;
}

/* An encrypted event that has failed for good (not just "no key yet"). */
static gboolean
decrypt_failed_for_good(MatrixEvent *event)
{
    const GError *error;

    if (!MATRIX_IS_ENCRYPTED_EVENT(event))
        return FALSE;
    if (matrix_encrypted_event_get_decrypted(MATRIX_ENCRYPTED_EVENT(event))
        != NULL)
        return FALSE;

    error = matrix_encrypted_event_get_decryption_error(
        MATRIX_ENCRYPTED_EVENT(event));
    return error != NULL && !g_error_matches(error, MATRIX_ERROR,
                                             MATRIX_ERROR_KEY);
}

/* ------------------------------------------------------------------------- */
/* Who sent it: the trust verdict (VENTURE #589)                             */
/* ------------------------------------------------------------------------- */

/*
 * EventTrust:
 * @EVENT_DROP: never acted on
 * @EVENT_UNTRUSTED: acted on, but its sender is only claimed: handed on
 *   with lc_inbound_message_set_sender_trusted(FALSE), so it passes no
 *   permission check
 * @EVENT_TRUSTED: the sender is as authenticated as this room allows
 *
 * In an encrypted room the homeserver is trusted with availability and
 * metadata only, never with who said what: it can forge a plaintext
 * event with any sender, or add a device to any of its users and send
 * Megolm from it.  Only matrix-glib's verdict on the decrypted event
 * says who wrote it.
 */
typedef enum {
    EVENT_DROP = 0,
    EVENT_UNTRUSTED,
    EVENT_TRUSTED
} EventTrust;

/*
 * event_trust:
 * @room: (nullable): the room @event is in
 * @event: the event as received (the envelope, not the decrypted one)
 * @why: (out): what was wrong with a dropped one, for the log
 *
 * - A room that is not encrypted (matrix-glib's sticky state) has no
 *   other source of truth than the homeserver: its events are trusted
 *   as the libsoup channel trusts them.
 * - In an encrypted room an event that was not encrypted is dropped,
 *   whatever it is: the server could have written it.
 * - A decrypted event goes by matrix-glib's verdict
 *   (matrix_encrypted_event_get_verification()): VERIFIED is trusted;
 *   UNVERIFIED_DEVICE (a device the sender lists, that nobody verified)
 *   is dropped unless `encryption_accept: unverified`, and then
 *   untrusted; UNKNOWN_DEVICE (the key is not the claimed sender's),
 *   UNTRUSTED_FORWARDED (a forwarded or backed-up key: the sender cannot
 *   be authenticated), UNDECRYPTABLE and PENDING are dropped.
 *
 * An encrypted event in a room not (yet) known as encrypted goes by its
 * verdict too: it was decrypted, so the verdict exists.  A room that is
 * not known at all is treated as encrypted.
 *
 * matrix-glib holds a room key that arrives over Olm until the sending
 * device is in the sender's device list, so UNKNOWN_DEVICE is never a
 * key that simply came first: it is a key no listed device owns.
 */
static EventTrust
event_trust(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room,
    MatrixEvent         *event,
    const gchar        **why
){
    MatrixEventVerification verdict;

    *why = NULL;

    if (!MATRIX_IS_ENCRYPTED_EVENT(event)) {
        if (room != NULL && !matrix_room_is_encrypted(room))
            return EVENT_TRUSTED;
        *why = "not encrypted in an encrypted room";
        return EVENT_DROP;
    }

    verdict = matrix_encrypted_event_get_verification(
        MATRIX_ENCRYPTED_EVENT(event));
    switch (verdict) {
    case MATRIX_EVENT_VERIFICATION_VERIFIED:
        return EVENT_TRUSTED;
    case MATRIX_EVENT_VERIFICATION_UNVERIFIED_DEVICE:
        if (self->accept_unverified)
            return EVENT_UNTRUSTED;
        *why = "from a device nobody verified (encryption_accept)";
        return EVENT_DROP;
    case MATRIX_EVENT_VERIFICATION_UNKNOWN_DEVICE:
        *why = "from a device the sender does not list";
        return EVENT_DROP;
    case MATRIX_EVENT_VERIFICATION_UNTRUSTED_FORWARDED:
        *why = "decrypted with a forwarded key; the sender is unknown";
        return EVENT_DROP;
    case MATRIX_EVENT_VERIFICATION_PENDING:
    case MATRIX_EVENT_VERIFICATION_UNDECRYPTABLE:
    default:
        *why = "not decrypted";
        return EVENT_DROP;
    }
}

/*
 * created_room_trust:
 * @hearing: room_hearing() for @room_id
 * @encrypted: whether the event was encrypted (its verdict is in @trust)
 * @trust: event_trust()'s verdict
 *
 * The terms of a room heard only because this channel created it
 * (HEARD_CREATED, VENTURE #478).  Its membership is the homeserver's and
 * the invitees', not the operator's, so:
 * - a sender who is not one of the people the agent invited is dropped
 *   (anyone the room let in afterwards);
 * - a sender is trusted only on an encrypted event matrix-glib VERIFIED:
 *   a plaintext event's sender is the homeserver's word, and is handed on
 *   untrusted, so it passes no command list, no config command and no
 *   $OVERRIDE (#589).
 * Any other room is left as event_trust() judged it.
 */
static EventTrust
created_room_trust(
    LcMatrixGlibChannel *self,
    RoomHearing          hearing,
    const gchar         *room_id,
    const gchar         *sender,
    gboolean             encrypted,
    EventTrust           trust
){
    GHashTable *invitees;

    if (hearing != HEARD_CREATED || trust == EVENT_DROP)
        return trust;

    invitees = g_hash_table_lookup(self->created_rooms, room_id);
    if (sender == NULL || invitees == NULL ||
        !g_hash_table_contains(invitees, sender))
        return EVENT_DROP;

    if (trust == EVENT_TRUSTED && !encrypted)
        return EVENT_UNTRUSTED;
    return trust;
}

MatrixCryptoMachine *
lc_matrix_glib_channel_get_machine(LcMatrixGlibChannel *self)
{
    return self->machine;
}

/* A call's view of who is heard (VENTURE #1050). */
gboolean
lc_matrix_glib_channel_may_speak(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room,
    const gchar         *user_id
){
    const gchar *room_id = matrix_room_get_room_id(room);
    MatrixRoomMember *member = matrix_room_get_member(room, user_id);
    RoomHearing hearing = room_hearing(self, room_id);

    if (hearing == HEARD_NO || strv_has(self->bot_users, user_id) ||
        g_strcmp0(user_id, self->user_id) == 0 || member == NULL ||
        matrix_room_member_get_membership(member) != MATRIX_MEMBERSHIP_JOIN)
        return FALSE;
    /* The verdict does not matter: who is in the call is judged by its
     * keys, not by one event. */
    return created_room_trust(self, hearing, room_id, user_id, TRUE,
                              EVENT_TRUSTED) != EVENT_DROP;
}

/* The Matrix tools' view of the same verdicts (VENTURE #735). */
gboolean
lc_matrix_glib_channel_event_verified(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room,
    MatrixEvent         *event
){
    const gchar *why;

    g_return_val_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self), FALSE);
    g_return_val_if_fail(MATRIX_IS_EVENT(event), FALSE);
    return event_trust(self, room, event, &why) == EVENT_TRUSTED;
}

MatrixEvent *
lc_matrix_glib_channel_event_readable(MatrixEvent *event)
{
    g_return_val_if_fail(MATRIX_IS_EVENT(event), NULL);
    return readable_event(event);
}

static void
on_item_decrypted(
    GObject    *object,
    GParamSpec *pspec,
    gpointer    user_data
){
    InItem *item = user_data;

    (void)object;
    (void)pspec;

    if (readable_event(item->event) == NULL &&
        !decrypt_failed_for_good(item->event))
        return;

    in_item_stop_decrypt_wait(item);
    in_flight_done(item);
}

static gboolean
on_decrypt_wait_expired(gpointer user_data)
{
    InItem *item = user_data;

    item->decrypt_timer = 0;
    item->decrypt_gave_up = TRUE;
    g_warning("matrix-glib: no room key for %s in %s after %u ms; it is "
              "not answered",
              matrix_event_get_event_id(item->event), item->room_id,
              decrypt_wait_ms);
    in_item_stop_decrypt_wait(item);
    in_flight_done(item);
    return G_SOURCE_REMOVE;
}

/*
 * wait_for_key:
 *
 * The head is encrypted and has not decrypted yet.  It holds its room
 * until its key arrives (MatrixEncryptedEvent:decrypted is notified) or
 * the wait runs out.  Returns FALSE when there is nothing to wait for.
 */
static gboolean
wait_for_key(InItem *item)
{
    if (!MATRIX_IS_ENCRYPTED_EVENT(item->event) || item->decrypt_gave_up ||
        readable_event(item->event) != NULL ||
        decrypt_failed_for_good(item->event))
        return FALSE;

    item->pending++;
    item->flights++;
    item->decrypt_id = g_signal_connect(item->event, "notify::decrypted",
                                        G_CALLBACK(on_item_decrypted), item);
    item->decrypt_timer = lc_timeout_add(decrypt_wait_ms,
                                         on_decrypt_wait_expired, item);
    return TRUE;
}

/* ------------------------------------------------------------------------- */
/* Mentions                                                                  */
/* ------------------------------------------------------------------------- */

/* Whether m.mentions.user_ids in @content names @user_id. */
static gboolean
mentions_list_has(
    JsonObject  *content,
    const gchar *user_id
){
    JsonObject *mentions;
    JsonArray *ids;
    guint i;

    if (!json_object_has_member(content, "m.mentions") ||
        !JSON_NODE_HOLDS_OBJECT(json_object_get_member(content,
                                                       "m.mentions")))
        return FALSE;

    mentions = json_object_get_object_member(content, "m.mentions");
    if (!json_object_has_member(mentions, "user_ids") ||
        !JSON_NODE_HOLDS_ARRAY(json_object_get_member(mentions, "user_ids")))
        return FALSE;

    ids = json_object_get_array_member(mentions, "user_ids");
    for (i = 0; i < json_array_get_length(ids); i++) {
        JsonNode *node = json_array_get_element(ids, i);

        if (JSON_NODE_HOLDS_VALUE(node) &&
            json_node_get_value_type(node) == G_TYPE_STRING &&
            g_strcmp0(json_node_get_string(node), user_id) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * mention_rule_ids:
 *
 * The server-default rules whose highlight is a mention of the bot: an
 * m.mentions naming it, its localpart as a word, its display name as a
 * word.  Nothing else highlights for require_mention -- not @room, not
 * a keyword, and never a rule from the account's own m.push_rules.
 */
static const gchar * const mention_rule_ids[] = {
    ".m.rule.is_user_mention",
    ".m.rule.contains_user_name",
    ".m.rule.contains_display_name",
    NULL
};

/*
 * push_rules_mention:
 *
 * The spec's server-default push rules (matrix_push_rules_new()),
 * evaluated on the decrypted event with its reply fallback already
 * stripped from @body (a quoted line naming the bot is not a mention).
 * An encrypted room's server cannot evaluate them, so this is the only
 * place they are.  A highlight counts as a mention only when it comes
 * from one of mention_rule_ids: the bot answers people who address it.
 *
 * Not the account's m.push_rules (VENTURE #591).  That is account data:
 * the homeserver, or any client logged in to the bot's account, writes
 * it, and one override with no conditions that highlights matches every
 * event -- the bot would answer every message in every encrypted room,
 * whatever require_mention says.  The homeserver must not decide who
 * the bot answers, so neither its rules nor the account's are read.
 *
 * Only for encrypted events.  In a plain room the libsoup channel's
 * rules alone decide, as they always have: the server-default rules
 * highlight the bare localpart as a word (.m.rule.contains_user_name),
 * and a bot called "bot" would answer every sentence with "bot" in it.
 */
static gboolean
push_rules_mention(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room,
    MatrixEvent         *envelope,
    JsonObject          *content,
    const gchar         *body
){
    g_autoptr(JsonObject) object = json_object_new();
    g_autoptr(JsonObject) copy = json_object_new();
    g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
    g_autoptr(MatrixEvent) event = NULL;
    g_autoptr(MatrixPushResult) result = NULL;
    g_autoptr(GError) error = NULL;
    GList *members;
    GList *l;
    const gchar *rule;

    if (self->client == NULL || room == NULL ||
        !MATRIX_IS_ENCRYPTED_EVENT(envelope))
        return FALSE;

    /* The content, with the stripped body; the rest shared, read only. */
    members = json_object_get_members(content);
    for (l = members; l != NULL; l = l->next) {
        if (strcmp(l->data, "body") != 0)
            json_object_set_member(copy, l->data,
                                   json_node_copy(json_object_get_member(
                                       content, l->data)));
    }
    g_list_free(members);
    json_object_set_string_member(copy, "body", body);

    json_object_set_string_member(object, "type", "m.room.message");
    json_object_set_string_member(object, "sender",
                                  matrix_event_get_sender(envelope));
    json_object_set_string_member(object, "event_id",
                                  matrix_event_get_event_id(envelope));
    json_object_set_int_member(object, "origin_server_ts",
                               matrix_event_get_origin_server_ts(envelope));
    json_object_set_object_member(object, "content",
                                  json_object_ref(copy));
    json_node_set_object(node, object);

    event = matrix_event_new_from_json(node, matrix_room_get_room_id(room),
                                       &error);
    if (event == NULL) {
        g_debug("matrix-glib: push rules not evaluated: %s", error->message);
        return FALSE;
    }

    result = matrix_push_rules_evaluate(self->mention_rules, event, room,
                                        self->user_id);
    if (result == NULL || !matrix_push_result_get_highlight(result))
        return FALSE;

    rule = matrix_push_result_get_rule_id(result);
    return rule != NULL && g_strv_contains(mention_rule_ids, rule);
}

/* ------------------------------------------------------------------------- */
/* Reply context                                                             */
/* ------------------------------------------------------------------------- */

/*
 * reply_context_format:
 *
 * "[reply to NAME: BODY]\n\n", the body cut at reply_context_limit --
 * or %NULL, leaving the quote out, unless the replied-to event is
 * TRUSTED for its room (VENTURE #707): event_trust(), and in a room
 * heard only because the agent created it, created_room_trust() too.
 * A quote is words put in somebody's mouth, and it travels inside the
 * replier's message, with the replier's trust.  lc_reply_context_format()
 * replaces what could close the quote, and in_deliver() states the
 * prefix's length, so LcApp never searches the quoted text for its end.
 */
static gchar *
reply_context_format(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room,
    MatrixEvent         *replied
){
    MatrixEvent *readable;
    JsonObject *content;
    const gchar *body;
    const gchar *name;
    const gchar *room_id;
    gsize limit;
    const gchar *why;
    EventTrust trust;

    readable = readable_event(replied);
    if (readable == NULL)
        return NULL;

    room_id = matrix_room_get_room_id(room);
    trust = event_trust(self, room, replied, &why);
    trust = created_room_trust(self, room_hearing(self, room_id), room_id,
                               matrix_event_get_sender(replied),
                               MATRIX_IS_ENCRYPTED_EVENT(replied), trust);
    if (trust != EVENT_TRUSTED) {
        g_debug("matrix-glib: reply context %s in %s left out: %s",
                matrix_event_get_event_id(replied), room_id,
                why != NULL ? why : "its sender is not trusted");
        return NULL;
    }

    content = matrix_event_get_content(readable);
    if (content == NULL || !json_object_has_member(content, "body") ||
        !JSON_NODE_HOLDS_VALUE(json_object_get_member(content, "body")) ||
        json_node_get_value_type(json_object_get_member(content, "body"))
            != G_TYPE_STRING)
        return NULL;

    body = json_object_get_string_member(content, "body");
    name = member_name(room, matrix_event_get_sender(replied));
    limit = self->reply_context_limit;

    if (limit > 0 && g_utf8_strlen(body, -1) > (glong)limit) {
        g_autofree gchar *cut = g_utf8_substring(body, 0, (glong)limit);

        return lc_reply_context_format(name, cut, TRUE);
    }

    return lc_reply_context_format(name, body, FALSE);
}

static void
on_reply_context(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    InItem *item = user_data;
    g_autoptr(GListModel) events = NULL;
    g_autoptr(GError) error = NULL;
    guint position = 0;

    events = matrix_room_get_event_context_finish(MATRIX_ROOM(source), result,
                                                  &position, NULL, NULL,
                                                  &error);
    if (!item->dropped && events != NULL &&
        position < g_list_model_get_n_items(events))
    {
        g_autoptr(MatrixEvent) replied = g_list_model_get_item(events,
                                                               position);

        item->reply_context = reply_context_format(item->self,
                                                   MATRIX_ROOM(source),
                                                   replied);
    } else if (error != NULL) {
        g_debug("matrix-glib: reply context fetch failed: %s",
                error->message);
    }

    in_flight_done(item);
}

/*
 * reply_context_start:
 *
 * The replied-to event from the room's timeline when it is loaded (no
 * I/O), else from /context.  Without either the message is handed on
 * with its own body, as the libsoup channel does.
 */
static void
reply_context_start(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room,
    InItem              *item,
    const gchar         *replied_id
){
    MatrixEvent *loaded;

    loaded = matrix_timeline_lookup_event(matrix_room_get_timeline(room),
                                          replied_id);
    if (loaded != NULL && readable_event(loaded) != NULL) {
        item->reply_context = reply_context_format(self, room, loaded);
        return;
    }

    item->pending++;
    item->flights++;
    matrix_room_get_event_context_async(room, replied_id, 0,
                                        self->inbound_cancellable,
                                        on_reply_context, item);
}

/* ------------------------------------------------------------------------- */
/* Inbound attachments                                                       */
/* ------------------------------------------------------------------------- */

/* What the worker writes, and where. */
typedef struct {
    GBytes *data;
    gchar  *dir;
    gchar  *name;
} MediaWrite;

static void
media_write_free(gpointer data)
{
    MediaWrite *job = data;

    g_bytes_unref(job->data);
    g_free(job->dir);
    g_free(job->name);
    g_free(job);
}

/* Worker: makes the directory and writes the file under a fresh name. */
static void
media_write_worker(
    GTask        *task,
    gpointer      source,
    gpointer      task_data,
    GCancellable *cancellable
){
    MediaWrite *job = task_data;
    g_autofree gchar *unique = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *rand = NULL;
    GError *error = NULL;
    gconstpointer data;
    gsize len;

    (void)source;
    (void)cancellable;

    if (lc_guarded_mkdir(job->dir, 0700) != 0) {
        g_task_return_new_error(task, G_IO_ERROR,
                                g_io_error_from_errno(errno),
                                "cannot create %s: %s", job->dir,
                                g_strerror(errno));
        return;
    }

    rand = g_uuid_string_random();
    unique = g_strdup_printf("%.8s-%s", rand, job->name);
    path = g_build_filename(job->dir, unique, NULL);
    data = g_bytes_get_data(job->data, &len);
    if (!lc_guarded_set_contents(path, data, (gssize)len, 0600, &error)) {
        g_task_return_error(task, error);
        return;
    }

    g_task_return_pointer(task, g_steal_pointer(&path), g_free);
}

static void
on_media_written(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    InItem *item = user_data;
    g_autoptr(GError) error = NULL;
    gchar *path;

    (void)source;

    path = g_task_propagate_pointer(G_TASK(result), &error);
    if (item->dropped)
        g_free(path);
    else if (path == NULL)
        g_warning("matrix-glib: attachment not saved: %s", error->message);
    else
        item->media_path = path;

    in_flight_done(item);
}

/*
 * media_downloaded:
 *
 * Either download finished with @data (or failed with @error).  The
 * flight carries on into the write on a worker.
 */
static void
media_downloaded(
    InItem *item,
    GBytes *data,
    GError *error
){
    MediaWrite *job;
    GTask *task;

    if (item->dropped || data == NULL) {
        if (error != NULL && !item->dropped)
            g_warning("matrix-glib: attachment %s not downloaded: %s",
                      item->media_url, error->message);
        g_clear_pointer(&data, g_bytes_unref);
        g_clear_error(&error);
        in_flight_done(item);
        return;
    }

    job = g_new0(MediaWrite, 1);
    job->data = data;
    job->dir  = g_strdup(lc_attachments_config_get_tmpdir(
                             item->self->attachments_config));
    job->name = g_strdup(item->media_filename);

    task = g_task_new(NULL, NULL, on_media_written, item);
    g_task_set_task_data(task, job, media_write_free);
    g_task_run_in_thread(task, media_write_worker);
    g_object_unref(task);
}

static void
on_media_downloaded(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GError *error = NULL;
    GBytes *data;

    data = matrix_media_manager_download_full_finish(
        MATRIX_MEDIA_MANAGER(source), result, &error);
    media_downloaded(user_data, data, error);
}

static void
on_media_downloaded_encrypted(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GError *error = NULL;
    GBytes *data;

    data = matrix_media_manager_download_encrypted_full_finish(
        MATRIX_MEDIA_MANAGER(source), result, &error);
    media_downloaded(user_data, data, error);
}

/*
 * media_prepare:
 *
 * An m.image/m.audio/m.video/m.file (or a sticker) is attached to the
 * message.  Its bytes are downloaded -- through the encrypted-attachment
 * path when the content carries `file` -- and written to the attachments
 * tmpdir on a worker.  A file larger than max_size is attached by URL
 * only and never downloaded.
 */
static void
media_prepare(
    LcMatrixGlibChannel *self,
    InItem              *item,
    const gchar         *event_type,
    JsonObject          *content
){
    g_autoptr(MatrixMediaInfo) info = NULL;
    g_autoptr(GError) error = NULL;
    MatrixMediaManager *media;
    const gchar *msgtype;
    const gchar *filename;
    gint64 max_bytes;

    if (self->attachments_config == NULL ||
        !lc_attachments_config_get_enabled(self->attachments_config))
        return;

    msgtype = g_strcmp0(event_type, "m.sticker") == 0 ? "m.sticker"
            : json_object_get_string_member_with_default(content, "msgtype",
                                                         NULL);
    item->media_kind = msgtype_to_attachment_kind(msgtype);
    if (item->media_kind < 0)
        return;

    info = matrix_media_info_new_from_content(content, &error);
    if (info == NULL) {
        g_debug("matrix-glib: media event without usable media: %s",
                error->message);
        return;
    }

    filename = matrix_media_info_get_filename(info);
    if (filename == NULL)
        filename = json_object_get_string_member_with_default(content, "body",
                                                              NULL);
    item->media_mime = g_strdup(matrix_media_info_get_mimetype(info));
    item->media_filename = sanitize_filename(filename, "attachment",
                                             extension_for_mime(
                                                 item->media_mime));
    item->media_size = matrix_media_info_get_size(info);
    item->media_url = g_strdup(matrix_media_info_get_url(info));
    item->media_attach = TRUE;

    max_bytes = (gint64)lc_attachments_config_get_max_size_bytes(
        self->attachments_config);
    if (max_bytes > 0 && item->media_size > max_bytes) {
        g_info("matrix-glib: attachment %s is %" G_GINT64_FORMAT
               " bytes, over the limit: attached by URL only",
               item->media_filename, item->media_size);
        return;
    }

    /* The limit is this download's own (VENTURE #737).  Set as the
     * client's max-download-size it also capped every media_download
     * the agent made afterwards, whatever max_bytes that asked for. */
    media = matrix_client_get_media_manager(self->client);

    item->pending++;
    item->flights++;

    /* An encrypted room's attachment is ciphertext: its `file` says how
     * to check and decrypt it. */
    if (matrix_media_info_is_encrypted(info)) {
        g_autoptr(MatrixEncryptedFile) file = NULL;

        file = matrix_encrypted_file_new_from_json(
            matrix_media_info_get_encrypted_file(info), &error);
        if (file == NULL) {
            g_warning("matrix-glib: encrypted attachment refused: %s",
                      error->message);
            item->pending--;
            item->flights--;
            return;
        }
        matrix_media_manager_download_encrypted_full_async(
            media, file, (guint64)MAX(max_bytes, 0),
            self->inbound_cancellable, on_media_downloaded_encrypted, item);
        return;
    }

    matrix_media_manager_download_full_async(media, item->media_url,
                                             (guint64)MAX(max_bytes, 0),
                                             self->inbound_cancellable,
                                             on_media_downloaded, item);
}

/* ------------------------------------------------------------------------- */
/* Filter and deliver                                                        */
/* ------------------------------------------------------------------------- */

/*
 * relation_thread_root:
 *
 * The thread root @relates names when it is an m.thread relation
 * (`rel_type: m.thread`, `event_id: <root>`), or NULL.  Borrowed from
 * @relates.
 */
static const gchar *
relation_thread_root(JsonObject *relates)
{
    const gchar *root;

    if (relates == NULL ||
        g_strcmp0(json_object_get_string_member_with_default(
                      relates, "rel_type", NULL), "m.thread") != 0)
        return NULL;
    if (!json_object_has_member(relates, "event_id") ||
        !JSON_NODE_HOLDS_VALUE(json_object_get_member(relates, "event_id")) ||
        json_node_get_value_type(json_object_get_member(relates, "event_id"))
            != G_TYPE_STRING)
        return NULL;
    root = json_object_get_string_member(relates, "event_id");
    return root != NULL && root[0] == '$' ? root : NULL;
}

/* Whether @relates says its m.in_reply_to is only a thread fallback. */
static gboolean
relation_is_falling_back(JsonObject *relates)
{
    JsonNode *node;

    if (!json_object_has_member(relates, "is_falling_back"))
        return FALSE;
    node = json_object_get_member(relates, "is_falling_back");
    return JSON_NODE_HOLDS_VALUE(node) &&
           json_node_get_value_type(node) == G_TYPE_BOOLEAN &&
           json_node_get_boolean(node);
}

/*
 * in_filter:
 *
 * The libsoup channel's filters, on what a reader sees.  Returns FALSE
 * to drop the event.  For one that passes, fills in what delivery
 * needs and starts its asynchronous steps (reply context, attachment).
 */
static gboolean
in_filter(
    LcMatrixGlibChannel *self,
    InItem              *item
){
    MatrixEvent *readable;
    MatrixRoom *room;
    JsonObject *content;
    JsonObject *relates = NULL;
    const gchar *type;
    const gchar *sender;
    const gchar *body;
    const gchar *mention_body;
    const gchar *replied_id = NULL;
    const gchar *thread_root = NULL;
    gboolean has_reply = FALSE;
    gboolean ringing;
    const gchar *why;
    const gchar *root;
    EventTrust trust;
    RoomHearing hearing;

    readable = readable_event(item->event);
    if (readable == NULL) {
        g_autofree gchar *event_esc = lc_verification_escape(
            matrix_event_get_event_id(item->event));

        g_debug("matrix-glib: %s not decrypted; not answered", event_esc);
        return FALSE;
    }

    /*
     * Who sent it, before anything reads it (#589): a plaintext event in
     * an encrypted room, or one from a device that does not authenticate
     * its sender, is dropped.  Logged by room and event id only: the
     * rest is whatever the homeserver chose to write.
     */
    room = self->client != NULL
        ? matrix_client_get_room(self->client, item->room_id) : NULL;
    trust = event_trust(self, room, item->event, &why);
    if (trust == EVENT_DROP) {
        g_autofree gchar *event_esc = lc_verification_escape(
            matrix_event_get_event_id(item->event));
        g_autofree gchar *room_esc = lc_verification_escape(item->room_id);

        g_debug("matrix-glib: %s in %s dropped: %s", event_esc, room_esc, why);
        return FALSE;
    }

    /*
     * A room the agent followed an upgrade out of (#478) is answered no
     * more: the conversation goes on in its replacement.  The room lists
     * below name the room the conversation started in, so a replacement
     * is what its first predecessor was.
     */
    if (g_hash_table_contains(self->successor, item->room_id)) {
        g_autofree gchar *event_esc = lc_verification_escape(
            matrix_event_get_event_id(item->event));
        g_autofree gchar *room_esc = lc_verification_escape(item->room_id);

        g_debug("matrix-glib: %s in %s dropped: the room was replaced",
                event_esc, room_esc);
        return FALSE;
    }
    root = upgrade_root(self, item->room_id);

    hearing = room_hearing(self, item->room_id);
    if (hearing == HEARD_NO)
        return FALSE;

    type = matrix_event_get_event_type(readable);
    ringing = g_strcmp0(type, MATRIX_RTC_NOTIFICATION_TYPE) == 0 ||
              g_strcmp0(type, "m.rtc.notification") == 0;
    if (g_strcmp0(type, "m.room.message") != 0 &&
        g_strcmp0(type, "m.sticker") != 0 && !ringing)
        return FALSE;

    sender = matrix_event_get_sender(item->event);
    if (sender == NULL || g_strcmp0(sender, self->user_id) == 0)
        return FALSE;

    /* A room the agent created: its invitees only, and on its terms. */
    trust = created_room_trust(self, hearing, item->room_id, sender,
                               MATRIX_IS_ENCRYPTED_EVENT(item->event), trust);
    if (trust == EVENT_DROP) {
        g_debug("matrix-glib: %s in %s dropped: not one of the people the "
                "agent invited to the room it created",
                matrix_event_get_event_id(item->event), item->room_id);
        return FALSE;
    }

    content = matrix_event_get_content(readable);
    if (content == NULL)
        return FALSE;

    /* Judged as a message is up to here; it starts a call and no turn
     * (VENTURE #1050). */
    if (ringing) {
        if (room != NULL)
            lc_matrix_glib_channel_call_event(
                self, room, readable,
                mentions_list_has(content, self->user_id),
                trust == EVENT_TRUSTED);
        return FALSE;
    }

    /* "Bots should not respond to m.notice", which is also what
     * clawtilla's cross-talk summaries are sent as. */
    if (g_strcmp0(json_object_get_string_member_with_default(
                      content, "msgtype", NULL), "m.notice") == 0)
        return FALSE;

    if (!json_object_has_member(content, "body") ||
        !JSON_NODE_HOLDS_VALUE(json_object_get_member(content, "body")) ||
        json_node_get_value_type(json_object_get_member(content, "body"))
            != G_TYPE_STRING)
        return FALSE;
    body = json_object_get_string_member(content, "body");
    if (!has_visible_text(body))
        return FALSE;

    if (!admit_sender(self, item->room_id, sender, FALSE))
        return FALSE;

    if (json_object_has_member(content, "m.relates_to") &&
        JSON_NODE_HOLDS_OBJECT(json_object_get_member(content,
                                                      "m.relates_to")))
    {
        JsonObject *in_reply_to;

        relates = json_object_get_object_member(content, "m.relates_to");
        if (json_object_has_member(relates, "m.in_reply_to") &&
            JSON_NODE_HOLDS_OBJECT(json_object_get_member(relates,
                                                          "m.in_reply_to")))
        {
            in_reply_to = json_object_get_object_member(relates,
                                                        "m.in_reply_to");
            replied_id = json_object_get_string_member_with_default(
                in_reply_to, "event_id", NULL);
            has_reply = replied_id != NULL;
        }
        thread_root = relation_thread_root(relates);

        /*
         * In a thread, an m.in_reply_to marked is_falling_back is there
         * for clients that do not show threads: it names the thread's
         * latest event, which the person did not choose to quote.  Only
         * a real reply inside the thread fetches its context.
         */
        if (thread_root != NULL && relation_is_falling_back(relates))
            replied_id = NULL;
    }

    /* A quoted fallback naming the bot is not a mention of it. */
    mention_body = relates != NULL ? strip_reply_fallback(body) : body;

    if (self->require_mention &&
        !strv_has(self->allowed_without_mention, item->room_id) &&
        (root == NULL || !strv_has(self->allowed_without_mention, root)))
    {
        if (!body_contains_mention(self->user_id, mention_body) &&
            !mentions_list_has(content, self->user_id) &&
            !push_rules_mention(self, room, item->event, content,
                                mention_body))
            return FALSE;

        /* Addressed in a group room: answer as a reply to it. */
        item->use_reply_to = matrix_event_get_event_id(item->event) != NULL;
    }

    item->sender      = g_strdup(sender);
    item->sender_name = g_strdup(member_name(room, sender));
    item->trusted     = trust == EVENT_TRUSTED;
    item->body        = g_strdup(has_reply
                                 ? strip_reply_fallback(body) : body);
    item->ts          = matrix_event_get_origin_server_ts(item->event) / 1000;

    /*
     * Written in a thread (#723): answered in it.  The reply is anchored
     * to this event, in a DM as much as in a group room, because the
     * send finds the thread from the event it answers.
     */
    if (thread_root != NULL) {
        item->thread_root  = g_strdup(thread_root);
        item->use_reply_to = matrix_event_get_event_id(item->event) != NULL;
    }

    /* Answered: counted now, in the room's order. */
    admit_sender(self, item->room_id, sender, TRUE);

    if (replied_id != NULL && room != NULL)
        reply_context_start(self, room, item, replied_id);

    media_prepare(self, item, type, content);
    return TRUE;
}

/* Remembers @event_id so a reaction to it can be reported. */
static void
reactions_track(
    LcMatrixGlibChannel *self,
    const gchar         *event_id
){
    if (event_id == NULL || g_hash_table_contains(self->reaction_seen,
                                                  event_id))
        return;

    map_bound(self->reaction_seen);
    g_hash_table_insert(self->reaction_seen, g_strdup(event_id),
                        g_hash_table_new_full(g_str_hash, g_str_equal,
                                              g_free, NULL));
}

static void
in_deliver(
    LcMatrixGlibChannel *self,
    InItem              *item
){
    g_autofree gchar *augmented = NULL;
    LcInboundMessage *msg;
    const gchar *event_id;

    event_id = matrix_event_get_event_id(item->event);
    if (item->reply_context != NULL)
        augmented = g_strconcat(item->reply_context, item->body, NULL);

    msg = lc_inbound_message_new("matrix", item->sender, item->sender_name,
                                 item->room_id,
                                 item->use_reply_to ? event_id : NULL,
                                 augmented != NULL ? augmented : item->body,
                                 item->ts);

    if (item->media_attach) {
        LcAttachment *att;

        att = lc_attachment_new((LcAttachmentKind)item->media_kind,
                                item->media_filename, item->media_mime,
                                item->media_url, item->media_path,
                                item->media_size);
        lc_inbound_message_add_attachment(msg, att);
        lc_attachment_free(att);
    }

    /* Only an authenticated sender may be granted anything (#589). */
    lc_inbound_message_set_sender_trusted(msg, item->trusted);

    /*
     * A replacement room carries on the replaced room's session (#478).
     * A thread shares its room's session unless thread_sessions keys it
     * on the thread (#723): the room part is still the channel's own.
     */
    if (item->thread_root != NULL && self->thread_sessions) {
        const gchar *base = upgrade_root(self, item->room_id);
        g_autofree gchar *keyed = g_strdup_printf(
            "%s/%s", base != NULL ? base : item->room_id, item->thread_root);

        lc_inbound_message_set_session_room(msg, keyed);
    } else {
        lc_inbound_message_set_session_room(msg,
                                            upgrade_root(self, item->room_id));
    }

    /* The thread it was written in (#723), remembered for the reply. */
    lc_inbound_message_set_thread_root(msg, item->thread_root);
    if (item->thread_root != NULL && event_id != NULL) {
        map_bound(self->thread_roots);
        g_hash_table_replace(self->thread_roots, g_strdup(event_id),
                             g_strdup(item->thread_root));
    }

    /* Where the quote ends, stated, never searched for (#707). */
    lc_inbound_message_set_reply_context_length(
        msg, item->reply_context != NULL ? strlen(item->reply_context) : 0);

    /* The event id is the message's own id: a reaction points at it. */
    lc_inbound_message_set_message_id(msg, event_id);
    reactions_track(self, event_id);

    g_signal_emit_by_name(LC_CHANNEL(self), "message-received", msg);
    lc_inbound_message_free(msg);
}

/*
 * room_drain:
 *
 * Hands on events from the head of @room_id's queue while the head has
 * nothing pending.  The head is filtered the first time it is looked at;
 * an event that fails is dropped and the next one becomes the head.  A
 * signal handler may stop the channel while an event is handed on: the
 * epoch says so, and the queue it no longer owns is left alone.
 */
static void
room_drain(
    LcMatrixGlibChannel *self,
    const gchar         *room_id
){
    g_autoptr(LcMatrixGlibChannel) hold = g_object_ref(self);
    g_autofree gchar *room = g_strdup(room_id);
    guint epoch = self->inbound_epoch;

    for (;;) {
        GQueue *queue;
        InItem *head;

        queue = g_hash_table_lookup(self->rooms_queued, room);
        if (queue == NULL)
            return;

        head = g_queue_peek_head(queue);
        if (head == NULL) {
            g_hash_table_remove(self->rooms_queued, room);
            g_queue_free(queue);
            return;
        }

        if (head->pending > 0)
            return;

        if (head->stage == IN_NEW) {
            if (wait_for_key(head))
                return;

            if (!in_filter(self, head)) {
                g_queue_pop_head(queue);
                in_item_free(head);
                continue;
            }
            head->stage = IN_READY;
            if (head->pending > 0)
                return;
        }

        g_queue_pop_head(queue);
        in_deliver(self, head);
        in_item_free(head);
        if (self->inbound_epoch != epoch)
            return;
    }
}

/* ------------------------------------------------------------------------- */
/* Reactions                                                                 */
/* ------------------------------------------------------------------------- */

/* Hands on one reaction, or its removal, and remembers nothing. */
static void
reaction_emit(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room,
    const gchar         *target,
    const gchar         *key,
    const gchar         *sender,
    gboolean             added,
    gboolean             trusted
){
    g_autoptr(LcInboundReaction) reaction = NULL;
    const gchar *excerpt;

    reaction = lc_inbound_reaction_new("matrix", sender,
                                       matrix_room_get_room_id(room),
                                       target, key, added);
    lc_inbound_reaction_set_sender_name(reaction, member_name(room, sender));
    lc_inbound_reaction_set_timestamp(reaction,
                                      g_get_real_time() / G_USEC_PER_SEC);
    excerpt = g_hash_table_lookup(self->own_messages, target);
    lc_inbound_reaction_set_target(reaction, excerpt != NULL, excerpt);
    lc_inbound_reaction_set_sender_trusted(reaction, trusted);

    g_debug("matrix-glib: reaction %s %s by %s on %s",
            key, added ? "added" : "removed", sender, target);
    lc_channel_emit_reaction(LC_CHANNEL(self), reaction);
}

/*
 * reaction_trust:
 * @quiet: no debug line for a reaction that is not loaded (it will be
 *   looked at again)
 * @not_loaded: (out): set when the reaction's event could not be found
 *
 * The verdict on one aggregated reaction, read from its own event
 * (matrix-glib keeps the m.reaction it aggregated, reachable by id
 * though it is not a timeline row).  One whose event is not loaded is
 * judged as a plaintext one would be: trusted in a plain room, dropped
 * in an encrypted one -- and @not_loaded says so, for the caller to
 * look again (see reactions_diff()).
 */
static EventTrust
reaction_trust(
    LcMatrixGlibChannel   *self,
    MatrixRoom            *room,
    MatrixReactionSummary *summary,
    const gchar           *key,
    const gchar           *sender,
    gboolean               quiet,
    gboolean              *not_loaded
){
    const gchar *event_id;
    const gchar *why = NULL;
    MatrixEvent *event = NULL;
    EventTrust trust;

    *not_loaded = FALSE;
    event_id = matrix_reaction_summary_get_reaction_event_id(summary, key,
                                                             sender);
    if (event_id != NULL && room != NULL)
        event = matrix_timeline_lookup_event(matrix_room_get_timeline(room),
                                             event_id);
    if (event == NULL) {
        if (room != NULL && !matrix_room_is_encrypted(room)) {
            trust = EVENT_TRUSTED;
        } else {
            *not_loaded = TRUE;
            if (quiet)
                return EVENT_DROP;
            why = "its event is not loaded";
            trust = EVENT_DROP;
        }
    } else {
        trust = event_trust(self, room, event, &why);
    }

    /* In a room the agent created: its invitees, on its terms (#478);
     * in one it refused, nobody. */
    if (trust != EVENT_DROP && room != NULL) {
        const gchar *room_id = matrix_room_get_room_id(room);

        if (g_hash_table_contains(self->refused_rooms, room_id)) {
            trust = EVENT_DROP;
            why = "in a room the agent created and refused";
        }

        trust = created_room_trust(self, room_hearing(self, room_id),
                                   room_id, sender,
                                   event != NULL &&
                                   MATRIX_IS_ENCRYPTED_EVENT(event),
                                   trust);
        if (trust == EVENT_DROP)
            why = "not one of the people invited to a room the agent made";
    }

    if (trust == EVENT_DROP)
        g_debug("matrix-glib: reaction %s in %s dropped: %s",
                event_id != NULL ? event_id : "(no id)",
                room != NULL ? matrix_room_get_room_id(room) : "(no room)",
                why);
    return trust;
}

static void reactions_diff(LcMatrixGlibChannel *self, MatrixRoom *room,
                           MatrixEvent *target, gboolean may_retry);

/* One look again at a target whose reaction was not indexed yet. */
typedef struct {
    GWeakRef  self;
    gchar    *room_id;
    gchar    *target_id;
} ReactionRetry;

/*
 * on_reaction_retry:
 *
 * Idle: the append that announced the target has finished, so the
 * reaction it aggregated is indexed now.  Diffs the target once more,
 * this time without asking for another retry: a reaction still not
 * found is dropped.  The channel may be gone or disconnected by now;
 * then nothing is done.
 */
static gboolean
on_reaction_retry(gpointer user_data)
{
    ReactionRetry *retry = user_data;
    g_autoptr(LcMatrixGlibChannel) self = g_weak_ref_get(&retry->self);

    if (self != NULL && self->client != NULL) {
        MatrixRoom *room;
        MatrixEvent *target = NULL;

        room = matrix_client_get_room(self->client, retry->room_id);
        if (room != NULL)
            target = matrix_timeline_lookup_event(
                matrix_room_get_timeline(room), retry->target_id);
        if (target != NULL)
            reactions_diff(self, room, target, FALSE);
    }

    g_weak_ref_clear(&retry->self);
    g_free(retry->room_id);
    g_free(retry->target_id);
    g_free(retry);
    return G_SOURCE_REMOVE;
}

/*
 * reactions_diff:
 * @may_retry: whether a reaction whose event is not indexed yet may be
 *   looked at again from an idle
 *
 * matrix-glib aggregates m.reaction (and its redaction) onto the target
 * and re-announces the target's row.  What changed is the difference
 * between the target's MatrixReactionSummary now and what was last seen
 * on it: a key a sender added is a reaction, one that went away was
 * taken back.  Our own reactions are not reported.
 *
 * In an encrypted room each reaction is judged by its own event, and
 * matrix-glib can announce the target before that event is indexed:
 * when the room key is already there, the reaction decrypts inside
 * process_crypto(), its aggregation re-announces the target, and only
 * then is the reaction indexed (matrix-timeline.c, append_live).  Its
 * aggregation later in the same append changes nothing, so there is no
 * second announcement.  Such a reaction is left out of this diff (so it
 * is still "new" next time) and the target is diffed again from an
 * idle, once.
 */
static void
reactions_diff(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room,
    MatrixEvent         *target,
    gboolean             may_retry
){
    GHashTable *seen;
    g_autoptr(GHashTable) now = NULL;
    MatrixReactionSummary *summary;
    GHashTableIter iter;
    gpointer key;
    gpointer value;
    const gchar *target_id;
    gboolean removal_trusted;
    gboolean retry = FALSE;

    target_id = matrix_event_get_event_id(target);
    seen = target_id != NULL ? g_hash_table_lookup(self->reaction_seen,
                                                   target_id) : NULL;
    if (seen == NULL)
        return;

    /* "key\x1fsender" -> GINT_TO_POINTER(EventTrust), dropped ones left
     * out: a reaction nobody may believe was never there. */
    now = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    summary = matrix_event_get_reactions(target);
    if (summary == NULL && readable_event(target) != NULL)
        summary = matrix_event_get_reactions(readable_event(target));

    if (summary != NULL) {
        g_auto(GStrv) keys = matrix_reaction_summary_get_keys(summary);
        guint i;

        for (i = 0; keys != NULL && keys[i] != NULL; i++) {
            g_auto(GStrv) senders = matrix_reaction_summary_get_senders(
                summary, keys[i]);
            guint j;

            for (j = 0; senders != NULL && senders[j] != NULL; j++) {
                g_autofree gchar *entry = NULL;
                EventTrust trust;
                gboolean not_loaded;

                if (g_strcmp0(senders[j], self->user_id) == 0)
                    continue;
                entry = g_strdup_printf("%s\x1f%s", keys[i], senders[j]);
                trust = reaction_trust(self, room, summary, keys[i],
                                       senders[j], may_retry, &not_loaded);
                if (not_loaded && may_retry) {
                    gpointer old;

                    /* Not judged yet: as it was, and look again. */
                    retry = TRUE;
                    if (g_hash_table_lookup_extended(seen, entry, NULL, &old))
                        g_hash_table_insert(now, g_steal_pointer(&entry),
                                            old);
                    continue;
                }
                if (trust == EVENT_DROP)
                    continue;
                g_hash_table_insert(now, g_steal_pointer(&entry),
                                    GINT_TO_POINTER(trust));
            }
        }
    }

    /* Added since last time. */
    g_hash_table_iter_init(&iter, now);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        if (!g_hash_table_contains(seen, key)) {
            g_auto(GStrv) parts = g_strsplit(key, "\x1f", 2);

            reaction_emit(self, room, target_id, parts[0], parts[1], TRUE,
                          GPOINTER_TO_INT(value) == EVENT_TRUSTED);
        }
    }

    /*
     * Taken back since last time.  In an encrypted room a redaction is
     * not encrypted and the server may strip an event itself, so who
     * took it back cannot be told: the removal is reported (it wakes
     * nobody) with its sender untrusted.
     */
    removal_trusted = room != NULL && !matrix_room_is_encrypted(room) &&
                      room_hearing(self, matrix_room_get_room_id(room)) !=
                          HEARD_CREATED;
    g_hash_table_iter_init(&iter, seen);
    while (g_hash_table_iter_next(&iter, &key, NULL)) {
        if (!g_hash_table_contains(now, key)) {
            g_auto(GStrv) parts = g_strsplit(key, "\x1f", 2);

            reaction_emit(self, room, target_id, parts[0], parts[1], FALSE,
                          removal_trusted);
        }
    }

    g_hash_table_replace(self->reaction_seen, g_strdup(target_id),
                         g_steal_pointer(&now));

    if (retry && room != NULL) {
        ReactionRetry *again = g_new0(ReactionRetry, 1);

        g_weak_ref_init(&again->self, self);
        again->room_id = g_strdup(matrix_room_get_room_id(room));
        again->target_id = g_strdup(target_id);
        lc_idle_add(on_reaction_retry, again);
    }
}

/* ------------------------------------------------------------------------- */
/* Timelines and batches                                                     */
/* ------------------------------------------------------------------------- */

/* One room's timeline, watched while connected. */
typedef struct {
    LcMatrixGlibChannel *self;     /* borrowed: the watch dies first */
    MatrixRoom          *room;     /* ref */
    MatrixTimeline      *timeline; /* ref */
    gulong               handler;
    gulong               state_handler; /* on room: ::state-changed */

    /* The newest event known, and a gap after it (VENTURE #1001): a sync
     * that says `limited` drops the timeline and carries only the newest
     * few.  What came with it, and after, is held until the rest is read. */
    gchar               *last_id;
    gchar               *gap_from;  /* last_id before the gap, or NULL */
    gboolean             filling;   /* a page is being read */
    guint                gap_pages;
    guint                gap_failures;
    GPtrArray           *held;      /* InItem, in order */
} RoomWatch;

/* The gap is over: forgets it and whatever it still held. */
static void
gap_clear(RoomWatch *watch)
{
    guint i;

    g_clear_pointer(&watch->gap_from, g_free);
    watch->gap_pages = 0;
    watch->gap_failures = 0;
    for (i = 0; i < watch->held->len; i++)
        in_item_free(g_ptr_array_index(watch->held, i));
    g_ptr_array_set_size(watch->held, 0);
}

static void
room_watch_free(gpointer data)
{
    RoomWatch *watch = data;

    if (watch->handler != 0)
        g_signal_handler_disconnect(watch->timeline, watch->handler);
    if (watch->state_handler != 0)
        g_signal_handler_disconnect(watch->room, watch->state_handler);
    gap_clear(watch);
    g_ptr_array_unref(watch->held);
    g_free(watch->last_id);
    g_clear_object(&watch->timeline);
    g_clear_object(&watch->room);
    g_free(watch);
}

/*
 * on_timeline_changed:
 *
 * Appends at the end with nothing removed are new events; they wait in
 * the batch for ::synced.  A row replaced in place (removed == added) is
 * a re-announcement: a decryption, an edit, or a reaction aggregated on
 * it, which is where reactions are read.  Everything dropped, the
 * newest known event with it, is a sync that skipped events: the gap is
 * read back once the batch ends (gap_fill()).  Anything else -- history
 * prepended by back-pagination -- is not new and is left.
 */
static void
on_timeline_changed(
    GListModel *model,
    guint       position,
    guint       removed,
    guint       added,
    gpointer    user_data
){
    RoomWatch *watch = user_data;
    LcMatrixGlibChannel *self = watch->self;
    guint n;
    guint i;

    n = g_list_model_get_n_items(model);

    if (removed > 0 && n == 0 && watch->last_id != NULL &&
        watch->gap_from == NULL &&
        matrix_timeline_lookup_event(watch->timeline, watch->last_id) == NULL)
    {
        watch->gap_from = g_strdup(watch->last_id);
        return;
    }

    if (removed == 0 && added > 0 && position + added == n) {
        const gchar *room_id = matrix_room_get_room_id(watch->room);

        for (i = position; i < n; i++) {
            g_autoptr(MatrixEvent) event = g_list_model_get_item(model, i);

            if (matrix_event_is_local_echo(event))
                continue;
            g_ptr_array_add(self->batch, in_item_new(self, room_id, event));
            g_free(watch->last_id);
            watch->last_id = g_strdup(matrix_event_get_event_id(event));
        }
        return;
    }

    if (removed > 0 && removed == added) {
        for (i = position; i < position + added && i < n; i++) {
            g_autoptr(MatrixEvent) event = g_list_model_get_item(model, i);

            reactions_diff(self, watch->room, event, TRUE);
        }
    }
}

/*
 * on_room_state_changed:
 *
 * Notes what a state event may need decided (#478) -- a tombstone, the
 * agent's own membership, somebody's knock -- for membership_work() at
 * the end of the batch.  Nothing is decided here: the batch is still
 * being applied.
 */
static void
on_room_state_changed(
    MatrixRoom  *room,
    const gchar *event_type,
    const gchar *state_key,
    gpointer     user_data
){
    RoomWatch *watch = user_data;
    LcMatrixGlibChannel *self = watch->self;
    const gchar *room_id = matrix_room_get_room_id(room);

    if (room_id == NULL || event_type == NULL)
        return;

    if (strcmp(event_type, "m.room.tombstone") == 0 ||
        strcmp(event_type, "m.room.create") == 0) {
        /* A tombstone, or the create event that names the predecessor:
         * either end of an upgrade (#706). */
        membership_note_room(self, room_id, FALSE);
    } else if (strcmp(event_type, "m.room.member") == 0 && state_key != NULL) {
        if (g_strcmp0(state_key, self->user_id) == 0)
            /* Our own membership: an invite, or a join that makes the
             * room's knocks and predecessor worth a look. */
            membership_note_room(self, room_id, TRUE);
        else
            g_hash_table_add(self->pending_knocks,
                             g_strconcat(room_id, "\x1f", state_key, NULL));
    }
}

static void
watch_room(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room
){
    RoomWatch *watch;
    const gchar *room_id;
    guint i;

    room_id = matrix_room_get_room_id(room);
    if (room_id == NULL || g_hash_table_contains(self->watches, room_id))
        return;

    watch = g_new0(RoomWatch, 1);
    watch->self     = self;
    watch->room     = g_object_ref(room);
    watch->timeline = g_object_ref(matrix_room_get_timeline(room));
    watch->held     = g_ptr_array_new();
    /* What the store remembers of it: a gap may be the first thing the
     * sync brings after a restart. */
    for (i = g_list_model_get_n_items(G_LIST_MODEL(watch->timeline));
         i > 0 && watch->last_id == NULL; i--)
    {
        g_autoptr(MatrixEvent) event =
            g_list_model_get_item(G_LIST_MODEL(watch->timeline), i - 1);

        if (!matrix_event_is_local_echo(event))
            watch->last_id = g_strdup(matrix_event_get_event_id(event));
    }
    watch->handler  = g_signal_connect(watch->timeline, "items-changed",
                                       G_CALLBACK(on_timeline_changed),
                                       watch);
    watch->state_handler = g_signal_connect(room, "state-changed",
                                            G_CALLBACK(on_room_state_changed),
                                            watch);
    g_hash_table_insert(self->watches, g_strdup(room_id), watch);

    /* A room seen for the first time -- restored, invited, joined -- is
     * looked at whole once the batch ends (#478). */
    membership_note_room(self, room_id, TRUE);
}

static void
on_room_added(
    MatrixClient *client,
    MatrixRoom   *room,
    gpointer      user_data
){
    (void)client;
    watch_room(LC_MATRIX_GLIB_CHANNEL(user_data), room);
}

static void
on_room_removed(
    MatrixClient *client,
    MatrixRoom   *room,
    gpointer      user_data
){
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(user_data);

    (void)client;
    g_hash_table_remove(self->watches, matrix_room_get_room_id(room));
    /* Left, refused or forgotten: a new invite to it is a new decision. */
    g_hash_table_remove(self->invite_seen, matrix_room_get_room_id(room));
}

/* ------------------------------------------------------------------------- */
/* A gap in a room's timeline (VENTURE #1001)                                */
/* ------------------------------------------------------------------------- */

typedef struct {
    GWeakRef  channel;
    guint     epoch;     /* inbound_epoch when it was asked */
    gchar    *room_id;
} GapPage;

static void
gap_page_free(GapPage *page)
{
    g_weak_ref_clear(&page->channel);
    g_free(page->room_id);
    g_free(page);
}

/*
 * gap_joined_since:
 *
 * Whether @event is the agent joining the room it was not in: what was
 * said before is not the agent's to answer.  A new display name is a
 * "join" too, over a join.
 */
static gboolean
gap_joined_since(
    LcMatrixGlibChannel *self,
    MatrixEvent         *event
){
    JsonObject *unsigned_data;
    JsonNode *before;

    if (!is_own_join(self, event))
        return FALSE;
    unsigned_data = matrix_event_get_unsigned(event);
    before = unsigned_data != NULL
        ? json_object_get_member(unsigned_data, "prev_content") : NULL;
    return before == NULL || !JSON_NODE_HOLDS_OBJECT(before) ||
           g_strcmp0(json_object_get_string_member_with_default(
                         json_node_get_object(before), "membership", NULL),
                     "join") != 0;
}

/*
 * gap_deliver:
 * @whole: whether everything since the last event known was read
 *
 * Hands on what the gap held and what was read back, in the room's
 * order: the timeline has both now.  Something held that is no longer in
 * it (another gap came meanwhile) goes first.
 */
static void
gap_deliver(
    LcMatrixGlibChannel *self,
    RoomWatch           *watch,
    gboolean             whole
){
    GListModel *model = G_LIST_MODEL(watch->timeline);
    g_autofree gchar *room_id = g_strdup(matrix_room_get_room_id(watch->room));
    g_autoptr(GPtrArray) out = g_ptr_array_new();
    guint first = 0;
    guint cut = 0;
    guint i;

    if (!whole)
        g_warning("matrix-glib: more was said in %s while the channel was "
                  "away than could be read back; its older messages are "
                  "skipped", room_id);

    /* This room's part of a batch still being applied is in the timeline
     * as well: it must not be handed on twice. */
    for (i = 0; i < self->batch->len; ) {
        InItem *item = g_ptr_array_index(self->batch, i);

        if (strcmp(item->room_id, room_id) == 0)
            g_ptr_array_add(watch->held,
                            g_ptr_array_remove_index(self->batch, i));
        else
            i++;
    }

    for (i = 0; i < watch->held->len; i++) {
        InItem *item = g_ptr_array_index(watch->held, i);

        if (matrix_timeline_lookup_event(
                watch->timeline, matrix_event_get_event_id(item->event))
            == NULL)
            g_ptr_array_add(out, in_item_new(self, room_id, item->event));
    }
    for (i = g_list_model_get_n_items(model); i > 0; i--) {
        g_autoptr(MatrixEvent) event = g_list_model_get_item(model, i - 1);

        if (g_strcmp0(matrix_event_get_event_id(event),
                      watch->gap_from) == 0) {
            first = i;
            break;
        }
    }
    for (i = first; i < g_list_model_get_n_items(model); i++) {
        g_autoptr(MatrixEvent) event = g_list_model_get_item(model, i);

        if (!matrix_event_is_local_echo(event))
            g_ptr_array_add(out, in_item_new(self, room_id, event));
    }
    gap_clear(watch);

    for (i = 0; i < out->len; i++) {
        InItem *item = g_ptr_array_index(out, i);

        if (gap_joined_since(self, item->event))
            cut = i + 1;
    }
    for (i = 0; i < out->len; i++) {
        InItem *item = g_ptr_array_index(out, i);

        if (i < cut) {
            in_item_free(item);
            continue;
        }
        reactions_track(self, matrix_event_get_event_id(item->event));
        queue_push(self, item);
    }
    room_drain(self, room_id);
}

static void gap_fill(LcMatrixGlibChannel *self, RoomWatch *watch);

static void
on_gap_page(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GapPage *page = user_data;
    g_autoptr(LcMatrixGlibChannel) self = g_weak_ref_get(&page->channel);
    MatrixTimeline *timeline = MATRIX_TIMELINE(source);
    g_autoptr(GError) error = NULL;
    RoomWatch *watch = NULL;
    gboolean ok;

    ok = matrix_timeline_paginate_backwards_finish(timeline, result, &error);
    if (self != NULL && page->epoch == self->inbound_epoch)
        watch = g_hash_table_lookup(self->watches, page->room_id);
    gap_page_free(page);
    if (watch == NULL || watch->timeline != timeline || !watch->filling)
        return;
    watch->filling = FALSE;
    if (watch->gap_from == NULL)
        return;

    if (!ok) {
        g_debug("matrix-glib: missed messages not read: %s", error->message);
        /* Asked again when the next batch ends; not for ever. */
        if (++watch->gap_failures >= GAP_MAX_FAILURES)
            gap_deliver(self, watch, FALSE);
        return;
    }
    if (matrix_timeline_lookup_event(timeline, watch->gap_from) != NULL)
        gap_deliver(self, watch, TRUE);
    else if (++watch->gap_pages >= GAP_MAX_PAGES ||
             !matrix_timeline_can_paginate_backwards(timeline))
        gap_deliver(self, watch, FALSE);
    else
        gap_fill(self, watch);
}

/* Reads one more page of @watch's gap. */
static void
gap_fill(
    LcMatrixGlibChannel *self,
    RoomWatch           *watch
){
    GapPage *page = g_new0(GapPage, 1);

    g_weak_ref_init(&page->channel, self);
    page->epoch = self->inbound_epoch;
    page->room_id = g_strdup(matrix_room_get_room_id(watch->room));
    watch->filling = TRUE;
    matrix_timeline_paginate_backwards_async(watch->timeline, GAP_PAGE_EVENTS,
                                             self->inbound_cancellable,
                                             on_gap_page, page);
}

/*
 * channel_live:
 *
 * Whether there is a session to work with: connected, or waiting for a
 * sync that failed to work again.  Sync being away says nothing about
 * other requests, so they are made (and matrix-glib's send queue keeps
 * what cannot go out yet), as they were when a back-off was not reported.
 */
static gboolean
channel_live(LcMatrixGlibChannel *self)
{
    return self->state == LC_CHANNEL_STATE_CONNECTED ||
           self->state == LC_CHANNEL_STATE_RECONNECTING;
}

/*
 * sync_away:
 *
 * A sync failed and matrix-glib waits before the next.  It retries by
 * itself, so this only says so, once for each outage: the channel called
 * itself connected however long the homeserver was gone (VENTURE #1014).
 */
static void
sync_away(LcMatrixGlibChannel *self)
{
    const GError *error;
    g_autofree gchar *why = NULL;

    if (self->state != LC_CHANNEL_STATE_CONNECTED)
        return;

    /* The homeserver's own words may be in it: no control characters. */
    error = matrix_sync_v2_get_last_error(MATRIX_SYNC_V2(self->provider));
    why = g_strescape(error != NULL ? error->message : "no reason given",
                      NULL);
    g_message("matrix-glib: sync with the homeserver failed (%s); trying "
              "again", why);
    self->state = LC_CHANNEL_STATE_RECONNECTING;
    g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", FALSE);
}

/* A sync succeeded: connected again, if it was not. */
static void
sync_back(LcMatrixGlibChannel *self)
{
    if (self->state != LC_CHANNEL_STATE_RECONNECTING)
        return;

    g_message("matrix-glib: sync with the homeserver works again");
    self->state = LC_CHANNEL_STATE_CONNECTED;
    g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", TRUE);
}

/*
 * on_synced:
 *
 * A batch ended.  The initial sync is history: its events are dropped,
 * as the libsoup channel skips its first /sync.  Otherwise each event
 * joins its room's queue in order and every room it touched drains --
 * but a room the batch left a gap in, whose events wait for the rest.
 */
static void
on_synced(
    MatrixSyncProvider *provider,
    gboolean            initial,
    gpointer            user_data
){
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(user_data);
    g_autoptr(GPtrArray) items = NULL;
    g_autoptr(GHashTable) touched = NULL;
    g_autoptr(GPtrArray) gaps = NULL;
    GHashTableIter iter;
    gpointer key;
    gpointer value;
    guint i;

    (void)provider;

    /* Here and not on the sync state: that reads SYNCING as soon as the
     * back-off is over, before the server has answered anything. */
    sync_back(self);
    if (self->client == NULL)
        return;     /* disconnected by whoever heard that */

    items = g_steal_pointer(&self->batch);
    self->batch = g_ptr_array_new();

    /* The gaps to fill; one before the agent's join, in the history of a
     * first sync, or in a room nobody listens to is not one. */
    gaps = g_ptr_array_new();
    g_hash_table_iter_init(&iter, self->watches);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        RoomWatch *watch = value;

        if (watch->gap_from == NULL)
            continue;
        if (initial || g_hash_table_contains(self->joining, key) ||
            room_hearing(self, key) == HEARD_NO)
            gap_clear(watch);
        else
            g_ptr_array_add(gaps, watch);
    }

    /* A room just joined brings its history with the join (#478). */
    drop_before_own_join(self, items);

    /* Invites, knocks and upgrades the batch brought, decided now that
     * it is applied in full; each is at most one request (#478). */
    membership_work(self);

    if (initial) {
        g_debug("matrix-glib: initial sync: %u events of history skipped",
                items->len);
        for (i = 0; i < items->len; i++) {
            InItem *item = g_ptr_array_index(items, i);

            reactions_track(self, matrix_event_get_event_id(item->event));
            in_item_free(item);
        }
        return;
    }

    touched = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (i = 0; i < items->len; i++) {
        InItem *item = g_ptr_array_index(items, i);
        RoomWatch *watch = g_hash_table_lookup(self->watches, item->room_id);

        reactions_track(self, matrix_event_get_event_id(item->event));
        if (watch != NULL && watch->gap_from != NULL) {
            g_ptr_array_add(watch->held, item);
            continue;
        }
        g_hash_table_add(touched, g_strdup(item->room_id));
        queue_push(self, item);
    }

    for (i = 0; i < gaps->len; i++) {
        RoomWatch *watch = g_ptr_array_index(gaps, i);

        if (!watch->filling)
            gap_fill(self, watch);
    }

    g_hash_table_iter_init(&iter, touched);
    while (g_hash_table_iter_next(&iter, &key, NULL))
        room_drain(self, key);
}

/*
 * connection_lost:
 *
 * The homeserver no longer takes the access token, and matrix-glib has
 * stopped sync.  With a token file the channel connects again: whoever
 * renews the token writes the file, and it is read at every connect.
 */
static void
connection_lost(LcMatrixGlibChannel *self)
{
    g_autoptr(GError) error = NULL;
    gboolean was_connected = self->state == LC_CHANNEL_STATE_CONNECTED;

    if (!channel_live(self))
        return;

    error = g_error_new_literal(
        LC_ERROR, LC_ERROR_CHANNEL_AUTH,
        "the homeserver no longer accepts the access token");
    g_warning("matrix-glib: %s; the channel is down %s", error->message,
              self->access_token_file != NULL
                  ? "until its token file holds one that works"
                  : "until it is reconnected");
    self->state = LC_CHANNEL_STATE_ERROR;
    connect_retry_later(self, error);
    if (was_connected)
        g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", FALSE);
}

static void
on_sync_state(
    MatrixClient    *client,
    MatrixSyncState  sync_state,
    gpointer         user_data
){
    (void)client;

    if (sync_state == MATRIX_SYNC_STATE_ERROR)
        connection_lost(LC_MATRIX_GLIB_CHANNEL(user_data));
    else if (sync_state == MATRIX_SYNC_STATE_BACKOFF)
        sync_away(LC_MATRIX_GLIB_CHANNEL(user_data));
}

/*
 * What a refused token really looks like: the client sees the answer
 * before the sync does and stops it, so the sync reads STOPPED, never
 * ERROR -- and the channel went on calling itself connected.
 */
static void
on_session_invalidated(
    MatrixClient *client,
    gboolean      soft_logout,
    gpointer      user_data
){
    (void)client;
    (void)soft_logout;
    connection_lost(LC_MATRIX_GLIB_CHANNEL(user_data));
}

/*
 * on_send_failed:
 *
 * An event the queue gave up on (its caller has been told) stays at the
 * head of its room until somebody retries or cancels it, and every later
 * send to the room waits behind it: one refused message muted the room
 * for the rest of the process (VENTURE #1000).
 */
static void
on_send_failed(
    MatrixSendQueue *queue,
    MatrixEvent     *local_echo,
    gpointer         user_data
){
    g_autoptr(GError) error = NULL;

    /* Except the one its job is about to retry: that is bounded. */
    if (send_is_retried(LC_MATRIX_GLIB_CHANNEL(user_data), local_echo))
        return;
    if (!matrix_send_queue_cancel(queue, local_echo, &error))
        g_debug("matrix-glib: a failed send was not dropped: %s",
                error->message);
}

/*
 * drop_held_sends:
 *
 * What the last run had not sent, matrix-glib keeps in the encrypted
 * store and shows as failed until the application decides.  A person
 * would be asked; an agent has nobody to ask, and sending it is wrong
 * twice over: the caller was told it failed and may have sent it again,
 * and an answer that turns up a day later answers nothing.  Left alone
 * they would pile up, in the store and at the end of every timeline.
 */
static void
drop_held_sends(LcMatrixGlibChannel *self)
{
    MatrixSendQueue *queue = matrix_client_get_send_queue(self->client);
    g_autoptr(GPtrArray) held = matrix_send_queue_get_held(queue);
    guint i;

    for (i = 0; i < held->len; i++)
        g_warning("matrix-glib: a message to %s was not sent before the "
                  "last stop, and is dropped",
                  matrix_event_get_room_id(g_ptr_array_index(held, i)));
    matrix_send_queue_discard_held(queue);
}

/* ========================================================================= */
/* Invites, knocks and room upgrades (VENTURE #478)                          */
/*                                                                           */
/* `accept_invites_from` lists Matrix user ids and server names.  An invite  */
/* from one of them is joined; a knock on a room where the agent may invite  */
/* is answered with an invite when the knocker is listed; anything else is   */
/* left as it is -- an invite pending, a knock waiting for a person to       */
/* answer it.  Nothing is refused on our side: a person can still act on     */
/* what the agent did not.  An upgrade (m.room.tombstone, which only a       */
/* member with the power to send it can, as the server enforces) is          */
/* followed: the replacement is joined once, the conversation's session      */
/* carries on there, and the old room is answered no more.                   */
/*                                                                           */
/* Joining grants nobody anything.  Messages in a joined room go through     */
/* in_filter() like any other, so an encrypted room's senders are trusted    */
/* only as #589/#595 say, the inviter included.                              */
/*                                                                           */
/* Nothing is decided while a batch is applied: rooms and knocks are noted,  */
/* and membership_work() decides once ::synced says the batch is in --       */
/* after a restore, too, so the whole room list is known first.  Every       */
/* decision is at most one matrix-glib request; nothing here touches a file  */
/* or waits.                                                                 */
/* ========================================================================= */

enum {
    DECIDED_IGNORED = 1,
    DECIDED_ACCEPTED
};

/* At most this many upgrades are followed back (or forward). */
#define UPGRADE_CHAIN_MAX          (16)

/*
 * accept_entry_valid:
 *
 * One `accept_invites_from` entry: a user id ("@name:server") or a bare
 * server name.  A wildcard, a suffix ("*.example.org", ".example.org")
 * or anything else is not one.
 */
static gboolean
accept_entry_valid(const gchar *entry)
{
    if (entry == NULL || entry[0] == '\0')
        return FALSE;
    if (entry[0] == '@')
        return matrix_id_is_valid_user_id(entry);

    /*
     * The spec's server-name grammar allows a leading or trailing dot.
     * Nobody's server is called that, and ".example.org" reads as "every
     * server under example.org" -- a suffix match this list does not do
     * -- so it is refused rather than taken as a name matching nobody.
     */
    if (entry[0] == '.' || entry[strlen(entry) - 1] == '.')
        return FALSE;
    return matrix_id_is_valid_server_name(entry);
}

/*
 * accept_listed:
 *
 * Whether @user_id is in `accept_invites_from`: the same user id, or a
 * server name equal to the server part of @user_id (after its first
 * colon).  Byte for byte: no suffixes, no wildcards and no case folding,
 * since the spec compares neither user ids nor server names that way.
 */
static gboolean
accept_listed(
    LcMatrixGlibChannel *self,
    const gchar         *user_id
){
    g_autofree gchar *server = NULL;
    guint i;

    if (self->accept_from == NULL || user_id == NULL ||
        !matrix_id_is_valid_user_id(user_id))
        return FALSE;

    server = matrix_id_get_server_name(user_id);
    for (i = 0; self->accept_from[i] != NULL; i++) {
        const gchar *entry = self->accept_from[i];

        if (entry[0] == '@' ? strcmp(entry, user_id) == 0
                            : server != NULL && strcmp(entry, server) == 0)
            return TRUE;
    }
    return FALSE;
}

/* The room a conversation started in, when @room_id replaced one the
 * agent followed out of; NULL when it replaced none. */
static const gchar *
upgrade_root(
    LcMatrixGlibChannel *self,
    const gchar         *room_id
){
    const gchar *root = NULL;
    const gchar *at = room_id;
    guint n;

    for (n = 0; at != NULL && n < UPGRADE_CHAIN_MAX; n++) {
        at = g_hash_table_lookup(self->predecessor, at);
        if (at != NULL)
            root = at;
    }
    return root;
}

/* The room that last replaced @room_id, or NULL when none did. */
static const gchar *
upgrade_final(
    LcMatrixGlibChannel *self,
    const gchar         *room_id
){
    const gchar *last = NULL;
    const gchar *at = room_id;
    guint n;

    for (n = 0; at != NULL && n < UPGRADE_CHAIN_MAX; n++) {
        at = g_hash_table_lookup(self->successor, at);
        if (at != NULL)
            last = at;
    }
    return last;
}

/*
 * upgrade_link:
 *
 * @old_id is answered no more; its conversation goes on in @new_id.  A
 * room is replaced once and replaces once, and a link that would close a
 * loop is refused, so the chains upgrade_root() and upgrade_final() walk
 * stay chains.
 */
static void
upgrade_link(
    LcMatrixGlibChannel *self,
    const gchar         *old_id,
    const gchar         *new_id
){
    g_autofree gchar *old_esc = NULL;
    g_autofree gchar *new_esc = NULL;

    if (strcmp(old_id, new_id) == 0 ||
        g_hash_table_contains(self->successor, old_id) ||
        g_hash_table_contains(self->predecessor, new_id) ||
        g_strcmp0(upgrade_final(self, new_id), old_id) == 0)
        return;

    /* Inserted in pairs, so the two empty together. */
    map_bound(self->successor);
    map_bound(self->predecessor);
    g_hash_table_insert(self->successor, g_strdup(old_id), g_strdup(new_id));
    g_hash_table_insert(self->predecessor, g_strdup(new_id), g_strdup(old_id));

    old_esc = lc_verification_escape(old_id);
    new_esc = lc_verification_escape(new_id);
    g_message("matrix-glib: room %s was upgraded to %s; the conversation "
              "carries on there", old_esc, new_esc);
}

/* A join in flight: an accepted invite, or an upgrade's replacement. */
typedef struct {
    LcMatrixGlibChannel *self;     /* ref */
    guint                gen;      /* connect_gen when it started */
    gchar               *room_id;  /* the room joined */
    gchar               *old_id;   /* an upgrade: the room it replaces */
} JoinCtx;

static void
join_ctx_free(JoinCtx *ctx)
{
    g_object_unref(ctx->self);
    g_free(ctx->room_id);
    g_free(ctx->old_id);
    g_free(ctx);
}

/*
 * on_joined:
 *
 * A join that failed is logged once and left: an invite stays pending, an
 * upgraded room keeps being answered where it is.  Never retried.  A
 * replacement that was joined is not linked here: only once its own
 * state names the replaced room as its predecessor (#706), which the
 * next sync brings -- see upgrade_consider().
 */
static void
on_joined(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    JoinCtx *ctx = user_data;
    LcMatrixGlibChannel *self = ctx->self;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *joined = NULL;

    joined = matrix_client_join_room_finish(MATRIX_CLIENT(source), result,
                                            &error);
    if (ctx->gen != self->connect_gen ||
        g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        join_ctx_free(ctx);
        return;
    }

    if (joined == NULL) {
        g_autofree gchar *room_esc = lc_verification_escape(ctx->room_id);
        g_autofree gchar *why = lc_verification_escape(error->message);

        g_hash_table_remove(self->joining, ctx->room_id);
        g_hash_table_remove(self->direct_pending, ctx->room_id);
        if (ctx->old_id != NULL) {
            g_autofree gchar *old_esc = lc_verification_escape(ctx->old_id);

            g_warning("matrix-glib: joining %s, which replaced %s, failed: "
                      "%s; still answering in %s, and not trying again",
                      room_esc, old_esc, why, old_esc);
        } else {
            g_message("matrix-glib: joining %s on its invite failed: %s",
                      room_esc, why);
        }
        join_ctx_free(ctx);
        return;
    }

    join_ctx_free(ctx);
}

/*
 * join_start:
 * @old_id: (nullable): an upgrade: the room @room_id replaces
 * @via: (nullable): servers to join through
 * @inviter: (nullable): an accepted invite: who sent it, under whom the
 *   room goes in m.direct if the invite turns out to be is_direct
 */
static void
join_start(
    LcMatrixGlibChannel *self,
    const gchar         *room_id,
    const gchar         *old_id,
    const gchar * const *via,
    const gchar         *inviter
){
    JoinCtx *ctx;

    ctx = g_new0(JoinCtx, 1);
    ctx->self    = g_object_ref(self);
    ctx->gen     = self->connect_gen;
    ctx->room_id = g_strdup(room_id);
    ctx->old_id  = g_strdup(old_id);
    map_bound(self->joining);
    g_hash_table_add(self->joining, g_strdup(room_id));
    /* Noted before the request: the sync bringing the join can be
     * applied before the join's own answer arrives. */
    if (inviter != NULL) {
        map_bound(self->direct_pending);
        g_hash_table_insert(self->direct_pending, g_strdup(room_id),
                            g_strdup(inviter));
    }
    matrix_client_join_room_async(self->client, room_id, via,
                                  self->inbound_cancellable, on_joined, ctx);
}

/*
 * invite_consider:
 *
 * An invite from a listed user or server is joined; any other is left
 * pending.  Once per room: a room left and invited to again is a new
 * decision (on_room_removed()).
 */
static void
invite_consider(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room
){
    const gchar *room_id = matrix_room_get_room_id(room);
    const gchar *inviter = NULL;
    g_autofree gchar *room_esc = NULL;
    g_autofree gchar *who_esc = NULL;

    if (matrix_room_get_membership(room) != MATRIX_MEMBERSHIP_INVITE ||
        g_hash_table_contains(self->invite_seen, room_id))
        return;

    inviter = matrix_room_get_invite_sender(room);

    room_esc = lc_verification_escape(room_id);
    who_esc  = lc_verification_escape(inviter != NULL ? inviter
                                                      : "an unknown sender");
    if (!accept_listed(self, inviter)) {
        map_bound(self->invite_seen);
        g_hash_table_insert(self->invite_seen, g_strdup(room_id),
                            GINT_TO_POINTER(DECIDED_IGNORED));
        g_debug("matrix-glib: invite to %s from %s left pending: not in "
                "accept_invites_from", room_esc, who_esc);
        return;
    }

    map_bound(self->invite_seen);
    g_hash_table_insert(self->invite_seen, g_strdup(room_id),
                        GINT_TO_POINTER(DECIDED_ACCEPTED));
    g_message("matrix-glib: joining %s on the invite from %s "
              "(accept_invites_from)", room_esc, who_esc);
    join_start(self, room_id, NULL, NULL, inviter);
}

/* An invite answering a knock, in flight. */
typedef struct {
    LcMatrixGlibChannel *self;     /* ref */
    gchar               *room_id;
    gchar               *user_id;
} KnockCtx;

static void
on_knock_invited(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    KnockCtx *ctx = user_data;
    g_autoptr(GError) error = NULL;

    if (!matrix_room_invite_finish(MATRIX_ROOM(source), result, &error) &&
        !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        g_autofree gchar *room_esc = lc_verification_escape(ctx->room_id);
        g_autofree gchar *who_esc = lc_verification_escape(ctx->user_id);
        g_autofree gchar *why = lc_verification_escape(error->message);

        g_message("matrix-glib: inviting %s into %s to answer the knock "
                  "failed: %s", who_esc, room_esc, why);
    }
    g_object_unref(ctx->self);
    g_free(ctx->room_id);
    g_free(ctx->user_id);
    g_free(ctx);
}

/*
 * knock_consider:
 *
 * @user_id's knock on @room is answered with an invite when the agent is
 * joined, may invite there, and @user_id is listed; otherwise it is left
 * for a person.  Once per knock: a member whose knock was answered,
 * withdrawn or refused is forgotten, so a later knock is looked at again.
 */
static void
knock_consider(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room,
    const gchar         *user_id
){
    const gchar *room_id = matrix_room_get_room_id(room);
    g_autofree gchar *key = NULL;
    g_autofree gchar *room_esc = NULL;
    g_autofree gchar *who_esc = NULL;
    MatrixRoomMember *member;
    KnockCtx *ctx;

    key = g_strconcat(room_id, "\x1f", user_id, NULL);
    member = matrix_room_get_member(room, user_id);
    if (member == NULL ||
        matrix_room_member_get_membership(member) != MATRIX_MEMBERSHIP_KNOCK) {
        g_hash_table_remove(self->knock_seen, key);
        return;
    }
    if (g_strcmp0(user_id, self->user_id) == 0 ||
        matrix_room_get_membership(room) != MATRIX_MEMBERSHIP_JOIN ||
        g_hash_table_contains(self->knock_seen, key))
        return;

    room_esc = lc_verification_escape(room_id);
    who_esc  = lc_verification_escape(user_id);
    if (!matrix_room_can_user(room, self->user_id, MATRIX_ROOM_ACTION_INVITE,
                              NULL)) {
        map_bound(self->knock_seen);
        g_hash_table_insert(self->knock_seen, g_steal_pointer(&key),
                            GINT_TO_POINTER(DECIDED_IGNORED));
        g_debug("matrix-glib: knock by %s on %s left pending: the agent "
                "may not invite there", who_esc, room_esc);
        return;
    }
    if (!accept_listed(self, user_id)) {
        map_bound(self->knock_seen);
        g_hash_table_insert(self->knock_seen, g_steal_pointer(&key),
                            GINT_TO_POINTER(DECIDED_IGNORED));
        g_debug("matrix-glib: knock by %s on %s left pending: not in "
                "accept_invites_from", who_esc, room_esc);
        return;
    }

    map_bound(self->knock_seen);
    g_hash_table_insert(self->knock_seen, g_steal_pointer(&key),
                        GINT_TO_POINTER(DECIDED_ACCEPTED));
    g_message("matrix-glib: answering the knock by %s on %s with an invite "
              "(accept_invites_from)", who_esc, room_esc);
    ctx = g_new0(KnockCtx, 1);
    ctx->self    = g_object_ref(self);
    ctx->room_id = g_strdup(room_id);
    ctx->user_id = g_strdup(user_id);
    matrix_room_invite_async(room, user_id, NULL, self->inbound_cancellable,
                             on_knock_invited, ctx);
}

/* Every pending knock on @room, when there is a list to answer them by. */
static void
knocks_scan(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room
){
    GListModel *members;
    guint i;
    guint n;

    if (self->accept_from == NULL ||
        matrix_room_get_membership(room) != MATRIX_MEMBERSHIP_JOIN)
        return;

    members = matrix_room_get_members(room);
    n = g_list_model_get_n_items(members);
    for (i = 0; i < n; i++) {
        g_autoptr(MatrixRoomMember) member = g_list_model_get_item(members, i);

        if (matrix_room_member_get_membership(member) ==
            MATRIX_MEMBERSHIP_KNOCK)
            knock_consider(self, room,
                           matrix_room_member_get_user_id(member));
    }
}

/*
 * room_made_by_agent:
 *
 * Whether this account created @room: the sender of its m.room.create
 * (room versions up to 11 also name a creator; the sender is the one
 * every version has).  Used only to follow less (upgrade_consider()).
 */
static gboolean
room_made_by_agent(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room
){
    MatrixEvent *create;

    create = matrix_room_get_state_event(room, "m.room.create", "");
    return create != NULL && self->user_id != NULL &&
           g_strcmp0(matrix_event_get_sender(create), self->user_id) == 0;
}

/*
 * upgrade_consider:
 *
 * @room, which the agent is in, carries a tombstone naming its
 * replacement.  Only the room's own full state counts (#706): the
 * m.room.tombstone with state_key "", never one an invite's or knock's
 * stripped state named (that has no event behind it), and never one under
 * another state key.  The replacement is joined -- once per process,
 * through the tombstone sender's server -- but the two rooms are linked
 * (the old room silenced, its room lists and session carried over) only
 * when both ends agree: the replacement's m.room.create names @room as
 * its predecessor, which matrix_room_get_successor_room() checks, and the
 * replacement is the room this tombstone names.  Until the replacement's
 * create event is known nothing is inherited.
 */
static void
upgrade_consider(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room
){
    const gchar *old_id = matrix_room_get_room_id(room);
    const gchar *replacement;
    g_autofree gchar *via_server = NULL;
    g_autofree gchar *old_esc = NULL;
    g_autofree gchar *new_esc = NULL;
    const gchar *via[2] = { NULL, NULL };
    MatrixRoom *next;
    MatrixEvent *tombstone;
    JsonObject *content;

    if (matrix_room_get_membership(room) != MATRIX_MEMBERSHIP_JOIN ||
        g_hash_table_contains(self->successor, old_id))
        return;

    /* The room's own tombstone: a full state event, state_key "". */
    tombstone = matrix_room_get_state_event(room, "m.room.tombstone", "");
    if (tombstone == NULL)
        return;
    content = matrix_event_get_content(tombstone);
    replacement = content != NULL
        ? json_object_get_string_member_with_default(content,
                                                     "replacement_room", NULL)
        : NULL;
    if (replacement == NULL || !matrix_id_is_valid_room_id(replacement) ||
        strcmp(replacement, old_id) == 0)
        return;

    old_esc = lc_verification_escape(old_id);
    new_esc = lc_verification_escape(replacement);

    /*
     * A room the agent created (#478) is not followed: its terms -- heard
     * past the room list, from its invitees only -- were given for the
     * room the agent made, whose invitations it chose.  The replacement's
     * membership is whoever upgraded it, so carrying the invitee set or
     * the hearing over would widen what the agent hears; joining it would
     * make the agent a member of a room it then would not hear.  The
     * conversation stops at the old room, which is still heard on its
     * terms.  Said once (upgrade_refused).
     *
     * created_rooms is in memory and bounded, so a room it forgot (a
     * restart, the bound) is known by its m.room.create sender: any room
     * this account created is not followed.  That reads the homeserver's
     * state, which can only make the agent follow less.
     */
    if (room_made_by_agent(self, room) ||
        g_hash_table_contains(self->created_rooms, old_id) ||
        g_hash_table_contains(self->refused_rooms, old_id)) {
        if (!g_hash_table_contains(self->upgrade_refused, old_id)) {
            map_bound(self->upgrade_refused);
            g_hash_table_add(self->upgrade_refused, g_strdup(old_id));
            g_message("matrix-glib: room %s, which the agent created, was "
                      "replaced by %s: not followed, so its invitees and "
                      "terms stay with the room the agent made",
                      old_esc, new_esc);
        }
        return;
    }

    next = matrix_client_get_room(self->client, replacement);
    if (next != NULL &&
        matrix_room_get_membership(next) == MATRIX_MEMBERSHIP_JOIN) {
        /* Both ends: the replacement names @room as its predecessor. */
        if (matrix_room_get_successor_room(room) != next ||
            g_strcmp0(matrix_room_get_predecessor_id(next), old_id) != 0) {
            g_debug("matrix-glib: %s, which %s's tombstone names, does not "
                    "name it as its predecessor (yet): not linked",
                    new_esc, old_esc);
            return;
        }

        /*
         * An encrypted room replaced by a plaintext one: its room lists,
         * mention exemption and session were given for a room whose
         * senders are vouched for (#589), and are not carried into one
         * where the homeserver can write as anybody.  Not linked; said
         * once.  The replacement is answered as any room is.
         */
        if (matrix_room_is_encrypted(room) && !matrix_room_is_encrypted(next)) {
            if (!g_hash_table_contains(self->upgrade_refused, old_id)) {
                map_bound(self->upgrade_refused);
                g_hash_table_add(self->upgrade_refused, g_strdup(old_id));
                g_message("matrix-glib: encrypted room %s was replaced by "
                          "%s, which is not encrypted: not linked, so it "
                          "carries over no room list, mention exemption "
                          "or session", old_esc, new_esc);
            }
            return;
        }
        upgrade_link(self, old_id, replacement);
        return;
    }

    if (g_hash_table_contains(self->upgrade_tried, old_id))
        return;
    map_bound(self->upgrade_tried);
    g_hash_table_add(self->upgrade_tried, g_strdup(old_id));

    via_server = matrix_id_get_server_name(matrix_event_get_sender(tombstone));
    via[0] = via_server;

    g_message("matrix-glib: room %s was replaced by %s; joining it",
              old_esc, new_esc);
    join_start(self, replacement, old_id, via, NULL);
}

/* A room that names a predecessor the agent is in: that predecessor's
 * tombstone is looked at (matrix-glib checks both ends name each other). */
static void
predecessor_consider(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room
){
    MatrixRoom *previous;

    if (matrix_room_get_membership(room) != MATRIX_MEMBERSHIP_JOIN)
        return;
    previous = matrix_room_get_predecessor_room(room);
    if (previous != NULL)
        upgrade_consider(self, previous);
}

/* ── Direct chats joined on an invite (VENTURE #738) ───────────────── */

/* A JSON member that is the boolean true; anything else is FALSE. */
static gboolean
json_true(
    JsonObject  *object,
    const gchar *member
){
    JsonNode *node;

    if (object == NULL)
        return FALSE;
    node = json_object_get_member(object, member);
    return node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
           json_node_get_value_type(node) == G_TYPE_BOOLEAN &&
           json_node_get_boolean(node);
}

/* A string member of @object, or NULL when it is absent or not one. */
static const gchar *
json_string(
    JsonObject  *object,
    const gchar *member
){
    JsonNode *node;

    if (object == NULL)
        return NULL;
    node = json_object_get_member(object, member);
    if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
        json_node_get_value_type(node) != G_TYPE_STRING)
        return NULL;
    return json_node_get_string(node);
}

/*
 * lc_matrix_glib_channel_room_says_direct:
 *
 * Whether @own_user_id's m.room.member in @room marks the room a direct
 * chat.  `is_direct` is set on the *invite*; the join that accepts it
 * carries no such key, so a joined room is read from the join's
 * `unsigned.prev_content` -- the invite it replaced, which homeservers
 * send with the join and which matrix-js-sdk's getDMInviter() reads the
 * same way.  A join whose own content says is_direct (some clients copy
 * it) counts too.  No I/O.
 */
gboolean
lc_matrix_glib_channel_room_says_direct(
    MatrixRoom  *room,
    const gchar *own_user_id
){
    MatrixEvent *own;
    JsonObject *content;
    JsonObject *prev;
    const gchar *membership;

    if (room == NULL || own_user_id == NULL)
        return FALSE;
    own = matrix_room_get_state_event(room, "m.room.member", own_user_id);
    if (own == NULL)
        return FALSE;
    content = matrix_event_get_content(own);
    membership = json_string(content, "membership");
    if (g_strcmp0(membership, "invite") == 0)
        return json_true(content, "is_direct");
    if (g_strcmp0(membership, "join") != 0)
        return FALSE;
    if (json_true(content, "is_direct"))
        return TRUE;
    {
        JsonObject *unsigned_object = matrix_event_get_unsigned(own);
        JsonNode *node = unsigned_object != NULL
            ? json_object_get_member(unsigned_object, "prev_content")
            : NULL;

        prev = node != NULL && JSON_NODE_HOLDS_OBJECT(node)
            ? json_node_get_object(node) : NULL;
    }
    return g_strcmp0(json_string(prev, "membership"), "invite") == 0 &&
           json_true(prev, "is_direct");
}

/*
 * direct_content_with:
 * @users: the users to file @room_id under
 * @changed: (out): whether the result differs from the cached m.direct
 *
 * The account's m.direct with @room_id added under each of @users and
 * every other entry kept.  Read from the client's cached account data
 * (no I/O): a change another client makes between that sync and the
 * write is lost, which is the same read-modify-write
 * matrix_client_create_dm_async() does.  A room already listed under a
 * user is not listed twice.  The cached object is never changed: the
 * result shares nothing with it.
 *
 * Returns: (transfer full): the new content
 */
static JsonObject *
direct_content_with(
    MatrixClient        *client,
    const gchar * const *users,
    const gchar         *room_id,
    gboolean            *changed
){
    JsonObject *content = json_object_new();
    JsonObject *current;
    guint i;

    *changed = FALSE;
    current = matrix_client_get_account_data(client, "m.direct");
    if (current != NULL) {
        g_autoptr(GList) members = json_object_get_members(current);
        GList *l;

        for (l = members; l != NULL; l = l->next)
            json_object_set_member(content, l->data,
                                   json_node_copy(json_object_get_member(
                                       current, l->data)));
    }

    for (i = 0; users[i] != NULL; i++) {
        JsonArray *rooms = json_array_new();
        JsonNode *had = json_object_get_member(content, users[i]);
        gboolean listed = FALSE;

        if (had != NULL && JSON_NODE_HOLDS_ARRAY(had)) {
            JsonArray *old = json_node_get_array(had);
            guint j;

            for (j = 0; j < json_array_get_length(old); j++) {
                JsonNode *element = json_array_get_element(old, j);

                if (JSON_NODE_HOLDS_VALUE(element) &&
                    json_node_get_value_type(element) == G_TYPE_STRING &&
                    g_strcmp0(json_node_get_string(element), room_id) == 0)
                    listed = TRUE;
                json_array_add_element(rooms, json_node_copy(element));
            }
        }
        if (!listed) {
            json_array_add_string_element(rooms, room_id);
            *changed = TRUE;
        }
        json_object_set_array_member(content, users[i], rooms);
    }
    return content;
}

/* An m.direct write for a joined invite, in flight. */
typedef struct {
    LcMatrixGlibChannel *self;     /* ref */
    gchar               *room_id;
    gchar               *inviter;
} DirectCtx;

static void
direct_ctx_free(DirectCtx *ctx)
{
    g_object_unref(ctx->self);
    g_free(ctx->room_id);
    g_free(ctx->inviter);
    g_free(ctx);
}

static void
on_direct_recorded(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    DirectCtx *ctx = user_data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *room_esc = lc_verification_escape(ctx->room_id);
    g_autofree gchar *who_esc = lc_verification_escape(ctx->inviter);

    if (matrix_client_set_account_data_finish(MATRIX_CLIENT(source), result,
                                              &error)) {
        g_message("matrix-glib: %s recorded in m.direct as the direct chat "
                  "with %s", room_esc, who_esc);
    } else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        g_autofree gchar *why = lc_verification_escape(error->message);

        /* Not retried: a send by user id still finds the room through
         * the joined-room fallback (lc-matrix-glib-tools.c). */
        g_warning("matrix-glib: recording %s in m.direct as the direct "
                  "chat with %s failed: %s", room_esc, who_esc, why);
    }
    direct_ctx_free(ctx);
}

/*
 * direct_consider:
 *
 * An invite the agent accepted, once its own join is in the room: if
 * the invite said is_direct, the room goes in the account's m.direct
 * under the inviter -- merged, the other entries kept, written
 * asynchronously -- which is where a send by user id and every other
 * client look for the direct chat with them.  Decided once per join.
 * A room whose join has not arrived yet stays pending for a later
 * batch.
 */
static void
direct_consider(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room
){
    const gchar *room_id = matrix_room_get_room_id(room);
    const gchar *users[2] = { NULL, NULL };
    g_autofree gchar *inviter = NULL;
    g_autoptr(JsonObject) content = NULL;
    MatrixEvent *own;
    DirectCtx *ctx;
    gboolean changed;
    gpointer stolen_key = NULL;
    gpointer stolen_value = NULL;

    if (room_id == NULL ||
        !g_hash_table_contains(self->direct_pending, room_id) ||
        matrix_room_get_membership(room) != MATRIX_MEMBERSHIP_JOIN)
        return;
    own = matrix_room_get_state_event(room, "m.room.member", self->user_id);
    if (own == NULL ||
        g_strcmp0(json_string(matrix_event_get_content(own), "membership"),
                  "join") != 0)
        return;

    g_hash_table_steal_extended(self->direct_pending, room_id, &stolen_key,
                                &stolen_value);
    g_free(stolen_key);
    inviter = stolen_value;
    if (!lc_matrix_glib_channel_room_says_direct(room, self->user_id)) {
        g_autofree gchar *room_esc = lc_verification_escape(room_id);

        g_debug("matrix-glib: %s was not a direct-chat invite; m.direct "
                "left as it is", room_esc);
        return;
    }

    users[0] = inviter;
    content = direct_content_with(self->client, users, room_id, &changed);
    if (!changed)
        return;

    ctx = g_new0(DirectCtx, 1);
    ctx->self    = g_object_ref(self);
    ctx->room_id = g_strdup(room_id);
    ctx->inviter = g_steal_pointer(&inviter);
    matrix_client_set_account_data_async(self->client, "m.direct", content,
                                         self->inbound_cancellable,
                                         on_direct_recorded, ctx);
}

/* Notes @room_id for membership_work(), whole or with its knocks too. */
static void
membership_note_room(
    LcMatrixGlibChannel *self,
    const gchar         *room_id,
    gboolean             knocks
){
    g_hash_table_add(self->pending_rooms, g_strdup(room_id));
    if (knocks)
        g_hash_table_add(self->knock_rooms, g_strdup(room_id));
}

/*
 * membership_work:
 *
 * Decides what the batch just applied noted: invites, the m.direct
 * entry of a direct-chat invite once joined, upgrades (from either
 * end), knocks.  The notes are taken first, so a decision that
 * notes more leaves it for the next batch.
 */
static void
membership_work(LcMatrixGlibChannel *self)
{
    g_autoptr(GHashTable) rooms = NULL;
    g_autoptr(GHashTable) knock_rooms = NULL;
    g_autoptr(GHashTable) knocks = NULL;
    GHashTableIter iter;
    gpointer key;

    rooms = g_steal_pointer(&self->pending_rooms);
    knock_rooms = g_steal_pointer(&self->knock_rooms);
    knocks = g_steal_pointer(&self->pending_knocks);
    self->pending_rooms = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, NULL);
    self->knock_rooms = g_hash_table_new_full(g_str_hash, g_str_equal,
                                              g_free, NULL);
    self->pending_knocks = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                 g_free, NULL);
    if (self->client == NULL)
        return;

    g_hash_table_iter_init(&iter, rooms);
    while (g_hash_table_iter_next(&iter, &key, NULL)) {
        MatrixRoom *room = matrix_client_get_room(self->client, key);

        if (room == NULL)
            continue;
        invite_consider(self, room);
        direct_consider(self, room);
        upgrade_consider(self, room);
        predecessor_consider(self, room);
        if (g_hash_table_contains(knock_rooms, key))
            knocks_scan(self, room);
    }

    g_hash_table_iter_init(&iter, knocks);
    while (g_hash_table_iter_next(&iter, &key, NULL)) {
        const gchar *sep = strchr(key, '\x1f');
        g_autofree gchar *room_id = NULL;
        MatrixRoom *room;

        if (sep == NULL)
            continue;
        room_id = g_strndup(key, (gsize)(sep - (const gchar *)key));
        room = matrix_client_get_room(self->client, room_id);
        if (room != NULL)
            knock_consider(self, room, sep + 1);
    }
}

/* Whether @event is the agent's own m.room.member saying "join". */
static gboolean
is_own_join(
    LcMatrixGlibChannel *self,
    MatrixEvent         *event
){
    JsonObject *content;

    if (g_strcmp0(matrix_event_get_event_type(event), "m.room.member") != 0 ||
        g_strcmp0(matrix_event_get_state_key(event), self->user_id) != 0)
        return FALSE;
    content = matrix_event_get_content(event);
    return content != NULL &&
           g_strcmp0(json_object_get_string_member_with_default(
                         content, "membership", NULL), "join") == 0;
}

/*
 * drop_before_own_join:
 *
 * The batch that brings a join the agent asked for also brings the room's
 * recent history.  Everything up to and including the agent's own join
 * is that history, and is dropped as the initial sync's is; the room
 * leaves `joining` once its join is seen.
 */
static void
drop_before_own_join(
    LcMatrixGlibChannel *self,
    GPtrArray           *items
){
    g_autoptr(GHashTable) cut = NULL;
    GHashTableIter iter;
    gpointer key;
    guint i;
    guint kept;

    if (g_hash_table_size(self->joining) == 0)
        return;

    /*
     * A join that came in the state section only -- a limited timeline
     * that starts after it -- leaves nothing of the room's history in
     * this batch: every timeline event is after the join.  The room is
     * joined and leaves `joining` with nothing dropped; left there, a
     * later own member event (a new display name) would be taken for the
     * join and the messages before it in that batch dropped.
     */
    if (self->client != NULL) {
        g_autoptr(GPtrArray) joined = g_ptr_array_new_with_free_func(g_free);
        GHashTableIter jiter;
        gpointer jkey;

        g_hash_table_iter_init(&jiter, self->joining);
        while (g_hash_table_iter_next(&jiter, &jkey, NULL)) {
            MatrixRoom *room = matrix_client_get_room(self->client, jkey);
            gboolean in_batch = FALSE;

            if (room == NULL ||
                matrix_room_get_membership(room) != MATRIX_MEMBERSHIP_JOIN)
                continue;
            for (i = 0; i < items->len && !in_batch; i++) {
                InItem *item = g_ptr_array_index(items, i);

                in_batch = strcmp(item->room_id, jkey) == 0 &&
                           is_own_join(self, item->event);
            }
            if (!in_batch)
                g_ptr_array_add(joined, g_strdup(jkey));
        }
        for (i = 0; i < joined->len; i++)
            g_hash_table_remove(self->joining, g_ptr_array_index(joined, i));
        if (g_hash_table_size(self->joining) == 0)
            return;
    }

    /* room id -> 1 + the index of its last own join in @items */
    cut = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (i = 0; i < items->len; i++) {
        InItem *item = g_ptr_array_index(items, i);

        if (g_hash_table_contains(self->joining, item->room_id) &&
            is_own_join(self, item->event))
            g_hash_table_insert(cut, g_strdup(item->room_id),
                                GUINT_TO_POINTER(i + 1));
    }
    if (g_hash_table_size(cut) == 0)
        return;

    /* Joined: the rooms leave `joining`. */
    g_hash_table_iter_init(&iter, cut);
    while (g_hash_table_iter_next(&iter, &key, NULL))
        g_hash_table_remove(self->joining, key);

    for (i = 0, kept = 0; i < items->len; i++) {
        InItem *item = g_ptr_array_index(items, i);
        guint end = GPOINTER_TO_UINT(g_hash_table_lookup(cut, item->room_id));

        if (end != 0 && i < end) {
            reactions_track(self, matrix_event_get_event_id(item->event));
            g_ptr_array_index(items, i) = NULL;
            in_item_free(item);
            continue;
        }
        g_ptr_array_index(items, kept++) = item;
    }

    g_ptr_array_set_size(items, kept);
}

/* ========================================================================= */
/* Outbound                                                                  */
/* ========================================================================= */

/*
 * A send in flight.  Attachments go first, one at a time: the file is
 * loaded (GIO, asynchronously), uploaded -- encrypted when the room is
 * -- and posted, and the next one starts once that event is SENT.  The
 * text goes last, in as many events as it needs (VENTURE #1034): one is
 * posted when the one before it is SENT, and the last one's SENT finishes
 * the caller's task.  An event that fails for good ends the job, so the
 * room never gets the end of a reply without its middle.  matrix-glib's
 * send queue retries a dropped connection and a 5xx on its own, which is
 * what the libsoup channel's "hold the text across a reconnect" did; when
 * it gives up, the job has it try again SEND_RETRIES times.
 */
struct _SendJob {
    LcMatrixGlibChannel *self;        /* ref */
    GTask               *task;        /* the caller's; completed once */
    LcOutboundMessage   *msg;         /* copy */
    MatrixRoom          *room;        /* ref */
    GCancellable        *cancel;      /* stops uploads */
    gulong               caller_handler;
    GCancellable        *caller_cancel;
    guint                deadline_id;
    gboolean             deadline_fired;
    guint                next_attachment;
    gboolean             in_flight;   /* a file load or upload runs */
    gboolean             finished;    /* the task is completed */
    MatrixEvent         *echo;        /* ref: the event being waited on */
    gulong               echo_handler;
    gboolean             echo_is_text;
    gchar               *sent_body;   /* for the reaction excerpt */
    guint                retry_id;    /* the failed echo is tried again */
    guint                retries;     /* ... this often so far */

    /* The text, once the attachments are out. */
    gchar               *body;        /* without speech tags */
    gchar               *html;        /* of the whole body, or NULL */
    GHashTable          *names;       /* user id -> name, for the pills */
    LcTextSplitter      *splitter;
    guint                parts_sent;
    gboolean             more_parts;  /* the event sent is not the last */
    gsize                size_max;    /* the largest event to send */
    gsize                size;        /* of the one sent last */
    guint                shrinks;
    guint64              turn;        /* its text's place among the texts;
                                       * 0: attachments still go out */
    gboolean             waiting;     /* ... until the ones before it end */
    gint64               ready_us;    /* monotonic: when it took its place */
    gint64               waited_ms;   /* behind texts the server did not
                                       * take, see SEND_BUDGET_MS */
    gchar               *unreachable; /* why the server did not take it: no
                                       * answer or a 5xx; else NULL */
};

static void send_next(SendJob *job);
static void send_next_text(LcMatrixGlibChannel *self, MatrixRoom *room,
                           const gchar *unreachable, gboolean last_try);
static gboolean send_smaller(SendJob *job);
static void send_text_part(SendJob *job);

static void
send_job_clear_echo(SendJob *job)
{
    if (job->echo != NULL && job->echo_handler != 0)
        g_signal_handler_disconnect(job->echo, job->echo_handler);
    job->echo_handler = 0;
    g_clear_object(&job->echo);
}

static void
send_job_free(SendJob *job)
{
    g_clear_object(&job->caller_cancel);
    g_clear_object(&job->cancel);
    g_clear_object(&job->room);
    g_clear_pointer(&job->msg, lc_outbound_message_free);
    g_free(job->sent_body);
    g_free(job->unreachable);
    g_free(job->body);
    g_free(job->html);
    g_clear_pointer(&job->names, g_hash_table_unref);
    g_clear_pointer(&job->splitter, lc_text_splitter_free);
    g_clear_object(&job->self);
    g_free(job);
}

/*
 * send_job_finish:
 *
 * Completes the caller's task (with @error, or success), once.  The job
 * itself is freed now, or -- when a file load or an upload still holds
 * it -- by that callback, which finds it finished.
 */
static void
send_job_finish(
    SendJob *job,
    GError  *error
){
    g_autoptr(LcMatrixGlibChannel) self = g_object_ref(job->self);
    g_autoptr(MatrixRoom) room = g_object_ref(job->room);
    g_autoptr(MatrixEvent) unsent = NULL;
    g_autofree gchar *unreachable = g_steal_pointer(&job->unreachable);
    gboolean last_try = job->waited_ms >= SEND_BUDGET_MS;

    self->sends = g_list_remove(self->sends, job);

    /* Waiting to retry: nobody will now, and the event must not stay at
     * the head of its room (see on_send_failed()). */
    if (job->retry_id != 0) {
        lc_source_remove(job->retry_id);
        job->retry_id = 0;
        unsent = g_object_ref(job->echo);
    }
    if (job->deadline_id != 0)
        lc_source_remove(job->deadline_id);
    job->deadline_id = 0;
    if (job->caller_cancel != NULL && job->caller_handler != 0)
        g_cancellable_disconnect(job->caller_cancel, job->caller_handler);
    job->caller_handler = 0;
    send_job_clear_echo(job);
    if (unsent != NULL && self->client != NULL)
        matrix_send_queue_cancel(matrix_client_get_send_queue(self->client),
                                 unsent, NULL);

    if (error != NULL && job->parts_sent > 0)
        g_prefix_error(&error, "after %u part%s of the text were sent: ",
                       job->parts_sent, job->parts_sent == 1 ? "" : "s");
    if (error != NULL) {
        g_warning("matrix-glib: reply to %s not sent: %s",
                  lc_outbound_message_get_target_room(job->msg),
                  error->message);
        g_task_return_error(job->task, error);
    } else {
        g_task_return_boolean(job->task, TRUE);
    }
    g_clear_object(&job->task);
    job->finished = TRUE;

    if (!job->in_flight)
        send_job_free(job);

    if (!self->failing_sends)
        send_next_text(self, room, unreachable, last_try);
}

/*
 * send_may_pass:
 *
 * Whether the event of @job that was not sent is tried again later: no
 * answer, a 5xx, a 429, or a member's device that could not be given the
 * key because of one of these.  By the HTTP status, which matrix-glib
 * knows: an errcode it has no name for is M_UNKNOWN under a 400 as well
 * as under a 500, and a refusal held up the room for a minute and a half.
 */
static gboolean
send_may_pass(
    SendJob     *job,
    MatrixEvent *echo
){
    const GError *why = matrix_event_get_send_error(echo);
    gboolean passes = matrix_event_is_send_error_transient(echo);

    /* A rate limit is an answer: it says nothing about the next reply. */
    g_clear_pointer(&job->unreachable, g_free);
    if (passes && !g_error_matches(why, MATRIX_SERVER_ERROR,
                                   MATRIX_SERVER_ERROR_LIMIT_EXCEEDED))
        job->unreachable = g_strdup(why != NULL ? why->message : "no answer");
    return passes && job->retries < SEND_RETRIES &&
           job->waited_ms + job->retries * SEND_ROUND_MS < SEND_BUDGET_MS;
}

static gboolean
send_is_retried(
    LcMatrixGlibChannel *self,
    MatrixEvent         *echo
){
    GList *l;

    for (l = self->sends; l != NULL; l = l->next) {
        SendJob *job = l->data;

        if (job->echo == echo && job->retry_id != 0)
            return TRUE;
    }
    return FALSE;
}

static gboolean
on_send_retry(gpointer user_data)
{
    SendJob *job = user_data;
    g_autoptr(GError) error = NULL;

    job->retry_id = 0;
    if (!matrix_send_queue_retry(
            matrix_client_get_send_queue(job->self->client), job->echo,
            &error))
        send_job_finish(job, g_error_new(LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                         "Matrix send failed: %s",
                                         error->message));
    return G_SOURCE_REMOVE;
}

/*
 * send_job_landed:
 *
 * A file load or upload callback is running.  Returns FALSE when the job
 * was finished meanwhile (a disconnect): it is freed and the callback
 * must stop.
 */
static gboolean
send_job_landed(SendJob *job)
{
    job->in_flight = FALSE;
    if (!job->finished)
        return TRUE;

    send_job_free(job);
    return FALSE;
}

/* Remembers a message this channel sent, for reactions on it. */
static void remember_own_message(LcMatrixGlibChannel *self,
                                 const gchar *event_id, const gchar *body);

void
lc_matrix_glib_channel_remember_sent(
    LcMatrixGlibChannel *self,
    const gchar         *event_id,
    const gchar         *body
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    remember_own_message(self, event_id, body);
}

static void
remember_own_message(
    LcMatrixGlibChannel *self,
    const gchar         *event_id,
    const gchar         *body
){
    g_autofree gchar *excerpt = NULL;

    if (event_id == NULL)
        return;

    if (body != NULL && g_utf8_strlen(body, -1) > OWN_EXCERPT_CHARS) {
        g_autofree gchar *head = g_utf8_substring(body, 0, OWN_EXCERPT_CHARS);

        excerpt = g_strconcat(head, "...", NULL);
    } else {
        excerpt = g_strdup(body != NULL ? body : "");
    }

    map_bound(self->own_messages);
    g_hash_table_replace(self->own_messages, g_strdup(event_id),
                         g_steal_pointer(&excerpt));
    reactions_track(self, event_id);
}

static void
on_echo_state(
    GObject    *object,
    GParamSpec *pspec,
    gpointer    user_data
){
    SendJob *job = user_data;
    MatrixEvent *echo = MATRIX_EVENT(object);
    MatrixSendState state;

    (void)pspec;

    state = matrix_event_get_send_state(echo);
    if (state == MATRIX_SEND_STATE_FAILED || state == MATRIX_SEND_STATE_CANCELLED) {
        const GError *why = matrix_event_get_send_error(echo);

        if (state == MATRIX_SEND_STATE_FAILED && job->self->client != NULL &&
            send_may_pass(job, echo)) {
            job->retries++;
            g_info("matrix-glib: a reply to %s is not sent yet (%s); "
                   "retry %u of %u in %u s",
                   matrix_room_get_room_id(job->room), why->message,
                   job->retries, SEND_RETRIES, send_retry_ms / 1000);
            job->retry_id = lc_timeout_add(send_retry_ms, on_send_retry, job);
            return;
        }
        if (state == MATRIX_SEND_STATE_FAILED && job->echo_is_text &&
            (g_error_matches(why, MATRIX_ERROR, MATRIX_ERROR_TOO_LARGE) ||
             g_error_matches(why, MATRIX_SERVER_ERROR,
                             MATRIX_SERVER_ERROR_TOO_LARGE)) &&
            send_smaller(job))
            return;

        send_job_finish(job, g_error_new(LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                         "Matrix send failed: %s",
                                         why != NULL ? why->message
                                                     : "cancelled"));
        return;
    }

    if (state != MATRIX_SEND_STATE_SENT)
        return;

    g_clear_pointer(&job->unreachable, g_free);
    job->waited_ms = 0;
    if (job->echo_is_text) {
        remember_own_message(job->self, matrix_event_get_event_id(echo),
                             job->sent_body);
        job->parts_sent++;
        if (!job->more_parts) {
            send_job_finish(job, NULL);
            return;
        }
        lc_text_splitter_advance(job->splitter);
        send_job_clear_echo(job);
        job->retries = 0;
        send_text_part(job);
        return;
    }

    send_job_clear_echo(job);
    send_next(job);
}

/* Waits for @echo (transfer full) to be sent before the job goes on. */
static void
send_job_wait(
    SendJob     *job,
    MatrixEvent *echo,
    gboolean     is_text
){
    job->echo = echo;
    job->echo_is_text = is_text;
    job->echo_handler = g_signal_connect(echo, "notify::send-state",
                                         G_CALLBACK(on_echo_state), job);
    /* Already settled (a queue that sends at once). */
    on_echo_state(G_OBJECT(echo), NULL, job);
}

/*
 * thread_relation:
 *
 * The m.relates_to for a message answering @answered inside its thread
 * (#723), or NULL when @answered was not written in one (or is not
 * remembered).  Per the spec's threading rules: the root in event_id,
 * and the event answered as an m.in_reply_to that is only a fallback
 * for clients without threads.  It stays in the clear in an encrypted
 * room; matrix-glib's send queue keeps m.relates_to outside the
 * ciphertext.  Returns: (transfer full) (nullable).
 */
static JsonObject *
thread_relation(
    LcMatrixGlibChannel *self,
    const gchar         *answered
){
    const gchar *root;
    JsonObject *relates;
    JsonObject *reply;

    if (answered == NULL || answered[0] == '\0')
        return NULL;
    root = g_hash_table_lookup(self->thread_roots, answered);
    if (root == NULL)
        return NULL;

    relates = json_object_new();
    json_object_set_string_member(relates, "rel_type", "m.thread");
    json_object_set_string_member(relates, "event_id", root);
    json_object_set_boolean_member(relates, "is_falling_back", TRUE);
    reply = json_object_new();
    json_object_set_string_member(reply, "event_id", answered);
    json_object_set_object_member(relates, "m.in_reply_to", reply);
    return relates;
}

/*
 * add_mentions:
 *
 * Resolves the mentions in the message's text against @room, for the ones
 * the caller did not name.
 */
static void
add_mentions(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room,
    LcOutboundMessage   *msg
){
    g_autoptr(GPtrArray) resolved = NULL;
    GPtrArray *mentions;
    guint i;

    resolved = lc_matrix_glib_channel_resolve_mentions_in_room(
        self, matrix_room_get_room_id(room),
        lc_outbound_message_get_body(msg));
    mentions = lc_outbound_message_get_mentions(msg);
    for (i = 0; i < resolved->len; i++) {
        const gchar *uid = g_ptr_array_index(resolved, i);
        gboolean have = FALSE;
        guint j;

        for (j = 0; mentions != NULL && j < mentions->len; j++)
            have = have || g_strcmp0(g_ptr_array_index(mentions, j),
                                     uid) == 0;
        if (!have)
            lc_outbound_message_add_mention(msg, uid);
        mentions = lc_outbound_message_get_mentions(msg);
    }
}

/*
 * build_text_content:
 *
 * The m.text content for @part of the job's text, exactly as the libsoup
 * channel builds it: mentions written to m.mentions, pills in the HTML,
 * and m.in_reply_to when the message answers a mention in a group room.
 *
 * A text sent whole keeps the HTML it came with; a part of one is
 * markdown of its own and is rendered here.  Only the first part names
 * the mentioned and quotes the message it answers, so one reply is one
 * notification; in a thread every part carries the thread, or the later
 * ones would land in the room.
 */
static JsonObject *
build_text_content(
    SendJob     *job,
    const gchar *part
){
    JsonObject *content;
    JsonObject *relates;
    const gchar *thread_id;
    GPtrArray *mentions;
    g_autofree gchar *rendered = NULL;
    g_autofree gchar *pilled = NULL;
    const gchar *html = NULL;
    gboolean first = job->parts_sent == 0;
    guint i;

    thread_id = lc_outbound_message_get_thread_id(job->msg);
    mentions = lc_outbound_message_get_mentions(job->msg);

    content = json_object_new();
    json_object_set_string_member(content, "msgtype", "m.text");
    json_object_set_string_member(content, "body", part);

    if (job->html != NULL && first && strcmp(part, job->body) == 0) {
        html = job->html;
    } else if (job->html != NULL) {
        gchar *raw = cmark_markdown_to_html(part, strlen(part),
                                            CMARK_OPT_DEFAULT);

        rendered = g_strdup(raw);
        free(raw);
        html = rendered;
    }
    if (html != NULL)
        pilled = lc_mention_pill_inject(html, mentions, job->names);
    if (pilled != NULL && pilled[0] != '\0') {
        json_object_set_string_member(content, "format",
                                      "org.matrix.custom.html");
        json_object_set_string_member(content, "formatted_body", pilled);
    }

    if (mentions != NULL && mentions->len > 0) {
        JsonObject *m = json_object_new();
        JsonArray *ids = json_array_new();

        for (i = 0; first && i < mentions->len; i++)
            json_array_add_string_element(ids, g_ptr_array_index(mentions,
                                                                 i));
        json_object_set_array_member(m, "user_ids", ids);
        json_object_set_object_member(content, "m.mentions", m);
    }

    relates = thread_relation(job->self, thread_id);
    if (relates != NULL) {
        json_object_set_object_member(content, "m.relates_to", relates);
    } else if (first && thread_id != NULL && thread_id[0] != '\0') {
        JsonObject *reply = json_object_new();

        relates = json_object_new();
        json_object_set_string_member(reply, "event_id", thread_id);
        json_object_set_object_member(relates, "m.in_reply_to", reply);
        json_object_set_object_member(content, "m.relates_to", relates);
    }

    return content;
}

/* Whether @part makes an event the room can take: measured encrypted
 * where the room is, as matrix-glib will check it. */
static gboolean
text_part_fits(
    const gchar *part,
    gpointer     user_data
){
    SendJob *job = user_data;
    g_autoptr(JsonObject) content = build_text_content(job, part);

    job->size = matrix_room_measure_event(job->room, "m.room.message",
                                          content);
    return job->size <= job->size_max;
}

/*
 * send_smaller:
 *
 * The event sent last was too large after all (a server with a limit of
 * its own): the same words again, in an event half as large.  Returns
 * %FALSE when that was tried often enough; the caller fails the job.
 */
static gboolean
send_smaller(SendJob *job)
{
    if (job->shrinks >= SEND_MAX_SHRINKS ||
        job->size / 2 < SEND_MIN_EVENT_BYTES)
        return FALSE;
    job->shrinks++;
    job->size_max = job->size / 2;
    send_job_clear_echo(job);
    send_text_part(job);
    return TRUE;
}

/*
 * send_text_part:
 *
 * Posts the next part of the text: all of it, when it fits.  The part is
 * chosen now, not when the reply came, because the room may have become
 * encrypted since the last one, and an encrypted event holds less.
 */
static void
send_text_part(SendJob *job)
{
    g_autoptr(JsonObject) content = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *part = NULL;
    MatrixEvent *echo;

    part = lc_text_splitter_peek(job->splitter, text_part_fits, job);
    if (part == NULL) {
        send_job_finish(job, g_error_new_literal(
            LC_ERROR, LC_ERROR_CHANNEL_SEND,
            "Matrix send refused: the event is too large without any text"));
        return;
    }
    job->more_parts = !lc_text_splitter_is_last(job->splitter);
    g_free(job->sent_body);
    job->sent_body = g_strdup(part);

    content = build_text_content(job, part);
    echo = matrix_room_send_event(job->room, "m.room.message", content,
                                  &error);
    if (echo == NULL) {
        if (g_error_matches(error, MATRIX_ERROR, MATRIX_ERROR_TOO_LARGE) &&
            send_smaller(job))
            return;
        send_job_finish(job, g_error_new(LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                         "Matrix send refused: %s",
                                         error->message));
        return;
    }

    send_job_wait(job, echo, TRUE);
}

/* The text of @room that comes first of those not finished, or NULL. */
static SendJob *
first_text(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room,
    gboolean             waiting,
    guint               *count
){
    SendJob *first = NULL;
    GList *l;

    *count = 0;
    for (l = self->sends; l != NULL; l = l->next) {
        SendJob *job = l->data;

        if (job->room != room || job->turn == 0 || (waiting && !job->waiting))
            continue;
        (*count)++;
        if (first == NULL || job->turn < first->turn)
            first = job;
    }
    return first;
}

/* The text of a job whose turn it is. */
static void
start_text(SendJob *job)
{
    const gchar *body = lc_outbound_message_get_body(job->msg);
    const gchar *html = lc_outbound_message_get_html_body(job->msg);

    add_mentions(job->self, job->room, job->msg);

    /* Vocal tags are for the synthesizer, not the reader. */
    job->body = lc_text_strip_speech_tags(body);
    if (job->body == NULL)
        job->body = g_strdup(body);
    if (html != NULL && html[0] != '\0') {
        job->html = lc_text_strip_speech_tags(html);
        if (job->html == NULL)
            job->html = g_strdup(html);
        job->names = room_names(job->room);
    }
    job->splitter = lc_text_splitter_new(job->body);
    job->size_max = MATRIX_EVENT_MAX_SIZE;
    send_text_part(job);
}

/*
 * send_next_text:
 *
 * A text of @room is out, or failed: the next one's turn.  One at a time,
 * and each from here: a text may need several events, or the same words
 * again in smaller ones, and matrix-glib's queue would put whatever it
 * was given meanwhile between them.  @unreachable: why the server did not
 * take the one before, or NULL.  What the next one waited for it counts as
 * tried; it still gets a round of its own, unless the one before was on
 * its @last_try as well: then the server has not come back.
 */
static void
send_next_text(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room,
    const gchar         *unreachable,
    gboolean             last_try
){
    guint count;
    SendJob *next = first_text(self, room, FALSE, &count);

    if (next == NULL || !next->waiting)
        return;
    next->waiting = FALSE;
    if (unreachable != NULL)
        next->waited_ms = (g_get_monotonic_time() - next->ready_us) / 1000;
    if (unreachable != NULL && last_try && next->waited_ms >= SEND_BUDGET_MS) {
        /* its end gives the next one its turn, for the same reason */
        next->unreachable = g_strdup(unreachable);
        send_job_finish(next, g_error_new(
            LC_ERROR, LC_ERROR_CHANNEL_SEND,
            "Matrix reply dropped without a try after %" G_GINT64_FORMAT
            " s: the homeserver did not take those before it: %s",
            next->waited_ms / 1000, unreachable));
        return;
    }
    start_text(next);
}

/* Posts the text, last, when those before it in the room are done.  The
 * job finishes when all of it is SENT. */
static void
send_text(SendJob *job)
{
    LcMatrixGlibChannel *self = job->self;
    SendJob *oldest;
    guint count;

    job->ready_us = g_get_monotonic_time();
    if (first_text(self, job->room, FALSE, &count) == NULL) {
        job->turn = ++self->send_serial;
        start_text(job);
        return;
    }
    oldest = first_text(self, job->room, TRUE, &count);
    job->turn = ++self->send_serial;
    job->waiting = TRUE;
    if (count >= SEND_WAITING_MAX)
        send_job_finish(oldest, g_error_new_literal(
            LC_ERROR, LC_ERROR_CHANNEL_SEND,
            "Matrix reply dropped: too many wait for the same room"));
}

/* The attachment @job->next_attachment - 1 is uploaded: post its event. */
static void
send_media_event(
    SendJob             *job,
    LcAttachment        *att,
    const gchar         *url,
    MatrixEncryptedFile *file,
    gsize                size
){
    g_autoptr(JsonObject) content = json_object_new();
    g_autoptr(GError) error = NULL;
    JsonObject *info = json_object_new();
    JsonObject *relates;
    const gchar *filename;
    const gchar *mime;
    MatrixEvent *echo;

    filename = lc_attachment_get_filename(att);
    mime = lc_attachment_get_mime_type(att);
    if (filename == NULL || filename[0] == '\0')
        filename = "attachment";
    if (mime == NULL || mime[0] == '\0')
        mime = "application/octet-stream";

    json_object_set_string_member(content, "msgtype",
        attachment_kind_to_msgtype(lc_attachment_get_kind(att)));
    json_object_set_string_member(content, "body", filename);
    if (file != NULL)
        json_object_set_object_member(content, "file",
                                      matrix_encrypted_file_to_json(file));
    else
        json_object_set_string_member(content, "url", url);
    json_object_set_string_member(info, "mimetype", mime);
    if (size > 0)
        json_object_set_int_member(info, "size", (gint64)size);
    json_object_set_object_member(content, "info", info);

    /* A file sent with a reply in a thread goes into the thread too. */
    relates = thread_relation(job->self,
                              lc_outbound_message_get_thread_id(job->msg));
    if (relates != NULL)
        json_object_set_object_member(content, "m.relates_to", relates);

    echo = matrix_room_send_event(job->room, "m.room.message", content,
                                  &error);
    if (echo == NULL) {
        send_job_finish(job, g_error_new(LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                         "Matrix attachment refused: %s",
                                         error->message));
        return;
    }

    send_job_wait(job, echo, FALSE);
}

/* The error for an upload that stopped: the deadline says so by name. */
static GError *
upload_error(
    SendJob *job,
    GError  *error
){
    GError *out;

    if (job->deadline_fired)
        out = g_error_new(LC_ERROR, LC_ERROR_NETWORK_TIMEOUT,
                          "Matrix attachment upload exceeded %u s "
                          "(upload_deadline_seconds)",
                          job->self->upload_deadline_s);
    else
        out = g_error_new(LC_ERROR, LC_ERROR_CHANNEL_SEND,
                          "Matrix attachment upload failed: %s",
                          error != NULL ? error->message : "unknown");
    g_clear_error(&error);
    return out;
}

/*
 * Carried from the file load into the upload, with the choice the load
 * made.  on_uploaded() used to ask matrix_room_is_encrypted() again and
 * pick the finish function from the answer (VENTURE #763): a room that
 * turned encrypted while a plain upload was in flight had that upload
 * finished with upload_encrypted_finish(), which returned the plain
 * upload's gchar * as a MatrixEncryptedFile -- to_json() read garbage
 * and the unref freed a string.  Now there is one upload call, plain,
 * and the step says whether its bytes were ciphertext.
 */
typedef struct {
    SendJob             *job;
    gsize                size;
    MatrixEncryptedFile *file;   /* set when the load chose encryption */
} UploadStep;

static void
upload_step_free(UploadStep *step)
{
    g_clear_pointer(&step->file, matrix_encrypted_file_unref);
    g_free(step);
}

static void
on_uploaded(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    UploadStep *step = user_data;
    SendJob *job = step->job;
    LcAttachment *att;
    GError *error = NULL;
    gsize size = step->size;
    g_autoptr(MatrixEncryptedFile) file = g_steal_pointer(&step->file);
    g_autofree gchar *url = NULL;

    upload_step_free(step);
    url = matrix_media_manager_upload_finish(MATRIX_MEDIA_MANAGER(source),
                                             result, &error);
    /* Finished meanwhile (a disconnect): the upload goes unused. */
    if (!send_job_landed(job)) {
        g_clear_error(&error);
        return;
    }
    att = g_ptr_array_index(lc_outbound_message_get_attachments(job->msg),
                            job->next_attachment - 1);

    if (url == NULL) {
        send_job_finish(job, upload_error(job, error));
        return;
    }
    if (file != NULL) {
        if (!matrix_encrypted_file_set_url(file, url, &error)) {
            send_job_finish(job, upload_error(job, error));
            return;
        }
        send_media_event(job, att, NULL, file, size);
        return;
    }
    send_media_event(job, att, url, NULL, size);
}

/* Up goes @wire: plaintext, or the ciphertext the worker made. */
static void
upload_step_send(
    UploadStep *step,
    GBytes     *wire
){
    SendJob *job = step->job;
    MatrixMediaManager *media;
    LcAttachment *att;

    att = g_ptr_array_index(lc_outbound_message_get_attachments(job->msg),
                            job->next_attachment - 1);
    media = matrix_client_get_media_manager(job->self->client);
    job->in_flight = TRUE;
    /* Ciphertext carries no name and no type: both are inside the
     * event's `file`, which only the room's members can read. */
    matrix_media_manager_upload_async(
        media, wire,
        step->file != NULL ? "application/octet-stream"
                           : lc_attachment_get_mime_type(att),
        step->file != NULL ? NULL : lc_attachment_get_filename(att),
        job->cancel, on_uploaded, step);
}

/* The worker encrypted the attachment (#812): upload the ciphertext. */
static void
on_attachment_encrypted(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    UploadStep *step = user_data;
    SendJob *job = step->job;
    g_autoptr(GBytes) wire = NULL;
    GError *error = NULL;
    gboolean ok;

    (void)source;
    ok = lc_matrix_tools_encrypt_finish(result, &step->file, &wire, &error);
    if (!send_job_landed(job)) {
        g_clear_error(&error);
        upload_step_free(step);
        return;
    }
    if (!ok) {
        upload_step_free(step);
        send_job_finish(job, upload_error(job, error));
        return;
    }
    if (job->self->client == NULL) {
        upload_step_free(step);
        send_job_finish(job, g_error_new(LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                         "Matrix channel disconnected"));
        return;
    }
    upload_step_send(step, wire);
}

static void
on_attachment_loaded(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    SendJob *job = user_data;
    UploadStep *step;
    GError *error = NULL;
    gchar *contents = NULL;
    gsize length = 0;
    g_autoptr(GBytes) data = NULL;

    if (!g_file_load_contents_finish(G_FILE(source), result, &contents,
                                     &length, NULL, &error)) {
        if (!send_job_landed(job)) {
            g_clear_error(&error);
            return;
        }
        send_job_finish(job, upload_error(job, error));
        return;
    }
    data = g_bytes_new_take(contents, length);
    if (!send_job_landed(job))
        return;

    if (job->self->client == NULL) {
        send_job_finish(job, g_error_new(LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                         "Matrix channel disconnected"));
        return;
    }

    step = g_new0(UploadStep, 1);
    step->job = job;
    step->size = length;

    /*
     * Asked once, here; the step carries the answer to the upload's
     * end.  An encrypted room's attachment is encrypted on the tools'
     * worker, never on the loop (#812): AES-CTR and SHA-256 over a
     * file of up to max_upload_bytes.
     */
    if (matrix_room_is_encrypted(job->room)) {
        job->in_flight = TRUE;
        lc_matrix_tools_encrypt_async(data, on_attachment_encrypted, step);
        return;
    }
    upload_step_send(step, data);
}

/* Starts the next attachment, or the text once they are all up. */
static void
send_next(SendJob *job)
{
    GPtrArray *atts;
    LcAttachment *att;
    g_autoptr(GFile) file = NULL;

    atts = lc_outbound_message_get_attachments(job->msg);
    if (atts == NULL || job->next_attachment >= atts->len) {
        send_text(job);
        return;
    }

    att = g_ptr_array_index(atts, job->next_attachment++);
    if (lc_attachment_get_file_path(att) == NULL) {
        send_job_finish(job, g_error_new(LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                         "attachment %s has no file",
                                         lc_attachment_get_filename(att)));
        return;
    }

    file = g_file_new_for_path(lc_attachment_get_file_path(att));
    job->in_flight = TRUE;
    g_file_load_contents_async(file, job->cancel, on_attachment_loaded, job);
}

static gboolean
on_upload_deadline(gpointer user_data)
{
    SendJob *job = user_data;

    job->deadline_id = 0;
    job->deadline_fired = TRUE;
    g_cancellable_cancel(job->cancel);
    return G_SOURCE_REMOVE;
}

/* GCancellable::cancelled passes the one that fired; cancel ours. */
static void
on_caller_cancelled(
    GCancellable *caller,
    gpointer      user_data
){
    (void)caller;
    g_cancellable_cancel(G_CANCELLABLE(user_data));
}

static void
lc_matrix_glib_channel_send_message_async(
    LcChannel          *channel,
    LcOutboundMessage  *msg,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(channel);
    g_autoptr(GTask) task = NULL;
    const gchar *room_id;
    MatrixRoom *room;
    GPtrArray *atts;
    SendJob *job;

    task = g_task_new(self, NULL, cb, data);
    g_task_set_source_tag(task, lc_matrix_glib_channel_send_message_async);

    room_id = lc_outbound_message_get_target_room(msg);
    if (room_id == NULL || lc_outbound_message_get_body(msg) == NULL) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                "Message must have a target room and body");
        return;
    }

    if (self->client == NULL) {
        g_warning("matrix-glib: dropping reply to %s: channel is not "
                  "connected", room_id);
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                "Matrix channel is not connected");
        return;
    }

    /* A room the agent followed an upgrade out of is not written to: a
     * reply still on its way there goes to the replacement (#478). */
    if (upgrade_final(self, room_id) != NULL)
        room_id = upgrade_final(self, room_id);

    room = matrix_client_get_room(self->client, room_id);
    if (room == NULL) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                "Matrix room %s is not joined", room_id);
        return;
    }

    job = g_new0(SendJob, 1);
    job->self   = g_object_ref(self);
    job->task   = g_steal_pointer(&task);
    job->msg    = lc_outbound_message_copy(msg);
    job->room   = g_object_ref(room);
    job->cancel = g_cancellable_new();
    self->sends = g_list_prepend(self->sends, job);

    atts = lc_outbound_message_get_attachments(job->msg);
    if (atts != NULL && atts->len > 0) {
        /* A wall-clock bound: a peer that dribbles bytes cannot outrun
         * it, as it can an inactivity timeout. */
        if (self->upload_deadline_s > 0)
            job->deadline_id = lc_timeout_add_seconds(
                self->upload_deadline_s, on_upload_deadline, job);
        if (cancellable != NULL) {
            job->caller_cancel = g_object_ref(cancellable);
            job->caller_handler = g_cancellable_connect(
                cancellable, G_CALLBACK(on_caller_cancelled),
                g_object_ref(job->cancel), g_object_unref);
        }
    }

    send_next(job);
}

static gboolean
lc_matrix_glib_channel_send_message_finish(
    LcChannel    *channel,
    GAsyncResult *res,
    GError      **err
){
    g_return_val_if_fail(g_task_is_valid(res, channel), FALSE);
    return g_task_propagate_boolean(G_TASK(res), err);
}

/* Fails every unfinished send (disconnect, dispose). */
static void
fail_sends(
    LcMatrixGlibChannel *self,
    const gchar         *reason
){
    /* None of them starts another that waited behind it. */
    self->failing_sends = TRUE;
    while (self->sends != NULL) {
        SendJob *job = self->sends->data;

        g_cancellable_cancel(job->cancel);
        send_job_finish(job, g_error_new(LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                         "Matrix reply dropped: %s", reason));
    }
    self->failing_sends = FALSE;
}

/* Best effort, like the libsoup channel's: logged, never raised. */
static void
on_best_effort_done(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GError) error = NULL;
    const gchar *what = user_data;
    gboolean ok;

    if (g_strcmp0(what, "typing") == 0)
        ok = matrix_room_set_typing_finish(MATRIX_ROOM(source), result,
                                           &error);
    else if (g_strcmp0(what, "redact") == 0)
        ok = matrix_room_redact_finish(MATRIX_ROOM(source), result, &error);
    else
        ok = matrix_client_set_presence_finish(MATRIX_CLIENT(source), result,
                                               &error);
    if (!ok)
        g_debug("matrix-glib: %s failed: %s", what, error->message);
}

/*
 * lc_matrix_glib_channel_set_typing_impl:
 *
 * Only ever called by LcApp, when it drains a message into a turn: the
 * channel itself never raises typing on receipt.
 */
static void
lc_matrix_glib_channel_set_typing_impl(
    LcChannel   *channel,
    const gchar *room_id,
    gboolean     typing
){
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(channel);
    MatrixRoom *room;

    if (self->client == NULL || room_id == NULL)
        return;

    /* As a reply: in the replacement of a replaced room (#478). */
    if (upgrade_final(self, room_id) != NULL)
        room_id = upgrade_final(self, room_id);

    room = matrix_client_get_room(self->client, room_id);
    if (room == NULL)
        return;

    matrix_room_set_typing_async(room, typing, TYPING_TIMEOUT_MS, NULL,
                                 on_best_effort_done, (gpointer)"typing");
}

/*
 * lc_matrix_glib_channel_send_reaction:
 *
 * Putting one on sends an m.reaction (encrypted in an encrypted room,
 * by the send queue).  Taking it back redacts our reaction event, which
 * matrix-glib's reaction summary on the target knows by its real id.
 */
static void
lc_matrix_glib_channel_send_reaction(
    LcChannel   *channel,
    const gchar *room_id,
    const gchar *message_id,
    const gchar *key,
    gboolean     add
){
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(channel);
    MatrixRoom *room;
    MatrixEvent *target;
    MatrixReactionSummary *summary = NULL;
    const gchar *ours = NULL;

    if (self->client == NULL || room_id == NULL || message_id == NULL ||
        key == NULL)
        return;

    room = matrix_client_get_room(self->client, room_id);
    if (room == NULL)
        return;

    target = matrix_timeline_lookup_event(matrix_room_get_timeline(room),
                                          message_id);
    if (target != NULL) {
        summary = matrix_event_get_reactions(target);
        if (summary == NULL && readable_event(target) != NULL)
            summary = matrix_event_get_reactions(readable_event(target));
    }
    if (summary != NULL)
        ours = matrix_reaction_summary_get_reaction_event_id(summary, key,
                                                             self->user_id);

    if (add) {
        g_autoptr(GError) error = NULL;
        g_autoptr(MatrixEvent) echo = NULL;

        /* Already on: Matrix shows it once anyway. */
        if (ours != NULL)
            return;
        echo = matrix_room_send_reaction(room, message_id, key, &error);
        if (echo == NULL)
            g_warning("matrix-glib: reaction not sent: %s", error->message);
        return;
    }

    if (ours == NULL || g_str_has_prefix(ours, "$local.")) {
        g_debug("matrix-glib: no reaction %s of ours on %s to remove",
                key, message_id);
        return;
    }

    matrix_room_redact_async(room, ours, NULL, NULL, on_best_effort_done,
                             (gpointer)"redact");
}

static LcChannelCapability
lc_matrix_glib_channel_get_capabilities(LcChannel *channel)
{
    (void)channel;
    return LC_CHANNEL_CAPABILITY_REACTIONS;
}

/* ========================================================================= */
/* Connect and disconnect                                                    */
/* ========================================================================= */

/* Everything a connect builds before it is the channel's. */
typedef struct {
    guint                gen;
    gchar               *token;
    LcMatrixCryptoState *crypto_state;  /* NULL: memory stores */
    MatrixStore         *store;
    MatrixSecretStore   *secrets;
    MatrixHttp          *http;
    gchar               *device_id;
    MatrixClient        *client;
    MatrixCryptoMachine *machine;
} ConnectData;

static void
connect_data_free(gpointer data)
{
    ConnectData *cd = data;

    if (cd->token != NULL)
        memset(cd->token, 0, strlen(cd->token));
    g_free(cd->token);
    g_free(cd->device_id);
    /* The users of the stores first, the state that owns them last:
     * its dispose hands the last store reference to a worker. */
    if (cd->machine != NULL)
        matrix_crypto_machine_stop(cd->machine);
    g_clear_object(&cd->machine);
    g_clear_object(&cd->client);
    g_clear_object(&cd->http);
    g_clear_object(&cd->store);
    g_clear_object(&cd->secrets);
    g_clear_object(&cd->crypto_state);
    g_free(cd);
}

/* Fails @task unless it is still the current connect. */
static gboolean
connect_stale(GTask *task)
{
    LcMatrixGlibChannel *self = g_task_get_source_object(task);
    ConnectData *cd = g_task_get_task_data(task);

    if (cd->gen == self->connect_gen)
        return FALSE;

    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                            "Matrix connect superseded by a disconnect");
    return TRUE;
}

static void
connect_fail(
    GTask  *task,
    GError *error
){
    LcMatrixGlibChannel *self = g_task_get_source_object(task);

    self->connecting = FALSE;
    self->state = LC_CHANNEL_STATE_ERROR;
    connect_retry_later(self, error);
    g_task_return_error(task, error);
}

static void
on_reconnected(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GError) error = NULL;

    (void)user_data;
    if (lc_channel_connect_finish(LC_CHANNEL(source), result, &error))
        g_message("matrix-glib: connected again");
    else
        g_info("matrix-glib: still not connected: %s", error->message);
}

static gboolean
on_connect_retry(gpointer user_data)
{
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(user_data);

    self->retry_id = 0;
    lc_channel_connect_async(LC_CHANNEL(self), NULL, on_reconnected, NULL);
    return G_SOURCE_REMOVE;
}

/*
 * connect_retry_later:
 *
 * A connect that failed is tried again by itself, waiting longer each
 * time: nobody else does, so a homeserver that came up after the agent
 * left it deaf until a restart (VENTURE #1000).  What only an edit can
 * mend -- the configuration, a token the server refuses -- is not tried
 * again, unless the token comes from a file, which somebody may renew.
 */
static void
connect_retry_later(
    LcMatrixGlibChannel *self,
    const GError        *error
){
    gboolean refused;
    guint delay;

    if (self->retry_id != 0 ||
        g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
        g_error_matches(error, LC_ERROR, LC_ERROR_CONFIG_INVALID))
        return;

    refused = g_error_matches(error, LC_ERROR, LC_ERROR_CHANNEL_AUTH) ||
              g_error_matches(error, MATRIX_SERVER_ERROR,
                              MATRIX_SERVER_ERROR_UNKNOWN_TOKEN) ||
              g_error_matches(error, MATRIX_SERVER_ERROR,
                              MATRIX_SERVER_ERROR_MISSING_TOKEN);
    if (refused && self->access_token_file == NULL)
        return;

    delay = self->retry_delay_ms != 0 ? self->retry_delay_ms
                                      : connect_retry_ms;
    self->retry_delay_ms = MIN(delay * 2, CONNECT_RETRY_MAX_MS);
    g_info("matrix-glib: connecting again in %u ms", delay);

    /* matrix-glib's callbacks do not push the channel's context. */
    g_main_context_push_thread_default(self->context);
    self->retry_id = lc_timeout_add(delay, on_connect_retry, self);
    g_main_context_pop_thread_default(self->context);
}

/* Reads the access-token file on a worker: YAML by extension, else JSON. */
static void
token_read_worker(
    GTask        *task,
    gpointer      source,
    gpointer      task_data,
    GCancellable *cancellable
){
    const gchar *path = task_data;
    GError *error = NULL;
    gchar *token = NULL;

    (void)source;
    (void)cancellable;

    if (g_str_has_suffix(path, ".yaml") || g_str_has_suffix(path, ".yml")) {
        g_autoptr(YamlParser) parser = yaml_parser_new();
        g_autoptr(YamlDocument) doc = NULL;
        YamlNode *root;

        if (lc_guarded_yaml_load(parser, path, &error) &&
            (doc = yaml_parser_dup_document(parser, 0)) != NULL &&
            (root = yaml_document_get_root(doc)) != NULL &&
            yaml_node_get_node_type(root) == YAML_NODE_MAPPING)
            token = g_strdup(yaml_mapping_get_string_member(
                yaml_node_get_mapping(root), "access_token"));
    } else {
        g_autofree gchar *contents = NULL;
        g_autoptr(JsonParser) parser = json_parser_new();
        gsize len;

        if (lc_guarded_get_contents(path, LC_GUARDED_TEXT_MAX, &contents,
                                    &len, &error) &&
            json_parser_load_from_data(parser, contents, (gssize)len,
                                       &error) &&
            JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
        {
            JsonObject *obj = json_node_get_object(
                json_parser_get_root(parser));

            token = g_strdup(json_object_get_string_member_with_default(
                obj, "access_token",
                json_object_get_string_member_with_default(
                    obj, "accessToken", NULL)));
        }
        if (contents != NULL)
            memset(contents, 0, len);
    }

    if (token == NULL) {
        if (error == NULL)
            error = g_error_new(LC_ERROR, LC_ERROR_CHANNEL_AUTH,
                                "%s has no access_token", path);
        g_task_return_error(task, error);
        return;
    }

    g_clear_error(&error);
    g_task_return_pointer(task, token, g_free);
}

static void connect_step_state(GTask *task);
static void connect_step_whoami(GTask *task);
static void connect_step_refused(GTask *task, const gchar *dir);
static void connect_step_client(GTask *task);

static void
on_token_read(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GTask) task = user_data;
    ConnectData *cd = g_task_get_task_data(task);
    GError *error = NULL;
    gchar *token;

    (void)source;

    token = g_task_propagate_pointer(G_TASK(result), &error);
    if (connect_stale(task)) {
        g_free(token);
        g_clear_error(&error);
        return;
    }
    if (token == NULL) {
        connect_fail(task, error);
        return;
    }

    cd->token = token;
    connect_step_state(g_steal_pointer(&task));
}

static void
on_state_opened(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GTask) task = user_data;
    ConnectData *cd = g_task_get_task_data(task);
    LcMatrixCryptoState *state;
    GError *error = NULL;

    (void)source;

    state = lc_matrix_crypto_state_open_finish(result, &error);
    if (state == NULL) {
        if (!connect_stale(task))
            connect_fail(task, error);
        else
            g_clear_error(&error);
        return;
    }

    /* Owned by the connect from here, stale or not: freeing the
     * connect data releases it after everything that uses it. */
    cd->crypto_state = state;
    if (connect_stale(task))
        return;

    /* get_store()/get_secret_store() are transfer none; the client
     * takes its own references, and the state outlives it. */
    cd->store   = g_object_ref(lc_matrix_crypto_state_get_store(state));
    cd->secrets = g_object_ref(
        lc_matrix_crypto_state_get_secret_store(state));

    connect_step_refused(g_steal_pointer(&task),
                         lc_matrix_crypto_state_get_directory(state));
}

/* ------------------------------------------------------------------------- */
/* Refused rooms across restarts (VENTURE #478)                              */
/*                                                                           */
/* A room the agent created and refused (asked for encryption, not          */
/* encrypted) is never heard, even with an empty room list.  The set is     */
/* kept in <state_dir>/agents/<id>/matrix/refused-rooms.json -- a JSON      */
/* array of room ids, 0600 -- so a restart does not forget it while the     */
/* agent is still in the room (its leave failed).  Read during connect,     */
/* before the first sync; written after every refusal.  Both on a worker:   */
/* the channel's context never touches the file.  Bounded by room_map_max   */
/* like the in-memory set, which is never emptied.                          */
/* ------------------------------------------------------------------------- */

/* Worker: the ids in @path, or an empty array (missing, unreadable or
 * not a JSON array of strings -- said in the error, never fatal). */
static void
refused_load_thread(
    GTask        *task,
    gpointer      source,
    gpointer      task_data,
    GCancellable *cancellable
){
    const gchar *path = task_data;
    GPtrArray *ids = g_ptr_array_new_with_free_func(g_free);
    g_autofree gchar *contents = NULL;
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(GError) error = NULL;
    gsize length = 0;
    JsonNode *root;
    JsonArray *array;
    guint i;

    (void)source;
    (void)cancellable;

    if (!lc_guarded_get_contents(path, LC_GUARDED_TEXT_MAX, &contents, &length,
                                 &error)) {
        if (!g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
            g_warning("matrix-glib: refused rooms not read from %s: %s",
                      path, error->message);
        g_task_return_pointer(task, ids, (GDestroyNotify)g_ptr_array_unref);
        return;
    }
    parser = json_parser_new();
    if (!json_parser_load_from_data(parser, contents, (gssize)length,
                                    &error) ||
        (root = json_parser_get_root(parser)) == NULL ||
        !JSON_NODE_HOLDS_ARRAY(root))
    {
        g_warning("matrix-glib: refused rooms in %s are not a JSON array; "
                  "ignored", path);
        g_task_return_pointer(task, ids, (GDestroyNotify)g_ptr_array_unref);
        return;
    }
    array = json_node_get_array(root);
    for (i = 0; i < json_array_get_length(array) && ids->len < room_map_max;
         i++)
    {
        JsonNode *node = json_array_get_element(array, i);

        if (JSON_NODE_HOLDS_VALUE(node) &&
            json_node_get_value_type(node) == G_TYPE_STRING &&
            matrix_id_is_valid_room_id(json_node_get_string(node)))
            g_ptr_array_add(ids, g_strdup(json_node_get_string(node)));
    }
    g_task_return_pointer(task, ids, (GDestroyNotify)g_ptr_array_unref);
}

static void
on_refused_loaded(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GTask) task = user_data;     /* the connect */
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(source);
    g_autoptr(GPtrArray) ids = NULL;
    guint i;

    ids = g_task_propagate_pointer(G_TASK(result), NULL);
    if (connect_stale(task))
        return;
    for (i = 0; ids != NULL && i < ids->len; i++) {
        if (g_hash_table_size(self->refused_rooms) >= room_map_max)
            break;
        g_hash_table_add(self->refused_rooms,
                         g_strdup(g_ptr_array_index(ids, i)));
    }
    if (ids != NULL && ids->len > 0)
        g_message("matrix-glib: %u refused room(s) kept from before; never "
                  "heard", ids->len);
    connect_step_whoami(g_steal_pointer(&task));
}

/*
 * connect_step_refused:
 * @dir: the agent's matrix state directory
 *
 * Reads the refused rooms kept in @dir on a worker, then goes on to
 * whoami.  Before the first sync, so a refused room is never heard
 * between the two.
 */
static void
connect_step_refused(
    GTask       *task,
    const gchar *dir
){
    LcMatrixGlibChannel *self = g_task_get_source_object(task);
    g_autoptr(GTask) load = NULL;

    g_free(self->refused_path);
    self->refused_path = g_build_filename(dir, "refused-rooms.json", NULL);

    load = g_task_new(self, NULL, on_refused_loaded, task);
    g_task_set_source_tag(load, connect_step_refused);
    g_task_set_task_data(load, g_strdup(self->refused_path), g_free);
    g_task_run_in_thread(load, refused_load_thread);
}

/* What a write takes to its worker: a snapshot, never the live set. */
typedef struct {
    gchar     *path;
    GPtrArray *ids;     /* gchar* */
} RefusedWrite;

static void
refused_write_free(gpointer data)
{
    RefusedWrite *w = data;

    g_free(w->path);
    g_ptr_array_unref(w->ids);
    g_free(w);
}

/* Worker: @task_data's ids as a JSON array, replaced atomically, 0600. */
static void
refused_write_thread(
    GTask        *task,
    gpointer      source,
    gpointer      task_data,
    GCancellable *cancellable
){
    RefusedWrite *w = task_data;
    g_autoptr(JsonBuilder) builder = json_builder_new();
    g_autoptr(JsonGenerator) generator = json_generator_new();
    g_autoptr(JsonNode) root = NULL;
    g_autofree gchar *text = NULL;
    GError *error = NULL;
    guint i;

    (void)source;
    (void)cancellable;

    json_builder_begin_array(builder);
    for (i = 0; i < w->ids->len; i++)
        json_builder_add_string_value(builder, g_ptr_array_index(w->ids, i));
    json_builder_end_array(builder);
    root = json_builder_get_root(builder);
    json_generator_set_root(generator, root);
    text = json_generator_to_data(generator, NULL);

    if (!lc_guarded_set_contents(w->path, text, -1, 0600, &error))
    {
        g_task_return_error(task, error);
        return;
    }
    g_task_return_boolean(task, TRUE);
}

static void
on_refused_saved(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(source);
    g_autoptr(GError) error = NULL;

    (void)user_data;
    if (!g_task_propagate_boolean(G_TASK(result), &error))
        g_warning("matrix-glib: refused rooms not kept: %s",
                  error->message);
    self->refused_saving = FALSE;
    if (self->refused_dirty) {
        self->refused_dirty = FALSE;
        refused_save(self);
    }
}

/*
 * refused_save:
 *
 * Writes refused_rooms (a snapshot) on a worker.  One write in flight;
 * a refusal made meanwhile writes again when it is done.  Nothing kept
 * without a state directory.
 */
static void
refused_save(LcMatrixGlibChannel *self)
{
    g_autoptr(GTask) task = NULL;
    RefusedWrite *w;
    GHashTableIter iter;
    gpointer key;

    if (self->refused_path == NULL)
        return;
    if (self->refused_saving) {
        self->refused_dirty = TRUE;
        return;
    }

    w = g_new0(RefusedWrite, 1);
    w->path = g_strdup(self->refused_path);
    w->ids = g_ptr_array_new_with_free_func(g_free);
    g_hash_table_iter_init(&iter, self->refused_rooms);
    while (g_hash_table_iter_next(&iter, &key, NULL))
        g_ptr_array_add(w->ids, g_strdup(key));

    self->refused_saving = TRUE;
    task = g_task_new(self, NULL, on_refused_saved, NULL);
    g_task_set_source_tag(task, refused_save);
    g_task_set_task_data(task, w, refused_write_free);
    g_task_run_in_thread(task, refused_write_thread);
}

/*
 * connect_step_state:
 *
 * The agent's crypto state (#473): its SQLCipher store and sealed
 * secret store under <state_dir>/agents/<id>/matrix, opened on a
 * worker.  Memory stores when no state directory was given.  Encryption without a state directory is
 * refused: keys that vanish at every restart make a new device each
 * time, which every other member of every room then has to trust again.
 */
static void
connect_step_state(GTask *task)
{
    LcMatrixGlibChannel *self = g_task_get_source_object(task);
    ConnectData *cd = g_task_get_task_data(task);

    if (self->state_dir != NULL && self->agent_id != NULL) {
        lc_matrix_crypto_state_open_async(self->state_dir, self->agent_id,
                                          g_task_get_cancellable(task),
                                          on_state_opened, task);
        return;
    }

    if (self->encryption) {
        connect_fail(task, g_error_new(LC_ERROR, LC_ERROR_CONFIG_INVALID,
                                       "Matrix encryption needs the agent's "
                                       "state directory and id"));
        g_object_unref(task);
        return;
    }

    cd->store   = MATRIX_STORE(matrix_store_memory_new());
    cd->secrets = MATRIX_SECRET_STORE(matrix_secret_store_memory_new());
    connect_step_whoami(task);
}

static void
on_whoami(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GTask) task = user_data;
    LcMatrixGlibChannel *self = g_task_get_source_object(task);
    ConnectData *cd = g_task_get_task_data(task);
    g_autoptr(JsonNode) reply = NULL;
    GError *error = NULL;
    JsonObject *obj;
    const gchar *who;
    const gchar *device;

    reply = matrix_http_request_finish(MATRIX_HTTP(source), result, NULL,
                                       &error);
    if (connect_stale(task)) {
        g_clear_error(&error);
        return;
    }
    if (reply == NULL) {
        connect_fail(task, error);
        return;
    }

    obj = JSON_NODE_HOLDS_OBJECT(reply) ? json_node_get_object(reply) : NULL;
    who = obj != NULL ? json_object_get_string_member_with_default(
                            obj, "user_id", NULL) : NULL;
    device = obj != NULL ? json_object_get_string_member_with_default(
                               obj, "device_id", NULL) : NULL;

    /* The token must be the configured account's, with a device. */
    if (g_strcmp0(who, self->user_id) != 0) {
        connect_fail(task, g_error_new(LC_ERROR, LC_ERROR_CHANNEL_AUTH,
                                       "the access token belongs to %s, not "
                                       "%s", who != NULL ? who : "nobody",
                                       self->user_id));
        return;
    }
    if (cd->device_id == NULL && device == NULL) {
        connect_fail(task, g_error_new(LC_ERROR, LC_ERROR_CHANNEL_AUTH,
                                       "the homeserver names no device for "
                                       "this token; set "
                                       "channels.matrix.device_id"));
        return;
    }
    if (cd->device_id == NULL)
        cd->device_id = g_strdup(device);

    connect_step_client(g_steal_pointer(&task));
}

/*
 * connect_step_whoami:
 *
 * The transport, on the channel's context (the #471 rule), and
 * /account/whoami: it proves the token is this account's and names its
 * device, which end-to-end encryption needs.
 */
static void
connect_step_whoami(GTask *task)
{
    LcMatrixGlibChannel *self = g_task_get_source_object(task);
    ConnectData *cd = g_task_get_task_data(task);
    GError *error = NULL;

    cd->http = matrix_http_new_with_context(self->homeserver, TRUE,
                                            self->context, &error);
    if (cd->http == NULL) {
        connect_fail(task, error);
        g_object_unref(task);
        return;
    }
    matrix_http_set_access_token(cd->http, cd->token);
    if (self->http_timeout_s > 0)
        matrix_http_set_timeout(cd->http, self->http_timeout_s);
    cd->device_id = g_strdup(self->device_id);

    matrix_http_request_async(cd->http, "GET",
                              "/_matrix/client/v3/account/whoami", NULL,
                              NULL, MATRIX_HTTP_FLAG_NONE,
                              g_task_get_cancellable(task), on_whoami, task);
}

/* What a device-name lookup carries: the channel weakly (a rename is
 * best effort and never keeps the channel alive), and the names. */
typedef struct {
    GWeakRef  channel;
    gchar    *device_id;
    gchar    *display_name;
} DeviceName;

static void
device_name_free(DeviceName *dn)
{
    g_weak_ref_clear(&dn->channel);
    g_free(dn->device_id);
    g_free(dn->display_name);
    g_free(dn);
}

static void
on_device_renamed(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    DeviceName *dn = user_data;
    g_autoptr(GError) error = NULL;

    if (!matrix_client_rename_device_finish(MATRIX_CLIENT(source), result,
                                            &error))
        g_debug("matrix-glib: naming device %s failed: %s",
                dn->device_id, error->message);
    device_name_free(dn);
}

static void
on_devices_listed(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    DeviceName *dn = user_data;
    g_autoptr(LcMatrixGlibChannel) self = NULL;
    g_autoptr(GListModel) devices = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *current = NULL;
    gboolean found = FALSE;
    guint i;

    devices = matrix_client_get_devices_finish(MATRIX_CLIENT(source),
                                               result, &error);
    self = g_weak_ref_get(&dn->channel);
    if (devices == NULL || self == NULL ||
        MATRIX_CLIENT(source) != self->client) {
        if (error != NULL)
            g_debug("matrix-glib: listing devices failed: %s",
                    error->message);
        device_name_free(dn);
        return;
    }

    for (i = 0; i < g_list_model_get_n_items(devices); i++) {
        g_autoptr(MatrixDeviceInfo) info = g_list_model_get_item(devices, i);

        if (g_strcmp0(matrix_device_info_get_device_id(info),
                      dn->device_id) == 0) {
            found = TRUE;
            current = matrix_device_info_get_display_name(info);
            break;
        }
    }

    /* A name somebody gave the device (or we gave it before) stays. */
    if (!found || (current != NULL && current[0] != '\0')) {
        device_name_free(dn);
        return;
    }

    matrix_client_rename_device_async(self->client, dn->device_id,
                                      dn->display_name,
                                      self->device_name_cancellable,
                                      on_device_renamed, dn);
}

/*
 * name_device:
 *
 * The channel logs in with an access token, so it never gets to pass
 * initial_device_display_name.  An encrypted agent's device is named
 * here instead, once, with the crypto state's name
 * ("clawtilla (<agent>)"), so the people verifying it in their client
 * see which agent it is.  Only an unnamed device is renamed; best
 * effort, and nothing waits for it.
 */
static void
name_device(
    LcMatrixGlibChannel *self,
    const gchar         *device_id
){
    DeviceName *dn;

    if (self->crypto_state == NULL || device_id == NULL)
        return;

    dn = g_new0(DeviceName, 1);
    g_weak_ref_init(&dn->channel, self);
    dn->device_id = g_strdup(device_id);
    dn->display_name = g_strdup(
        lc_matrix_crypto_state_get_device_display_name(self->crypto_state));
    if (self->device_name_cancellable == NULL)
        self->device_name_cancellable = g_cancellable_new();
    matrix_client_get_devices_async(self->client,
                                    self->device_name_cancellable,
                                    on_devices_listed, dn);
}

static void
connect_complete(GTask *task)
{
    LcMatrixGlibChannel *self = g_task_get_source_object(task);
    ConnectData *cd = g_task_get_task_data(task);
    GListModel *rooms;
    guint i;

    self->client   = g_steal_pointer(&cd->client);
    self->machine  = g_steal_pointer(&cd->machine);
    self->crypto_state = g_steal_pointer(&cd->crypto_state);
    self->provider = g_object_ref(matrix_client_get_sync_provider(
                                      self->client));
    verify_attach(self);

    self->room_added_id = g_signal_connect(self->client, "room-added",
                                           G_CALLBACK(on_room_added), self);
    self->room_removed_id = g_signal_connect(self->client, "room-removed",
                                             G_CALLBACK(on_room_removed),
                                             self);
    self->sync_state_id = g_signal_connect(self->client, "sync-state-changed",
                                           G_CALLBACK(on_sync_state), self);
    self->session_invalid_id = g_signal_connect(
        self->client, "session-invalidated",
        G_CALLBACK(on_session_invalidated), self);
    self->synced_id = g_signal_connect(self->provider, "synced",
                                       G_CALLBACK(on_synced), self);
    self->send_failed_id = g_signal_connect(
        matrix_client_get_send_queue(self->client), "failed",
        G_CALLBACK(on_send_failed), self);
    drop_held_sends(self);

    /* Rooms the store already knew. */
    rooms = matrix_client_get_rooms(self->client);
    for (i = 0; i < g_list_model_get_n_items(rooms); i++) {
        g_autoptr(MatrixRoom) room = g_list_model_get_item(rooms, i);

        watch_room(self, room);
    }

    /* Present while syncing, and said so once at once. */
    matrix_client_set_sync_presence(self->client, MATRIX_PRESENCE_ONLINE);
    matrix_client_set_presence_async(self->client, MATRIX_PRESENCE_ONLINE,
                                     NULL, NULL, on_best_effort_done,
                                     (gpointer)"presence");
    matrix_client_start_sync(self->client);
    name_device(self, cd->device_id);

    self->connecting = FALSE;
    self->retry_delay_ms = 0;
    self->state = LC_CHANNEL_STATE_CONNECTED;
    g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", TRUE);
    g_task_return_boolean(task, TRUE);
}

static void
on_machine_started(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GTask) task = user_data;
    GError *error = NULL;

    if (!matrix_crypto_machine_start_finish(MATRIX_CRYPTO_MACHINE(source),
                                            result, &error)) {
        if (!connect_stale(task))
            connect_fail(task, error);
        else
            g_clear_error(&error);
        return;
    }
    if (connect_stale(task))
        return;

    connect_complete(task);
}

static void
on_store_loaded(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GTask) task = user_data;
    LcMatrixGlibChannel *self = g_task_get_source_object(task);
    ConnectData *cd = g_task_get_task_data(task);
    GCancellable *cancellable;
    GError *error = NULL;

    if (!matrix_client_load_from_store_finish(MATRIX_CLIENT(source), result,
                                              &error)) {
        if (!connect_stale(task))
            connect_fail(task, error);
        else
            g_clear_error(&error);
        return;
    }
    if (connect_stale(task))
        return;

    if (!self->encryption) {
        connect_complete(task);
        return;
    }

    cd->machine = matrix_crypto_machine_new(cd->client, NULL);
    /* Who gets the room keys of what the bot says (encryption_share). */
    matrix_crypto_machine_set_policy(cd->machine, self->policy);
    /* Plaintext verification messages (encryption_verify_allow_plaintext):
     * off unless asked for, matrix-glib's own default. */
    matrix_crypto_machine_set_verification_allow_plaintext(
        cd->machine, self->verify_allow_plaintext);
    /* The cancellable first: the task is handed over in the same call. */
    cancellable = g_task_get_cancellable(task);
    matrix_crypto_machine_start_async(cd->machine, cancellable,
                                      on_machine_started,
                                      g_steal_pointer(&task));
}

/*
 * connect_step_client:
 *
 * One client per account and one store per client (the #471 rule).
 * Sync v2, as the libsoup channel uses: it carries presence.  The store
 * is loaded on its own thread before sync starts.
 */
static void
connect_step_client(GTask *task)
{
    LcMatrixGlibChannel *self = g_task_get_source_object(task);
    ConnectData *cd = g_task_get_task_data(task);
    g_autoptr(MatrixSession) session = NULL;
    GError *error = NULL;

    cd->client = matrix_client_new(cd->http, cd->secrets, cd->store);
    matrix_client_set_sync_mode(cd->client, MATRIX_SYNC_MODE_V2);
    if (self->http_timeout_s > 0)
        matrix_client_set_request_timeout(cd->client, self->http_timeout_s);

    session = matrix_session_new(self->homeserver, self->user_id,
                                 cd->device_id, cd->token);
    if (!matrix_client_set_session(cd->client, session, &error)) {
        connect_fail(task, error);
        g_object_unref(task);
        return;
    }

    matrix_client_load_from_store_async(cd->client,
                                        g_task_get_cancellable(task),
                                        on_store_loaded, task);
}

static void teardown(LcMatrixGlibChannel *self, const gchar *reason);

static void
lc_matrix_glib_channel_connect_async(
    LcChannel          *channel,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(channel);
    ConnectData *cd;
    GTask *task;

    task = g_task_new(self, cancellable, cb, data);
    g_task_set_source_tag(task, lc_matrix_glib_channel_connect_async);

    /* Sync stopped for good: the client is dead, not live. */
    if (self->client != NULL && self->state == LC_CHANNEL_STATE_ERROR)
        teardown(self, "the connection was lost");

    /* A second connect would replace the live client under the first. */
    if (self->connecting || self->client != NULL) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_CONNECTION,
                                "Matrix channel is already %s",
                                self->connecting ? "connecting"
                                                 : "connected");
        g_object_unref(task);
        return;
    }

    /* This is the retry, if one was waiting. */
    if (self->retry_id != 0) {
        lc_source_remove(self->retry_id);
        self->retry_id = 0;
    }
    self->connecting = TRUE;
    self->state = LC_CHANNEL_STATE_CONNECTING;

    cd = g_new0(ConnectData, 1);
    cd->gen = self->connect_gen;
    g_task_set_task_data(task, cd, connect_data_free);

    /* The token file is read on a worker, never here. */
    if (self->access_token_file != NULL) {
        GTask *read;

        read = g_task_new(NULL, cancellable, on_token_read, task);
        g_task_set_task_data(read, g_strdup(self->access_token_file),
                             g_free);
        g_task_run_in_thread(read, token_read_worker);
        g_object_unref(read);
        return;
    }

    if (self->access_token == NULL) {
        connect_fail(task, g_error_new(LC_ERROR, LC_ERROR_CHANNEL_AUTH,
                                       "channels.matrix has neither "
                                       "access_token nor access_token_file"));
        g_object_unref(task);
        return;
    }

    cd->token = g_strdup(self->access_token);
    connect_step_state(task);
}

static gboolean
lc_matrix_glib_channel_connect_finish(
    LcChannel    *channel,
    GAsyncResult *res,
    GError      **err
){
    g_return_val_if_fail(g_task_is_valid(res, channel), FALSE);
    return g_task_propagate_boolean(G_TASK(res), err);
}

/*
 * teardown:
 *
 * Stops sync and encryption, drops every queued event and fails every
 * unfinished send.  The store and the keys stay where they are.
 */
static void
teardown(
    LcMatrixGlibChannel *self,
    const gchar         *reason
){
    self->connect_gen++;
    self->connecting = FALSE;
    if (self->retry_id != 0) {
        lc_source_remove(self->retry_id);
        self->retry_id = 0;
    }

    inbound_drop_all(self);
    fail_sends(self, reason);
    g_hash_table_remove_all(self->watches);
    /* Notes for a batch, and joins in flight, end with the connection;
     * decisions, links and tried upgrades are kept (#478). */
    g_hash_table_remove_all(self->pending_rooms);
    g_hash_table_remove_all(self->knock_rooms);
    g_hash_table_remove_all(self->pending_knocks);
    g_hash_table_remove_all(self->joining);

    if (self->provider != NULL && self->synced_id != 0)
        g_signal_handler_disconnect(self->provider, self->synced_id);
    self->synced_id = 0;
    g_clear_object(&self->provider);

    if (self->client != NULL) {
        g_signal_handler_disconnect(self->client, self->room_added_id);
        g_signal_handler_disconnect(self->client, self->room_removed_id);
        g_signal_handler_disconnect(self->client, self->sync_state_id);
        g_signal_handler_disconnect(self->client, self->session_invalid_id);
        self->session_invalid_id = 0;
        g_signal_handler_disconnect(matrix_client_get_send_queue(self->client),
                                    self->send_failed_id);
        self->send_failed_id = 0;
        self->room_added_id = self->room_removed_id = 0;
        self->sync_state_id = 0;
        matrix_client_stop_sync(self->client);
    }

    if (self->device_name_cancellable != NULL)
        g_cancellable_cancel(self->device_name_cancellable);
    g_clear_object(&self->device_name_cancellable);

    /* Calls end with it too, while there is a client to leave with. */
    lc_call_carrier_leave(LC_CALL_CARRIER(self), NULL, reason);

    /* Open verifications end with the machine: reported cancelled. */
    verify_detach(self, reason);

    if (self->machine != NULL)
        matrix_crypto_machine_stop(self->machine);
    g_clear_object(&self->machine);
    g_clear_object(&self->client);
    /* After the client: the stores it used close on the state's
     * worker, not here. */
    g_clear_object(&self->crypto_state);
}

static void
on_store_flushed(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GTask) task = user_data;
    GError *error = NULL;

    if (!matrix_store_flush_finish(MATRIX_STORE(source), result, &error))
        g_task_return_error(task, error);
    else
        g_task_return_boolean(task, TRUE);
}

static void
lc_matrix_glib_channel_disconnect_async(
    LcChannel          *channel,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(channel);
    g_autoptr(MatrixStore) store = NULL;
    GTask *task;
    gboolean was_up;

    task = g_task_new(self, cancellable, cb, data);
    g_task_set_source_tag(task, lc_matrix_glib_channel_disconnect_async);

    /*
     * The store outlives the teardown by this reference: stopping
     * encryption saves the machine's last state (ratchets, trust) into
     * it.  matrix-glib writes through a detached thread of its own, so
     * the task completes only once those writes are on disk -- a
     * process that exits when its disconnect completes keeps them
     * (VENTURE #595).  The teardown itself is immediate, as before.
     */
    if (self->crypto_state != NULL)
        store = g_object_ref(
            lc_matrix_crypto_state_get_store(self->crypto_state));

    was_up = self->state != LC_CHANNEL_STATE_DISCONNECTED;
    teardown(self, "channel disconnected");
    self->retry_delay_ms = 0;
    self->state = LC_CHANNEL_STATE_DISCONNECTED;
    if (was_up)
        g_signal_emit_by_name(LC_CHANNEL(self), "connection-changed", FALSE);

    if (store == NULL) {
        g_task_return_boolean(task, TRUE);
        g_object_unref(task);
        return;
    }
    /* The wait is on the store's thread; the store's last reference
     * goes with the task data, and its close runs on that thread too. */
    g_task_set_task_data(task, g_object_ref(store), g_object_unref);
    matrix_store_flush_async(store, NULL, on_store_flushed, task);
}

static gboolean
lc_matrix_glib_channel_disconnect_finish(
    LcChannel    *channel,
    GAsyncResult *res,
    GError      **err
){
    g_return_val_if_fail(g_task_is_valid(res, channel), FALSE);
    return g_task_propagate_boolean(G_TASK(res), err);
}

/* ========================================================================= */
/* LcChannel                                                                 */
/* ========================================================================= */

static const gchar *
lc_matrix_glib_channel_get_id(LcChannel *channel)
{
    (void)channel;
    return "matrix";
}

static const gchar *
lc_matrix_glib_channel_get_display_name(LcChannel *channel)
{
    (void)channel;
    return "Matrix";
}

static gboolean
lc_matrix_glib_channel_is_connected(LcChannel *channel)
{
    return LC_MATRIX_GLIB_CHANNEL(channel)->state ==
           LC_CHANNEL_STATE_CONNECTED;
}

static void
lc_matrix_glib_channel_iface_init(LcChannelInterface *iface)
{
    iface->get_id              = lc_matrix_glib_channel_get_id;
    iface->get_display_name    = lc_matrix_glib_channel_get_display_name;
    iface->is_connected        = lc_matrix_glib_channel_is_connected;
    iface->connect_async       = lc_matrix_glib_channel_connect_async;
    iface->connect_finish      = lc_matrix_glib_channel_connect_finish;
    iface->disconnect_async    = lc_matrix_glib_channel_disconnect_async;
    iface->disconnect_finish   = lc_matrix_glib_channel_disconnect_finish;
    iface->send_message_async  = lc_matrix_glib_channel_send_message_async;
    iface->send_message_finish = lc_matrix_glib_channel_send_message_finish;
    iface->set_typing          = lc_matrix_glib_channel_set_typing_impl;
    iface->send_reaction       = lc_matrix_glib_channel_send_reaction;
    iface->get_capabilities    = lc_matrix_glib_channel_get_capabilities;
}

/* ========================================================================= */
/* Device verification (VENTURE #595)                                        */
/*                                                                           */
/* matrix-glib does the protocol: requests, SAS, the MACs, cross-signing and */
/* secret storage, and keeps every verdict in the agent's store.  What is    */
/* here is the operator's side of it, as LcDeviceVerifier: each flow gets an */
/* id of ours (the protocol's transaction id is the other side's choice),    */
/* its states are reported as snapshots that carry only what SAS shows, and  */
/* the operator's answers are applied.  Nothing here reads or writes a file  */
/* on this thread: the recovery key is written on a worker.                  */
/* ========================================================================= */

/* The most flows open at once; more incoming requests are cancelled, so
 * anybody who can send the agent a to-device message cannot pile them up. */
#define VERIFY_MAX_FLOWS   (16)

/* ... and at most this many incoming ones from any one user, so one
 * sender cannot take every slot. */
#define VERIFY_MAX_FLOWS_PER_SENDER (2)

/* The recovery key's file, in the agent's crypto state directory. */
#define RECOVERY_KEY_FILE  "recovery-key"

typedef struct {
    LcMatrixGlibChannel       *self;        /* owns the flow (self->flows) */
    gchar                     *id;
    MatrixVerificationRequest *request;
    gulong                     state_id;
    guint64                    serial;
    gboolean                   sas_started;
    gboolean                   final;       /* done or cancelled reported */
    gint                       reported;    /* LcVerificationState, -1 none */
    gboolean                   reported_refused;
    gchar                     *expect_device; /* in-room flow for one device */
} VerifyFlow;

static void
verify_flow_free(gpointer data)
{
    VerifyFlow *flow = data;

    if (flow->state_id != 0)
        g_signal_handler_disconnect(flow->request, flow->state_id);
    g_object_unref(flow->request);
    g_free(flow->id);
    g_free(flow->expect_device);
    g_free(flow);
}

/* matrix-glib's states, as an operator sees them. */
static LcVerificationState
verify_map_state(MatrixVerificationState state)
{
    switch (state) {
    case MATRIX_VERIFICATION_STATE_REQUESTED:
        return LC_VERIFICATION_STATE_REQUESTED;
    case MATRIX_VERIFICATION_STATE_READY:
        return LC_VERIFICATION_STATE_READY;
    case MATRIX_VERIFICATION_STATE_KEYS_EXCHANGED:
        return LC_VERIFICATION_STATE_SAS;
    case MATRIX_VERIFICATION_STATE_CONFIRMED:
        return LC_VERIFICATION_STATE_CONFIRMED;
    case MATRIX_VERIFICATION_STATE_DONE:
        return LC_VERIFICATION_STATE_DONE;
    case MATRIX_VERIFICATION_STATE_CANCELLED:
        return LC_VERIFICATION_STATE_CANCELLED;
    case MATRIX_VERIFICATION_STATE_STARTED:
    case MATRIX_VERIFICATION_STATE_RECIPROCATED:
    default:
        return LC_VERIFICATION_STATE_STARTED;
    }
}

/* Whether matrix-glib refused a plaintext message of the peer's
 * (v0.22.3's typed getter: the exact pin makes a mismatch a compile
 * error, never a runtime property lookup). */
static gboolean
verify_flow_refused(VerifyFlow *flow)
{
    return matrix_verification_request_get_plaintext_refused(flow->request);
}

/*
 * The operator's one line, raw: lc_verification_set_hint() and
 * lc_verification_set_cancelled() escape what they store, at the
 * boundary.  This escaped the peer's id as well, so a backslash in it
 * reached the operator escaped two or three times (VENTURE #605 I-3).
 */
static gchar *
verify_refused_hint_text(const gchar *peer)
{
    return g_strdup_printf("%s is verifying in plaintext; verify from an "
                           "encrypted DM, or set "
                           "encryption_verify_allow_plaintext: true",
                           peer != NULL ? peer : "the other side");
}

static gchar *
verify_refused_hint(MatrixVerificationRequest *req)
{
    return verify_refused_hint_text(
        matrix_verification_request_get_other_user_id(req));
}

void
lc_matrix_glib_channel_test_refused_snapshot(
    const gchar     *peer,
    LcVerification  *v
){
    g_autofree gchar *hint = verify_refused_hint_text(peer);
    g_autofree gchar *why = g_strdup_printf("%s (ended as %s)", hint,
                                            "m.timeout");

    /* What verify_snapshot() does with it, for a refused flow that ended. */
    lc_verification_set_hint(v, hint);
    lc_verification_set_cancelled(v, "lc.plaintext_refused", why);
}

/*
 * verify_snapshot:
 *
 * What one flow looks like now.  The emoji, their names and the
 * decimals once the keys are exchanged; the cancellation's code and
 * words (sanitised by matrix-glib) once it ended.  No key, no
 * commitment, no MAC: only what both people compare.
 */
static LcVerification *
verify_snapshot(
    VerifyFlow          *flow,
    LcVerificationState  state
){
    MatrixVerificationRequest *req = flow->request;
    LcVerification *v;
    const gchar *other;

    other = matrix_verification_request_get_other_user_id(req);
    v = lc_verification_new(flow->id, "matrix", state,
                            other != NULL ? other : "",
                            matrix_verification_request_get_other_device_id(
                                req),
                            matrix_verification_request_get_room_id(req),
                            matrix_verification_request_is_we_started(req));

    if (state == LC_VERIFICATION_STATE_SAS ||
        state == LC_VERIFICATION_STATE_CONFIRMED) {
        g_auto(GStrv) symbols = NULL;
        g_auto(GStrv) names = NULL;
        guint16 decimals[LC_VERIFICATION_SAS_DECIMAL_COUNT];
        gboolean have_decimals;

        symbols = matrix_verification_request_get_sas_emoji(req);
        names = matrix_verification_request_get_sas_emoji_descriptions(req);
        have_decimals = matrix_verification_request_get_sas_decimals(
            req, &decimals[0], &decimals[1], &decimals[2]);
        if (symbols != NULL && names != NULL &&
            g_strv_length(symbols) == LC_VERIFICATION_SAS_EMOJI_COUNT &&
            g_strv_length(names) == LC_VERIFICATION_SAS_EMOJI_COUNT)
            lc_verification_set_sas(v, (const gchar *const *)symbols,
                                    (const gchar *const *)names,
                                    have_decimals ? decimals : NULL);
    }

    /*
     * The strict default dropped a plaintext message of the peer's
     * (matrix-glib v0.22.3, MatrixVerificationRequest:plaintext-refused):
     * the operator is told why the flow will not get anywhere, and a flow
     * that ends so says that, not a generic cancel or timeout.
     */
    if (verify_flow_refused(flow)) {
        g_autofree gchar *hint = verify_refused_hint(req);

        lc_verification_set_hint(v, hint);
        if (state == LC_VERIFICATION_STATE_CANCELLED) {
            g_autofree gchar *why = g_strdup_printf(
                "%s (ended as %s)", hint,
                matrix_verification_request_get_cancel_code(req) != NULL ?
                    matrix_verification_request_get_cancel_code(req) :
                    "cancelled");

            lc_verification_set_cancelled(v, "lc.plaintext_refused", why);
            return v;
        }
    }

    if (state == LC_VERIFICATION_STATE_CANCELLED)
        lc_verification_set_cancelled(
            v, matrix_verification_request_get_cancel_code(req),
            matrix_verification_request_get_cancel_reason(req));
    return v;
}

/* How many refused flows a late decision can still be told about. */
#define VERIFY_REFUSED_KEPT (32)

/* Keeps why @id ended, for a decision that comes after it. */
static void
verify_remember_refused(
    LcMatrixGlibChannel *self,
    const gchar         *id,
    const gchar         *hint
){
    gchar *key = g_strdup(id);

    g_hash_table_replace(self->refused_ended, key, g_strdup(hint));
    g_queue_push_tail(&self->refused_order, g_strdup(id));
    while (g_queue_get_length(&self->refused_order) > VERIFY_REFUSED_KEPT) {
        g_autofree gchar *old = g_queue_pop_head(&self->refused_order);

        g_hash_table_remove(self->refused_ended, old);
    }
}

/* Drops the flows that have ended; their final snapshot went out. */
static gboolean
verify_purge(gpointer user_data)
{
    LcMatrixGlibChannel *self = user_data;
    GHashTableIter iter;
    gpointer value;

    self->flow_purge_id = 0;
    g_hash_table_iter_init(&iter, self->flows);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        VerifyFlow *flow = value;

        if (flow->final)
            g_hash_table_iter_remove(&iter);
    }
    return G_SOURCE_REMOVE;
}

/*
 * verify_report:
 *
 * Emits ::verification-changed when the flow's state is not the one last
 * reported.  A flow that ended is marked final at once (no decision
 * reaches it any more) and dropped from an idle: it may be reported from
 * inside its own request's notify, which must not lose its last
 * reference there.
 */
static void
verify_report(VerifyFlow *flow)
{
    LcMatrixGlibChannel *self = flow->self;
    g_autoptr(LcVerification) v = NULL;
    LcVerificationState state;
    gboolean refused;

    if (flow->final)
        return;
    state = verify_map_state(
        matrix_verification_request_get_state(flow->request));
    refused = verify_flow_refused(flow);
    if ((gint)state == flow->reported && refused == flow->reported_refused)
        return;

    flow->reported = (gint)state;
    flow->reported_refused = refused;
    v = verify_snapshot(flow, state);
    if (lc_verification_is_final(v)) {
        flow->final = TRUE;
        if (refused)
            verify_remember_refused(self, flow->id,
                                    lc_verification_get_hint(v));
        if (self->flow_purge_id == 0)
            self->flow_purge_id = lc_idle_add(verify_purge, self);
        g_info("matrix-glib: verification %s with %s %s %s",
               flow->id, lc_verification_get_other_user_id(v),
               lc_verification_get_other_device_id(v) != NULL ?
                   lc_verification_get_other_device_id(v) : "(any device)",
               state == LC_VERIFICATION_STATE_DONE ? "done" : "cancelled");
    }
    g_signal_emit_by_name(self, "verification-changed", v);
}

/* What starts SAS once a flow is ready: the flow by id, weakly. */
typedef struct {
    GWeakRef  channel;
    gchar    *id;
} VerifyStart;

static void
verify_start_free(VerifyStart *vs)
{
    g_weak_ref_clear(&vs->channel);
    g_free(vs->id);
    g_free(vs);
}

/*
 * The short authentication string, started by whichever side is ready
 * first (both starting is resolved by the protocol: the smaller user id
 * wins).  Run from an idle, never from the request's own notify: a
 * `start` queued from inside matrix-glib's state change could leave
 * ahead of the `ready` that change is still sending.
 */
static gboolean
verify_start_sas_idle(gpointer user_data)
{
    VerifyStart *vs = user_data;
    g_autoptr(LcMatrixGlibChannel) self = NULL;
    g_autoptr(GError) error = NULL;
    VerifyFlow *flow;

    self = g_weak_ref_get(&vs->channel);
    flow = (self != NULL) ? g_hash_table_lookup(self->flows, vs->id) : NULL;
    if (flow != NULL && !flow->final &&
        matrix_verification_request_get_state(flow->request) ==
            MATRIX_VERIFICATION_STATE_READY &&
        !matrix_verification_request_start_sas(flow->request, &error)) {
        g_autofree gchar *why = lc_verification_escape(error->message);

        g_message("matrix-glib: verification %s could not start SAS: %s; "
                  "cancelling it", flow->id, why);
        matrix_verification_request_cancel(flow->request);
    }
    verify_start_free(vs);
    return G_SOURCE_REMOVE;
}

static void
on_flow_state(
    GObject    *object,
    GParamSpec *pspec,
    gpointer    user_data
){
    VerifyFlow *flow = user_data;

    (void)object;
    (void)pspec;

    if (flow->final)
        return;

    /*
     * An in-room request asked for one device: any device of the user can
     * answer it, so another one that does is turned away before SAS.
     */
    if (flow->expect_device != NULL &&
        matrix_verification_request_get_other_device_id(flow->request) !=
            NULL &&
        g_strcmp0(matrix_verification_request_get_other_device_id(
                      flow->request), flow->expect_device) != 0 &&
        matrix_verification_request_get_state(flow->request) !=
            MATRIX_VERIFICATION_STATE_CANCELLED) {
        g_message("matrix-glib: verification %s was answered by another "
                  "device than the one asked for; cancelling it", flow->id);
        matrix_verification_request_cancel(flow->request);
        return;
    }

    if (matrix_verification_request_get_state(flow->request) ==
            MATRIX_VERIFICATION_STATE_READY && !flow->sas_started) {
        VerifyStart *vs = g_new0(VerifyStart, 1);

        flow->sas_started = TRUE;
        g_weak_ref_init(&vs->channel, flow->self);
        vs->id = g_strdup(flow->id);
        lc_idle_add(verify_start_sas_idle, vs);
    }
    verify_report(flow);
}

/* The flows not ended yet. */
static guint
verify_open_count(LcMatrixGlibChannel *self)
{
    GHashTableIter iter;
    gpointer value;
    guint n = 0;

    g_hash_table_iter_init(&iter, self->flows);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        if (!((VerifyFlow *)value)->final)
            n++;
    return n;
}

/* The incoming flows not ended yet from @user_id. */
static guint
verify_open_from(
    LcMatrixGlibChannel *self,
    const gchar         *user_id
){
    GHashTableIter iter;
    gpointer value;
    guint n = 0;

    g_hash_table_iter_init(&iter, self->flows);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        VerifyFlow *flow = value;

        if (!flow->final &&
            !matrix_verification_request_is_we_started(flow->request) &&
            g_strcmp0(matrix_verification_request_get_other_user_id(
                          flow->request), user_id) == 0)
            n++;
    }
    return n;
}

/* Takes @request in as a flow of ours and reports it. */
static VerifyFlow *
verify_flow_add(
    LcMatrixGlibChannel       *self,
    MatrixVerificationRequest *request
){
    VerifyFlow *flow;

    flow = g_new0(VerifyFlow, 1);
    flow->self = self;
    flow->id = g_uuid_string_random();
    flow->request = g_object_ref(request);
    flow->serial = ++self->flow_serial;
    flow->reported = -1;
    /*
     * Every property change, not only the state's: a refused plaintext
     * message (plaintext-refused) moves no state, but the operator must
     * see it.  verify_report() reads both through their typed getters and
     * reports only when either changed, so no property is looked up by
     * name here.
     */
    flow->state_id = g_signal_connect(request, "notify",
                                      G_CALLBACK(on_flow_state), flow);
    g_hash_table_insert(self->flows, flow->id, flow);

    /* A flow can come in already READY (both sides asked at once). */
    on_flow_state(G_OBJECT(request), NULL, flow);
    if (!flow->final && flow->reported < 0)
        verify_report(flow);
    return flow;
}

/*
 * MatrixCryptoMachine::verification-request: somebody asks to verify the
 * agent's device (to-device, or in a room).  Nothing is accepted here:
 * the operator answers with LC_VERIFICATION_DECISION_ACCEPT.
 */
static void
on_verification_request(
    MatrixCryptoMachine       *machine,
    MatrixVerificationRequest *request,
    gpointer                   user_data
){
    LcMatrixGlibChannel *self = user_data;
    g_autofree gchar *who = lc_verification_escape(
        matrix_verification_request_get_other_user_id(request));

    (void)machine;

    if (verify_open_count(self) >= VERIFY_MAX_FLOWS) {
        g_message("matrix-glib: %u verifications are open; cancelling a "
                  "new one from %s", VERIFY_MAX_FLOWS, who);
        matrix_verification_request_cancel(request);
        return;
    }
    /* No one sender takes every slot (VENTURE #595 review). */
    if (verify_open_from(self, matrix_verification_request_get_other_user_id(
                                   request)) >= VERIFY_MAX_FLOWS_PER_SENDER) {
        g_message("matrix-glib: %s already has %u verifications open; "
                  "cancelling another", who, VERIFY_MAX_FLOWS_PER_SENDER);
        matrix_verification_request_cancel(request);
        return;
    }
    verify_flow_add(self, request);
}

/* At connect: incoming requests start flows. */
static void
verify_attach(LcMatrixGlibChannel *self)
{
    if (self->machine == NULL)
        return;
    self->verify_request_id = g_signal_connect(
        self->machine, "verification-request",
        G_CALLBACK(on_verification_request), self);
}

/*
 * At disconnect: every open flow is reported cancelled (matrix-glib's
 * flows end with its machine) and forgotten.
 */
static void
verify_detach(
    LcMatrixGlibChannel *self,
    const gchar         *reason
){
    GHashTableIter iter;
    gpointer value;

    if (self->machine != NULL && self->verify_request_id != 0)
        g_signal_handler_disconnect(self->machine, self->verify_request_id);
    self->verify_request_id = 0;
    lc_source_remove(self->flow_purge_id);
    self->flow_purge_id = 0;

    g_hash_table_iter_init(&iter, self->flows);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        VerifyFlow *flow = value;

        if (!flow->final) {
            g_autoptr(LcVerification) v = NULL;

            g_signal_handler_disconnect(flow->request, flow->state_id);
            flow->state_id = 0;
            flow->final = TRUE;
            v = verify_snapshot(flow, LC_VERIFICATION_STATE_CANCELLED);
            lc_verification_set_cancelled(v, "lc.disconnected", reason);
            g_signal_emit_by_name(self, "verification-changed", v);
        }
    }
    g_hash_table_remove_all(self->flows);
}

static GPtrArray *
verify_list(LcDeviceVerifier *verifier)
{
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(verifier);
    g_autoptr(GPtrArray) flows = g_ptr_array_new();
    GPtrArray *out;
    GHashTableIter iter;
    gpointer value;
    guint i;
    guint j;

    g_hash_table_iter_init(&iter, self->flows);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        if (!((VerifyFlow *)value)->final)
            g_ptr_array_add(flows, value);

    /* Oldest first: insertion sort on the opening serial (a few flows). */
    for (i = 1; i < flows->len; i++) {
        for (j = i; j > 0 &&
                    ((VerifyFlow *)flows->pdata[j - 1])->serial >
                    ((VerifyFlow *)flows->pdata[j])->serial; j--) {
            gpointer tmp = flows->pdata[j];

            flows->pdata[j] = flows->pdata[j - 1];
            flows->pdata[j - 1] = tmp;
        }
    }

    out = g_ptr_array_new_with_free_func(g_object_unref);
    for (i = 0; i < flows->len; i++) {
        VerifyFlow *flow = flows->pdata[i];

        g_ptr_array_add(out, verify_snapshot(
            flow, verify_map_state(
                      matrix_verification_request_get_state(flow->request))));
    }
    return out;
}

static gboolean
verify_decide(
    LcDeviceVerifier       *verifier,
    const gchar            *id,
    LcVerificationDecision  decision,
    GError                **error
){
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(verifier);
    MatrixVerificationState state;
    GError *local = NULL;
    VerifyFlow *flow;

    flow = g_hash_table_lookup(self->flows, id);
    if (flow == NULL || flow->final) {
        const gchar *hint = g_hash_table_lookup(self->refused_ended, id);

        /* One that ended because the peer verified in plaintext says so. */
        if (hint != NULL)
            g_set_error(error, LC_VERIFICATION_ERROR,
                        LC_VERIFICATION_ERROR_PLAINTEXT_REFUSED,
                        "verification '%s' ended: %s", id, hint);
        else
            g_set_error(error, LC_VERIFICATION_ERROR,
                        LC_VERIFICATION_ERROR_NOT_FOUND,
                        "no open verification '%s'", id);
        return FALSE;
    }
    state = matrix_verification_request_get_state(flow->request);

    switch (decision) {
    case LC_VERIFICATION_DECISION_ACCEPT:
        if (state != MATRIX_VERIFICATION_STATE_REQUESTED ||
            matrix_verification_request_is_we_started(flow->request))
            break;
        if (!matrix_verification_request_accept(flow->request, &local))
            goto failed;
        return TRUE;

    case LC_VERIFICATION_DECISION_MATCH:
        if (state != MATRIX_VERIFICATION_STATE_KEYS_EXCHANGED)
            break;
        g_info("matrix-glib: verification %s: the operator confirmed the "
               "emoji", flow->id);
        if (!matrix_verification_request_confirm_sas(flow->request, &local))
            goto failed;
        return TRUE;

    case LC_VERIFICATION_DECISION_MISMATCH:
        if (state != MATRIX_VERIFICATION_STATE_KEYS_EXCHANGED)
            break;
        g_info("matrix-glib: verification %s: the operator said the emoji "
               "do not match", flow->id);
        matrix_verification_request_mismatch_sas(flow->request);
        return TRUE;

    case LC_VERIFICATION_DECISION_CANCEL:
        matrix_verification_request_cancel(flow->request);
        return TRUE;

    default:
        g_set_error(error, LC_VERIFICATION_ERROR,
                    LC_VERIFICATION_ERROR_INVALID,
                    "unknown decision %d", (gint)decision);
        return FALSE;
    }

    g_set_error(error, LC_VERIFICATION_ERROR,
                LC_VERIFICATION_ERROR_WRONG_STATE,
                "verification '%s' is %s; it does not take that decision",
                id, lc_verification_state_to_string(verify_map_state(state)));
    return FALSE;

failed:
    {
        g_autofree gchar *why = lc_verification_escape(local->message);

        g_set_error(error, LC_VERIFICATION_ERROR,
                    LC_VERIFICATION_ERROR_FAILED, "verification '%s': %s",
                    id, why);
    }
    g_clear_error(&local);
    return FALSE;
}

/* A Matrix user id: "@local:server", one line, short. */
static gboolean
verify_user_id_ok(const gchar *user_id)
{
    return user_id != NULL && user_id[0] == '@' &&
           strchr(user_id, ':') != NULL && strlen(user_id) <= 255 &&
           strpbrk(user_id, " \t\r\n") == NULL &&
           g_utf8_validate(user_id, -1, NULL);
}

/* A device id: non-empty, one line, short. */
static gboolean
verify_device_id_ok(const gchar *device_id)
{
    return device_id != NULL && device_id[0] != '\0' &&
           strlen(device_id) <= 255 &&
           strpbrk(device_id, " \t\r\n") == NULL &&
           g_utf8_validate(device_id, -1, NULL);
}

/*
 * The encrypted room both we and @user_id have joined with the fewest
 * members -- a direct chat if there is one -- where an in-room request
 * goes.  In memory: the client's rooms and their member lists.
 */
static MatrixRoom *
verify_shared_room(
    LcMatrixGlibChannel *self,
    const gchar         *user_id
){
    GListModel *rooms = matrix_client_get_rooms(self->client);
    MatrixRoom *best = NULL;
    guint best_members = G_MAXUINT;
    guint i;

    for (i = 0; i < g_list_model_get_n_items(rooms); i++) {
        g_autoptr(MatrixRoom) room = g_list_model_get_item(rooms, i);
        MatrixRoomMember *member;
        guint members;

        if (!matrix_room_is_encrypted(room) ||
            matrix_room_get_membership(room) != MATRIX_MEMBERSHIP_JOIN)
            continue;
        member = matrix_room_get_member(room, user_id);
        if (member == NULL ||
            matrix_room_member_get_membership(member) !=
                MATRIX_MEMBERSHIP_JOIN)
            continue;
        members = matrix_room_get_joined_member_count(room);
        if (best == NULL || members < best_members) {
            g_clear_object(&best);
            best = g_object_ref(room);
            best_members = members;
        }
    }
    return best;
}

typedef struct {
    gchar               *user_id;
    gchar               *device_id;
    MatrixCryptoMachine *machine;    /* the one asked; stale if replaced */
    MatrixClient        *client;     /* waiting for a new DM to appear */
    gchar               *dm_id;      /* the DM made for this request */
    gulong               room_added_id;
    guint                dm_timeout_id;  /* lc_source token */
    MatrixRoom          *dm_room;    /* the DM, waiting to be encrypted */
    gulong               encrypted_id;
} VerifyStartData;

static void
verify_start_data_free(gpointer data)
{
    VerifyStartData *sd = data;

    if (sd->client != NULL && sd->room_added_id != 0)
        g_signal_handler_disconnect(sd->client, sd->room_added_id);
    if (sd->dm_room != NULL && sd->encrypted_id != 0)
        g_signal_handler_disconnect(sd->dm_room, sd->encrypted_id);
    g_clear_object(&sd->dm_room);
    lc_source_remove(sd->dm_timeout_id);
    g_free(sd->user_id);
    g_free(sd->device_id);
    g_free(sd->dm_id);
    g_clear_object(&sd->client);
    g_clear_object(&sd->machine);
    g_free(sd);
}

/* How long a DM made for a verification may take to reach the client,
 * encrypted. */
#define VERIFY_DM_WAIT_MS (30000)
static guint verify_dm_wait_ms = VERIFY_DM_WAIT_MS;

void
lc_matrix_glib_channel_test_set_verify_dm_wait(guint ms)
{
    verify_dm_wait_ms = ms > 0 ? ms : VERIFY_DM_WAIT_MS;
}

/* Asks @sd's user to verify in @room (in-room: Megolm, works under the
 * strict default), as a flow of ours; returns the task. */
static void
verify_request_in_room(
    GTask      *task,
    MatrixRoom *room
){
    LcMatrixGlibChannel *self = g_task_get_source_object(task);
    VerifyStartData *sd = g_task_get_task_data(task);
    g_autoptr(MatrixVerificationRequest) request = NULL;
    g_autoptr(GError) error = NULL;
    VerifyFlow *flow;

    if (self->machine == NULL || self->machine != sd->machine) {
        g_task_return_new_error(task, LC_VERIFICATION_ERROR,
                                LC_VERIFICATION_ERROR_NOT_CONNECTED,
                                "the Matrix channel disconnected");
        return;
    }
    /*
     * In an encrypted room only (VENTURE #605 I-1): the request is a room
     * message, and in a room whose m.room.encryption the client has not
     * applied -- not yet, or because a homeserver dropped it -- it would
     * go out in the clear.  The shared-room search takes encrypted rooms
     * only; a DM made for this waits for its encryption first
     * (verify_in_dm()).  This is the check both rely on.
     */
    if (!matrix_room_is_encrypted(room)) {
        g_autofree gchar *room_esc = lc_verification_escape(
            matrix_room_get_room_id(room));

        g_task_return_new_error(task, LC_VERIFICATION_ERROR,
                                LC_VERIFICATION_ERROR_FAILED,
                                "%s is not encrypted; nothing was sent",
                                room_esc);
        return;
    }
    request = matrix_crypto_machine_request_user_verification(
        self->machine, room, sd->user_id, &error);
    if (request == NULL) {
        /* The homeserver's or matrix-glib's words reach a terminal and a
         * card: escaped, like every other text of theirs (I-2). */
        g_autofree gchar *why = lc_verification_escape(
            error != NULL ? error->message : "unknown");

        g_task_return_new_error(task, LC_VERIFICATION_ERROR,
                                LC_VERIFICATION_ERROR_FAILED,
                                "could not ask %s to verify: %s", sd->user_id,
                                why);
        return;
    }
    flow = verify_flow_add(self, request);
    flow->expect_device = g_strdup(sd->device_id);
    g_task_return_pointer(task,
                          verify_snapshot(flow, verify_map_state(
                              matrix_verification_request_get_state(
                                  request))),
                          g_object_unref);
}

static void
verify_dm_waited(GTask *task)
{
    VerifyStartData *sd = g_task_get_task_data(task);

    if (sd->room_added_id != 0)
        g_signal_handler_disconnect(sd->client, sd->room_added_id);
    sd->room_added_id = 0;
    if (sd->encrypted_id != 0)
        g_signal_handler_disconnect(sd->dm_room, sd->encrypted_id);
    sd->encrypted_id = 0;
    g_clear_object(&sd->dm_room);
    lc_source_remove(sd->dm_timeout_id);
    sd->dm_timeout_id = 0;
}

static gboolean on_verify_dm_timeout(gpointer user_data);

static void
on_verify_dm_encrypted(
    GObject    *object,
    GParamSpec *pspec,
    gpointer    user_data
){
    GTask *task = user_data;

    (void)pspec;
    if (!matrix_room_is_encrypted(MATRIX_ROOM(object)))
        return;
    verify_dm_waited(task);
    verify_request_in_room(task, MATRIX_ROOM(object));
    g_object_unref(task);
}

/*
 * The DM made for this request is known to the client: ask in it once it
 * is encrypted (I-1).  A new room's m.room.encryption may be applied a
 * sync after the room itself arrives, or never if a homeserver dropped
 * it; the request waits for it, within the same VERIFY_DM_WAIT_MS, and
 * fails rather than going out in the clear.  Takes @task's reference.
 */
static void
verify_in_dm(
    GTask      *task,
    MatrixRoom *room
){
    VerifyStartData *sd = g_task_get_task_data(task);

    if (matrix_room_is_encrypted(room)) {
        verify_dm_waited(task);
        verify_request_in_room(task, room);
        g_object_unref(task);
        return;
    }
    if (sd->room_added_id != 0)
        g_signal_handler_disconnect(sd->client, sd->room_added_id);
    sd->room_added_id = 0;
    sd->dm_room = g_object_ref(room);
    sd->encrypted_id = g_signal_connect(room, "notify::encrypted",
                                        G_CALLBACK(on_verify_dm_encrypted),
                                        task);
    if (sd->dm_timeout_id == 0)
        sd->dm_timeout_id = lc_timeout_add(verify_dm_wait_ms,
                                           on_verify_dm_timeout, task);
}

static void
on_verify_dm_room(
    MatrixClient *client,
    MatrixRoom   *room,
    gpointer      user_data
){
    GTask *task = user_data;
    VerifyStartData *sd = g_task_get_task_data(task);

    (void)client;
    if (g_strcmp0(matrix_room_get_room_id(room), sd->dm_id) != 0)
        return;
    verify_in_dm(task, room);
}

static gboolean
on_verify_dm_timeout(gpointer user_data)
{
    GTask *task = user_data;
    VerifyStartData *sd = g_task_get_task_data(task);

    sd->dm_timeout_id = 0;
    verify_dm_waited(task);
    g_task_return_new_error(task, LC_VERIFICATION_ERROR,
                            LC_VERIFICATION_ERROR_FAILED,
                            "the direct chat made with %s never reached "
                            "the client encrypted; nothing was sent",
                            sd->user_id);
    g_object_unref(task);
    return G_SOURCE_REMOVE;
}

/* The DM is made: ask in it once the client knows it. */
static void
on_verify_dm_created(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GTask *task = user_data;
    VerifyStartData *sd = g_task_get_task_data(task);
    g_autoptr(GError) error = NULL;
    MatrixRoom *room;

    sd->dm_id = matrix_client_create_dm_finish(MATRIX_CLIENT(source), result,
                                               &error);
    if (sd->dm_id == NULL) {
        g_autofree gchar *why = lc_verification_escape(error->message);

        g_task_return_new_error(task, LC_VERIFICATION_ERROR,
                                LC_VERIFICATION_ERROR_FAILED,
                                "could not make an encrypted direct chat "
                                "with %s: %s", sd->user_id, why);
        g_object_unref(task);
        return;
    }
    sd->client = g_object_ref(MATRIX_CLIENT(source));
    room = matrix_client_get_room(MATRIX_CLIENT(source), sd->dm_id);
    if (room != NULL) {
        verify_in_dm(task, room);
        return;
    }
    sd->room_added_id = g_signal_connect(sd->client, "room-added",
                                         G_CALLBACK(on_verify_dm_room), task);
    sd->dm_timeout_id = lc_timeout_add(verify_dm_wait_ms,
                                       on_verify_dm_timeout, task);
}

static void
on_verify_keys(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GTask) task = user_data;
    LcMatrixGlibChannel *self = g_task_get_source_object(task);
    VerifyStartData *sd = g_task_get_task_data(task);
    g_autoptr(MatrixVerificationRequest) request = NULL;
    g_autoptr(GError) error = NULL;
    GCancellable *cancellable;
    VerifyFlow *flow;

    if (!matrix_crypto_machine_query_keys_finish(MATRIX_CRYPTO_MACHINE(source),
                                                 result, &error)) {
        g_autofree gchar *why = lc_verification_escape(error->message);

        g_task_return_new_error(task, LC_VERIFICATION_ERROR,
                                LC_VERIFICATION_ERROR_FAILED,
                                "could not fetch %s's devices: %s",
                                sd->user_id, why);
        return;
    }
    if (self->machine == NULL || self->machine != sd->machine) {
        g_task_return_new_error(task, LC_VERIFICATION_ERROR,
                                LC_VERIFICATION_ERROR_NOT_CONNECTED,
                                "the Matrix channel disconnected");
        return;
    }
    if (verify_open_count(self) >= VERIFY_MAX_FLOWS) {
        g_task_return_new_error(task, LC_VERIFICATION_ERROR,
                                LC_VERIFICATION_ERROR_BUSY,
                                "%u verifications are already open",
                                VERIFY_MAX_FLOWS);
        return;
    }

    /* A named device must be one the user lists, whichever way we ask. */
    if (sd->device_id != NULL &&
        matrix_crypto_machine_get_device(self->machine, sd->user_id,
                                         sd->device_id) == NULL) {
        g_task_return_new_error(task, LC_VERIFICATION_ERROR,
                                LC_VERIFICATION_ERROR_NOT_FOUND,
                                "%s lists no device %s", sd->user_id,
                                sd->device_id);
        return;
    }

    /*
     * In a room by default (VENTURE #595 round 2): matrix-glib sends a
     * to-device SAS in the clear, and under the strict default
     * (encryption_verify_allow_plaintext: false) neither side would take
     * it, so such a flow could never finish.  An in-room flow is Megolm.
     * The smallest encrypted room shared with the user, else a new
     * encrypted direct chat.  To-device only when plaintext is allowed
     * and a device was named.
     */
    if (sd->device_id == NULL || !self->verify_allow_plaintext) {
        g_autoptr(MatrixRoom) room = verify_shared_room(self, sd->user_id);

        if (room != NULL) {
            verify_request_in_room(task, room);
            return;
        }
        /* The cancellable first: the task is handed over in the call. */
        cancellable = g_task_get_cancellable(task);
        matrix_client_create_dm_async(self->client, sd->user_id, TRUE,
                                      cancellable, on_verify_dm_created,
                                      g_steal_pointer(&task));
        return;
    }

    request = matrix_crypto_machine_request_device_verification(
        self->machine, sd->user_id, sd->device_id, &error);
    if (request == NULL) {
        g_task_return_new_error(task, LC_VERIFICATION_ERROR,
                                LC_VERIFICATION_ERROR_FAILED,
                                "could not ask %s to verify: %s", sd->user_id,
                                error != NULL ? error->message : "unknown");
        return;
    }

    flow = verify_flow_add(self, request);
    g_task_return_pointer(task,
                          verify_snapshot(flow, verify_map_state(
                              matrix_verification_request_get_state(
                                  request))),
                          g_object_unref);
}

static void
verify_start_async(
    LcDeviceVerifier   *verifier,
    const gchar        *user_id,
    const gchar        *device_id,
    GCancellable       *cancellable,
    GAsyncReadyCallback callback,
    gpointer            user_data
){
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(verifier);
    VerifyStartData *sd;
    GTask *task;
    const gchar *users[2] = { NULL, NULL };

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, verify_start_async);

    if (self->machine == NULL) {
        g_task_return_new_error(task, LC_VERIFICATION_ERROR,
                                LC_VERIFICATION_ERROR_NOT_CONNECTED,
                                "the Matrix channel is not connected with "
                                "encryption");
        g_object_unref(task);
        return;
    }
    if (!verify_user_id_ok(user_id) ||
        (device_id != NULL && !verify_device_id_ok(device_id))) {
        g_task_return_new_error(task, LC_VERIFICATION_ERROR,
                                LC_VERIFICATION_ERROR_INVALID,
                                "not a Matrix user id and device id");
        g_object_unref(task);
        return;
    }
    if (g_strcmp0(user_id, self->user_id) == 0 && device_id != NULL &&
        g_strcmp0(device_id,
                  matrix_crypto_machine_get_device_id(self->machine)) == 0) {
        g_task_return_new_error(task, LC_VERIFICATION_ERROR,
                                LC_VERIFICATION_ERROR_INVALID,
                                "a device cannot verify itself");
        g_object_unref(task);
        return;
    }

    sd = g_new0(VerifyStartData, 1);
    sd->user_id = g_strdup(user_id);
    sd->device_id = g_strdup(device_id);
    sd->machine = g_object_ref(self->machine);
    g_task_set_task_data(task, sd, verify_start_data_free);

    /* Their devices first: a device the machine does not list yet cannot
     * be asked, and a flow needs its keys. */
    users[0] = user_id;
    matrix_crypto_machine_query_keys_async(self->machine, users, cancellable,
                                           on_verify_keys, task);
}

static LcVerification *
verify_start_finish(
    LcDeviceVerifier *verifier,
    GAsyncResult     *result,
    GError          **error
){
    g_return_val_if_fail(g_task_is_valid(result, verifier), NULL);
    return g_task_propagate_pointer(G_TASK(result), error);
}

/* ---- cross-signing bootstrap ---- */

typedef struct {
    gchar               *user_id;
    gchar               *password;      /* wiped as soon as UIA is over */
    gboolean             reset;
    gchar               *directory;     /* the agent's crypto state */
    gchar               *recovery_key;  /* secret: wiped at free */
    gchar               *path;          /* where it was written */
    MatrixCryptoMachine *machine;
} BootData;

static void
boot_wipe_password(BootData *bd)
{
    lc_verification_secret_free(g_steal_pointer(&bd->password));
}

static void
boot_data_free(gpointer data)
{
    BootData *bd = data;

    boot_wipe_password(bd);
    lc_verification_secret_free(bd->recovery_key);
    g_free(bd->user_id);
    g_free(bd->directory);
    g_free(bd->path);
    g_clear_object(&bd->machine);
    g_free(bd);
}

/* Ends a bootstrap: the next one may start. */
static void
boot_return_error(
    GTask  *task,
    gint    code,
    gchar  *message
){
    LcMatrixGlibChannel *self = g_task_get_source_object(task);
    BootData *bd = g_task_get_task_data(task);

    self->bootstrapping = FALSE;
    boot_wipe_password(bd);
    g_task_return_new_error(task, LC_VERIFICATION_ERROR, code, "%s", message);
    g_free(message);
}

/*
 * The homeserver's user-interactive authentication: the operator's
 * password for m.login.password, and m.login.dummy where a server asks
 * for nothing.  Anything else cannot be answered here (an SSO-only
 * account has to bootstrap from a client that can do SSO).
 */
static JsonNode *
boot_stage(
    MatrixUia   *uia,
    const gchar *stage,
    gpointer     user_data
){
    BootData *bd = user_data;

    if (g_strcmp0(stage, "m.login.password") == 0 && bd->password != NULL)
        return matrix_uia_build_password_auth(uia, bd->user_id, bd->password);
    if (g_strcmp0(stage, "m.login.dummy") == 0)
        return matrix_uia_build_dummy_auth(uia);
    g_message("matrix-glib: cross-signing bootstrap: the homeserver asks "
              "for '%s', which this agent cannot do",
              stage != NULL ? stage : "(none)");
    return NULL;
}

/* Writes the recovery key, mode 0600, by a temporary file and rename. */
static void
boot_write_worker(
    GTask        *task,
    gpointer      source,
    gpointer      task_data,
    GCancellable *cancellable
){
    BootData *bd = task_data;
    g_autofree gchar *path = NULL;
    GError *error = NULL;
    gchar *line;
    gboolean saved;

    (void)source;
    (void)cancellable;

    path = g_build_filename(bd->directory, RECOVERY_KEY_FILE, NULL);
    line = g_strconcat(bd->recovery_key, "\n", NULL);
    saved = lc_guarded_set_contents(path, line, -1, 0600, &error);
    lc_verification_secret_free(line);
    if (!saved) {
        g_task_return_error(task, error);
        return;
    }
    g_task_return_pointer(task, g_steal_pointer(&path), g_free);
}

static void
on_boot_written(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GTask) task = user_data;
    LcMatrixGlibChannel *self = g_task_get_source_object(task);
    BootData *bd = g_task_get_task_data(task);
    g_autoptr(GError) error = NULL;
    gchar *path;

    (void)source;

    path = g_task_propagate_pointer(G_TASK(result), &error);
    if (path == NULL) {
        /* The keys exist now and this is the only copy of the recovery
         * key: the operator still gets it, with the failure logged. */
        g_message("matrix-glib: the recovery key could not be saved (%s); "
                  "it is shown once and nowhere else",
                  error != NULL ? error->message : "unknown error");
    }
    bd->path = path;
    self->bootstrapping = FALSE;
    g_info("matrix-glib: cross-signing bootstrapped for %s", bd->user_id);
    g_task_return_pointer(task, g_steal_pointer(&bd->recovery_key),
                          (GDestroyNotify)lc_verification_secret_free);
}

static void
on_boot_storage(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GTask *task = user_data;
    BootData *bd = g_task_get_task_data(task);
    g_autoptr(GError) error = NULL;
    GTask *write;

    bd->recovery_key = matrix_crypto_machine_create_secret_storage_finish(
        MATRIX_CRYPTO_MACHINE(source), result, &error);
    if (bd->recovery_key == NULL) {
        boot_return_error(task, LC_VERIFICATION_ERROR_FAILED,
                          g_strdup_printf("the cross-signing keys were made, "
                                          "but secret storage failed: %s",
                                          error != NULL ? error->message
                                                        : "unknown error"));
        g_object_unref(task);
        return;
    }

    /* The file is written on a worker; the task data rides along. */
    write = g_task_new(NULL, NULL, on_boot_written, task);
    g_task_set_task_data(write, bd, NULL);
    g_task_run_in_thread(write, boot_write_worker);
    g_object_unref(write);
}

static void
on_boot_signed(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GTask *task = user_data;
    BootData *bd = g_task_get_task_data(task);
    g_autoptr(GError) error = NULL;

    boot_wipe_password(bd);
    if (!matrix_crypto_machine_bootstrap_cross_signing_finish(
            MATRIX_CRYPTO_MACHINE(source), result, &error)) {
        boot_return_error(task, LC_VERIFICATION_ERROR_FAILED,
                          g_strdup_printf("cross-signing bootstrap failed: "
                                          "%s", error->message));
        g_object_unref(task);
        return;
    }

    /* Secret storage holding the new keys; its recovery key is the
     * operator's, shown once.  A random key: no passphrase to derive. */
    matrix_crypto_machine_create_secret_storage_async(
        bd->machine, NULL, g_task_get_cancellable(task), on_boot_storage,
        task);
}

static void
on_boot_keys(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GTask *task = user_data;
    LcMatrixGlibChannel *self = g_task_get_source_object(task);
    BootData *bd = g_task_get_task_data(task);
    g_autoptr(GError) error = NULL;
    MatrixUserIdentity *identity;
    gboolean has_identity;

    if (!matrix_crypto_machine_query_keys_finish(MATRIX_CRYPTO_MACHINE(source),
                                                 result, &error)) {
        boot_return_error(task, LC_VERIFICATION_ERROR_FAILED,
                          g_strdup_printf("could not read the account's "
                                          "keys: %s", error->message));
        g_object_unref(task);
        return;
    }
    if (self->machine != bd->machine) {
        boot_return_error(task, LC_VERIFICATION_ERROR_NOT_CONNECTED,
                          g_strdup("the Matrix channel disconnected"));
        g_object_unref(task);
        return;
    }

    /* Keys the account already has are somebody's identity: replacing
     * them makes everyone who verified it see a reset. */
    identity = matrix_crypto_machine_get_user_identity(bd->machine,
                                                       bd->user_id);
    has_identity = (identity != NULL &&
                    matrix_user_identity_get_master_key(identity) != NULL) ||
                   matrix_crypto_machine_has_cross_signing_keys(bd->machine);
    if (has_identity && !bd->reset) {
        boot_return_error(task, LC_VERIFICATION_ERROR_EXISTS,
                          g_strdup_printf("%s already has cross-signing keys; "
                                          "a reset replaces them, and "
                                          "everyone who verified the agent "
                                          "sees an identity reset",
                                          bd->user_id));
        g_object_unref(task);
        return;
    }

    matrix_crypto_machine_bootstrap_cross_signing_async(
        bd->machine, boot_stage, bd, NULL, g_task_get_cancellable(task),
        on_boot_signed, task);
}

static void
verify_bootstrap_async(
    LcDeviceVerifier   *verifier,
    const gchar        *password,
    gboolean            reset,
    GCancellable       *cancellable,
    GAsyncReadyCallback callback,
    gpointer            user_data
){
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(verifier);
    const gchar *users[2] = { NULL, NULL };
    BootData *bd;
    GTask *task;

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, verify_bootstrap_async);

    if (self->machine == NULL || self->crypto_state == NULL) {
        g_task_return_new_error(task, LC_VERIFICATION_ERROR,
                                LC_VERIFICATION_ERROR_NOT_CONNECTED,
                                "the Matrix channel is not connected with "
                                "encryption");
        g_object_unref(task);
        return;
    }
    if (password == NULL || password[0] == '\0') {
        g_task_return_new_error(task, LC_VERIFICATION_ERROR,
                                LC_VERIFICATION_ERROR_INVALID,
                                "the account's password is needed");
        g_object_unref(task);
        return;
    }
    if (self->bootstrapping) {
        g_task_return_new_error(task, LC_VERIFICATION_ERROR,
                                LC_VERIFICATION_ERROR_BUSY,
                                "a cross-signing bootstrap is already "
                                "running");
        g_object_unref(task);
        return;
    }

    bd = g_new0(BootData, 1);
    bd->user_id = g_strdup(self->user_id);
    bd->password = g_strdup(password);
    bd->reset = reset;
    bd->directory = g_strdup(
        lc_matrix_crypto_state_get_directory(self->crypto_state));
    bd->machine = g_object_ref(self->machine);
    g_task_set_task_data(task, bd, boot_data_free);
    self->bootstrapping = TRUE;

    /* The account's own keys as the server lists them now. */
    users[0] = self->user_id;
    matrix_crypto_machine_query_keys_async(self->machine, users, cancellable,
                                           on_boot_keys, task);
}

static gchar *
verify_bootstrap_finish(
    LcDeviceVerifier *verifier,
    GAsyncResult     *result,
    gchar           **recovery_key_path,
    GError          **error
){
    BootData *bd;
    gchar *key;

    g_return_val_if_fail(g_task_is_valid(result, verifier), NULL);

    key = g_task_propagate_pointer(G_TASK(result), error);
    if (key != NULL && recovery_key_path != NULL) {
        bd = g_task_get_task_data(G_TASK(result));
        *recovery_key_path = g_steal_pointer(&bd->path);
    }
    return key;
}

static gboolean
verify_has_cross_signing(LcDeviceVerifier *verifier)
{
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(verifier);

    return self->machine != NULL &&
           matrix_crypto_machine_has_cross_signing_keys(self->machine);
}

static void
on_shutdown_disconnected(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GTask) task = user_data;
    GError *error = NULL;

    if (!lc_channel_disconnect_finish(LC_CHANNEL(source), result, &error))
        g_task_return_error(task, error);
    else
        g_task_return_boolean(task, TRUE);
}

void
lc_matrix_glib_channel_shutdown_async(
    LcMatrixGlibChannel *self,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    GTask *task;

    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, lc_matrix_glib_channel_shutdown_async);
    /* The disconnect completes once the store's writes are on disk. */
    lc_channel_disconnect_async(LC_CHANNEL(self), cancellable,
                                on_shutdown_disconnected, task);
}

gboolean
lc_matrix_glib_channel_shutdown_finish(
    LcMatrixGlibChannel *self,
    GAsyncResult        *result,
    GError             **error
){
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
    return g_task_propagate_boolean(G_TASK(result), error);
}

static void
lc_matrix_glib_channel_verifier_init(LcDeviceVerifierInterface *iface)
{
    iface->list_verifications             = verify_list;
    iface->start_verification_async       = verify_start_async;
    iface->start_verification_finish      = verify_start_finish;
    iface->decide_verification            = verify_decide;
    iface->bootstrap_cross_signing_async  = verify_bootstrap_async;
    iface->bootstrap_cross_signing_finish = verify_bootstrap_finish;
    iface->has_cross_signing              = verify_has_cross_signing;
}

/* ========================================================================= */
/* GObject                                                                   */
/* ========================================================================= */

static void
lc_matrix_glib_channel_dispose(GObject *object)
{
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(object);

    teardown(self, "channel shutting down");
    if (self->inbound_cancellable != NULL)
        g_cancellable_cancel(self->inbound_cancellable);
    g_clear_object(&self->inbound_cancellable);

    G_OBJECT_CLASS(lc_matrix_glib_channel_parent_class)->dispose(object);
}

static void
lc_matrix_glib_channel_finalize(GObject *object)
{
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(object);

    if (self->access_token != NULL)
        memset(self->access_token, 0, strlen(self->access_token));
    g_free(self->homeserver);
    g_free(self->user_id);
    g_free(self->access_token);
    g_free(self->access_token_file);
    g_free(self->device_id);
    g_free(self->state_dir);
    g_free(self->agent_id);
    g_strfreev(self->rooms);
    g_strfreev(self->allowed_without_mention);
    g_strfreev(self->bot_users);
    g_clear_pointer(&self->attachments_config, lc_attachments_config_free);
    g_clear_pointer(&self->policy, matrix_crypto_policy_free);
    g_clear_object(&self->mention_rules);
    g_clear_pointer(&self->context, g_main_context_unref);
    g_hash_table_unref(self->watches);
    g_ptr_array_unref(self->batch);
    g_hash_table_unref(self->rooms_queued);
    g_hash_table_unref(self->bot_runs);
    g_hash_table_unref(self->created_rooms);
    g_hash_table_unref(self->refused_rooms);
    g_free(self->refused_path);
    g_hash_table_unref(self->own_messages);
    g_hash_table_unref(self->reaction_seen);
    g_hash_table_unref(self->thread_roots);
    g_hash_table_unref(self->flows);
    g_hash_table_unref(self->refused_ended);
    g_queue_clear_full(&self->refused_order, g_free);
    g_strfreev(self->accept_from);
    g_hash_table_unref(self->invite_seen);
    g_hash_table_unref(self->knock_seen);
    g_hash_table_unref(self->pending_rooms);
    g_hash_table_unref(self->knock_rooms);
    g_hash_table_unref(self->pending_knocks);
    g_hash_table_unref(self->joining);
    g_hash_table_unref(self->direct_pending);
    g_hash_table_unref(self->successor);
    g_hash_table_unref(self->predecessor);
    g_hash_table_unref(self->upgrade_tried);
    g_hash_table_unref(self->upgrade_refused);

    G_OBJECT_CLASS(lc_matrix_glib_channel_parent_class)->finalize(object);
}

static void
lc_matrix_glib_channel_class_init(LcMatrixGlibChannelClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose  = lc_matrix_glib_channel_dispose;
    object_class->finalize = lc_matrix_glib_channel_finalize;
}

static void
lc_matrix_glib_channel_init(LcMatrixGlibChannel *self)
{
    self->state               = LC_CHANNEL_STATE_DISCONNECTED;
    self->max_bot_replies     = DEFAULT_MAX_BOT_REPLIES;
    self->reply_context_limit = DEFAULT_REPLY_CONTEXT;
    self->upload_deadline_s   = DEFAULT_UPLOAD_DEADLINE_S;
    /* Overridden by the configured policy (default: share with all). */
    self->policy              = matrix_crypto_policy_new();
    self->mention_rules       = matrix_push_rules_new();
    self->context             = g_main_context_ref_thread_default();
    self->watches = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                          room_watch_free);
    self->batch = g_ptr_array_new();
    self->rooms_queued = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, NULL);
    self->inbound_cancellable = g_cancellable_new();
    self->bot_runs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                           NULL);
    /* room id -> GHashTable set of the invitees (VENTURE #478) */
    self->created_rooms = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_hash_table_unref);
    self->refused_rooms = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, NULL);
    self->own_messages = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, g_free);
    self->reaction_seen = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free,
        (GDestroyNotify)g_hash_table_unref);
    self->thread_roots = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, g_free);
    self->flows = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
                                        verify_flow_free);
    self->refused_ended = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, g_free);
    g_queue_init(&self->refused_order);
    self->invite_seen = g_hash_table_new_full(g_str_hash, g_str_equal,
                                              g_free, NULL);
    self->knock_seen = g_hash_table_new_full(g_str_hash, g_str_equal,
                                             g_free, NULL);
    self->pending_rooms = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, NULL);
    self->knock_rooms = g_hash_table_new_full(g_str_hash, g_str_equal,
                                              g_free, NULL);
    self->pending_knocks = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                 g_free, NULL);
    self->joining = g_hash_table_new_full(g_str_hash, g_str_equal,
                                          g_free, NULL);
    self->direct_pending = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                 g_free, g_free);
    self->successor = g_hash_table_new_full(g_str_hash, g_str_equal,
                                            g_free, g_free);
    self->predecessor = g_hash_table_new_full(g_str_hash, g_str_equal,
                                              g_free, g_free);
    self->upgrade_tried = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, NULL);
    self->upgrade_refused = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                  g_free, NULL);
}

/* ========================================================================= */
/* Public API                                                                */
/* ========================================================================= */

LcMatrixGlibChannel *
lc_matrix_glib_channel_new(
    const gchar *homeserver,
    const gchar *user_id,
    const gchar *access_token,
    gboolean     require_mention
){
    LcMatrixGlibChannel *self;

    g_return_val_if_fail(homeserver != NULL, NULL);
    g_return_val_if_fail(user_id != NULL, NULL);

    self = g_object_new(LC_TYPE_MATRIX_GLIB_CHANNEL, NULL);
    self->homeserver      = g_strdup(homeserver);
    self->user_id         = g_strdup(user_id);
    self->access_token    = g_strdup(access_token);
    self->require_mention = require_mention;
    return self;
}

/* Replaces a NULL-terminated list, an empty one counting as none. */
static void
set_strv(
    GStrv              *slot,
    const gchar *const *list
){
    g_strfreev(*slot);
    *slot = list != NULL && list[0] != NULL ? g_strdupv((GStrv)list) : NULL;
}

void
lc_matrix_glib_channel_set_rooms(
    LcMatrixGlibChannel *self,
    const gchar *const  *rooms
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    set_strv(&self->rooms, rooms);
}

/* Whether every entry of @entries is a user id or a server name; the
 * first that is not is named in @error. */
static gboolean
accept_list_check(
    const gchar *const  *entries,
    GError             **error
){
    guint i;

    for (i = 0; entries != NULL && entries[i] != NULL; i++) {
        g_autofree gchar *shown = NULL;

        if (accept_entry_valid(entries[i]))
            continue;
        shown = lc_verification_escape(entries[i]);
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "channels.matrix.accept_invites_from: '%s' is neither a "
                    "Matrix user id nor a server name (no wildcards or "
                    "suffixes)", shown);
        return FALSE;
    }
    return TRUE;
}

void
lc_matrix_glib_channel_set_accept_invites_from(
    LcMatrixGlibChannel *self,
    const gchar *const  *entries
){
    g_autoptr(GPtrArray) valid = NULL;
    GHashTableIter iter;
    gpointer key;
    gpointer value;
    guint i;

    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));

    /* Only well-formed entries; a bad one is said and skipped. */
    valid = g_ptr_array_new();
    for (i = 0; entries != NULL && entries[i] != NULL; i++) {
        g_autoptr(GError) error = NULL;
        const gchar *one[2] = { entries[i], NULL };

        if (accept_list_check(one, &error))
            g_ptr_array_add(valid, (gpointer)entries[i]);
        else
            g_message("matrix-glib: %s; ignored", error->message);
    }
    g_ptr_array_add(valid, NULL);
    set_strv(&self->accept_from, (const gchar *const *)valid->pdata);

    /*
     * A new list may take what the old one left: invites and knocks left
     * pending are forgotten, and every watched room is looked at again
     * after the next batch.
     */
    g_hash_table_iter_init(&iter, self->invite_seen);
    while (g_hash_table_iter_next(&iter, &key, &value))
        if (GPOINTER_TO_INT(value) == DECIDED_IGNORED)
            g_hash_table_iter_remove(&iter);
    g_hash_table_iter_init(&iter, self->knock_seen);
    while (g_hash_table_iter_next(&iter, &key, &value))
        if (GPOINTER_TO_INT(value) == DECIDED_IGNORED)
            g_hash_table_iter_remove(&iter);
    g_hash_table_iter_init(&iter, self->watches);
    while (g_hash_table_iter_next(&iter, &key, NULL))
        membership_note_room(self, key, TRUE);
}

void
lc_matrix_glib_channel_set_allowed_without_mention(
    LcMatrixGlibChannel *self,
    const gchar *const  *rooms
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    set_strv(&self->allowed_without_mention, rooms);
}

void
lc_matrix_glib_channel_set_bot_users(
    LcMatrixGlibChannel *self,
    const gchar *const  *user_ids
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    set_strv(&self->bot_users, user_ids);
}

void
lc_matrix_glib_channel_set_max_bot_replies(
    LcMatrixGlibChannel *self,
    guint                max
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    self->max_bot_replies = max;
}

void
lc_matrix_glib_channel_set_require_mention(
    LcMatrixGlibChannel *self,
    gboolean             require
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    self->require_mention = require;
}

void
lc_matrix_glib_channel_set_thread_sessions(
    LcMatrixGlibChannel *self,
    gboolean             thread_sessions
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    self->thread_sessions = thread_sessions;
}

void
lc_matrix_glib_channel_set_reply_context_limit(
    LcMatrixGlibChannel *self,
    gsize                limit
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    self->reply_context_limit = limit;
}

void
lc_matrix_glib_channel_set_access_token_file(
    LcMatrixGlibChannel *self,
    const gchar         *path
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    g_free(self->access_token_file);
    self->access_token_file = g_strdup(path);
}

void
lc_matrix_glib_channel_set_device_id(
    LcMatrixGlibChannel *self,
    const gchar         *device_id
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    g_free(self->device_id);
    self->device_id = g_strdup(device_id);
}

void
lc_matrix_glib_channel_set_http_timeout(
    LcMatrixGlibChannel *self,
    guint                seconds
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    self->http_timeout_s = seconds;
}

void
lc_matrix_glib_channel_set_upload_deadline(
    LcMatrixGlibChannel *self,
    guint                seconds
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    self->upload_deadline_s = seconds;
}

void
lc_matrix_glib_channel_set_attachments_config(
    LcMatrixGlibChannel       *self,
    const LcAttachmentsConfig *config
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    g_clear_pointer(&self->attachments_config, lc_attachments_config_free);
    if (config != NULL)
        self->attachments_config = lc_attachments_config_copy(config);
}

void
lc_matrix_glib_channel_set_encryption(
    LcMatrixGlibChannel *self,
    gboolean             encryption
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    self->encryption = encryption;
}

void
lc_matrix_glib_channel_set_crypto_policy(
    LcMatrixGlibChannel      *self,
    const MatrixCryptoPolicy *policy
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    g_return_if_fail(policy != NULL);
    g_clear_pointer(&self->policy, matrix_crypto_policy_free);
    self->policy = matrix_crypto_policy_copy(policy);
    /* A live machine follows at once, as on a reload. */
    if (self->machine != NULL)
        matrix_crypto_machine_set_policy(self->machine, self->policy);
}

void
lc_matrix_glib_channel_set_accept_unverified(
    LcMatrixGlibChannel *self,
    gboolean             accept
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    self->accept_unverified = accept;
}

void
lc_matrix_glib_channel_set_verify_allow_plaintext(
    LcMatrixGlibChannel *self,
    gboolean             allow
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    self->verify_allow_plaintext = allow;
    /* A live machine follows at once. */
    if (self->machine != NULL)
        matrix_crypto_machine_set_verification_allow_plaintext(self->machine,
                                                                allow);
}

void
lc_matrix_glib_channel_set_state(
    LcMatrixGlibChannel *self,
    const gchar         *state_dir,
    const gchar         *agent_id
){
    g_return_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self));
    g_free(self->state_dir);
    g_free(self->agent_id);
    self->state_dir = g_strdup(state_dir);
    self->agent_id  = g_strdup(agent_id);
}

const gchar *
lc_matrix_glib_channel_get_homeserver(LcMatrixGlibChannel *self)
{
    g_return_val_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self), NULL);
    return self->homeserver;
}

const gchar *
lc_matrix_glib_channel_get_user_id(LcMatrixGlibChannel *self)
{
    g_return_val_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self), NULL);
    return self->user_id;
}

MatrixClient *
lc_matrix_glib_channel_get_client(LcMatrixGlibChannel *self)
{
    g_return_val_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self), NULL);
    return self->client;
}

GPtrArray *
lc_matrix_glib_channel_resolve_mentions_in_room(
    LcMatrixGlibChannel *self,
    const gchar         *room_id,
    const gchar         *body
){
    g_autoptr(GHashTable) names = NULL;
    g_autofree gchar *lower = NULL;
    GHashTableIter iter;
    gpointer key;
    gpointer value;
    GPtrArray *result;
    MatrixRoom *room;

    g_return_val_if_fail(LC_IS_MATRIX_GLIB_CHANNEL(self), NULL);
    g_return_val_if_fail(body != NULL, NULL);

    result = g_ptr_array_new_with_free_func(g_free);
    if (room_id == NULL || room_id[0] == '\0' || self->client == NULL)
        return result;

    room = matrix_client_get_room(self->client, room_id);
    if (room == NULL)
        return result;

    names = room_names(room);
    lower = g_utf8_strdown(body, -1);
    g_hash_table_iter_init(&iter, names);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        if (user_mentioned_in(lower, key, value))
            g_ptr_array_add(result, g_strdup(key));
    }

    return result;
}

void
lc_matrix_glib_channel_test_set_create_wait(guint ms)
{
    create_wait_ms = ms > 0 ? ms : CREATE_ROOM_LINK_WAIT_MS;
}

void
lc_matrix_glib_channel_test_set_room_map_max(guint max)
{
    room_map_max = max > 0 ? max : EVENT_MAP_MAX;
}

void
lc_matrix_glib_channel_test_set_connect_retry(guint ms)
{
    connect_retry_ms = ms > 0 ? ms : CONNECT_RETRY_MS;
}

void
lc_matrix_glib_channel_test_set_send_retry(guint ms)
{
    send_retry_ms = ms > 0 ? ms : SEND_RETRY_MS;
}

void
lc_matrix_glib_channel_test_set_decrypt_wait(guint ms)
{
    decrypt_wait_ms = ms > 0 ? ms : DECRYPT_WAIT_MS_DEFAULT;
}

/* ========================================================================= */
/* LcMatrixBackend and the factory                                           */
/* ========================================================================= */

static const gchar *
backend_get_user_id(LcMatrixBackend *backend)
{
    return LC_MATRIX_GLIB_CHANNEL(backend)->user_id;
}

static GPtrArray *
backend_resolve_mentions_in_room(
    LcMatrixBackend *backend,
    const gchar     *room_id,
    const gchar     *body
){
    return lc_matrix_glib_channel_resolve_mentions_in_room(
        LC_MATRIX_GLIB_CHANNEL(backend), room_id, body);
}

/*
 * accept_from_config:
 * @accept_unverified: (out): whether `unverified` was asked for
 *
 * `channels.matrix.encryption_accept`: `unverified` (the default: answered, but
 * never trusted) or `verified` (strict).  Anything else is refused, as encryption_share is: a
 * typo must never be read as the wider setting.
 */
static gboolean
accept_from_config(
    LcConfig  *config,
    gboolean  *accept_unverified,
    GError   **error
){
    const gchar *accept;

    accept = lc_config_get_channel_string(config, "matrix",
                                          "encryption_accept");
    if (accept == NULL || g_strcmp0(accept, "unverified") == 0) {
        *accept_unverified = TRUE;
        return TRUE;
    }
    if (g_strcmp0(accept, "verified") == 0) {
        *accept_unverified = FALSE;
        return TRUE;
    }

    g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                "channels.matrix.encryption_accept '%s' is not one of "
                "verified or unverified", accept);
    return FALSE;
}

/* The keys that may change on a live channel, as the libsoup one has. */
static void
backend_apply_config(
    LcMatrixBackend *backend,
    LcConfig        *config
){
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(backend);
    g_auto(GStrv) rooms = NULL;
    gint limit;

    self->require_mention = lc_config_get_channel_boolean(
        config, "matrix", "require_mention", TRUE);
    self->thread_sessions = lc_config_get_channel_boolean(
        config, "matrix", "thread_sessions", FALSE);
    rooms = lc_matrix_backend_config_room_ids(config);
    set_strv(&self->rooms, (const gchar *const *)rooms);
    set_strv(&self->allowed_without_mention,
             (const gchar *const *)lc_config_get_channel_string_list(
                 config, "matrix", "allowed_without_mention"));
    set_strv(&self->bot_users,
             (const gchar *const *)lc_config_get_channel_string_list(
                 config, "matrix", "bot_users"));
    /* accept_invites_from (#478): live; a bad entry is skipped here and
     * refused when the channel is built. */
    lc_matrix_glib_channel_set_accept_invites_from(
        self, (const gchar *const *)lc_config_get_channel_string_list(
                  config, "matrix", "accept_invites_from"));
    self->max_bot_replies = (guint)MAX(lc_config_get_channel_int(
        config, "matrix", "max_bot_replies", DEFAULT_MAX_BOT_REPLIES), 0);
    limit = lc_config_get_channel_int(config, "matrix",
                                      "reply_context_limit",
                                      DEFAULT_REPLY_CONTEXT);
    if (limit >= 0)
        self->reply_context_limit = (gsize)limit;
}

/* ========================================================================= */
/* Room creation (VENTURE #478)                                              */
/*                                                                           */
/* lc_matrix_backend_create_room_async(): POST /createRoom with the          */
/* request's invites, then the steps that only make sense once the room      */
/* exists -- its m.direct entry, and its m.space.child / m.space.parent      */
/* links.  Those run side by side; a failed one is a warning on the result,  */
/* never an error, because the room and its invites are already out and a   */
/* caller told "failed" would make a second room.  The one exception is     */
/* encryption: a room asked for encrypted that the client does not see      */
/* encrypted is an error, is left, and is never heard.  No gate here: the    */
/* caller is the gate (the REST API's rooms.create scope).  Nothing touches  */
/* a file; every step is an async request on the channel's context.         */
/* ========================================================================= */

/* create_wait_ms (CREATE_ROOM_LINK_WAIT_MS, at the top): how long the new
 * room may take to reach the client before it is given up -- an
 * encrypted room unconfirmed, a space's m.space.parent unsent. */

/* The power levels every created room starts with: invitees (0) can
 * neither invite, kick, nor change state -- the join rules, so not make
 * it public -- and the agent keeps 100. */
#define CREATE_ROOM_INVITE_LEVEL   (50)

typedef struct {
    LcMatrixGlibChannel *self;          /* ref */
    MatrixClient        *client;        /* ref */
    LcMatrixBackendRoomRequest *request;       /* ref */
    gchar               *room_id;
    gchar               *server;        /* our server, for via */
    GPtrArray           *warnings;      /* gchar* */
    guint                pending;       /* follow-up steps outstanding */
    gulong               room_added_id;
    guint                wait_id;       /* lc_source token */
} CreateRoom;

static void
create_room_free(gpointer data)
{
    CreateRoom *cr = data;

    if (cr->room_added_id != 0)
        g_signal_handler_disconnect(cr->client, cr->room_added_id);
    lc_source_remove(cr->wait_id);
    if (cr->self != NULL && cr->self->rooms_creating > 0)
        cr->self->rooms_creating--;
    g_clear_object(&cr->client);
    g_clear_object(&cr->self);
    g_clear_pointer(&cr->request, lc_matrix_backend_room_request_unref);
    g_free(cr->room_id);
    g_free(cr->server);
    g_ptr_array_unref(cr->warnings);
    g_free(cr);
}

/* One follow-up step ended; with the last, the task returns the room. */
static void
create_room_step_done(GTask *task)
{
    CreateRoom *cr = g_task_get_task_data(task);

    g_assert(cr->pending > 0);
    if (--cr->pending > 0)
        return;
    g_task_return_pointer(task, g_strdup(cr->room_id), g_free);
}

/* Records what a step could not do, for the result's warnings. */
static void
create_room_warn(
    CreateRoom  *cr,
    const gchar *step,
    GError      *error
){
    /* A fixed line: the homeserver's text is not ours to log at warning
     * level; escaped, it is at debug for whoever is looking. */
    g_warning("matrix-glib: room %s was created, but %s failed",
              cr->room_id, step);
    if (error != NULL) {
        g_autofree gchar *escaped = g_strescape(error->message, NULL);

        g_debug("matrix-glib: room %s, %s: %s", cr->room_id, step, escaped);
    }
    g_ptr_array_add(cr->warnings, g_strdup_printf("%s: failed", step));
}

/* A {"via": [server]} content, plus "canonical" for a parent link. */
static JsonObject *
create_room_link_content(
    CreateRoom *cr,
    gboolean    canonical
){
    JsonObject *content = json_object_new();
    JsonArray *via = json_array_new();

    json_array_add_string_element(via, cr->server);
    json_object_set_array_member(content, "via", via);
    if (canonical)
        json_object_set_boolean_member(content, "canonical", TRUE);
    return content;
}

static void
on_create_room_direct(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GTask) task = user_data;
    g_autoptr(GError) error = NULL;

    if (!matrix_client_set_account_data_finish(MATRIX_CLIENT(source), result,
                                               &error))
        create_room_warn(g_task_get_task_data(task), "m.direct", error);
    create_room_step_done(task);
}

/*
 * The room in m.direct under every invitee, the account's other entries
 * kept (direct_content_with()).
 */
static void
create_room_mark_direct(GTask *task)
{
    CreateRoom *cr = g_task_get_task_data(task);
    g_autoptr(JsonObject) content = NULL;
    gboolean changed;

    content = direct_content_with(
        cr->client, lc_matrix_backend_room_request_get_invitees(cr->request),
        cr->room_id, &changed);
    cr->pending++;
    matrix_client_set_account_data_async(cr->client, "m.direct", content,
                                         g_task_get_cancellable(task),
                                         on_create_room_direct,
                                         g_object_ref(task));
}

static void
on_create_room_child(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GTask) task = user_data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *event_id = NULL;

    event_id = matrix_room_send_state_event_finish(MATRIX_ROOM(source),
                                                   result, &error);
    if (event_id == NULL)
        create_room_warn(g_task_get_task_data(task),
                         "m.space.child in the parent space", error);
    create_room_step_done(task);
}

static void
on_create_room_parent(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GTask) task = user_data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *event_id = NULL;

    event_id = matrix_room_send_state_event_finish(MATRIX_ROOM(source),
                                                   result, &error);
    if (event_id == NULL)
        create_room_warn(g_task_get_task_data(task),
                         "m.space.parent in the new room", error);
    create_room_step_done(task);
}

/* The new room is known to the client: its m.space.parent goes out.
 * Takes the step count create_room_accept() took for it. */
static void
create_room_send_parent(
    GTask      *task,
    MatrixRoom *room
){
    CreateRoom *cr = g_task_get_task_data(task);
    g_autoptr(JsonObject) content = NULL;

    content = create_room_link_content(cr, TRUE);
    matrix_room_send_state_event_async(
        room, "m.space.parent",
        lc_matrix_backend_room_request_get_parent_space(cr->request), content,
        g_task_get_cancellable(task), on_create_room_parent,
        g_object_ref(task));
}

/*
 * Links the room into its space: m.space.child in the space (which the
 * space shows) and m.space.parent in the room (which points back).  The
 * space was found joined before the room was made.  @room is the new
 * room as the client knows it, or %NULL when it never arrived.
 */
static void
create_room_link_space(
    GTask      *task,
    MatrixRoom *room
){
    CreateRoom *cr = g_task_get_task_data(task);
    const gchar *space_id;
    MatrixRoom *space;

    space_id = lc_matrix_backend_room_request_get_parent_space(cr->request);
    space = matrix_client_get_room(cr->client, space_id);
    if (space == NULL) {
        create_room_warn(cr, "m.space.child in the parent space", NULL);
    } else {
        g_autoptr(JsonObject) content = create_room_link_content(cr, FALSE);

        cr->pending++;
        matrix_room_send_state_event_async(
            space, "m.space.child", cr->room_id, content,
            g_task_get_cancellable(task), on_create_room_child,
            g_object_ref(task));
    }

    if (room == NULL) {
        create_room_warn(cr, "m.space.parent in the new room", NULL);
        return;
    }
    cr->pending++;
    create_room_send_parent(task, room);
}

/*
 * create_room_accept:
 * @room: (nullable): the new room as the client knows it
 *
 * The room is the one asked for: it becomes heard -- by its invitees
 * only (created_room_trust()) -- and its follow-up steps run.
 */
static void
create_room_accept(
    GTask      *task,
    MatrixRoom *room
){
    CreateRoom *cr = g_task_get_task_data(task);
    const gchar * const *invitees;
    GHashTable *heard;
    guint i;

    invitees = lc_matrix_backend_room_request_get_invitees(cr->request);
    heard = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (i = 0; invitees[i] != NULL; i++)
        g_hash_table_add(heard, g_strdup(invitees[i]));
    /* Bounded like part A's maps: emptying it only narrows what is
     * heard (a forgotten created room is heard no more, unless listed). */
    if (!g_hash_table_contains(cr->self->created_rooms, cr->room_id) &&
        g_hash_table_size(cr->self->created_rooms) >= room_map_max)
        g_hash_table_remove_all(cr->self->created_rooms);
    g_hash_table_replace(cr->self->created_rooms, g_strdup(cr->room_id),
                         heard);

    g_message("matrix-glib: created room %s (%u invited%s%s)", cr->room_id,
              i,
              lc_matrix_backend_room_request_get_direct(cr->request)
                  ? ", direct" : "",
              lc_matrix_backend_room_request_get_encrypted(cr->request)
                  ? ", encrypted" : ", NOT encrypted");

    /* One count for this function, so no step can finish the task
     * before every step has started. */
    cr->pending = 1;
    if (lc_matrix_backend_room_request_get_direct(cr->request))
        create_room_mark_direct(task);
    if (lc_matrix_backend_room_request_get_parent_space(cr->request) != NULL)
        create_room_link_space(task, room);
    create_room_step_done(task);
}

static void
on_create_room_left(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GError) error = NULL;

    (void)user_data;
    if (!matrix_room_leave_finish(MATRIX_ROOM(source), result, &error)) {
        g_autofree gchar *escaped = g_strescape(error->message, NULL);

        g_debug("matrix-glib: leaving %s failed: %s",
                matrix_room_get_room_id(MATRIX_ROOM(source)), escaped);
    }
}

/*
 * on_create_room_left_by_id:
 * @user_data: (transfer full): the room id, a gchar*
 *
 * The leave of a room the client never saw (matrix-glib 0.22.6's leave by
 * id).  Best effort, like on_create_room_left(): the room is refused
 * whether or not the homeserver took the leave.
 */
static void
on_create_room_left_by_id(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autofree gchar *room_id = user_data;
    g_autoptr(GError) error = NULL;

    if (!matrix_client_leave_room_finish(MATRIX_CLIENT(source), result,
                                         &error))
    {
        g_autofree gchar *escaped = g_strescape(error->message, NULL);

        g_debug("matrix-glib: leaving %s failed: %s", room_id, escaped);
    }
}

/* The wait for the new room is over, one way or the other. */
static void
create_room_wait_end(CreateRoom *cr)
{
    if (cr->room_added_id != 0)
        g_signal_handler_disconnect(cr->client, cr->room_added_id);
    cr->room_added_id = 0;
    lc_source_remove(cr->wait_id);
    cr->wait_id = 0;
}

/*
 * create_room_known:
 * @room: (nullable): the new room, or %NULL when it did not arrive in time
 *
 * The check that needs the room as the client sees it.  Asked for
 * encrypted and not encrypted -- the homeserver dropped the
 * m.room.encryption it was sent -- the call fails, the room is left
 * (best effort) and it is never heard: the agent must not talk in the
 * clear in a room it was told is private.  Not seen at all, an encrypted
 * room cannot be confirmed, and fails the same way.
 */
static void
create_room_known(
    GTask      *task,
    MatrixRoom *room
){
    CreateRoom *cr = g_task_get_task_data(task);

    create_room_wait_end(cr);

    if (lc_matrix_backend_room_request_get_encrypted(cr->request) &&
        (room == NULL || !matrix_room_is_encrypted(room)))
    {
        /* Never heard from now on, even with an empty rooms list, and
         * after a restart (refused_save()). */
        g_hash_table_add(cr->self->refused_rooms, g_strdup(cr->room_id));
        refused_save(cr->self);
        g_warning("matrix-glib: room %s was asked for encrypted and is "
                  "not%s; leaving it", cr->room_id,
                  room == NULL ? " known to the client" : "");
        /* Leave it either way, so the agent is not a member of a room it
         * will never hear.  Not yet seen, there is no MatrixRoom to leave
         * through: leave by id (POST /rooms/{id}/leave). */
        if (room != NULL)
            matrix_room_leave_async(room, NULL, NULL, on_create_room_left,
                                    NULL);
        else
            matrix_client_leave_room_async(cr->client, cr->room_id, NULL,
                                           NULL, on_create_room_left_by_id,
                                           g_strdup(cr->room_id));
        if (room == NULL)
            g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                    "the room %s did not reach the client "
                                    "within %d s, so its encryption could "
                                    "not be confirmed; it is not used and "
                                    "the agent left it",
                                    cr->room_id,
                                    MAX(create_wait_ms / 1000, 1u));
        else
            g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                    "the homeserver created %s without the "
                                    "encryption it was asked for; the agent "
                                    "left it", cr->room_id);
        return;
    }
    create_room_accept(task, room);
}

static void
on_create_room_added(
    MatrixClient *client,
    MatrixRoom   *room,
    gpointer      user_data
){
    GTask *task = user_data;
    CreateRoom *cr = g_task_get_task_data(task);

    (void)client;
    if (g_strcmp0(matrix_room_get_room_id(room), cr->room_id) != 0)
        return;
    create_room_known(task, room);
    /* The reference the wait held. */
    g_object_unref(task);
}

static gboolean
on_create_room_wait(gpointer user_data)
{
    GTask *task = user_data;

    /* wait_id stays set: create_room_wait_end() hands it to
     * lc_source_remove(), which is what drops it from lc-source's table
     * even for a source that is firing now. */
    create_room_known(task, NULL);
    g_object_unref(task);
    return G_SOURCE_REMOVE;
}

static void
on_create_room_created(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    g_autoptr(GTask) task = user_data;
    CreateRoom *cr = g_task_get_task_data(task);
    g_autoptr(GError) error = NULL;
    MatrixRoom *room;

    cr->room_id = matrix_client_create_room_with_options_finish(
        MATRIX_CLIENT(source), result, &error);
    if (cr->room_id == NULL) {
        g_autofree gchar *escaped = g_strescape(error->message, NULL);

        /* The caller is told why; the log gets a fixed line. */
        g_warning("matrix-glib: the homeserver did not create a room");
        g_debug("matrix-glib: /createRoom failed: %s", escaped);
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                "the homeserver did not create the room: %s",
                                error->message);
        return;
    }

    /* Nothing that needs the room as the client sees it: done now. */
    if (!lc_matrix_backend_room_request_get_encrypted(cr->request) &&
        lc_matrix_backend_room_request_get_parent_space(cr->request) == NULL)
    {
        create_room_accept(task, NULL);
        return;
    }

    /* Else wait for it, bounded: the next sync brings it. */
    room = matrix_client_get_room(cr->client, cr->room_id);
    if (room != NULL) {
        create_room_known(task, room);
        return;
    }
    cr->room_added_id = g_signal_connect(cr->client, "room-added",
                                         G_CALLBACK(on_create_room_added),
                                         task);
    cr->wait_id = lc_timeout_add(create_wait_ms, on_create_room_wait,
                                 g_object_ref(task));
}

static void
backend_create_room_async(
    LcMatrixBackend     *backend,
    LcMatrixBackendRoomRequest *request,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(backend);
    g_autoptr(GTask) task = NULL;
    g_autoptr(MatrixCreateRoomOptions) options = NULL;
    g_autoptr(GError) error = NULL;
    const gchar * const *invitees;
    const gchar *space_id;
    CreateRoom *cr;
    guint i;

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, backend_create_room_async);
    /* Once the room exists the answer is its id, cancelled or not: a
     * caller told "cancelled" would believe there is no room. */
    g_task_set_check_cancellable(task, FALSE);

    if (!channel_live(self) || self->client == NULL ||
        self->user_id == NULL)
    {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_CONNECTION,
                                "the Matrix channel is not connected");
        return;
    }

    /*
     * refused_rooms is never emptied (a refusal forgotten is a room heard
     * again), so it is bounded here: no new room while it, with the
     * creations still in flight that could each add to it, is full.
     */
    if (g_hash_table_size(self->refused_rooms) + self->rooms_creating >=
        room_map_max)
    {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_CHANNEL_SEND,
                                "this channel has refused or is creating "
                                "%u rooms; it creates no more until it is "
                                "restarted", room_map_max);
        return;
    }

    /* Inviting ourselves is a homeserver error; say so plainly. */
    invitees = lc_matrix_backend_room_request_get_invitees(request);
    if (lc_matrix_backend_room_request_get_direct(request) &&
        (invitees[0] == NULL || invitees[1] != NULL))
    {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                "is_direct: a direct chat has exactly one "
                                "invitee");
        return;
    }
    for (i = 0; invitees[i] != NULL; i++) {
        if (g_strcmp0(invitees[i], self->user_id) == 0) {
            g_task_return_new_error(task, G_IO_ERROR,
                                    G_IO_ERROR_INVALID_ARGUMENT,
                                    "invitees[%u]: %s is this agent's own "
                                    "account", i, invitees[i]);
            return;
        }
    }

    /*
     * A parent space must be one this account is joined to, checked
     * before the room is made: finding out afterwards would leave a room
     * nobody asked for outside any space.
     */
    space_id = lc_matrix_backend_room_request_get_parent_space(request);
    if (space_id != NULL) {
        MatrixRoom *space = matrix_client_get_room(self->client, space_id);

        if (space == NULL ||
            matrix_room_get_membership(space) != MATRIX_MEMBERSHIP_JOIN)
        {
            g_task_return_new_error(task, G_IO_ERROR,
                                    G_IO_ERROR_INVALID_ARGUMENT,
                                    "parent_space: %s is not a room this "
                                    "account has joined", space_id);
            return;
        }
        if (!matrix_room_is_space(space)) {
            g_task_return_new_error(task, G_IO_ERROR,
                                    G_IO_ERROR_INVALID_ARGUMENT,
                                    "parent_space: %s is not a space",
                                    space_id);
            return;
        }
    }

    /* The request, built and checked again by matrix-glib. */
    options = matrix_create_room_options_new();
    matrix_create_room_options_set_name(
        options, lc_matrix_backend_room_request_get_name(request));
    matrix_create_room_options_set_topic(
        options, lc_matrix_backend_room_request_get_topic(request));
    /*
     * private_chat, never trusted_private_chat (which gives every invitee
     * the creator's power): invitees may talk, nothing else -- not
     * invite more people, not kick, not change state such as the join
     * rules.  The agent, as creator, keeps 100 (or, from room
     * version 12, a creator's unbounded power).
     */
    matrix_create_room_options_set_preset(options,
                                          MATRIX_ROOM_PRESET_PRIVATE_CHAT);
    {
        g_autoptr(JsonObject) levels = json_object_new();

        json_object_set_int_member(levels, "invite",
                                   CREATE_ROOM_INVITE_LEVEL);
        json_object_set_int_member(levels, "kick", CREATE_ROOM_INVITE_LEVEL);
        json_object_set_int_member(levels, "state_default",
                                   CREATE_ROOM_INVITE_LEVEL);
        json_object_set_int_member(levels, "events_default", 0);
        /* No "users" member: the creator gets 100 from the server, and
         * from room version 12 (MSC4289) is above every level and must
         * not be listed -- a users entry for it fails /createRoom. */
        matrix_create_room_options_set_power_level_content_override(options,
                                                                    levels);
    }
    matrix_create_room_options_set_encrypted(
        options, lc_matrix_backend_room_request_get_encrypted(request));
    matrix_create_room_options_set_is_direct(
        options, lc_matrix_backend_room_request_get_direct(request));
    matrix_create_room_options_set_published(options, FALSE);
    if (!matrix_create_room_options_set_invite(options, invitees, &error)) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                "invitees: %s", error->message);
        return;
    }

    cr = g_new0(CreateRoom, 1);
    cr->self = g_object_ref(self);
    self->rooms_creating++;
    cr->client = g_object_ref(self->client);
    cr->request = lc_matrix_backend_room_request_ref(request);
    cr->server = matrix_id_get_server_name(self->user_id);
    cr->warnings = g_ptr_array_new_with_free_func(g_free);
    g_task_set_task_data(task, cr, create_room_free);

    matrix_client_create_room_with_options_async(
        self->client, options, cancellable, on_create_room_created,
        g_steal_pointer(&task));
}

static gchar *
backend_create_room_finish(
    LcMatrixBackend  *backend,
    GAsyncResult     *result,
    GStrv            *out_warnings,
    GError          **error
){
    CreateRoom *cr;
    gchar *room_id;

    g_return_val_if_fail(g_task_is_valid(result, backend), NULL);

    room_id = g_task_propagate_pointer(G_TASK(result), error);
    cr = g_task_get_task_data(G_TASK(result));
    if (out_warnings != NULL && room_id != NULL && cr != NULL &&
        cr->warnings->len > 0)
    {
        GStrv warnings = g_new0(gchar *, cr->warnings->len + 1);
        guint i;

        for (i = 0; i < cr->warnings->len; i++)
            warnings[i] = g_strdup(g_ptr_array_index(cr->warnings, i));
        *out_warnings = warnings;
    }
    return room_id;
}

static void
lc_matrix_glib_channel_backend_init(LcMatrixBackendInterface *iface)
{
    iface->get_user_id              = backend_get_user_id;
    iface->resolve_mentions_in_room = backend_resolve_mentions_in_room;
    iface->apply_config             = backend_apply_config;
    iface->create_room_async        = backend_create_room_async;
    iface->create_room_finish       = backend_create_room_finish;
}

LcChannel *
lc_matrix_glib_channel_new_from_config(
    LcConfig     *config,
    const gchar  *config_path,
    gpointer      user_data,
    GError      **error
){
    LcMatrixGlibChannel *self;
    const gchar *homeserver;
    const gchar *user_id;
    const gchar *token_file;
    g_autoptr(MatrixCryptoPolicy) policy = NULL;
    g_autofree gchar *state_dir = NULL;
    g_autofree gchar *agent_id = NULL;
    gboolean accept_unverified;
    gint seconds;

    (void)user_data;

    homeserver = lc_config_get_channel_string(config, "matrix", "homeserver");
    user_id    = lc_config_get_channel_string(config, "matrix", "user_id");
    if (homeserver == NULL || user_id == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "channels.matrix needs homeserver and user_id");
        return NULL;
    }

    self = lc_matrix_glib_channel_new(
        homeserver, user_id,
        lc_config_get_channel_string(config, "matrix", "access_token"),
        TRUE);

    token_file = lc_config_get_channel_string(config, "matrix",
                                              "access_token_file");
    if (token_file != NULL) {
        g_autofree gchar *expanded = lc_matrix_backend_expand_home(token_file);

        lc_matrix_glib_channel_set_access_token_file(self, expanded);
    }

    lc_matrix_glib_channel_set_device_id(
        self, lc_config_get_channel_string(config, "matrix", "device_id"));

    seconds = lc_config_get_matrix_http_timeout_seconds(config);
    if (seconds >= 0)
        lc_matrix_glib_channel_set_http_timeout(self, (guint)seconds);
    seconds = lc_config_get_matrix_upload_deadline_seconds(config);
    if (seconds >= 0)
        lc_matrix_glib_channel_set_upload_deadline(self, (guint)seconds);

    lc_matrix_glib_channel_set_attachments_config(
        self, lc_config_get_attachments_config(config));
    lc_matrix_glib_channel_set_encryption(
        self, lc_config_get_channel_boolean(config, "matrix", "encryption",
                                            FALSE));

    /*
     * encryption_share (verified, the default since #806; cross_signed;
     * all): one
     * key for the key-sharing policy, parsed by the crypto state.  A
     * typo is refused rather than guessed at: guessing "all" would hand
     * room keys to devices nobody vouched for.
     */
    policy = lc_matrix_crypto_state_policy_from_config(config, error);
    if (policy == NULL) {
        g_object_unref(self);
        return NULL;
    }
    lc_matrix_glib_channel_set_crypto_policy(self, policy);

    /*
     * encryption_accept (unverified, the default; verified): which
     * decrypted messages are read at all.  Refused when misspelt, like
     * encryption_share.  Read when the channel is built.
     */
    if (!accept_from_config(config, &accept_unverified, error)) {
        g_object_unref(self);
        return NULL;
    }
    lc_matrix_glib_channel_set_accept_unverified(self, accept_unverified);

    /*
     * encryption_verify_allow_plaintext (false, the default): whether a
     * verification message that no Olm or Megolm session ties to a
     * device -- plaintext to-device, an unencrypted room -- may move a
     * flow (matrix-glib v0.22.3, VENTURE #595).  Off, a SAS can only be
     * run with a device that encrypts its messages.
     */
    lc_matrix_glib_channel_set_verify_allow_plaintext(
        self, lc_config_get_channel_boolean(
                  config, "matrix", "encryption_verify_allow_plaintext",
                  FALSE));

    /*
     * accept_invites_from (empty, the default: no invite is joined and no
     * knock answered): user ids and server names.  An entry that is
     * neither is refused, like encryption_accept's typos: a wildcard read
     * as a server name would match nobody and say nothing.
     */
    if (!accept_list_check((const gchar *const *)
                               lc_config_get_channel_string_list(
                                   config, "matrix", "accept_invites_from"),
                           error)) {
        g_object_unref(self);
        return NULL;
    }

    /* Where the agent's crypto state is; without one the channel runs
     * on memory stores, and refuses encryption when it connects. */
    if (lc_matrix_glib_crypto_state_location(config, config_path,
                                             &state_dir, &agent_id, NULL))
        lc_matrix_glib_channel_set_state(self, state_dir, agent_id);

    backend_apply_config(LC_MATRIX_BACKEND(self), config);
    return LC_CHANNEL(self);
}

gboolean
lc_matrix_glib_crypto_state_location(
    LcConfig     *config,
    const gchar  *config_path,
    gchar       **state_dir,
    gchar       **agent_id,
    GError      **error
){
    g_autofree gchar *fallback_dir = NULL;
    g_autofree gchar *expanded_dir = NULL;
    const gchar *dir;
    const gchar *name;

    g_return_val_if_fail(config != NULL, FALSE);
    g_return_val_if_fail(state_dir != NULL && agent_id != NULL, FALSE);

    *state_dir = NULL;
    *agent_id = NULL;

    /* The session persist directory, else the configuration's own. */
    dir = lc_config_get_session_persist_dir(config);
    if (dir == NULL && config_path != NULL) {
        fallback_dir = g_path_get_dirname(config_path);
        dir = fallback_dir;
    }
    name = lc_config_get_agent_name(config);
    if (dir == NULL || name == NULL || name[0] == '\0') {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "the agent's Matrix crypto state needs %s",
                    dir == NULL ? "session.persist_dir or a configuration "
                                  "file"
                                : "agent.name");
        return FALSE;
    }

    /* The crypto state wants an absolute root: "~" and a relative
     * path are resolved here, as strings (no file is touched). */
    expanded_dir = lc_matrix_backend_expand_home(dir);
    *state_dir = g_canonicalize_filename(expanded_dir, NULL);
    *agent_id = g_strdup(name);
    return TRUE;
}

void
lc_matrix_glib_register(void)
{
    lc_matrix_backend_set_factory(lc_matrix_glib_channel_new_from_config,
                                  NULL, NULL);
}
