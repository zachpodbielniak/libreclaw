/*
 * lc-matrix-glib-calls.c - Calls in Matrix rooms, for clawtilla
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcMatrixGlibChannel's LcCallCarrier (VENTURE #1050): which rings are for
 * the agent, and the calls it is in.  Whether a ring is answered is the
 * daemon's to say; one call is lc-matrix-call.c.
 */

#include "matrix/lc-matrix-call.h"
#include "matrix/lc-matrix-glib-channel-private.h"

/* Rings that nobody answered or refused; each is gone when it expires. */
#define MAX_RINGS (32)

typedef struct {
    MatrixRoom *room;
    gint64      expires_ms;
    gboolean    video;
} Ring;

typedef struct {
    GHashTable *rings;   /* the notification's event id -> Ring */
    GHashTable *calls;   /* the daemon's call id -> LcMatrixCall */
} Calls;

static void
ring_free(gpointer data)
{
    Ring *ring = data;

    g_object_unref(ring->room);
    g_free(ring);
}

static void
calls_free(gpointer data)
{
    Calls *calls = data;

    g_hash_table_unref(calls->rings);
    g_hash_table_unref(calls->calls);
    g_free(calls);
}

static Calls *
calls_of(gpointer channel)
{
    static const gchar key[] = "lc-matrix-calls";
    Calls *calls = g_object_get_data(channel, key);

    if (calls == NULL) {
        calls = g_new0(Calls, 1);
        calls->rings = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                             ring_free);
        calls->calls = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                             g_object_unref);
        g_object_set_data_full(channel, key, calls, calls_free);
    }
    return calls;
}

static gint64
now_ms(void)
{
    return g_get_real_time() / 1000;
}

/* Our call in @room, or NULL. */
static LcMatrixCall *
call_in(
    Calls      *calls,
    MatrixRoom *room
){
    GHashTableIter iter;
    gpointer call;

    g_hash_table_iter_init(&iter, calls->calls);
    while (g_hash_table_iter_next(&iter, NULL, &call))
        if (lc_matrix_call_get_room(call) == room)
            return call;
    return NULL;
}

static gboolean
may_speak(
    MatrixRoom  *room,
    const gchar *user_id,
    gpointer     user_data
){
    return lc_matrix_glib_channel_may_speak(user_data, room, user_id);
}

/* A line in the room, as a notice: agents do not answer those. */
static void
say_in(
    MatrixRoom  *room,
    const gchar *text
){
    g_autoptr(GError) error = NULL;
    g_autoptr(MatrixEvent) echo = matrix_room_send_notice(room, text, NULL,
                                                          &error);

    if (echo == NULL)
        g_message("matrix-glib: a note about a call was not sent: %s",
                  error->message);
}

static void
on_call_state(
    LcMatrixCall *call,
    const gchar  *state,
    const gchar  *reason,
    gpointer      user_data
){
    Calls *calls = calls_of(user_data);
    g_autofree gchar *id = g_strdup(lc_matrix_call_get_id(call));

    g_info("matrix-glib: call %s: %s%s%s", id, state,
           reason != NULL && reason[0] != '\0' ? ": " : "",
           reason != NULL ? reason : "");
    /* Whoever is not heard is looking at the room, not at clawtilla. */
    if (g_str_equal(state, "trouble") && reason != NULL && reason[0] != '\0')
        say_in(lc_matrix_call_get_room(call), reason);
    if (g_str_equal(state, "left"))
        g_hash_table_remove(calls->calls, id);
    lc_call_carrier_emit_state(LC_CALL_CARRIER(user_data), id, state, reason);
}

static LcMatrixCall *
call_new(
    LcMatrixGlibChannel *self,
    const gchar         *id,
    MatrixRoom          *room
){
    LcMatrixCall *call = lc_matrix_call_new(
        id, lc_matrix_glib_channel_get_client(self), room,
        lc_matrix_glib_channel_get_machine(self), may_speak, self);

    g_signal_connect_object(call, "state", G_CALLBACK(on_call_state), self, 0);
    g_hash_table_replace(calls_of(self)->calls, g_strdup(id),
                         g_object_ref(call));
    return call;
}

void
lc_matrix_glib_channel_call_event(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room,
    MatrixEvent         *event,
    gboolean             named,
    gboolean             trusted
){
    g_autoptr(GError) error = NULL;
    g_autoptr(MatrixRtcNotification) note =
        matrix_rtc_notification_new_from_event(event, &error);
    g_autoptr(JsonObject) said = NULL;
    Calls *calls = calls_of(self);
    const gchar *id;
    const gchar *sender;
    const gchar *name;
    MatrixRoomMember *member;
    GHashTableIter iter;
    gpointer value;
    gboolean direct;
    gint64 now = now_ms();
    Ring *ring;

    if (note == NULL) {
        g_debug("matrix-glib: a call notification made no sense: %s",
                error->message);
        return;
    }
    id = matrix_rtc_notification_get_event_id(note);
    sender = matrix_rtc_notification_get_sender(note);
    /*
     * In a direct chat a ring is for the agent.  In a group it is when it
     * names the agent: one for the whole room is people calling each
     * other, and an agent that walked in on each of those is one more
     * than they invited.
     */
    direct = matrix_room_get_joined_member_count(room) <= 2;
    if (matrix_rtc_notification_get_kind(note) !=
            MATRIX_RTC_NOTIFICATION_KIND_RING ||
        matrix_rtc_notification_is_expired(note, now) ||
        (!direct && !named) || id == NULL || sender == NULL ||
        !lc_matrix_glib_channel_may_speak(self, room, sender) ||
        call_in(calls, room) != NULL ||
        g_hash_table_contains(calls->rings, id))
        return;

    g_hash_table_iter_init(&iter, calls->rings);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        if (((Ring *)value)->expires_ms <= now)
            g_hash_table_iter_remove(&iter);
    if (g_hash_table_size(calls->rings) >= MAX_RINGS)
        return;

    ring = g_new0(Ring, 1);
    ring->room = g_object_ref(room);
    ring->expires_ms = matrix_rtc_notification_get_expires_ts(note);
    ring->video = matrix_rtc_notification_get_intent(note) ==
                  MATRIX_RTC_CALL_INTENT_VIDEO;
    g_hash_table_insert(calls->rings, g_strdup(id), ring);

    member = matrix_room_get_member(room, sender);
    name = member != NULL ? matrix_room_member_get_raw_display_name(member)
                          : NULL;
    said = json_object_new();
    json_object_set_string_member(said, "ring", id);
    json_object_set_string_member(said, "room", matrix_room_get_room_id(room));
    json_object_set_string_member(said, "room_name",
        matrix_room_get_display_name(room) != NULL
            ? matrix_room_get_display_name(room) : "");
    json_object_set_string_member(said, "sender", sender);
    json_object_set_string_member(said, "sender_name",
        name != NULL && name[0] != '\0' ? name : sender);
    json_object_set_boolean_member(said, "video", ring->video);
    json_object_set_boolean_member(said, "group", !direct);
    json_object_set_boolean_member(said, "trusted", trusted);
    json_object_set_int_member(said, "expires_ms", ring->expires_ms);
    lc_call_carrier_emit_ring(LC_CALL_CARRIER(self), said);
}

/* ========================================================================= */
/* LcCallCarrier                                                             */
/* ========================================================================= */

static gboolean
carrier_join(
    LcCallCarrier *carrier,
    const gchar   *id,
    const gchar   *ring_id,
    const gchar   *socket_path,
    const gchar   *token,
    GError       **error
){
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(carrier);
    Calls *calls = calls_of(self);
    g_autoptr(LcMatrixCall) call = NULL;
    Ring *ring;

    /* A call that we placed, and that was answered. */
    if (ring_id == NULL) {
        call = g_hash_table_lookup(calls->calls, id);
        if (call == NULL) {
            g_set_error_literal(error, LC_CALL_CARRIER_ERROR,
                                LC_CALL_CARRIER_ERROR_NO_RING,
                                "that call is over");
            return FALSE;
        }
        g_object_ref(call);
        lc_matrix_call_open_media(call, socket_path, token);
        return TRUE;
    }

    if (lc_matrix_glib_channel_get_client(self) == NULL) {
        g_set_error_literal(error, LC_CALL_CARRIER_ERROR,
                            LC_CALL_CARRIER_ERROR_NOT_CONNECTED,
                            "the agent is not connected to Matrix");
        return FALSE;
    }
    ring = g_hash_table_lookup(calls->rings, ring_id);
    if (ring == NULL || ring->expires_ms <= now_ms()) {
        g_hash_table_remove(calls->rings, ring_id);
        g_set_error_literal(error, LC_CALL_CARRIER_ERROR,
                            LC_CALL_CARRIER_ERROR_NO_RING,
                            "it is not ringing any more");
        return FALSE;
    }
    if (g_hash_table_contains(calls->calls, id) ||
        call_in(calls, ring->room) != NULL)
    {
        g_set_error_literal(error, LC_CALL_CARRIER_ERROR,
                            LC_CALL_CARRIER_ERROR_BUSY,
                            "the agent is in a call in that room already");
        return FALSE;
    }
    call = call_new(self, id, ring->room);
    lc_matrix_call_open_media(call, socket_path, token);
    lc_matrix_call_join(call, ring->video, NULL);
    g_hash_table_remove(calls->rings, ring_id);
    return TRUE;
}

/* Whom to ring in @room: @user, or in a direct chat whoever else is in
 * it; empty in a group with nobody named. */
static GStrv
whom(
    LcMatrixGlibChannel *self,
    MatrixRoom          *room,
    const gchar         *user
){
    g_autoptr(GStrvBuilder) people = g_strv_builder_new();
    GListModel *members;
    guint i;

    if (user != NULL) {
        g_strv_builder_add(people, user);
    } else if (matrix_room_get_joined_member_count(room) <= 2) {
        members = matrix_room_get_members(room);
        for (i = 0; i < g_list_model_get_n_items(members); i++) {
            g_autoptr(MatrixRoomMember) one = g_list_model_get_item(members, i);
            const gchar *id = matrix_room_member_get_user_id(one);

            if (lc_matrix_glib_channel_may_speak(self, room, id))
                g_strv_builder_add(people, id);
        }
    }
    return g_strv_builder_end(people);
}

static gboolean
carrier_place(
    LcCallCarrier *carrier,
    const gchar   *id,
    const gchar   *room_id,
    const gchar   *user,
    gboolean       video,
    GError       **error
){
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(carrier);
    MatrixClient *client = lc_matrix_glib_channel_get_client(self);
    Calls *calls = calls_of(self);
    g_autoptr(LcMatrixCall) call = NULL;
    g_auto(GStrv) people = NULL;
    MatrixRoom *room;

    if (client == NULL) {
        g_set_error_literal(error, LC_CALL_CARRIER_ERROR,
                            LC_CALL_CARRIER_ERROR_NOT_CONNECTED,
                            "the agent is not connected to Matrix");
        return FALSE;
    }
    room = room_id != NULL ? matrix_client_get_room(client, room_id)
                           : lc_matrix_tools_existing_dm(client, user);
    if (room == NULL ||
        matrix_room_get_membership(room) != MATRIX_MEMBERSHIP_JOIN)
    {
        g_set_error(error, LC_CALL_CARRIER_ERROR,
                    LC_CALL_CARRIER_ERROR_NO_ROOM,
                    room_id != NULL ? "the agent is not in %s"
                                    : "the agent has no direct chat with %s",
                    room_id != NULL ? room_id : user);
        return FALSE;
    }
    if (g_hash_table_contains(calls->calls, id) || call_in(calls, room) != NULL)
    {
        g_set_error_literal(error, LC_CALL_CARRIER_ERROR,
                            LC_CALL_CARRIER_ERROR_BUSY,
                            "the agent is in a call in that room already");
        return FALSE;
    }
    /* A ring to somebody it would then not hear is a call into silence. */
    if (user != NULL && !lc_matrix_glib_channel_may_speak(self, room, user)) {
        g_set_error(error, LC_CALL_CARRIER_ERROR,
                    LC_CALL_CARRIER_ERROR_NO_ROOM,
                    "%s is not in that room, or is not somebody this agent "
                    "listens to there (channels.matrix.rooms, bot_users)",
                    user);
        return FALSE;
    }
    people = whom(self, room, user);
    if (people[0] == NULL && matrix_room_get_joined_member_count(room) <= 2) {
        g_set_error_literal(error, LC_CALL_CARRIER_ERROR,
                            LC_CALL_CARRIER_ERROR_NO_ROOM,
                            "there is nobody in that room to call");
        return FALSE;
    }
    call = call_new(self, id, room);
    lc_matrix_call_join(call, video, (const gchar *const *)people);
    return TRUE;
}

static void
carrier_refuse(
    LcCallCarrier *carrier,
    const gchar   *ring_id,
    const gchar   *text
){
    Calls *calls = calls_of(carrier);
    Ring *ring = g_hash_table_lookup(calls->rings, ring_id);
    g_autoptr(MatrixRtcSession) session = NULL;
    g_autoptr(MatrixEvent) echo = NULL;
    g_autoptr(GError) error = NULL;
    LcMatrixGlibChannel *self = LC_MATRIX_GLIB_CHANNEL(carrier);

    if (ring == NULL || lc_matrix_glib_channel_get_client(self) == NULL)
        return;
    session = matrix_rtc_session_new(lc_matrix_glib_channel_get_client(self),
                                     ring->room,
                                     lc_matrix_glib_channel_get_machine(self));
    echo = matrix_rtc_session_send_decline(session, ring_id, &error);
    if (echo == NULL)
        g_message("matrix-glib: a call was not declined: %s", error->message);
    if (text != NULL && text[0] != '\0')
        say_in(ring->room, text);
    g_hash_table_remove(calls->rings, ring_id);
}

static void
carrier_leave(
    LcCallCarrier *carrier,
    const gchar   *id,
    const gchar   *reason
){
    Calls *calls = calls_of(carrier);
    g_autoptr(GPtrArray) leaving = g_ptr_array_new_with_free_func(
        g_object_unref);
    GHashTableIter iter;
    gpointer key;
    gpointer call;
    guint i;

    /* Each takes itself out of the table when it has left. */
    g_hash_table_iter_init(&iter, calls->calls);
    while (g_hash_table_iter_next(&iter, &key, &call))
        if (id == NULL || g_str_equal(key, id))
            g_ptr_array_add(leaving, g_object_ref(call));
    for (i = 0; i < leaving->len; i++)
        lc_matrix_call_leave(g_ptr_array_index(leaving, i), reason);
    /* Rings name rooms of a client that is going. */
    if (id == NULL)
        g_hash_table_remove_all(calls->rings);
}

void
lc_matrix_glib_channel_carrier_iface_init(LcCallCarrierInterface *iface)
{
    iface->join = carrier_join;
    iface->place = carrier_place;
    iface->refuse = carrier_refuse;
    iface->leave = carrier_leave;
}
