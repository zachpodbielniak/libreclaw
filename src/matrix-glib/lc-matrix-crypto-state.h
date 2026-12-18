/*
 * lc-matrix-crypto-state.h - An agent's Matrix store and secret store
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * The API VENTURE #473 provides (wildebuild): the per-agent crypto store,
 * its store key and the headless secret store.  Until #473 lands on
 * epic/467-libreclaw this tree builds lc-matrix-crypto-state-stub.c
 * behind exactly these declarations, which keeps nothing across a
 * restart.  The matrix-glib channel (VENTURE #472) calls only these.
 *
 * Built only into the libreclaw executable with MATRIX_GLIB=1.
 */

#pragma once

#include <gio/gio.h>
#include <matrix-glib.h>

G_BEGIN_DECLS

/**
 * lc_matrix_crypto_state_open_async:
 * @state_dir: the directory the agent's state lives under
 * @agent_id: the agent, which names its store inside @state_dir
 * @cancellable: (nullable): a #GCancellable
 * @callback: called on the thread-default main context of the caller
 * @user_data: data for @callback
 *
 * Opens (creating on first use) the agent's Matrix store and the secret
 * store that holds its keys.  All file and key work happens off the
 * caller's main context.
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
 * @result: the #GAsyncResult
 * @store: (out) (transfer full): the agent's #MatrixStore
 * @secrets: (out) (transfer full): the agent's #MatrixSecretStore
 * @error: return location for a #GError
 *
 * Returns: %TRUE with both out parameters set, or %FALSE with @error set
 */
gboolean
lc_matrix_crypto_state_open_finish(
    GAsyncResult       *result,
    MatrixStore       **store,
    MatrixSecretStore **secrets,
    GError            **error
);

/**
 * lc_matrix_crypto_state_remove:
 * @state_dir: the directory the agent's state lives under
 * @agent_id: the agent
 * @error: return location for a #GError
 *
 * Deletes the agent's store and keys.  File I/O: never on a main loop.
 *
 * Returns: %TRUE when nothing is left
 */
gboolean
lc_matrix_crypto_state_remove(
    const gchar  *state_dir,
    const gchar  *agent_id,
    GError      **error
);

G_END_DECLS
