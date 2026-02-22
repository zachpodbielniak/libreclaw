/*
 * lc-routing-config.h - Smart routing configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Holds the parsed routing configuration: profiles (eco, auto,
 * premium, free), tier-to-provider mappings, scorer config overrides,
 * and the debug_output flag.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/* ------------------------------------------------------------------ */
/* Routing profile enum                                                */
/* ------------------------------------------------------------------ */

/**
 * LcRoutingProfile:
 * @LC_ROUTING_PROFILE_OFF: no routing, use configured model directly
 * @LC_ROUTING_PROFILE_ECO: maximum cost savings
 * @LC_ROUTING_PROFILE_AUTO: balanced quality / cost (default)
 * @LC_ROUTING_PROFILE_PREMIUM: best quality, highest cost
 * @LC_ROUTING_PROFILE_FREE: free models only
 *
 * Named routing strategy that maps tiers to provider selections.
 */
typedef enum {
    LC_ROUTING_PROFILE_OFF = 0,
    LC_ROUTING_PROFILE_ECO,
    LC_ROUTING_PROFILE_AUTO,
    LC_ROUTING_PROFILE_PREMIUM,
    LC_ROUTING_PROFILE_FREE
} LcRoutingProfile;

const gchar *     lc_routing_profile_to_string(LcRoutingProfile profile);
LcRoutingProfile  lc_routing_profile_from_string(const gchar *str);

/* ------------------------------------------------------------------ */
/* Tier mapping (boxed)                                                */
/* ------------------------------------------------------------------ */

/**
 * LcTierMapping:
 *
 * Maps a single tier (simple/medium/complex/reasoning) to
 * a provider name from the ai.providers list.
 */
typedef struct _LcTierMapping LcTierMapping;

#define LC_TYPE_TIER_MAPPING (lc_tier_mapping_get_type())

GType lc_tier_mapping_get_type(void) G_GNUC_CONST;

LcTierMapping * lc_tier_mapping_new(const gchar *simple,
                                    const gchar *moderate,
                                    const gchar *complex,
                                    const gchar *reasoning);
LcTierMapping * lc_tier_mapping_copy(const LcTierMapping *m);
void            lc_tier_mapping_free(LcTierMapping *m);

const gchar * lc_tier_mapping_get_simple(const LcTierMapping *m);
const gchar * lc_tier_mapping_get_moderate(const LcTierMapping *m);
const gchar * lc_tier_mapping_get_complex(const LcTierMapping *m);
const gchar * lc_tier_mapping_get_reasoning(const LcTierMapping *m);

/**
 * lc_tier_mapping_get_for_tier:
 * @m: an #LcTierMapping
 * @tier: an #AiPromptTier
 *
 * Returns the provider name for the given tier.
 *
 * Returns: (transfer none): the provider name string
 */
const gchar * lc_tier_mapping_get_for_tier(const LcTierMapping *m,
                                           AiPromptTier         tier);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcTierMapping, lc_tier_mapping_free)

/* ------------------------------------------------------------------ */
/* Routing config (boxed)                                              */
/* ------------------------------------------------------------------ */

/**
 * LcRoutingConfig:
 *
 * Top-level routing configuration parsed from the "routing:" YAML
 * section.  Holds the default profile, per-profile tier mappings,
 * scorer config overrides, and the debug flag.
 */
typedef struct _LcRoutingConfig LcRoutingConfig;

#define LC_TYPE_ROUTING_CONFIG (lc_routing_config_get_type())

GType lc_routing_config_get_type(void) G_GNUC_CONST;

LcRoutingConfig * lc_routing_config_new(void);
LcRoutingConfig * lc_routing_config_copy(const LcRoutingConfig *rc);
void              lc_routing_config_free(LcRoutingConfig *rc);

gboolean          lc_routing_config_get_enabled(const LcRoutingConfig *rc);
void              lc_routing_config_set_enabled(LcRoutingConfig *rc,
                                                gboolean enabled);

LcRoutingProfile  lc_routing_config_get_default_profile(const LcRoutingConfig *rc);
void              lc_routing_config_set_default_profile(LcRoutingConfig  *rc,
                                                        LcRoutingProfile  profile);

gboolean          lc_routing_config_get_debug_output(const LcRoutingConfig *rc);
void              lc_routing_config_set_debug_output(LcRoutingConfig *rc,
                                                     gboolean debug);

/**
 * lc_routing_config_set_profile_mapping:
 * @rc: an #LcRoutingConfig
 * @profile: which profile to set
 * @mapping: (transfer none): the tier mapping (copied internally)
 *
 * Associates a tier mapping with a routing profile.
 */
void lc_routing_config_set_profile_mapping(LcRoutingConfig  *rc,
                                           LcRoutingProfile  profile,
                                           const LcTierMapping *mapping);

/**
 * lc_routing_config_get_profile_mapping:
 * @rc: an #LcRoutingConfig
 * @profile: the routing profile to look up
 *
 * Returns the tier mapping for @profile, or %NULL if not configured.
 *
 * Returns: (transfer none) (nullable): the tier mapping
 */
const LcTierMapping *
lc_routing_config_get_profile_mapping(const LcRoutingConfig *rc,
                                      LcRoutingProfile       profile);

/**
 * lc_routing_config_get_scorer_config:
 * @rc: an #LcRoutingConfig
 *
 * Returns the scorer config overrides, or %NULL if using defaults.
 *
 * Returns: (transfer none) (nullable): the scorer config
 */
const AiScorerConfig *
lc_routing_config_get_scorer_config(const LcRoutingConfig *rc);

void
lc_routing_config_set_scorer_config(LcRoutingConfig      *rc,
                                    const AiScorerConfig *config);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcRoutingConfig, lc_routing_config_free)

G_END_DECLS
