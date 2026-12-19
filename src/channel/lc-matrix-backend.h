/*
 * lc-matrix-backend.h - What LcApp needs from a Matrix channel, and who
 *                       builds one
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>

#include "lc-types.h"
#include "channel/lc-channel.h"

G_BEGIN_DECLS

#define LC_TYPE_MATRIX_BACKEND (lc_matrix_backend_get_type())
G_DECLARE_INTERFACE(LcMatrixBackend, lc_matrix_backend, LC, MATRIX_BACKEND, GObject)

/**
 * LC_MATRIX_ROOM_MAX_INVITEES:
 *
 * The most people one room creation may invite (VENTURE #478).  A room
 * an agent makes is a conversation, not a mailing list: twenty covers a
 * team, and a larger fan-out is a broadcast, which has its own scope.
 * matrix-glib's own limit (1000) is far above it.
 *
 * Since: 0.43.0
 */
#define LC_MATRIX_ROOM_MAX_INVITEES  (20)

/**
 * LC_MATRIX_ROOM_MAX_NAME_LEN:
 *
 * The longest room name accepted, in bytes of UTF-8.
 *
 * Since: 0.43.0
 */
#define LC_MATRIX_ROOM_MAX_NAME_LEN  (255)

/**
 * LC_MATRIX_ROOM_MAX_TOPIC_LEN:
 *
 * The longest room topic accepted, in bytes of UTF-8.
 *
 * Since: 0.43.0
 */
#define LC_MATRIX_ROOM_MAX_TOPIC_LEN (1024)

/**
 * LcMatrixBackendRoomRequest:
 *
 * A room or direct chat to create: who is invited, its name and topic,
 * whether it is encrypted (by default it is), whether it is a direct
 * chat, and the space it belongs to.  Every field is validated when it
 * is set, so a request that exists is one a channel may send as it
 * stands (VENTURE #478).
 *
 * Since: 0.43.0
 */
typedef struct _LcMatrixBackendRoomRequest LcMatrixBackendRoomRequest;

#define LC_TYPE_MATRIX_BACKEND_ROOM_REQUEST \
    (lc_matrix_backend_room_request_get_type())

GType lc_matrix_backend_room_request_get_type(void) G_GNUC_CONST;

/**
 * lc_matrix_backend_user_id_is_valid:
 * @user_id: (nullable): a candidate Matrix user id
 *
 * Checks `@localpart:server`: at most 255 bytes, a non-empty localpart
 * of printable ASCII without `:`, and a server name that is a DNS name,
 * an IPv4 address or a bracketed IPv6 literal, with an optional port.
 * The same rule matrix-glib applies, kept here because liblc never
 * links matrix-glib.
 *
 * Returns: %TRUE if @user_id is well formed
 *
 * Since: 0.43.0
 */
gboolean
lc_matrix_backend_user_id_is_valid(const gchar *user_id);

/**
 * lc_matrix_backend_room_id_is_valid:
 * @room_id: (nullable): a candidate Matrix room id
 *
 * Checks `!opaque` (with or without a `:server` suffix): at most 255
 * bytes of printable ASCII without whitespace.
 *
 * Returns: %TRUE if @room_id is well formed
 *
 * Since: 0.43.0
 */
gboolean
lc_matrix_backend_room_id_is_valid(const gchar *room_id);

/**
 * lc_matrix_backend_room_request_new:
 * @invitees: (array zero-terminated=1): the people to invite
 * @error: return location for a #GError
 *
 * Starts a request inviting @invitees: between one and
 * %LC_MATRIX_ROOM_MAX_INVITEES valid user ids, none repeated.  The room
 * is encrypted, not a direct chat, unnamed and in no space until a
 * setter says otherwise.  Anything else fails with
 * %G_IO_ERROR_INVALID_ARGUMENT naming the problem.
 *
 * Returns: (transfer full) (nullable): the request, or %NULL with @error set
 *
 * Since: 0.43.0
 */
LcMatrixBackendRoomRequest *
lc_matrix_backend_room_request_new(
    const gchar * const *invitees,
    GError             **error
);

/**
 * lc_matrix_backend_room_request_ref:
 * @self: an #LcMatrixBackendRoomRequest
 *
 * Returns: (transfer full): @self
 *
 * Since: 0.43.0
 */
LcMatrixBackendRoomRequest *
lc_matrix_backend_room_request_ref(LcMatrixBackendRoomRequest *self);

/**
 * lc_matrix_backend_room_request_unref:
 * @self: (transfer full): an #LcMatrixBackendRoomRequest
 *
 * Drops a reference; frees @self with the last one.
 *
 * Since: 0.43.0
 */
void
lc_matrix_backend_room_request_unref(LcMatrixBackendRoomRequest *self);

/**
 * lc_matrix_backend_room_request_set_name:
 * @self: an #LcMatrixBackendRoomRequest
 * @name: (nullable): the room name, or %NULL for none
 * @error: return location for a #GError
 *
 * Sets the room name: 1..%LC_MATRIX_ROOM_MAX_NAME_LEN bytes of UTF-8
 * without control characters, bidirectional overrides or isolates
 * (U+202A-202E, U+2066-2069) or zero-width characters (U+200B-200F,
 * U+FEFF) (%G_IO_ERROR_INVALID_ARGUMENT otherwise; nothing changes).
 *
 * Returns: %TRUE on success
 *
 * Since: 0.43.0
 */
gboolean
lc_matrix_backend_room_request_set_name(
    LcMatrixBackendRoomRequest *self,
    const gchar         *name,
    GError             **error
);

/**
 * lc_matrix_backend_room_request_set_topic:
 * @self: an #LcMatrixBackendRoomRequest
 * @topic: (nullable): the topic, or %NULL for none
 * @error: return location for a #GError
 *
 * Sets the topic: 1..%LC_MATRIX_ROOM_MAX_TOPIC_LEN bytes of UTF-8
 * without control characters other than newline and tab, and without
 * the bidi or zero-width characters lc_matrix_backend_room_request_set_name()
 * refuses (%G_IO_ERROR_INVALID_ARGUMENT otherwise; nothing changes).
 *
 * Returns: %TRUE on success
 *
 * Since: 0.43.0
 */
gboolean
lc_matrix_backend_room_request_set_topic(
    LcMatrixBackendRoomRequest *self,
    const gchar         *topic,
    GError             **error
);

/**
 * lc_matrix_backend_room_request_set_encrypted:
 * @self: an #LcMatrixBackendRoomRequest
 * @encrypted: whether the room starts end-to-end encrypted
 *
 * %TRUE unless this is called with %FALSE.
 *
 * Since: 0.43.0
 */
void
lc_matrix_backend_room_request_set_encrypted(
    LcMatrixBackendRoomRequest *self,
    gboolean             encrypted
);

/**
 * lc_matrix_backend_room_request_set_direct:
 * @self: an #LcMatrixBackendRoomRequest
 * @is_direct: whether the room is a direct chat
 *
 * A direct chat has exactly one invitee (the channel and the REST API
 * refuse any other count), carries `is_direct` on its invite and is
 * recorded in the account's `m.direct` under that invitee.  Its preset
 * and power levels are any room's: the invitee is not given the
 * creator's power.
 *
 * Since: 0.43.0
 */
void
lc_matrix_backend_room_request_set_direct(
    LcMatrixBackendRoomRequest *self,
    gboolean             is_direct
);

/**
 * lc_matrix_backend_room_request_set_parent_space:
 * @self: an #LcMatrixBackendRoomRequest
 * @space_id: (nullable): the space the room belongs to, or %NULL
 * @error: return location for a #GError
 *
 * The new room is linked into @space_id (`m.space.child` in the space,
 * `m.space.parent` in the room).  Only a valid room id is accepted
 * (%G_IO_ERROR_INVALID_ARGUMENT otherwise; nothing changes).
 *
 * Returns: %TRUE on success
 *
 * Since: 0.43.0
 */
gboolean
lc_matrix_backend_room_request_set_parent_space(
    LcMatrixBackendRoomRequest *self,
    const gchar         *space_id,
    GError             **error
);

/**
 * lc_matrix_backend_room_request_get_invitees:
 * @self: an #LcMatrixBackendRoomRequest
 *
 * Returns: (transfer none) (array zero-terminated=1): the invitees
 *
 * Since: 0.43.0
 */
const gchar * const *
lc_matrix_backend_room_request_get_invitees(LcMatrixBackendRoomRequest *self);

/**
 * lc_matrix_backend_room_request_get_name:
 * @self: an #LcMatrixBackendRoomRequest
 *
 * Returns: (transfer none) (nullable): the room name
 *
 * Since: 0.43.0
 */
const gchar *
lc_matrix_backend_room_request_get_name(LcMatrixBackendRoomRequest *self);

/**
 * lc_matrix_backend_room_request_get_topic:
 * @self: an #LcMatrixBackendRoomRequest
 *
 * Returns: (transfer none) (nullable): the topic
 *
 * Since: 0.43.0
 */
const gchar *
lc_matrix_backend_room_request_get_topic(LcMatrixBackendRoomRequest *self);

/**
 * lc_matrix_backend_room_request_get_encrypted:
 * @self: an #LcMatrixBackendRoomRequest
 *
 * Returns: whether the room starts encrypted
 *
 * Since: 0.43.0
 */
gboolean
lc_matrix_backend_room_request_get_encrypted(LcMatrixBackendRoomRequest *self);

/**
 * lc_matrix_backend_room_request_get_direct:
 * @self: an #LcMatrixBackendRoomRequest
 *
 * Returns: whether the room is a direct chat
 *
 * Since: 0.43.0
 */
gboolean
lc_matrix_backend_room_request_get_direct(LcMatrixBackendRoomRequest *self);

/**
 * lc_matrix_backend_room_request_get_parent_space:
 * @self: an #LcMatrixBackendRoomRequest
 *
 * Returns: (transfer none) (nullable): the parent space's id
 *
 * Since: 0.43.0
 */
const gchar *
lc_matrix_backend_room_request_get_parent_space(LcMatrixBackendRoomRequest *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcMatrixBackendRoomRequest,
                              lc_matrix_backend_room_request_unref)

/**
 * LcMatrixBackendInterface:
 * @parent_iface: the parent interface
 * @get_user_id: the account the channel speaks as
 * @resolve_mentions_in_room: user ids an outbound body names in a room
 * @apply_config: re-reads the settings that may change while connected
 * @create_room_async: creates a room or a direct chat (Since: 0.43.0);
 *   %NULL when the channel cannot, which lc_matrix_backend_create_room_async()
 *   reports as %LC_ERROR_UNSUPPORTED
 * @create_room_finish: completes @create_room_async (Since: 0.43.0)
 *
 * The Matrix-specific part of a channel registered as "matrix".  LcApp
 * talks to the channel only through #LcChannel and this interface, so
 * it never names an implementation: the libsoup channel in liblc
 * (#LcMatrixChannel) and the matrix-glib channel that only the
 * libreclaw executable links both implement it (VENTURE #472).
 *
 * Since: 0.41.0
 */
struct _LcMatrixBackendInterface {
    GTypeInterface parent_iface;

    const gchar * (*get_user_id)              (LcMatrixBackend *self);
    GPtrArray *   (*resolve_mentions_in_room) (LcMatrixBackend *self,
                                               const gchar     *room_id,
                                               const gchar     *body);
    void          (*apply_config)             (LcMatrixBackend *self,
                                               LcConfig        *config);
    void          (*create_room_async)        (LcMatrixBackend     *self,
                                               LcMatrixBackendRoomRequest *request,
                                               GCancellable        *cancellable,
                                               GAsyncReadyCallback  callback,
                                               gpointer             user_data);
    gchar *       (*create_room_finish)       (LcMatrixBackend  *self,
                                               GAsyncResult     *result,
                                               GStrv            *out_warnings,
                                               GError          **error);

    /*< private >*/
    gpointer _reserved[2];
};

/**
 * LcMatrixBackendFactory:
 * @config: the loaded configuration
 * @config_path: (nullable): the configuration file's path, for files kept
 *   beside it
 * @user_data: the data given at registration
 * @error: return location for a #GError
 *
 * Builds a Matrix channel from `channels.matrix`.  No I/O: anything that
 * reads a file or the network happens when the channel connects.
 *
 * Returns: (transfer full) (nullable): the channel, or %NULL with @error set
 *
 * Since: 0.41.0
 */
typedef LcChannel * (*LcMatrixBackendFactory)(LcConfig     *config,
                                              const gchar  *config_path,
                                              gpointer      user_data,
                                              GError      **error);

/**
 * lc_matrix_backend_get_user_id:
 * @self: an #LcMatrixBackend
 *
 * Returns: (transfer none) (nullable): the Matrix user id the channel uses
 *
 * Since: 0.41.0
 */
const gchar *
lc_matrix_backend_get_user_id(LcMatrixBackend *self);

/**
 * lc_matrix_backend_resolve_mentions_in_room:
 * @self: an #LcMatrixBackend
 * @room_id: (nullable): the room the reply goes to
 * @body: the reply text
 *
 * Returns: (transfer full) (element-type utf8): the user ids @body
 *   mentions among @room_id's members; empty, never %NULL
 *
 * Since: 0.41.0
 */
GPtrArray *
lc_matrix_backend_resolve_mentions_in_room(
    LcMatrixBackend *self,
    const gchar     *room_id,
    const gchar     *body
);

/**
 * lc_matrix_backend_apply_config:
 * @self: an #LcMatrixBackend
 * @config: the reloaded configuration
 *
 * Applies the keys that are safe to change on a live channel: rooms,
 * require_mention, allowed_without_mention, bot_users, max_bot_replies
 * and reply_context_limit.  Connection keys need a restart.
 *
 * Since: 0.41.0
 */
void
lc_matrix_backend_apply_config(
    LcMatrixBackend *self,
    LcConfig        *config
);

/**
 * lc_matrix_backend_create_room_async:
 * @self: an #LcMatrixBackend
 * @request: what to create
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (closure user_data): called when done
 * @user_data: data for @callback
 *
 * Creates the room or direct chat @request describes and invites its
 * people (VENTURE #478).  This is an outward action and does no
 * permission check of its own: whoever calls it is the gate (the REST
 * API's `rooms.create` scope).  A channel that cannot create rooms (the
 * libsoup channel) fails with %LC_ERROR_UNSUPPORTED.
 *
 * Since: 0.43.0
 */
void
lc_matrix_backend_create_room_async(
    LcMatrixBackend     *self,
    LcMatrixBackendRoomRequest *request,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

/**
 * lc_matrix_backend_create_room_finish:
 * @self: an #LcMatrixBackend
 * @result: the #GAsyncResult
 * @out_warnings: (out) (optional) (transfer full) (array zero-terminated=1) (nullable):
 *   what did not happen after the room was made (its `m.direct` entry,
 *   its space links), or %NULL when everything did
 * @error: return location for a #GError
 *
 * The room exists once this returns an id, whatever @out_warnings says:
 * a later step that failed is reported there rather than as an error,
 * so a caller never makes the room a second time.
 *
 * Returns: (transfer full) (nullable): the new room's id, or %NULL with
 *   @error set
 *
 * Since: 0.43.0
 */
gchar *
lc_matrix_backend_create_room_finish(
    LcMatrixBackend  *self,
    GAsyncResult     *result,
    GStrv            *out_warnings,
    GError          **error
);

/**
 * lc_matrix_backend_set_factory: (skip)
 * @factory: (nullable): builds the matrix-glib channel, or %NULL to
 *   forget the one set
 * @user_data: passed to @factory
 * @destroy: (nullable): frees @user_data
 *
 * Installs the builder for the matrix-glib channel.  Only the libreclaw
 * executable built with `MATRIX_GLIB=1` calls this, from main(); liblc
 * never does, so an embedding host (clawtilla, cmacs) cannot reach
 * matrix-glib or SQLCipher.  Process wide, main thread, before LcApp
 * loads its configuration.
 *
 * Since: 0.41.0
 */
void
lc_matrix_backend_set_factory(
    LcMatrixBackendFactory factory,
    gpointer               user_data,
    GDestroyNotify         destroy
);

/**
 * lc_matrix_backend_has_factory:
 *
 * Returns: whether a matrix-glib factory is installed in this process
 *
 * Since: 0.41.0
 */
gboolean
lc_matrix_backend_has_factory(void);

/**
 * lc_matrix_backend_wants_matrix_glib:
 * @config: the configuration
 *
 * Whether `channels.matrix` asks for the matrix-glib channel:
 * `encryption: true`, or `backend: matrix-glib`.
 *
 * Returns: %TRUE when only the matrix-glib channel will do
 *
 * Since: 0.41.0
 */
gboolean
lc_matrix_backend_wants_matrix_glib(LcConfig *config);

/**
 * lc_matrix_backend_create:
 * @config: the loaded configuration
 * @config_path: (nullable): the configuration file's path
 * @error: return location for a #GError
 *
 * Builds the "matrix" channel the configuration asks for.  The libsoup
 * channel unless lc_matrix_backend_wants_matrix_glib(); then the
 * installed factory's, and without one the request is refused with
 * %LC_ERROR_UNSUPPORTED and a message naming the process runtime --
 * an embedding host never carries the encrypted channel, and is never
 * silently given the unencrypted one in its place.
 *
 * Returns: (transfer full) (nullable): the channel, or %NULL with @error set
 *
 * Since: 0.41.0
 */
LcChannel *
lc_matrix_backend_create(
    LcConfig     *config,
    const gchar  *config_path,
    GError      **error
);

/**
 * lc_matrix_backend_config_room_ids:
 * @config: the configuration
 *
 * The room ids of `channels.matrix.rooms`, for a channel's room filter.
 *
 * Returns: (transfer full) (nullable) (array zero-terminated=1): the ids,
 *   or %NULL when no room is listed (every joined room is monitored)
 *
 * Since: 0.41.0
 */
GStrv
lc_matrix_backend_config_room_ids(LcConfig *config);

/**
 * lc_matrix_backend_expand_home:
 * @path: a path from the configuration
 *
 * Expands a leading `~` or `~/` to the home directory.  No I/O.
 *
 * Returns: (transfer full): the expanded path
 *
 * Since: 0.41.0
 */
gchar *
lc_matrix_backend_expand_home(const gchar *path);

G_END_DECLS
