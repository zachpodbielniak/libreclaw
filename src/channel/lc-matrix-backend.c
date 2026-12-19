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

#include <string.h>

G_DEFINE_INTERFACE(LcMatrixBackend, lc_matrix_backend, G_TYPE_OBJECT)

static void
lc_matrix_backend_default_init(LcMatrixBackendInterface *iface)
{
    (void)iface;
}

/* ========================================================================= */
/* Matrix ids                                                                */
/*                                                                           */
/* liblc never links matrix-glib (see the top of the file), so the id rules  */
/* a room request is checked against live here.  They are matrix-glib's     */
/* (core/matrix-ids.c): the channel's matrix-glib checks the same request    */
/* again before anything is sent.                                            */
/* ========================================================================= */

/* The longest user or room id the spec allows, in bytes. */
#define MATRIX_ID_MAX_LEN (255)

/* A DNS name: labels of letters, digits and '-', joined by '.'. */
static gboolean
is_dns_name(
    const gchar *name,
    gsize        len
){
    gsize i;
    gsize label = 0;

    if (len == 0 || len > 253)
        return FALSE;
    for (i = 0; i < len; i++) {
        gchar c = name[i];

        if (c == '.') {
            if (label == 0)
                return FALSE;
            label = 0;
            continue;
        }
        if (!g_ascii_isalnum(c) && c != '-')
            return FALSE;
        if (++label > 63)
            return FALSE;
    }
    return label > 0;
}

/* An IPv6 literal between brackets: hex digits, ':' and '.' only. */
static gboolean
is_ipv6_literal(
    const gchar *name,
    gsize        len
){
    gsize i;

    if (len < 4 || name[0] != '[' || name[len - 1] != ']' || len > 47)
        return FALSE;
    for (i = 1; i + 1 < len; i++) {
        gchar c = name[i];

        if (!g_ascii_isxdigit(c) && c != ':' && c != '.')
            return FALSE;
    }
    return TRUE;
}

/*
 * A server name: a host (a DNS name, which also covers an IPv4 address,
 * or a bracketed IPv6 literal) and an optional ":port" of 1-5 digits no
 * larger than 65535.
 */
static gboolean
is_server_name(const gchar *server)
{
    const gchar *port;
    gsize host_len;

    if (server == NULL || server[0] == '\0')
        return FALSE;

    if (server[0] == '[') {
        const gchar *close = strchr(server, ']');

        if (close == NULL)
            return FALSE;
        host_len = (gsize)(close - server) + 1;
        port = server[host_len] == ':' ? server + host_len + 1 : NULL;
        if (port == NULL && server[host_len] != '\0')
            return FALSE;
        if (!is_ipv6_literal(server, host_len))
            return FALSE;
    } else {
        const gchar *colon = strchr(server, ':');

        host_len = colon != NULL ? (gsize)(colon - server) : strlen(server);
        port = colon != NULL ? colon + 1 : NULL;
        if (!is_dns_name(server, host_len))
            return FALSE;
    }

    if (port != NULL) {
        gsize digits = strlen(port);
        guint64 value;
        gsize i;

        if (digits == 0 || digits > 5)
            return FALSE;
        for (i = 0; i < digits; i++)
            if (!g_ascii_isdigit(port[i]))
                return FALSE;
        value = g_ascii_strtoull(port, NULL, 10);
        if (value == 0 || value > 65535)
            return FALSE;
    }
    return TRUE;
}

gboolean
lc_matrix_backend_user_id_is_valid(const gchar *user_id)
{
    const gchar *colon;
    const gchar *p;
    gsize len;

    if (user_id == NULL || user_id[0] != '@')
        return FALSE;
    len = strnlen(user_id, MATRIX_ID_MAX_LEN + 1);
    if (len > MATRIX_ID_MAX_LEN)
        return FALSE;

    /* The localpart ends at the first ':' (it may not contain one). */
    colon = strchr(user_id + 1, ':');
    if (colon == NULL || colon == user_id + 1)
        return FALSE;
    for (p = user_id + 1; p < colon; p++)
        if (*p < 0x21 || *p > 0x7e)
            return FALSE;

    return is_server_name(colon + 1);
}

gboolean
lc_matrix_backend_room_id_is_valid(const gchar *room_id)
{
    const gchar *p;
    gsize len;

    if (room_id == NULL || room_id[0] != '!')
        return FALSE;
    len = strnlen(room_id, MATRIX_ID_MAX_LEN + 1);
    if (len < 2 || len > MATRIX_ID_MAX_LEN)
        return FALSE;
    for (p = room_id + 1; *p != '\0'; p++)
        if (*p < 0x21 || *p > 0x7e)
            return FALSE;
    return TRUE;
}

/* ========================================================================= */
/* LcMatrixBackendRoomRequest                                                 */
/* ========================================================================= */

struct _LcMatrixBackendRoomRequest
{
    gint      ref_count;
    GStrv     invitees;
    gchar    *name;
    gchar    *topic;
    gboolean  encrypted;
    gboolean  is_direct;
    gchar    *parent_space;
};

G_DEFINE_BOXED_TYPE(LcMatrixBackendRoomRequest, lc_matrix_backend_room_request,
                    lc_matrix_backend_room_request_ref,
                    lc_matrix_backend_room_request_unref)

/*
 * Bidirectional overrides and isolates (U+202A-202E, U+2066-2069) and
 * zero-width characters (U+200B-200F, U+FEFF): text that displays as
 * something other than what it says -- a name that reads "Ops" and
 * sorts, copies and matches as something else.
 */
static gboolean
is_deceptive_char(gunichar c)
{
    return (c >= 0x202a && c <= 0x202e) ||
           (c >= 0x2066 && c <= 0x2069) ||
           (c >= 0x200b && c <= 0x200f) ||
           c == 0xfeff;
}

/*
 * clean_text:
 *
 * Whether @text is 1..@max bytes of valid UTF-8 without control
 * characters, except the ones @allowed names (ASCII only), and without
 * bidi or zero-width characters (is_deceptive_char()).
 */
static gboolean
clean_text(
    const gchar *text,
    gsize        max,
    const gchar *allowed
){
    const gchar *p;
    gsize len;

    len = strnlen(text, max + 1);
    if (len == 0 || len > max || !g_utf8_validate(text, (gssize)len, NULL))
        return FALSE;
    for (p = text; *p != '\0'; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);

        if (is_deceptive_char(c))
            return FALSE;
        if (!g_unichar_iscntrl(c))
            continue;
        if (c < 0x80 && strchr(allowed, (gchar)c) != NULL)
            continue;
        return FALSE;
    }
    return TRUE;
}

LcMatrixBackendRoomRequest *
lc_matrix_backend_room_request_new(
    const gchar * const *invitees,
    GError             **error
){
    LcMatrixBackendRoomRequest *self;
    guint n;
    guint i;
    guint j;

    g_return_val_if_fail(error == NULL || *error == NULL, NULL);

    /*
     * Count first, without reading past the cap: a list of a million
     * entries is refused after LC_MATRIX_ROOM_MAX_INVITEES + 1 of them.
     */
    for (n = 0; invitees != NULL && invitees[n] != NULL; n++)
        if (n >= LC_MATRIX_ROOM_MAX_INVITEES)
            break;

    if (n == 0) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "invitees: at least one Matrix user id is "
                            "required");
        return NULL;
    }
    if (invitees[n] != NULL) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "invitees: at most %d people may be invited at once",
                    LC_MATRIX_ROOM_MAX_INVITEES);
        return NULL;
    }

    /* Every id well formed, and none twice. */
    for (i = 0; i < n; i++) {
        if (!lc_matrix_backend_user_id_is_valid(invitees[i])) {
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "invitees[%u]: not a Matrix user id "
                        "(@localpart:server)", i);
            return NULL;
        }
        for (j = 0; j < i; j++) {
            if (strcmp(invitees[i], invitees[j]) == 0) {
                g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "invitees[%u]: %s is listed twice", i,
                            invitees[i]);
                return NULL;
            }
        }
    }

    self = g_new0(LcMatrixBackendRoomRequest, 1);
    self->ref_count = 1;
    self->invitees = g_strdupv((gchar **)invitees);
    self->encrypted = TRUE;
    return self;
}

LcMatrixBackendRoomRequest *
lc_matrix_backend_room_request_ref(LcMatrixBackendRoomRequest *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    g_atomic_int_inc(&self->ref_count);
    return self;
}

void
lc_matrix_backend_room_request_unref(LcMatrixBackendRoomRequest *self)
{
    g_return_if_fail(self != NULL);

    if (!g_atomic_int_dec_and_test(&self->ref_count))
        return;
    g_strfreev(self->invitees);
    g_free(self->name);
    g_free(self->topic);
    g_free(self->parent_space);
    g_free(self);
}

gboolean
lc_matrix_backend_room_request_set_name(
    LcMatrixBackendRoomRequest *self,
    const gchar         *name,
    GError             **error
){
    g_return_val_if_fail(self != NULL, FALSE);

    if (name != NULL && !clean_text(name, LC_MATRIX_ROOM_MAX_NAME_LEN, "")) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "name: 1 to %d bytes of UTF-8 without control, "
                    "bidi or zero-width characters", LC_MATRIX_ROOM_MAX_NAME_LEN);
        return FALSE;
    }
    g_free(self->name);
    self->name = g_strdup(name);
    return TRUE;
}

gboolean
lc_matrix_backend_room_request_set_topic(
    LcMatrixBackendRoomRequest *self,
    const gchar         *topic,
    GError             **error
){
    g_return_val_if_fail(self != NULL, FALSE);

    if (topic != NULL &&
        !clean_text(topic, LC_MATRIX_ROOM_MAX_TOPIC_LEN, "\n\t"))
    {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "topic: 1 to %d bytes of UTF-8 without bidi or "
                    "zero-width characters, or control characters "
                    "other than newline and tab",
                    LC_MATRIX_ROOM_MAX_TOPIC_LEN);
        return FALSE;
    }
    g_free(self->topic);
    self->topic = g_strdup(topic);
    return TRUE;
}

void
lc_matrix_backend_room_request_set_encrypted(
    LcMatrixBackendRoomRequest *self,
    gboolean             encrypted
){
    g_return_if_fail(self != NULL);

    self->encrypted = encrypted ? TRUE : FALSE;
}

void
lc_matrix_backend_room_request_set_direct(
    LcMatrixBackendRoomRequest *self,
    gboolean             is_direct
){
    g_return_if_fail(self != NULL);

    self->is_direct = is_direct ? TRUE : FALSE;
}

gboolean
lc_matrix_backend_room_request_set_parent_space(
    LcMatrixBackendRoomRequest *self,
    const gchar         *space_id,
    GError             **error
){
    g_return_val_if_fail(self != NULL, FALSE);

    if (space_id != NULL && !lc_matrix_backend_room_id_is_valid(space_id)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "parent_space: not a Matrix room id (!opaque)");
        return FALSE;
    }
    g_free(self->parent_space);
    self->parent_space = g_strdup(space_id);
    return TRUE;
}

const gchar * const *
lc_matrix_backend_room_request_get_invitees(LcMatrixBackendRoomRequest *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return (const gchar * const *)self->invitees;
}

const gchar *
lc_matrix_backend_room_request_get_name(LcMatrixBackendRoomRequest *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->name;
}

const gchar *
lc_matrix_backend_room_request_get_topic(LcMatrixBackendRoomRequest *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->topic;
}

gboolean
lc_matrix_backend_room_request_get_encrypted(LcMatrixBackendRoomRequest *self)
{
    g_return_val_if_fail(self != NULL, TRUE);

    return self->encrypted;
}

gboolean
lc_matrix_backend_room_request_get_direct(LcMatrixBackendRoomRequest *self)
{
    g_return_val_if_fail(self != NULL, FALSE);

    return self->is_direct;
}

const gchar *
lc_matrix_backend_room_request_get_parent_space(LcMatrixBackendRoomRequest *self)
{
    g_return_val_if_fail(self != NULL, NULL);

    return self->parent_space;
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
lc_matrix_backend_create_room_async(
    LcMatrixBackend     *self,
    LcMatrixBackendRoomRequest *request,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    LcMatrixBackendInterface *iface;

    g_return_if_fail(LC_IS_MATRIX_BACKEND(self));
    g_return_if_fail(request != NULL);

    iface = LC_MATRIX_BACKEND_GET_IFACE(self);
    if (iface->create_room_async == NULL || iface->create_room_finish == NULL)
    {
        /* The libsoup channel: say so, rather than pretend. */
        g_task_report_new_error(self, callback, user_data,
                                lc_matrix_backend_create_room_async,
                                LC_ERROR, LC_ERROR_UNSUPPORTED,
                                "this Matrix channel cannot create rooms; "
                                "the matrix-glib channel can "
                                "(channels.matrix.backend: matrix-glib)");
        return;
    }
    iface->create_room_async(self, request, cancellable, callback, user_data);
}

gchar *
lc_matrix_backend_create_room_finish(
    LcMatrixBackend  *self,
    GAsyncResult     *result,
    GStrv            *out_warnings,
    GError          **error
){
    LcMatrixBackendInterface *iface;

    g_return_val_if_fail(LC_IS_MATRIX_BACKEND(self), NULL);

    if (out_warnings != NULL)
        *out_warnings = NULL;

    /* The refusal reported by lc_matrix_backend_create_room_async(). */
    if (g_async_result_is_tagged(result, lc_matrix_backend_create_room_async))
        return g_task_propagate_pointer(G_TASK(result), error);

    iface = LC_MATRIX_BACKEND_GET_IFACE(self);
    g_return_val_if_fail(iface->create_room_finish != NULL, NULL);
    return iface->create_room_finish(self, result, out_warnings, error);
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
