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
    gchar            *default_model;      /* name of default model (for cost display) */
    gdouble           cost_selected_usd;  /* estimated cost for selected model */
    gdouble           cost_default_usd;   /* estimated cost for default model */
    gchar            *selected_priced;    /* the model the selected provider runs, or NULL */
    gchar            *default_priced;     /* the same for the default provider, or NULL */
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
    c->provider_name     = g_strdup(d->provider_name);
    c->tier              = d->tier;
    c->profile           = d->profile;
    c->scoring           = ai_scoring_result_copy(d->scoring);
    c->default_model     = g_strdup(d->default_model);
    c->selected_priced   = g_strdup(d->selected_priced);
    c->default_priced    = g_strdup(d->default_priced);
    c->cost_selected_usd = d->cost_selected_usd;
    c->cost_default_usd  = d->cost_default_usd;

    return c;
}

void
lc_route_decision_free(LcRouteDecision *d)
{
    if (d == NULL)
        return;

    g_free(d->provider_name);
    g_free(d->default_model);
    g_free(d->selected_priced);
    g_free(d->default_priced);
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
    g_return_val_if_fail(d != NULL, AI_PROMPT_TIER_MODERATE);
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

/* ================================================================== */
/* Pricing table                                                       */
/* ================================================================== */

typedef struct {
    const gchar *name;       /* matches provider alias (e.g. "haiku") */
    gdouble      in_per_m;   /* USD per million input tokens           */
    gdouble      out_per_m;  /* USD per million output tokens          */
} ModelPrice;

/*
 * USD per-million-token pricing for the model aliases used in config
 * (the alias resolves to the current GA model in Claude Code).  Values
 * track Anthropic's published pricing — see
 *   https://platform.claude.com/docs/en/about-claude/pricing
 *
 * Current GA tiers:
 *   fable  (claude-fable-5-2)  $8    / $40
 *   opus   (claude-opus-5-6)   $4    / $20
 *   sonnet (claude-sonnet-5-6) $2    / $10
 *   haiku  (claude-haiku-5-5)  $0.10 / $0.50
 *
 * Both bare aliases and the dated model IDs are listed so the table
 * matches whether routing is fed the config alias or a fully resolved
 * model string.  Unknown models fall through to 0.0 (treated as free).
 */
static const ModelPrice MODEL_PRICES[] = {
    /* aliases (as written in config), at the newest model of the tier */
    { "fable",    8.00, 40.00 },
    { "opus",     4.00, 20.00 },
    { "sonnet",   2.00, 10.00 },
    { "haiku",    0.10,  0.50 },
    /* current model IDs */
    { "claude-fable-5-2",           8.00, 40.00 },
    { "claude-fable-5-1",          10.00, 50.00 },
    { "claude-fable-5",            10.00, 50.00 },
    { "claude-opus-5-6",            4.00, 20.00 },
    { "claude-opus-5-5",            4.00, 20.00 },
    { "claude-opus-5",              5.00, 25.00 },
    { "claude-sonnet-5-6",          2.00, 10.00 },
    { "claude-sonnet-5-5",          2.00, 10.00 },
    { "claude-sonnet-5",            2.00, 10.00 },
    /* five times this for a prompt over 100,000 tokens, which a
     * per-turn total cannot show: an estimate from below */
    { "claude-haiku-5-5",           0.10,  0.50 },
    { "claude-haiku-4-5",           1.00,  5.00 },
    { "claude-haiku-4-5-20251001",  1.00,  5.00 },
    /* still-available legacy tiers */
    { "claude-opus-4-8",           5.00, 25.00 },
    { "claude-opus-4-7",           5.00, 25.00 },
    { "claude-opus-4-6",           5.00, 25.00 },
    { "claude-opus-4-5",           5.00, 25.00 },
    { "claude-sonnet-4-6",         3.00, 15.00 },
    { "claude-sonnet-4-5",         3.00, 15.00 },
    { "claude-opus-4-1",          15.00, 75.00 },
};

/* The price of @model_name, or NULL when the table has none. */
static const ModelPrice *
model_price(const gchar *model_name)
{
    gsize i;

    for (i = 0; model_name != NULL && i < G_N_ELEMENTS(MODEL_PRICES); i++) {
        if (g_ascii_strcasecmp(model_name, MODEL_PRICES[i].name) == 0)
            return &MODEL_PRICES[i];
    }

    return NULL;
}

/* Compute actual cost in USD for @model_name given real token counts.
 * Returns 0.0 for unknown models. */
static gdouble
actual_cost_usd(const gchar *model_name, guint input_tokens, guint output_tokens)
{
    const ModelPrice *price = model_price(model_name);

    if (price == NULL)
        return 0.0;
    return (input_tokens  / 1e6) * price->in_per_m
         + (output_tokens / 1e6) * price->out_per_m;
}

/* Estimate cost in USD for @model_name given @input_tokens.
 * Output tokens are approximated as 1.5× input tokens.
 * Returns 0.0 for unknown models. */
static gdouble
model_cost_usd(const gchar *model_name, guint input_tokens)
{
    /* ~1.5× */
    return actual_cost_usd(model_name, input_tokens,
                           input_tokens + (input_tokens / 2));
}

/*
 * What a side of the comparison is priced as: the model its provider
 * runs, when lc_route_decision_set_models() said which, or else the
 * provider's name, which is a model's in a config that names it so.
 */
static const gchar *
selected_priced_as(const LcRouteDecision *d)
{
    return d->selected_priced != NULL ? d->selected_priced
                                      : d->provider_name;
}

static const gchar *
default_priced_as(const LcRouteDecision *d)
{
    return d->default_priced != NULL ? d->default_priced : d->default_model;
}

static void
price_estimate(LcRouteDecision *d)
{
    guint tokens = ai_scoring_result_get_estimated_tokens(d->scoring);

    d->cost_selected_usd = model_cost_usd(selected_priced_as(d), tokens);
    d->cost_default_usd  = model_cost_usd(default_priced_as(d), tokens);
}

void
lc_route_decision_set_models(LcRouteDecision *d,
                             const gchar     *selected_model,
                             const gchar     *default_model)
{
    g_return_if_fail(d != NULL);

    g_set_str(&d->selected_priced, selected_model);
    g_set_str(&d->default_priced, default_model);
    price_estimate(d);
}

/* ================================================================== */
/* Debug formatting                                                    */
/* ================================================================== */

gchar *
lc_route_decision_format_debug(const LcRouteDecision *d,
                                const AiUsage         *actual_usage)
{
    g_autofree gchar *scoring_debug = NULL;
    GString *s;

    g_return_val_if_fail(d != NULL, g_strdup(""));

    scoring_debug = ai_scoring_result_format_debug(d->scoring);

    s = g_string_new("\n\n---\nRouted: ");
    g_string_append_printf(s,
        "profile=%s provider=%s\n",
        lc_routing_profile_to_string(d->profile),
        d->provider_name);
    g_string_append(s, scoring_debug);

    /*
     * Show actual cost from the API response when available.
     * This uses real token counts and is accurate for providers
     * like claude-code where the session context is large.
     * Falls back to the pre-routing estimate when no usage data.
     */
    if (d->default_model != NULL && model_price(selected_priced_as(d)) == NULL) {
        /* No price is not a price of nothing, nor a saving of all of it */
        g_string_append_printf(s, "\nCost: not known (no price for %s)",
                               selected_priced_as(d));
    } else if (actual_usage != NULL && d->default_model != NULL) {
        guint in_tok  = (guint)ai_usage_get_input_tokens(actual_usage);
        guint out_tok = (guint)ai_usage_get_output_tokens(actual_usage);
        gdouble actual_cost  = actual_cost_usd(selected_priced_as(d),
                                               in_tok, out_tok);
        gdouble default_cost = actual_cost_usd(default_priced_as(d),
                                               in_tok, out_tok);

        if (default_cost > 0.0 &&
            g_ascii_strcasecmp(d->provider_name, d->default_model) != 0)
        {
            gdouble savings_pct =
                (default_cost - actual_cost) / default_cost * 100.0;
            g_string_append_printf(s,
                "\nCost: $%.5f vs $%.5f %s (%.0f%% savings, %u in + %u out tokens)",
                actual_cost, default_cost,
                d->default_model, savings_pct,
                in_tok, out_tok);
        } else {
            g_string_append_printf(s,
                "\nCost: $%.5f (%u in + %u out tokens)",
                actual_cost, in_tok, out_tok);
        }
    } else if (d->default_model != NULL) {
        /* Fallback: pre-routing estimate (no actual usage available) */
        guint tokens = ai_scoring_result_get_estimated_tokens(d->scoring);

        if (d->cost_default_usd > 0.0 &&
            g_ascii_strcasecmp(d->provider_name, d->default_model) != 0)
        {
            gdouble savings_pct =
                (d->cost_default_usd - d->cost_selected_usd) /
                d->cost_default_usd * 100.0;
            g_string_append_printf(s,
                "\nCost: ~$%.5f vs $%.5f %s (~%.0f%% savings, ~%u tokens est.)",
                d->cost_selected_usd,
                d->cost_default_usd,
                d->default_model,
                savings_pct,
                tokens);
        } else {
            g_string_append_printf(s,
                "\nCost: ~$%.5f (~%u tokens est.)",
                d->cost_selected_usd,
                tokens);
        }
    }

    return g_string_free(s, FALSE);
}

/* ================================================================== */
/* Main routing function                                               */
/* ================================================================== */

LcRouteDecision *
lc_smart_router_route(const gchar           *prompt,
                      const gchar           *system_prompt,
                      const LcRoutingConfig *routing_config,
                      LcRoutingProfile       profile,
                      const gchar           *default_model)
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

    /* Cost savings vs default model */
    decision->default_model = g_strdup(default_model);
    price_estimate(decision);

    g_info("Smart router: %s -> tier=%s provider=%s (confidence=%.2f)",
           lc_routing_profile_to_string(profile),
           ai_prompt_tier_to_string(decision->tier),
           provider_name,
           ai_scoring_result_get_confidence(scoring));

    return decision;
}
