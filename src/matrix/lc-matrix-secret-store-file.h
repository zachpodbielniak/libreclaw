/*
 * lc-matrix-secret-store-file.h - Headless MatrixSecretStore sealed with a key
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Only built with MATRIX_GLIB=1 (VENTURE #473).  A daemon has no Secret
 * Service session, and matrix-glib's only headless store derives its key
 * with scrypt N=2^17 (about 128 MiB and real CPU per open, per agent).
 * This one is keyed by the agent's random 32-byte root key instead, so
 * opening it costs one HKDF.
 */

#ifndef LC_MATRIX_SECRET_STORE_FILE_H
#define LC_MATRIX_SECRET_STORE_FILE_H

#include <gio/gio.h>
#include <matrix-glib.h>

G_BEGIN_DECLS

/**
 * LC_MATRIX_SECRET_FILE_VERSION:
 *
 * Format version of the secret files #LcMatrixSecretStoreFile writes.
 */
#define LC_MATRIX_SECRET_FILE_VERSION (1)

#define LC_TYPE_MATRIX_SECRET_STORE_FILE (lc_matrix_secret_store_file_get_type())

G_DECLARE_FINAL_TYPE(LcMatrixSecretStoreFile, lc_matrix_secret_store_file, LC, MATRIX_SECRET_STORE_FILE, GObject)

/**
 * lc_matrix_secret_store_file_new:
 * @directory: the secrets directory; created 0700 if missing, its last
 *   component must not be a symlink
 * @key: 32 random bytes; the store derives its own keys from them and
 *   keeps no copy of @key
 * @error: return location for a #GError
 *
 * Opens the store and checks @key against the store's key-check file
 * (written on first use), so a wrong key fails here rather than at the
 * first lookup.
 *
 * Blocking I/O: call it from a worker thread.  The store's own
 * #MatrixSecretStore operations run on worker threads by themselves.
 *
 * Returns: (transfer full) (nullable): the store, or %NULL with @error set
 */
LcMatrixSecretStoreFile *
lc_matrix_secret_store_file_new(
    const gchar  *directory,
    GBytes       *key,
    GError      **error
);

/**
 * lc_matrix_secret_store_file_new_at:
 * @parent_fd: an open directory, opened without following symlinks
 * @name: the secrets directory's name in @parent_fd (one component)
 * @key: 32 random bytes
 * @error: return location for a #GError
 *
 * As lc_matrix_secret_store_file_new(), relative to @parent_fd: no path
 * is walked again after the caller's O_NOFOLLOW walk.  @parent_fd stays
 * the caller's.  Blocking I/O: worker threads only.
 *
 * Returns: (transfer full) (nullable): the store, or %NULL with @error set
 */
LcMatrixSecretStoreFile *
lc_matrix_secret_store_file_new_at(
    gint          parent_fd,
    const gchar  *name,
    GBytes       *key,
    GError      **error
);

G_END_DECLS

#endif /* LC_MATRIX_SECRET_STORE_FILE_H */
