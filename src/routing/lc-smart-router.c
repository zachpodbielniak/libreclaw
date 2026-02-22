/*
 * lc-smart-router.c - Per-message smart routing
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/* ================================================================== */
/* LcRouteDecision boxed type                                          */
/* ================================================================== */

struct _LcRouteDecision {
    gchar            *provider_name;
    AiPromptTier      tier;
    LcRoutingProfile  profile;
    AiScoringResult  *scoring;
};

G_DEFINE_BOXED_TYPE(LcRouteDecision, lc_route_decision,
                    lc_route_decision_copy,
                    lc_route_decision_free)

LcRouteDecision *
lc_route_decision_copy(const LcRouteDecision *d)
{
    LcRouteDecision *c;

    g_return_val_if_fail(d != NULL, NULL);

    c = g_slice_new0(LcRouteDecision);
    c->provider_name = g_strdup(d->provider_name);
    c->tier          = d->tier;
    c->profile       = d->profile;
    c->scoring       = ai_scoring_result_copy(d->scoring);

    return c;
}

void
lc_route_decision_free(LcRouteDecision *d)
{
    if (d == NULL)
        return;

    g_free(d->provider_name);
    ai_scoring_result_free(d->scoring);
    g_slice_free(LcRouteDecision, d);
}

const gchar *
lc_route_decision_get_provider_name(const LcRouteDecision *d)
{
    g_return_val_if_fail(d != NULL, NULL);
    return d->provider_name;
}

AiPromptTier
lc_route_decision_get_tier(const LcRouteDecision *d)
{
    g_return_val_if_fail(d != NULL, AI_PROMPT_TIER_MEDIUM);
    return d->tier;
}

LcRoutingProfile
lc_route_decision_get_profile(const LcRouteDecision *d)
{
    g_return_val_if_fail(d != NULL, LC_ROUTING_PROFILE_OFF);
    return d->profile;
}

const AiScoringResult *
lc_route_decision_get_scoring_result(const LcRouteDecision *d)
{
    g_return_val_if_fail(d != NULL, NULL);
    return d->scoring;
}

gchar *
lc_route_decision_format_debug(const LcRouteDecision *d)
{
    g_autofree gchar *scoring_debug = NULL;
    GString *s;

    g_return_val_if_fail(d != NULL, g_strdup(""));

    scoring_debug = ai_scoring_result_format_debug(d->scoring);

    s = g_string_new("\n---\nRouted: ");
    g_string_append_printf(s,
        "profile=%s provider=%s %s",
        lc_routing_profile_to_string(d->profile),
        d->provider_name,
        scoring_debug);

    return g_string_free(s, FALSE);
}

/* ================================================================== */
/* Main routing function                                               */
/* ================================================================== */

LcRouteDecision *
lc_smart_router_route(const gchar           *prompt,
                      const gchar           *system_prompt,
                      const LcRoutingConfig *routing_config,
                      LcRoutingProfile       profile)
{
    const AiScorerConfig *scorer_config;
    const LcTierMapping  *mapping;
    AiScoringResult      *scoring;
    LcRouteDecision      *decision;
    const gchar          *provider_name;

    g_return_val_if_fail(prompt != NULL, NULL);
    g_return_val_if_fail(routing_config != NULL, NULL);

    /* No routing if disabled or profile is OFF */
    if (!lc_routing_config_get_enabled(routing_config))
        return NULL;
    if (profile == LC_ROUTING_PROFILE_OFF)
        return NULL;

    /* Get the tier mapping for this profile */
    mapping = lc_routing_config_get_profile_mapping(routing_config, profile);
    if (mapping == NULL) {
        g_debug("Smart router: no tier mapping for profile '%s'",
                lc_routing_profile_to_string(profile));
        return NULL;
    }

    /* Score the prompt */
    scorer_config = lc_routing_config_get_scorer_config(routing_config);
    scoring = ai_prompt_scorer_classify(prompt, system_prompt, scorer_config);

    /* Look up provider for the assigned tier */
    provider_name = lc_tier_mapping_get_for_tier(
        mapping,
        ai_scoring_result_get_tier(scoring));

    if (provider_name == NULL) {
        g_debug("Smart router: no provider mapped for tier %s",
                ai_prompt_tier_to_string(ai_scoring_result_get_tier(scoring)));
        ai_scoring_result_free(scoring);
        return NULL;
    }

    /* Build decision */
    decision = g_slice_new0(LcRouteDecision);
    decision->provider_name = g_strdup(provider_name);
    decision->tier          = ai_scoring_result_get_tier(scoring);
    decision->profile       = profile;
    decision->scoring       = scoring;  /* takes ownership */

    g_info("Smart router: %s -> tier=%s provider=%s (confidence=%.2f)",
           lc_routing_profile_to_string(profile),
           ai_prompt_tier_to_string(decision->tier),
           provider_name,
           ai_scoring_result_get_confidence(scoring));

    return decision;
}
