/*
 * lc-matrix-tools.h - Acting in Matrix on an agent's behalf: send,
 *                     rooms, history, media down and up, react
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
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/**
 * LC_MATRIX_TOOLS_MAX_BODY_BYTES:
 *
 * The longest `body` a `send` takes, in bytes of UTF-8.  A Matrix event
 * is at most 65536 bytes with its HTML rendering beside the body, so a
 * longer one would be refused by the homeserver after the fact.
 *
 * Since: 0.44.0
 */
#define LC_MATRIX_TOOLS_MAX_BODY_BYTES     (32768)

/**
 * LC_MATRIX_TOOLS_MAX_MENTIONS:
 *
 * The most user ids one `send` may mention.
 *
 * Since: 0.44.0
 */
#define LC_MATRIX_TOOLS_MAX_MENTIONS       (32)

/**
 * LC_MATRIX_TOOLS_HISTORY_DEFAULT:
 *
 * How many messages a `history` without `limit` returns.
 *
 * Since: 0.44.0
 */
#define LC_MATRIX_TOOLS_HISTORY_DEFAULT    (20)

/**
 * LC_MATRIX_TOOLS_HISTORY_MAX:
 *
 * The largest `limit` a `history` takes.
 *
 * Since: 0.44.0
 */
#define LC_MATRIX_TOOLS_HISTORY_MAX        (50)

/**
 * LC_MATRIX_TOOLS_HISTORY_BODY_MAX:
 *
 * The most bytes of one message's body a `history` returns; a longer
 * body is cut on a character boundary and marked `body_truncated`, so
 * an answer stays far below the link's frame limit.
 *
 * Since: 0.44.0
 */
#define LC_MATRIX_TOOLS_HISTORY_BODY_MAX   (8192)

/**
 * LC_MATRIX_TOOLS_ROOMS_MAX:
 *
 * The most rooms a `rooms` lists; past it the answer says `truncated`.
 *
 * Since: 0.44.0
 */
#define LC_MATRIX_TOOLS_ROOMS_MAX          (500)

/**
 * LC_MATRIX_TOOLS_DEFAULT_MAX_BYTES:
 *
 * The size cap of a `media_download` or `media_upload` that names no
 * `max_bytes`: 50 MiB.
 *
 * Since: 0.44.0
 */
#define LC_MATRIX_TOOLS_DEFAULT_MAX_BYTES  (G_GUINT64_CONSTANT(50) * 1024 * 1024)

/**
 * LC_MATRIX_TOOLS_LIMIT_MAX_BYTES:
 *
 * The largest `max_bytes` accepted: 100 MiB, matrix-glib's own media
 * limit.  A file is held in memory whole while it crosses.
 *
 * Since: 0.44.0
 */
#define LC_MATRIX_TOOLS_LIMIT_MAX_BYTES    (G_GUINT64_CONSTANT(100) * 1024 * 1024)

/**
 * LC_MATRIX_TOOLS_ERROR:
 *
 * The error domain of #LcMatrixTools.
 *
 * Since: 0.44.0
 */
#define LC_MATRIX_TOOLS_ERROR (lc_matrix_tools_error_quark())
GQuark lc_matrix_tools_error_quark(void);

/**
 * LcMatrixToolsError:
 * @LC_MATRIX_TOOLS_ERROR_UNSUPPORTED: the agent has no Matrix channel
 *   that can act (not the matrix-glib backend)
 * @LC_MATRIX_TOOLS_ERROR_INVALID: an unknown action, or a missing or
 *   malformed member
 * @LC_MATRIX_TOOLS_ERROR_NOT_CONNECTED: the Matrix channel is not
 *   connected
 * @LC_MATRIX_TOOLS_ERROR_UNKNOWN_ROOM: no such room: an id the account
 *   never saw, or an alias that resolves to nothing
 * @LC_MATRIX_TOOLS_ERROR_NOT_JOINED: the room exists, but the account
 *   has not joined it (invited, left, banned)
 * @LC_MATRIX_TOOLS_ERROR_NO_DM: a user id with no direct chat, and the
 *   request did not allow making one
 * @LC_MATRIX_TOOLS_ERROR_NOT_FOUND: no such event, or the event carries
 *   no media, or it could not be decrypted
 * @LC_MATRIX_TOOLS_ERROR_TOO_LARGE: the file is larger than the cap
 * @LC_MATRIX_TOOLS_ERROR_PATH_REFUSED: a path outside the root the
 *   request named, through a symbolic link, or not a regular file
 * @LC_MATRIX_TOOLS_ERROR_EXISTS: the download's target exists and the
 *   request did not allow overwriting it
 * @LC_MATRIX_TOOLS_ERROR_FAILED: the homeserver, the crypto layer or
 *   the file system refused
 *
 * Why a Matrix tool call failed.  lc_matrix_tools_error_reason() names
 * each for the wire.
 *
 * Since: 0.44.0
 */
typedef enum {
    LC_MATRIX_TOOLS_ERROR_UNSUPPORTED,
    LC_MATRIX_TOOLS_ERROR_INVALID,
    LC_MATRIX_TOOLS_ERROR_NOT_CONNECTED,
    LC_MATRIX_TOOLS_ERROR_UNKNOWN_ROOM,
    LC_MATRIX_TOOLS_ERROR_NOT_JOINED,
    LC_MATRIX_TOOLS_ERROR_NO_DM,
    LC_MATRIX_TOOLS_ERROR_NOT_FOUND,
    LC_MATRIX_TOOLS_ERROR_TOO_LARGE,
    LC_MATRIX_TOOLS_ERROR_PATH_REFUSED,
    LC_MATRIX_TOOLS_ERROR_EXISTS,
    LC_MATRIX_TOOLS_ERROR_FAILED
} LcMatrixToolsError;

/**
 * lc_matrix_tools_error_reason:
 * @error: (nullable): an error
 *
 * The wire name of @error: `unsupported`, `invalid`, `not_connected`,
 * `unknown_room`, `not_joined`, `no_dm`, `not_found`, `too_large`,
 * `path_refused`, `exists` or `failed` (also for any error outside
 * %LC_MATRIX_TOOLS_ERROR, and for %NULL).
 *
 * Returns: (transfer none): the reason
 *
 * Since: 0.44.0
 */
const gchar *
lc_matrix_tools_error_reason(const GError *error);

/**
 * lc_matrix_tools_action_is_valid:
 * @action: (nullable): a candidate action
 *
 * Returns: %TRUE for `send`, `rooms`, `history`, `media_download`,
 *   `media_upload` and `react`
 *
 * Since: 0.44.0
 */
gboolean
lc_matrix_tools_action_is_valid(const gchar *action);

/* ========================================================================= */
/* Files: confined to the root a request names                               */
/* ========================================================================= */

/**
 * lc_matrix_tools_sanitize_filename:
 * @raw: (nullable): a name somebody else chose (an attachment's)
 *
 * One path component made from @raw: its last `/`-separated part, with
 * control characters, `\` and leading dots removed, at most 128 bytes
 * of UTF-8.  Never empty, never `.` or `..`: `attachment` instead.
 *
 * Returns: (transfer full): the name
 *
 * Since: 0.44.0
 */
gchar *
lc_matrix_tools_sanitize_filename(const gchar *raw);

/**
 * lc_matrix_tools_resolve_source:
 * @root: the directory the request may read from
 * @path: the file, absolute or relative to @root
 * @error: return location for a #GError
 *
 * Canonicalises @root and @path (every symbolic link resolved) and
 * checks that the file is a regular file at or below @root.  Refuses a
 * relative @root and a @root of `/` (%LC_MATRIX_TOOLS_ERROR_INVALID),
 * and anything outside @root, a missing file or a directory
 * (%LC_MATRIX_TOOLS_ERROR_PATH_REFUSED).
 *
 * Blocking: it reads the file system.  Call it on a worker.
 *
 * Returns: (transfer full) (nullable): the canonical path, or %NULL
 *   with @error set
 *
 * Since: 0.44.0
 */
gchar *
lc_matrix_tools_resolve_source(
    const gchar  *root,
    const gchar  *path,
    GError      **error
);

/**
 * lc_matrix_tools_resolve_target:
 * @root: the directory the request may write in
 * @path: (nullable): where to write, absolute or relative to @root; an
 *   existing directory (or %NULL, for @root itself) takes @fallback_name
 * @fallback_name: (nullable): the name to use in a directory, sanitised
 *   with lc_matrix_tools_sanitize_filename()
 * @out_dir: (out) (transfer full): the canonical directory
 * @out_name: (out) (transfer full): the file's name in it
 * @error: return location for a #GError
 *
 * Decides where a download goes: a directory that canonicalises to
 * @root or below it, and a single path component.  The file itself is
 * not looked at; lc_matrix_tools_write_file() creates it without
 * following a link.  Refuses as lc_matrix_tools_resolve_source() does.
 *
 * Blocking: call it on a worker.
 *
 * Returns: %TRUE with both out values set, or %FALSE with @error set
 *
 * Since: 0.44.0
 */
gboolean
lc_matrix_tools_resolve_target(
    const gchar  *root,
    const gchar  *path,
    const gchar  *fallback_name,
    gchar       **out_dir,
    gchar       **out_name,
    GError      **error
);

/**
 * lc_matrix_tools_read_file:
 * @canonical: a path from lc_matrix_tools_resolve_source()
 * @max_bytes: the largest size accepted
 * @error: return location for a #GError
 *
 * Opens @canonical without following a link, checks it is a regular
 * file of at most @max_bytes (%LC_MATRIX_TOOLS_ERROR_TOO_LARGE, before
 * anything is read) and reads it whole, never more than @max_bytes.
 *
 * Blocking: call it on a worker.
 *
 * Returns: (transfer full) (nullable): the contents, or %NULL with
 *   @error set
 *
 * Since: 0.44.0
 */
GBytes *
lc_matrix_tools_read_file(
    const gchar  *canonical,
    guint64       max_bytes,
    GError      **error
);

/**
 * lc_matrix_tools_write_file:
 * @root: the directory the request may write in
 * @dir: a directory from lc_matrix_tools_resolve_target()
 * @name: a single path component in it
 * @data: what to write
 * @overwrite: whether an existing file of that name is replaced
 * @error: return location for a #GError
 *
 * Writes @data as @dir/@name: into a new temporary file in @dir, made
 * without following a link, then renamed over the name -- refusing an
 * existing one (%LC_MATRIX_TOOLS_ERROR_EXISTS) unless @overwrite.  @dir
 * is opened once, not followed through a link, and checked again to
 * still be inside @root after it was opened, so a directory swapped for
 * a link after it was resolved is refused rather than written through.
 *
 * Blocking: call it on a worker.
 *
 * Returns: (transfer full) (nullable): the path written, or %NULL with
 *   @error set
 *
 * Since: 0.44.0
 */
gchar *
lc_matrix_tools_write_file(
    const gchar  *root,
    const gchar  *dir,
    const gchar  *name,
    GBytes       *data,
    gboolean      overwrite,
    GError      **error
);

/**
 * lc_matrix_tools_msgtype_for_mime:
 * @mime: (nullable): a MIME type
 *
 * Returns: (transfer none): `m.image`, `m.audio`, `m.video` for those
 *   families, `m.file` for anything else
 *
 * Since: 0.44.0
 */
const gchar *
lc_matrix_tools_msgtype_for_mime(const gchar *mime);

/* ========================================================================= */
/* LcMatrixTools                                                             */
/* ========================================================================= */

#define LC_TYPE_MATRIX_TOOLS (lc_matrix_tools_get_type())
G_DECLARE_INTERFACE(LcMatrixTools, lc_matrix_tools, LC, MATRIX_TOOLS, GObject)

/**
 * LcMatrixToolsInterface:
 * @parent_iface: the parent interface
 * @call_async: runs one action
 * @call_finish: finishes @call_async
 *
 * A Matrix channel that can act on its account's behalf when asked:
 * send a message, list its rooms, read a room's history, download and
 * upload media, react (VENTURE #735).  Today the matrix-glib channel,
 * which only the libreclaw executable links; the agent's own process
 * owns its client, its store and its keys, so the work is done there
 * and the daemon asks over the clawtilla link (`matrix.tool`,
 * docs/bridge.org).
 *
 * A request is the frame's payload, a JSON object with `action` and the
 * action's members; an answer is a JSON object of the answer's members.
 * The interface decides nothing about whether the action is allowed --
 * which rooms, whether at all -- that is the caller's.  It does keep
 * files where the request says: nothing is read or written outside the
 * request's `root`.  Every call returns at once and finishes on the
 * channel's main context; file I/O and media encryption run on workers.
 * Nothing in an answer or a log carries a credential.
 *
 * Since: 0.44.0
 */
struct _LcMatrixToolsInterface {
    GTypeInterface parent_iface;

    void         (*call_async)  (LcMatrixTools      *self,
                                 JsonObject         *request,
                                 GCancellable       *cancellable,
                                 GAsyncReadyCallback callback,
                                 gpointer            user_data);
    JsonObject * (*call_finish) (LcMatrixTools *self,
                                 GAsyncResult  *result,
                                 GError       **error);

    /*< private >*/
    gpointer _reserved[6];
};

/**
 * lc_matrix_tools_call_async:
 * @self: a #LcMatrixTools
 * @request: the request: `action` and its members (docs/bridge.org,
 *   "Matrix tools"); referenced, not copied
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the result
 * @user_data: data for @callback
 *
 * Runs one action.  An unknown `action` finishes with
 * %LC_MATRIX_TOOLS_ERROR_INVALID without reaching the implementation.
 *
 * Since: 0.44.0
 */
void
lc_matrix_tools_call_async(
    LcMatrixTools      *self,
    JsonObject         *request,
    GCancellable       *cancellable,
    GAsyncReadyCallback callback,
    gpointer            user_data
);

/**
 * lc_matrix_tools_call_finish:
 * @self: a #LcMatrixTools
 * @result: the #GAsyncResult
 * @error: return location for a #GError, in %LC_MATRIX_TOOLS_ERROR
 *
 * Returns: (transfer full) (nullable): the answer's members, or %NULL
 *   with @error set
 *
 * Since: 0.44.0
 */
JsonObject *
lc_matrix_tools_call_finish(
    LcMatrixTools *self,
    GAsyncResult  *result,
    GError       **error
);

G_END_DECLS
