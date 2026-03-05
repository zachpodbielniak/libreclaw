/*
 * lc-guardian-config.c - Boxed type for guardian configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

struct _LcGuardianConfig {
	gboolean        enabled;
	GPtrArray      *constraints;    /* (element-type LcGuardianConstraint) */
	gboolean        model_enabled;
	AiProviderType  model_provider;
	gchar          *model_name;
	gchar          *system_prompt;
	guint           timeout;
	GStrv           override_whitelist;
	GHashTable     *room_overrides; /* room_id -> GINT_TO_POINTER(bool) */
};

G_DEFINE_BOXED_TYPE(LcGuardianConfig, lc_guardian_config,
                    lc_guardian_config_copy,
                    lc_guardian_config_free)

LcGuardianConfig *
lc_guardian_config_new(void)
{
	LcGuardianConfig *config;

	config = g_slice_new0(LcGuardianConfig);
	config->enabled        = FALSE;
	config->constraints    = g_ptr_array_new_with_free_func(
	    (GDestroyNotify)lc_guardian_constraint_free);
	config->model_enabled  = FALSE;
	config->model_provider = AI_PROVIDER_CLAUDE;
	config->model_name     = NULL;
	config->system_prompt  = NULL;
	config->timeout        = 5;
	config->override_whitelist = NULL;
	config->room_overrides = g_hash_table_new_full(
	    g_str_hash, g_str_equal, g_free, NULL);

	return config;
}

LcGuardianConfig *
lc_guardian_config_copy(const LcGuardianConfig *config)
{
	LcGuardianConfig *copy;
	guint             i;
	GHashTableIter    iter;
	gpointer          key, val;

	g_return_val_if_fail(config != NULL, NULL);

	copy = lc_guardian_config_new();
	copy->enabled        = config->enabled;
	copy->model_enabled  = config->model_enabled;
	copy->model_provider = config->model_provider;
	copy->model_name     = g_strdup(config->model_name);
	copy->system_prompt  = g_strdup(config->system_prompt);
	copy->timeout        = config->timeout;

	/* Deep-copy constraints */
	for (i = 0; i < config->constraints->len; i++) {
		g_ptr_array_add(copy->constraints,
		    lc_guardian_constraint_copy(
		        g_ptr_array_index(config->constraints, i)));
	}

	/* Copy whitelist */
	copy->override_whitelist = g_strdupv(config->override_whitelist);

	/* Copy room overrides */
	g_hash_table_iter_init(&iter, config->room_overrides);
	while (g_hash_table_iter_next(&iter, &key, &val)) {
		g_hash_table_insert(copy->room_overrides,
		                    g_strdup((gchar *)key), val);
	}

	return copy;
}

void
lc_guardian_config_free(LcGuardianConfig *config)
{
	if (config == NULL)
		return;

	g_ptr_array_unref(config->constraints);
	g_free(config->model_name);
	g_free(config->system_prompt);
	g_strfreev(config->override_whitelist);
	g_hash_table_unref(config->room_overrides);
	g_slice_free(LcGuardianConfig, config);
}

gboolean
lc_guardian_config_get_enabled(const LcGuardianConfig *config)
{
	g_return_val_if_fail(config != NULL, FALSE);
	return config->enabled;
}

void
lc_guardian_config_set_enabled(LcGuardianConfig *config, gboolean enabled)
{
	g_return_if_fail(config != NULL);
	config->enabled = enabled;
}

GPtrArray *
lc_guardian_config_get_constraints(const LcGuardianConfig *config)
{
	g_return_val_if_fail(config != NULL, NULL);
	return config->constraints;
}

void
lc_guardian_config_set_constraints(LcGuardianConfig *config,
                                   GPtrArray        *constraints)
{
	guint i;

	g_return_if_fail(config != NULL);

	g_ptr_array_set_size(config->constraints, 0);
	if (constraints != NULL) {
		for (i = 0; i < constraints->len; i++) {
			g_ptr_array_add(config->constraints,
			    lc_guardian_constraint_copy(
			        g_ptr_array_index(constraints, i)));
		}
	}
}

gboolean
lc_guardian_config_get_model_enabled(const LcGuardianConfig *config)
{
	g_return_val_if_fail(config != NULL, FALSE);
	return config->model_enabled;
}

void
lc_guardian_config_set_model_enabled(LcGuardianConfig *config,
                                     gboolean          enabled)
{
	g_return_if_fail(config != NULL);
	config->model_enabled = enabled;
}

AiProviderType
lc_guardian_config_get_model_provider(const LcGuardianConfig *config)
{
	g_return_val_if_fail(config != NULL, AI_PROVIDER_CLAUDE);
	return config->model_provider;
}

void
lc_guardian_config_set_model_provider(LcGuardianConfig *config,
                                      AiProviderType    provider)
{
	g_return_if_fail(config != NULL);
	config->model_provider = provider;
}

const gchar *
lc_guardian_config_get_model_name(const LcGuardianConfig *config)
{
	g_return_val_if_fail(config != NULL, NULL);
	return config->model_name;
}

void
lc_guardian_config_set_model_name(LcGuardianConfig *config,
                                  const gchar      *model)
{
	g_return_if_fail(config != NULL);
	g_free(config->model_name);
	config->model_name = g_strdup(model);
}

const gchar *
lc_guardian_config_get_system_prompt(const LcGuardianConfig *config)
{
	g_return_val_if_fail(config != NULL, NULL);
	return config->system_prompt;
}

void
lc_guardian_config_set_system_prompt(LcGuardianConfig *config,
                                     const gchar      *prompt)
{
	g_return_if_fail(config != NULL);
	g_free(config->system_prompt);
	config->system_prompt = g_strdup(prompt);
}

guint
lc_guardian_config_get_timeout(const LcGuardianConfig *config)
{
	g_return_val_if_fail(config != NULL, 5);
	return config->timeout;
}

void
lc_guardian_config_set_timeout(LcGuardianConfig *config, guint seconds)
{
	g_return_if_fail(config != NULL);
	config->timeout = seconds > 0 ? seconds : 5;
}

GStrv
lc_guardian_config_get_override_whitelist(const LcGuardianConfig *config)
{
	g_return_val_if_fail(config != NULL, NULL);
	return config->override_whitelist;
}

void
lc_guardian_config_set_override_whitelist(LcGuardianConfig *config,
                                          GStrv             whitelist)
{
	g_return_if_fail(config != NULL);
	g_strfreev(config->override_whitelist);
	config->override_whitelist = g_strdupv(whitelist);
}

gboolean
lc_guardian_config_is_user_whitelisted(const LcGuardianConfig *config,
                                       const gchar            *user_id)
{
	guint i;

	g_return_val_if_fail(config != NULL, FALSE);

	if (user_id == NULL || config->override_whitelist == NULL)
		return FALSE;

	for (i = 0; config->override_whitelist[i] != NULL; i++) {
		if (g_strcmp0(config->override_whitelist[i], user_id) == 0)
			return TRUE;
	}

	return FALSE;
}

gboolean
lc_guardian_config_is_room_enabled(const LcGuardianConfig *config,
                                   const gchar            *room_id)
{
	gpointer val;

	g_return_val_if_fail(config != NULL, FALSE);

	if (!config->enabled)
		return FALSE;

	if (room_id != NULL &&
	    g_hash_table_lookup_extended(config->room_overrides,
	                                 room_id, NULL, &val))
	{
		return GPOINTER_TO_INT(val);
	}

	return config->enabled;
}

void
lc_guardian_config_set_room_override(LcGuardianConfig *config,
                                     const gchar      *room_id,
                                     gboolean          enabled)
{
	g_return_if_fail(config != NULL);
	g_return_if_fail(room_id != NULL);

	g_hash_table_insert(config->room_overrides,
	                    g_strdup(room_id),
	                    GINT_TO_POINTER(enabled));
}
