/*
 * lc-routing-config.c - Smart routing configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/* ================================================================== */
/* Routing profile string conversion                                   */
/* ================================================================== */

const gchar *
lc_routing_profile_to_string(LcRoutingProfile profile)
{
    switch (profile) {
    case LC_ROUTING_PROFILE_OFF:     return "off";
    case LC_ROUTING_PROFILE_ECO:     return "eco";
    case LC_ROUTING_PROFILE_AUTO:    return "auto";
    case LC_ROUTING_PROFILE_PREMIUM: return "premium";
    case LC_ROUTING_PROFILE_FREE:    return "free";
    default:                         return "off";
    }
}

LcRoutingProfile
lc_routing_profile_from_string(const gchar *str)
{
    if (str == NULL)                             return LC_ROUTING_PROFILE_OFF;
    if (g_ascii_strcasecmp(str, "off")     == 0) return LC_ROUTING_PROFILE_OFF;
    if (g_ascii_strcasecmp(str, "eco")     == 0) return LC_ROUTING_PROFILE_ECO;
    if (g_ascii_strcasecmp(str, "auto")    == 0) return LC_ROUTING_PROFILE_AUTO;
    if (g_ascii_strcasecmp(str, "premium") == 0) return LC_ROUTING_PROFILE_PREMIUM;
    if (g_ascii_strcasecmp(str, "free")    == 0) return LC_ROUTING_PROFILE_FREE;
    return LC_ROUTING_PROFILE_OFF;
}

/* ================================================================== */
/* LcTierMapping boxed type                                            */
/* ================================================================== */

struct _LcTierMapping {
    gchar *simple;
    gchar *moderate;
    gchar *complex;
    gchar *reasoning;
};

G_DEFINE_BOXED_TYPE(LcTierMapping, lc_tier_mapping,
                    lc_tier_mapping_copy,
                    lc_tier_mapping_free)

LcTierMapping *
lc_tier_mapping_new(const gchar *simple,
                    const gchar *moderate,
                    const gchar *complex,
                    const gchar *reasoning)
{
    LcTierMapping *m;

    m = g_slice_new0(LcTierMapping);
    m->simple    = g_strdup(simple);
    m->moderate  = g_strdup(moderate);
    m->complex   = g_strdup(complex);
    m->reasoning = g_strdup(reasoning);

    return m;
}

LcTierMapping *
lc_tier_mapping_copy(const LcTierMapping *m)
{
    g_return_val_if_fail(m != NULL, NULL);
    return lc_tier_mapping_new(m->simple, m->moderate,
                               m->complex, m->reasoning);
}

void
lc_tier_mapping_free(LcTierMapping *m)
{
    if (m == NULL)
        return;
    g_free(m->simple);
    g_free(m->moderate);
    g_free(m->complex);
    g_free(m->reasoning);
    g_slice_free(LcTierMapping, m);
}

const gchar *
lc_tier_mapping_get_simple(const LcTierMapping *m)
{
    g_return_val_if_fail(m != NULL, NULL);
    return m->simple;
}

const gchar *
lc_tier_mapping_get_moderate(const LcTierMapping *m)
{
    g_return_val_if_fail(m != NULL, NULL);
    return m->moderate;
}

const gchar *
lc_tier_mapping_get_complex(const LcTierMapping *m)
{
    g_return_val_if_fail(m != NULL, NULL);
    return m->complex;
}

const gchar *
lc_tier_mapping_get_reasoning(const LcTierMapping *m)
{
    g_return_val_if_fail(m != NULL, NULL);
    return m->reasoning;
}

const gchar *
lc_tier_mapping_get_for_tier(const LcTierMapping *m,
                             AiPromptTier         tier)
{
    g_return_val_if_fail(m != NULL, NULL);

    switch (tier) {
    case AI_PROMPT_TIER_SIMPLE:    return m->simple;
    case AI_PROMPT_TIER_MODERATE:    return m->moderate;
    case AI_PROMPT_TIER_COMPLEX:   return m->complex;
    case AI_PROMPT_TIER_REASONING: return m->reasoning;
    default:                       return m->moderate;
    }
}

/* ================================================================== */
/* LcRoutingConfig boxed type                                          */
/* ================================================================== */

#define N_PROFILES 5  /* OFF, ECO, AUTO, PREMIUM, FREE */

struct _LcRoutingConfig {
    gboolean         enabled;
    LcRoutingProfile default_profile;
    gboolean         debug_output;
    LcTierMapping   *profiles[N_PROFILES];
    AiScorerConfig  *scorer_config;   /* nullable */
};

G_DEFINE_BOXED_TYPE(LcRoutingConfig, lc_routing_config,
                    lc_routing_config_copy,
                    lc_routing_config_free)

LcRoutingConfig *
lc_routing_config_new(void)
{
    LcRoutingConfig *rc;

    rc = g_slice_new0(LcRoutingConfig);
    rc->enabled         = FALSE;
    rc->default_profile = LC_ROUTING_PROFILE_OFF;
    rc->debug_output    = FALSE;

    return rc;
}

LcRoutingConfig *
lc_routing_config_copy(const LcRoutingConfig *rc)
{
    LcRoutingConfig *c;
    guint i;

    g_return_val_if_fail(rc != NULL, NULL);

    c = lc_routing_config_new();
    c->enabled         = rc->enabled;
    c->default_profile = rc->default_profile;
    c->debug_output    = rc->debug_output;

    for (i = 0; i < N_PROFILES; i++) {
        if (rc->profiles[i] != NULL)
            c->profiles[i] = lc_tier_mapping_copy(rc->profiles[i]);
    }

    if (rc->scorer_config != NULL)
        c->scorer_config = ai_scorer_config_copy(rc->scorer_config);

    return c;
}

void
lc_routing_config_free(LcRoutingConfig *rc)
{
    guint i;

    if (rc == NULL)
        return;

    for (i = 0; i < N_PROFILES; i++)
        lc_tier_mapping_free(rc->profiles[i]);

    ai_scorer_config_free(rc->scorer_config);
    g_slice_free(LcRoutingConfig, rc);
}

gboolean
lc_routing_config_get_enabled(const LcRoutingConfig *rc)
{
    g_return_val_if_fail(rc != NULL, FALSE);
    return rc->enabled;
}

void
lc_routing_config_set_enabled(LcRoutingConfig *rc, gboolean enabled)
{
    g_return_if_fail(rc != NULL);
    rc->enabled = enabled;
}

LcRoutingProfile
lc_routing_config_get_default_profile(const LcRoutingConfig *rc)
{
    g_return_val_if_fail(rc != NULL, LC_ROUTING_PROFILE_OFF);
    return rc->default_profile;
}

void
lc_routing_config_set_default_profile(LcRoutingConfig  *rc,
                                      LcRoutingProfile  profile)
{
    g_return_if_fail(rc != NULL);
    rc->default_profile = profile;
}

gboolean
lc_routing_config_get_debug_output(const LcRoutingConfig *rc)
{
    g_return_val_if_fail(rc != NULL, FALSE);
    return rc->debug_output;
}

void
lc_routing_config_set_debug_output(LcRoutingConfig *rc, gboolean debug)
{
    g_return_if_fail(rc != NULL);
    rc->debug_output = debug;
}

void
lc_routing_config_set_profile_mapping(LcRoutingConfig     *rc,
                                      LcRoutingProfile     profile,
                                      const LcTierMapping *mapping)
{
    g_return_if_fail(rc != NULL);
    g_return_if_fail((guint)profile < N_PROFILES);

    lc_tier_mapping_free(rc->profiles[profile]);
    rc->profiles[profile] = mapping ? lc_tier_mapping_copy(mapping) : NULL;
}

const LcTierMapping *
lc_routing_config_get_profile_mapping(const LcRoutingConfig *rc,
                                      LcRoutingProfile       profile)
{
    g_return_val_if_fail(rc != NULL, NULL);
    g_return_val_if_fail((guint)profile < N_PROFILES, NULL);

    return rc->profiles[profile];
}

const AiScorerConfig *
lc_routing_config_get_scorer_config(const LcRoutingConfig *rc)
{
    g_return_val_if_fail(rc != NULL, NULL);
    return rc->scorer_config;
}

void
lc_routing_config_set_scorer_config(LcRoutingConfig      *rc,
                                    const AiScorerConfig *config)
{
    g_return_if_fail(rc != NULL);

    ai_scorer_config_free(rc->scorer_config);
    rc->scorer_config = config ? ai_scorer_config_copy(config) : NULL;
}
