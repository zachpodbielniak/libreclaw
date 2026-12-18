/*
 * lc-matrix-crypto-state-stub.c - Stand-in for VENTURE #473
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * STUB.  VENTURE #473 (wildebuild) provides the real per-agent crypto
 * store behind lc-matrix-crypto-state.h; this file goes away when that
 * lands on epic/467-libreclaw.  It hands out an in-memory store and an
 * in-memory secret store, so a device's keys, its Olm and Megolm sessions
 * and the sync position are all lost when the process exits: every start
 * is a new device and an initial sync.  Good enough for the channel's
 * tests and for nothing else, which is why it says so once per process.
 */

#include "matrix-glib/lc-matrix-crypto-state.h"

/* Holds the two stores a finished open hands back. */
typedef struct {
    MatrixStore       *store;
    MatrixSecretStore *secrets;
} CryptoState;

static void
crypto_state_free(gpointer data)
{
    CryptoState *state = data;

    g_clear_object(&state->store);
    g_clear_object(&state->secrets);
    g_free(state);
}

void
lc_matrix_crypto_state_open_async(
    const gchar         *state_dir,
    const gchar         *agent_id,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    static gsize warned = 0;
    g_autoptr(GTask) task = NULL;
    CryptoState *state;

    (void)state_dir;

    task = g_task_new(NULL, cancellable, callback, user_data);
    g_task_set_source_tag(task, lc_matrix_crypto_state_open_async);

    if (g_once_init_enter(&warned)) {
        g_message("matrix-glib: the crypto state is a stub (VENTURE #473): "
                  "agent '%s' keeps no Matrix keys or sync position across "
                  "a restart", agent_id != NULL ? agent_id : "(none)");
        g_once_init_leave(&warned, 1);
    }

    /* Nothing to read, so nothing to move off the caller's context. */
    state = g_new0(CryptoState, 1);
    state->store   = MATRIX_STORE(matrix_store_memory_new());
    state->secrets = MATRIX_SECRET_STORE(matrix_secret_store_memory_new());
    g_task_return_pointer(task, state, crypto_state_free);
}

gboolean
lc_matrix_crypto_state_open_finish(
    GAsyncResult       *result,
    MatrixStore       **store,
    MatrixSecretStore **secrets,
    GError            **error
){
    CryptoState *state;

    g_return_val_if_fail(g_task_is_valid(result, NULL), FALSE);

    state = g_task_propagate_pointer(G_TASK(result), error);
    if (state == NULL)
        return FALSE;

    *store   = g_steal_pointer(&state->store);
    *secrets = g_steal_pointer(&state->secrets);
    crypto_state_free(state);
    return TRUE;
}

gboolean
lc_matrix_crypto_state_remove(
    const gchar  *state_dir,
    const gchar  *agent_id,
    GError      **error
){
    (void)state_dir;
    (void)agent_id;
    (void)error;

    /* The stub keeps nothing on disk. */
    return TRUE;
}
