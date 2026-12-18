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

#include "lc-types.h"
#include "channel/lc-channel.h"

G_BEGIN_DECLS

#define LC_TYPE_MATRIX_BACKEND (lc_matrix_backend_get_type())
G_DECLARE_INTERFACE(LcMatrixBackend, lc_matrix_backend, LC, MATRIX_BACKEND, GObject)

/**
 * LcMatrixBackendInterface:
 * @parent_iface: the parent interface
 * @get_user_id: the account the channel speaks as
 * @resolve_mentions_in_room: user ids an outbound body names in a room
 * @apply_config: re-reads the settings that may change while connected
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

    /*< private >*/
    gpointer _reserved[4];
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
