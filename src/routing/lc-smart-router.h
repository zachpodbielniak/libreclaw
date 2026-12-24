/*
 * lc-smart-router.h - Per-message smart routing
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Given a prompt and routing config, scores the prompt and selects
 * the appropriate provider from the tier mapping.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/* ------------------------------------------------------------------ */
/* Route decision (boxed)                                              */
/* ------------------------------------------------------------------ */

/**
 * LcRouteDecision:
 *
 * The result of a routing decision: which provider to use, the
 * scoring details, and an optional debug string for appending
 * to the response.
 */
typedef struct _LcRouteDecision LcRouteDecision;

#define LC_TYPE_ROUTE_DECISION (lc_route_decision_get_type())

GType lc_route_decision_get_type(void) G_GNUC_CONST;

LcRouteDecision * lc_route_decision_copy(const LcRouteDecision *d);
void              lc_route_decision_free(LcRouteDecision *d);

/**
 * lc_route_decision_get_provider_name:
 * @d: an #LcRouteDecision
 *
 * Returns the selected provider name from the ai.providers list.
 *
 * Returns: (transfer none): the provider name
 */
const gchar * lc_route_decision_get_provider_name(const LcRouteDecision *d);

/**
 * lc_route_decision_get_tier:
 * @d: an #LcRouteDecision
 *
 * Returns the tier assigned by the scorer.
 */
AiPromptTier lc_route_decision_get_tier(const LcRouteDecision *d);

/**
 * lc_route_decision_get_profile:
 * @d: an #LcRouteDecision
 *
 * Returns the routing profile that was used.
 */
LcRoutingProfile lc_route_decision_get_profile(const LcRouteDecision *d);

/**
 * lc_route_decision_get_scoring_result:
 * @d: an #LcRouteDecision
 *
 * Returns the full scoring result for inspection.
 *
 * Returns: (transfer none): the scoring result
 */
const AiScoringResult *
lc_route_decision_get_scoring_result(const LcRouteDecision *d);

/**
 * lc_route_decision_set_models:
 * @d: an #LcRouteDecision
 * @selected_model: (nullable): the model the selected provider runs, or
 *   %NULL to price it by its name
 * @default_model: (nullable): the model the default provider runs, or
 *   %NULL to price it by its name
 *
 * Says what the two providers of the cost comparison run.  Prices are
 * per model, and the router knows only the names given to the providers
 * in ai.providers, which need not be models'.
 *
 * Since: 0.47.0
 */
void
lc_route_decision_set_models(LcRouteDecision *d,
                             const gchar     *selected_model,
                             const gchar     *default_model);

/**
 * lc_route_decision_format_debug:
 * @d: an #LcRouteDecision
 * @actual_usage: (nullable): actual token usage from the API response
 *
 * Returns a human-readable debug footer string for appending to
 * responses when debug_output is enabled.  When @actual_usage is
 * provided, the footer includes actual cost computed from real token
 * counts alongside the pre-routing estimate.
 *
 * Returns: (transfer full): debug string. Free with g_free().
 */
gchar * lc_route_decision_format_debug(const LcRouteDecision *d,
                                       const AiUsage         *actual_usage);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcRouteDecision, lc_route_decision_free)

/* ------------------------------------------------------------------ */
/* Router function                                                     */
/* ------------------------------------------------------------------ */

/**
 * lc_smart_router_route:
 * @prompt: the user prompt text
 * @system_prompt: (nullable): the system prompt
 * @routing_config: the routing configuration
 * @profile: the active routing profile for this request
 * @default_model: (nullable): name of the default model (e.g. "opus"),
 *   used only for cost-savings display in the debug footer
 *
 * Scores @prompt using the ai-glib prompt scorer and selects a
 * provider name based on the tier mapping for @profile.
 *
 * If @profile is %LC_ROUTING_PROFILE_OFF or routing is disabled,
 * returns %NULL (caller should use the default provider).
 *
 * Returns: (transfer full) (nullable): a new #LcRouteDecision,
 *   or %NULL if routing is not applicable.
 */
LcRouteDecision *
lc_smart_router_route(const gchar           *prompt,
                      const gchar           *system_prompt,
                      const LcRoutingConfig *routing_config,
                      LcRoutingProfile       profile,
                      const gchar           *default_model);

G_END_DECLS
