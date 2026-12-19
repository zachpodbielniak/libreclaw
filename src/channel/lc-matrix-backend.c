/*
 * lc-matrix-backend.c - What LcApp needs from a Matrix channel, and who
 *                       builds one
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Why this exists (VENTURE #472, decision 0b6f1393).  matrix-glib keeps
 * its store in SQLCipher, and SQLCipher and plain SQLite export the same
 * unversioned sqlite3_* symbols: whichever the executable names first
 * wins for the whole process (docs/design/sqlcipher-sqlite.org).
 * clawtilla and cmacs link liblc and need plain SQLite (FTS5), so
 * matrix-glib may live only in the libreclaw executable.  A static link
 * pulls an archive member in by any reference, so liblc must not name
 * the matrix-glib channel at all: LcApp asks this file for "a Matrix
 * channel", and the executable's main() installs the matrix-glib
 * builder here when it was built with MATRIX_GLIB=1.
 */

#include "libreclaw.h"
#include "channel/lc-matrix-backend.h"

G_DEFINE_INTERFACE(LcMatrixBackend, lc_matrix_backend, G_TYPE_OBJECT)

static void
lc_matrix_backend_default_init(LcMatrixBackendInterface *iface)
{
    (void)iface;
}

/* The matrix-glib builder, installed by the executable (main thread). */
static LcMatrixBackendFactory backend_factory = NULL;
static gpointer               backend_factory_data = NULL;
static GDestroyNotify         backend_factory_destroy = NULL;

const gchar *
lc_matrix_backend_get_user_id(LcMatrixBackend *self)
{
    LcMatrixBackendInterface *iface;

    g_return_val_if_fail(LC_IS_MATRIX_BACKEND(self), NULL);

    iface = LC_MATRIX_BACKEND_GET_IFACE(self);
    if (iface->get_user_id == NULL)
        return NULL;
    return iface->get_user_id(self);
}

GPtrArray *
lc_matrix_backend_resolve_mentions_in_room(
    LcMatrixBackend *self,
    const gchar     *room_id,
    const gchar     *body
){
    LcMatrixBackendInterface *iface;

    g_return_val_if_fail(LC_IS_MATRIX_BACKEND(self), NULL);
    g_return_val_if_fail(body != NULL, NULL);

    iface = LC_MATRIX_BACKEND_GET_IFACE(self);
    if (iface->resolve_mentions_in_room == NULL)
        return g_ptr_array_new_with_free_func(g_free);
    return iface->resolve_mentions_in_room(self, room_id, body);
}

void
lc_matrix_backend_apply_config(
    LcMatrixBackend *self,
    LcConfig        *config
){
    LcMatrixBackendInterface *iface;

    g_return_if_fail(LC_IS_MATRIX_BACKEND(self));
    g_return_if_fail(config != NULL);

    iface = LC_MATRIX_BACKEND_GET_IFACE(self);
    if (iface->apply_config != NULL)
        iface->apply_config(self, config);
}

void
lc_matrix_backend_set_factory(
    LcMatrixBackendFactory factory,
    gpointer               user_data,
    GDestroyNotify         destroy
){
    /* Forget the previous builder first, so its data is freed once. */
    if (backend_factory_destroy != NULL && backend_factory_data != NULL)
        backend_factory_destroy(backend_factory_data);

    backend_factory         = factory;
    backend_factory_data    = factory != NULL ? user_data : NULL;
    backend_factory_destroy = factory != NULL ? destroy : NULL;
}

gboolean
lc_matrix_backend_has_factory(void)
{
    return backend_factory != NULL;
}

gboolean
lc_matrix_backend_wants_matrix_glib(LcConfig *config)
{
    const gchar *backend;

    g_return_val_if_fail(config != NULL, FALSE);

    if (lc_config_get_channel_boolean(config, "matrix", "encryption", FALSE))
        return TRUE;

    backend = lc_config_get_channel_string(config, "matrix", "backend");
    return g_strcmp0(backend, "matrix-glib") == 0;
}

LcChannel *
lc_matrix_backend_create(
    LcConfig     *config,
    const gchar  *config_path,
    GError      **error
){
    const gchar *backend;

    g_return_val_if_fail(config != NULL, NULL);
    g_return_val_if_fail(error == NULL || *error == NULL, NULL);

    /* An unknown backend name is a typo, not a request for the default. */
    backend = lc_config_get_channel_string(config, "matrix", "backend");
    if (backend != NULL && g_strcmp0(backend, "libsoup") != 0 &&
        g_strcmp0(backend, "matrix-glib") != 0)
    {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "channels.matrix.backend '%s' is not one of "
                    "'libsoup' or 'matrix-glib'", backend);
        return NULL;
    }

    if (!lc_matrix_backend_wants_matrix_glib(config)) {
        const gchar * const *accept;

        /*
         * Invites, knocks and room upgrades (VENTURE #478) are the
         * matrix-glib channel's.  The libsoup one is removed at parity
         * and is not taught them; a list given to it is said, once,
         * rather than silently doing nothing.
         */
        accept = (const gchar * const *)lc_config_get_channel_string_list(
            config, "matrix", "accept_invites_from");
        if (accept != NULL && accept[0] != NULL)
            g_message("matrix-channel: accept_invites_from is read only by "
                      "the matrix-glib channel (backend: matrix-glib); the "
                      "libsoup channel joins no invite and answers no knock");
        return lc_matrix_channel_new_from_config(config, config_path, error);
    }

    /*
     * Encryption (or the matrix-glib channel by name) was asked for.  It
     * is never quietly replaced by the libsoup channel: that one cannot
     * read an encrypted room, and an agent that is deaf in its rooms with
     * no error anywhere is worse than one that refuses to start its
     * Matrix channel.
     */
    if (backend_factory == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_UNSUPPORTED,
                    "channels.matrix asks for the matrix-glib channel "
                    "(encryption: true or backend: matrix-glib), and this "
                    "libreclaw does not carry it.  It is linked only into "
                    "the standalone libreclaw executable built with "
                    "MATRIX_GLIB=1; a host that embeds libreclaw "
                    "(clawtilla's embedded runtime, cmacs) never links "
                    "matrix-glib or SQLCipher.  Run this agent as a "
                    "libreclaw process (clawtilla: runtime: process) built "
                    "with MATRIX_GLIB=1, or turn encryption off.");
        return NULL;
    }

    return backend_factory(config, config_path, backend_factory_data, error);
}

GStrv
lc_matrix_backend_config_room_ids(LcConfig *config)
{
    GPtrArray *room_cfgs;
    GStrv room_ids;
    guint i;

    g_return_val_if_fail(config != NULL, NULL);

    room_cfgs = lc_config_get_matrix_room_configs(config);
    if (room_cfgs == NULL || room_cfgs->len == 0)
        return NULL;

    room_ids = g_new0(gchar *, room_cfgs->len + 1);
    for (i = 0; i < room_cfgs->len; i++) {
        LcRoomConfig *rc = (LcRoomConfig *)g_ptr_array_index(room_cfgs, i);

        room_ids[i] = g_strdup(lc_room_config_get_room_id(rc));
    }
    return room_ids;
}

gchar *
lc_matrix_backend_expand_home(const gchar *path)
{
    g_return_val_if_fail(path != NULL, NULL);

    if (path[0] == '~' && (path[1] == '/' || path[1] == '\0'))
        return g_build_filename(g_get_home_dir(), path + 1, NULL);
    return g_strdup(path);
}
