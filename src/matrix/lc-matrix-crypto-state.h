/*
 * lc-matrix-crypto-state.h - Per-agent Matrix E2EE state on disk
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Only built with MATRIX_GLIB=1, and only into liblc-matrix-1.0.a, which
 * the standalone `libreclaw` executable links.  liblc-1.0 never
 * references this file, so an embedded host (clawtilla, cmacs) never
 * pulls matrix-glib or SQLCipher into its link (VENTURE #473, design in
 * docs/design/sqlcipher-sqlite.org, option 3).
 *
 * One agent's encrypted Matrix state lives in one directory:
 *
 *   <state_dir>/agents/<agent_id>/matrix/          0700
 *       store.key       0600  32 random bytes (getrandom(2)), the root key
 *       store.db        SQLCipher MatrixStore (+ -wal, -shm)
 *       secrets/        0700  LcMatrixSecretStoreFile, one 0600 file per secret
 *
 * Every function that touches the disk runs on a worker thread.  The
 * async calls may be made from the main loop; the sync remove may not.
 */

#ifndef LC_MATRIX_CRYPTO_STATE_H
#define LC_MATRIX_CRYPTO_STATE_H

#include <gio/gio.h>
#include <matrix-glib.h>

#include "libreclaw.h"

G_BEGIN_DECLS

/**
 * LC_MATRIX_CRYPTO_POLICY_KEY:
 *
 * The key under `channels.matrix` that sets who receives the room keys of
 * the agent's messages: `verified` (the default, strict: only devices the
 * agent verified), `cross_signed` (also devices their owner
 * cross-signed) or `all` (every device that is not blocked).  The one
 * key for that policy; see lc_matrix_crypto_state_policy_from_config().
 */
#define LC_MATRIX_CRYPTO_POLICY_KEY "encryption_share"

#define LC_TYPE_MATRIX_CRYPTO_STATE (lc_matrix_crypto_state_get_type())

G_DECLARE_FINAL_TYPE(LcMatrixCryptoState, lc_matrix_crypto_state, LC, MATRIX_CRYPTO_STATE, GObject)

/**
 * lc_matrix_crypto_state_open_async:
 * @state_dir: absolute path of the agent state root (never HOME)
 * @agent_id: the agent id: one path component, [A-Za-z0-9._-], no leading dot
 * @cancellable: (nullable): a #GCancellable
 * @callback: called on the caller's thread-default main context
 * @user_data: data for @callback
 *
 * Opens, creating on first use, the agent's Matrix crypto directory, its
 * root key, the SQLCipher #MatrixStore and the file #MatrixSecretStore.
 * All of it runs on a worker thread.
 */
void
lc_matrix_crypto_state_open_async(
    const gchar         *state_dir,
    const gchar         *agent_id,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

/**
 * lc_matrix_crypto_state_open_finish:
 * @result: the #GAsyncResult given to the callback
 * @error: return location for a #GError
 *
 * Finishes lc_matrix_crypto_state_open_async().  A wrong root key, a key
 * file that is not 0600 or not owned by this user, or a symlink anywhere
 * under `agents/<id>/matrix` fails here.
 *
 * Returns: (transfer full) (nullable): the opened state
 */
LcMatrixCryptoState *
lc_matrix_crypto_state_open_finish(
    GAsyncResult  *result,
    GError       **error
);

/**
 * lc_matrix_crypto_state_get_store:
 * @self: an #LcMatrixCryptoState
 *
 * Returns: (transfer none): the agent's SQLCipher #MatrixStore
 */
MatrixStore *
lc_matrix_crypto_state_get_store(LcMatrixCryptoState *self);

/**
 * lc_matrix_crypto_state_get_secret_store:
 * @self: an #LcMatrixCryptoState
 *
 * Returns: (transfer none): the agent's headless #MatrixSecretStore
 */
MatrixSecretStore *
lc_matrix_crypto_state_get_secret_store(LcMatrixCryptoState *self);

/**
 * lc_matrix_crypto_state_get_directory:
 * @self: an #LcMatrixCryptoState
 *
 * Returns: (transfer none): `<state_dir>/agents/<id>/matrix`
 */
const gchar *
lc_matrix_crypto_state_get_directory(LcMatrixCryptoState *self);

/**
 * lc_matrix_crypto_state_get_device_display_name:
 * @self: an #LcMatrixCryptoState
 *
 * Returns: (transfer none): `clawtilla (<agent_id>)`, the
 *   initial_device_display_name to log in with
 */
const gchar *
lc_matrix_crypto_state_get_device_display_name(LcMatrixCryptoState *self);

/**
 * lc_matrix_crypto_state_policy_from_config:
 * @config: (nullable): the agent's #LcConfig
 * @error: return location for a #GError
 *
 * Builds the key-sharing policy from `channels.matrix.encryption_share`
 * (#LC_MATRIX_CRYPTO_POLICY_KEY; default `verified`).  Any other value is
 * refused with %LC_ERROR_CONFIG_INVALID rather than guessed at: guessing
 * wider would hand room keys to devices nobody vouched for.  Reads only
 * the parsed config: no I/O.
 *
 * Returns: (transfer full) (nullable): a new #MatrixCryptoPolicy, or
 *   %NULL with @error set
 */
MatrixCryptoPolicy *
lc_matrix_crypto_state_policy_from_config(
    LcConfig  *config,
    GError   **error
);

/**
 * lc_matrix_crypto_state_remove_async:
 * @state_dir: absolute path of the agent state root
 * @agent_id: the agent id
 * @cancellable: (nullable): a #GCancellable
 * @callback: called on the caller's thread-default main context
 * @user_data: data for @callback
 *
 * lc_matrix_crypto_state_remove() on a worker thread, for agent deletion
 * from the main loop.
 */
void
lc_matrix_crypto_state_remove_async(
    const gchar         *state_dir,
    const gchar         *agent_id,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

/**
 * lc_matrix_crypto_state_remove_finish:
 * @result: the #GAsyncResult given to the callback
 * @error: return location for a #GError
 *
 * Returns: %TRUE when nothing of the agent's crypto state is left
 */
gboolean
lc_matrix_crypto_state_remove_finish(
    GAsyncResult  *result,
    GError       **error
);

/**
 * lc_matrix_crypto_state_remove:
 * @state_dir: absolute path of the agent state root
 * @agent_id: the agent id
 * @error: return location for a #GError
 *
 * Deletes `<state_dir>/agents/<id>/matrix` and everything in it, without
 * following symlinks; the root key file is overwritten with zeros first
 * (best effort: a copy-on-write filesystem may keep the old blocks).
 * Close every #LcMatrixCryptoState of the agent first.  Removing state
 * that does not exist succeeds.
 *
 * Blocking I/O: call it from a worker thread, never from a thread that
 * owns the default #GMainContext (that is refused).
 *
 * Returns: %TRUE when nothing of the agent's crypto state is left
 */
gboolean
lc_matrix_crypto_state_remove(
    const gchar  *state_dir,
    const gchar  *agent_id,
    GError      **error
);

/*
 * lc_matrix_crypto_state_test_ignore_flock:
 * @ignore: %TRUE to take every lock without flock()
 *
 * Test seam (VENTURE #605): what NFS does to flock() within a process --
 * a second open of the same state in the same process gets the lock --
 * so a test can show the process's own set still refuses it.
 */
void lc_matrix_crypto_state_test_ignore_flock(gboolean ignore);

G_END_DECLS

#endif /* LC_MATRIX_CRYPTO_STATE_H */
