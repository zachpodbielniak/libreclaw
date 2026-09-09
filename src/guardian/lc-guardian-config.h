/*
 * lc-guardian-config.h - Boxed type for guardian configuration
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

G_BEGIN_DECLS

#define LC_TYPE_GUARDIAN_CONFIG (lc_guardian_config_get_type())

GType lc_guardian_config_get_type(void) G_GNUC_CONST;

/**
 * lc_guardian_config_new:
 *
 * Creates a new empty guardian config with defaults:
 * - enabled: FALSE
 * - model_enabled: FALSE
 * - timeout: 5s
 *
 * Returns: (transfer full): a new #LcGuardianConfig
 */
LcGuardianConfig *
lc_guardian_config_new(void);

LcGuardianConfig *
lc_guardian_config_copy(const LcGuardianConfig *config);

void
lc_guardian_config_free(LcGuardianConfig *config);

gboolean
lc_guardian_config_get_enabled(const LcGuardianConfig *config);

void
lc_guardian_config_set_enabled(LcGuardianConfig *config, gboolean enabled);

/**
 * lc_guardian_config_get_constraints:
 * @config: an #LcGuardianConfig
 *
 * Returns: (transfer none) (element-type LcGuardianConstraint) (nullable):
 *   the constraints array
 */
GPtrArray *
lc_guardian_config_get_constraints(const LcGuardianConfig *config);

/**
 * lc_guardian_config_set_constraints:
 * @config: the guardian configuration
 * @constraints: (element-type LcGuardianConstraint) (nullable): constraints to copy
 *
 * Replaces the configured constraints with independently owned copies.
 */
void
lc_guardian_config_set_constraints(LcGuardianConfig *config,
                                   GPtrArray        *constraints);

gboolean
lc_guardian_config_get_model_enabled(const LcGuardianConfig *config);

void
lc_guardian_config_set_model_enabled(LcGuardianConfig *config,
                                     gboolean          enabled);

AiProviderType
lc_guardian_config_get_model_provider(const LcGuardianConfig *config);

void
lc_guardian_config_set_model_provider(LcGuardianConfig *config,
                                      AiProviderType    provider);

const gchar *
lc_guardian_config_get_model_name(const LcGuardianConfig *config);

void
lc_guardian_config_set_model_name(LcGuardianConfig *config,
                                  const gchar      *model);

const gchar *
lc_guardian_config_get_system_prompt(const LcGuardianConfig *config);

void
lc_guardian_config_set_system_prompt(LcGuardianConfig *config,
                                     const gchar      *prompt);

guint
lc_guardian_config_get_timeout(const LcGuardianConfig *config);

void
lc_guardian_config_set_timeout(LcGuardianConfig *config, guint seconds);

/**
 * lc_guardian_config_get_override_whitelist:
 * @config: an #LcGuardianConfig
 *
 * Returns the list of user IDs allowed to use $OVERRIDE(guardian=off).
 *
 * Returns: (transfer none) (nullable): NULL-terminated string array
 */
GStrv
lc_guardian_config_get_override_whitelist(const LcGuardianConfig *config);

void
lc_guardian_config_set_override_whitelist(LcGuardianConfig *config,
                                          GStrv             whitelist);

/**
 * lc_guardian_config_is_user_whitelisted:
 * @config: an #LcGuardianConfig
 * @user_id: the user identifier to check
 *
 * Returns: %TRUE if @user_id is in the override whitelist
 */
gboolean
lc_guardian_config_is_user_whitelisted(const LcGuardianConfig *config,
                                       const gchar            *user_id);

/**
 * lc_guardian_config_is_room_enabled:
 * @config: an #LcGuardianConfig
 * @room_id: room identifier to check
 *
 * Checks if guardian is enabled for a specific room. If per-room
 * overrides exist and the room is listed, uses that setting.
 * Otherwise falls back to the global enabled flag.
 *
 * Returns: %TRUE if guardian should run for this room
 */
gboolean
lc_guardian_config_is_room_enabled(const LcGuardianConfig *config,
                                   const gchar            *room_id);

/**
 * lc_guardian_config_set_room_override:
 * @config: an #LcGuardianConfig
 * @room_id: room identifier
 * @enabled: whether guardian is enabled for this room
 */
void
lc_guardian_config_set_room_override(LcGuardianConfig *config,
                                     const gchar      *room_id,
                                     gboolean          enabled);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcGuardianConfig, lc_guardian_config_free)

G_END_DECLS
