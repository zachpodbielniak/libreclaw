/*
 * lc-guardian-manager.h - Guardian evaluation orchestrator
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

G_BEGIN_DECLS

#define LC_TYPE_GUARDIAN_MANAGER (lc_guardian_manager_get_type())

G_DECLARE_FINAL_TYPE(LcGuardianManager, lc_guardian_manager,
                     LC, GUARDIAN_MANAGER, GObject)

/**
 * lc_guardian_manager_new:
 * @config: the guardian configuration
 *
 * Creates a new manager and instantiates the appropriate guardians
 * (constraint guardian, model guardian, or both) based on @config.
 *
 * Returns: (transfer full): a new #LcGuardianManager
 */
LcGuardianManager *
lc_guardian_manager_new(const LcGuardianConfig *config);

/**
 * lc_guardian_manager_evaluate_async:
 * @self: an #LcGuardianManager
 * @message: the message text to evaluate
 * @sender: (nullable): sender identifier
 * @room_id: (nullable): room/channel identifier
 * @cancellable: (nullable): a #GCancellable
 * @callback: callback when all guardians complete
 * @user_data: data for @callback
 *
 * Runs all configured guardians in parallel. The merged result is
 * available via lc_guardian_manager_evaluate_finish().
 */
void
lc_guardian_manager_evaluate_async(
    LcGuardianManager   *self,
    const gchar         *message,
    const gchar         *sender,
    const gchar         *room_id,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

/**
 * lc_guardian_manager_evaluate_finish:
 * @self: an #LcGuardianManager
 * @result: the #GAsyncResult from the callback
 * @error: (out) (optional): return location for error
 *
 * Retrieves the merged result from all guardians.
 *
 * Returns: (transfer full) (nullable): merged result
 */
LcGuardianResult *
lc_guardian_manager_evaluate_finish(
    LcGuardianManager *self,
    GAsyncResult      *result,
    GError           **error
);

/**
 * lc_guardian_manager_is_enabled_for_room:
 * @self: an #LcGuardianManager
 * @room_id: (nullable): the room identifier
 *
 * Returns: %TRUE if guardian evaluation should run for this room
 */
gboolean
lc_guardian_manager_is_enabled_for_room(
    LcGuardianManager *self,
    const gchar       *room_id
);

/**
 * lc_guardian_manager_is_user_whitelisted:
 * @self: an #LcGuardianManager
 * @user_id: the user identifier
 *
 * Returns: %TRUE if @user_id can bypass guardian via $OVERRIDE
 */
gboolean
lc_guardian_manager_is_user_whitelisted(
    LcGuardianManager *self,
    const gchar       *user_id
);

/**
 * lc_guardian_manager_reload:
 * @self: an #LcGuardianManager
 * @config: the new configuration
 *
 * Hot-reloads the constraint guardian with new rules from @config.
 * Also updates the model guardian system prompt if changed.
 */
void
lc_guardian_manager_reload(
    LcGuardianManager      *self,
    const LcGuardianConfig *config
);

/**
 * lc_guardian_manager_set_environment:
 * @self: an #LcGuardianManager
 * @environment: (nullable) (element-type utf8 utf8): the variables a CLI
 *   that runs the model guardian is started with; not to be changed any
 *   more
 *
 * Kept over lc_guardian_manager_reload().
 * See lc_client_factory_set_environment().
 *
 * Since: 0.48.0
 */
void
lc_guardian_manager_set_environment(
    LcGuardianManager *self,
    GHashTable        *environment
);

/**
 * lc_guardian_manager_get_config:
 * @self: an #LcGuardianManager
 *
 * Returns: (transfer none): the current guardian config
 */
const LcGuardianConfig *
lc_guardian_manager_get_config(LcGuardianManager *self);

G_END_DECLS
