/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-smart-router.c - Unit tests for smart routing (config, router,
 *                       route decision, session integration)
 */

#include "libreclaw.h"
#include <string.h>

/* ================================================================== */
/* LcRoutingProfile enum tests                                         */
/* ================================================================== */

static void
test_profile_to_string(void)
{
    g_assert_cmpstr(lc_routing_profile_to_string(LC_ROUTING_PROFILE_OFF),
                    ==, "off");
    g_assert_cmpstr(lc_routing_profile_to_string(LC_ROUTING_PROFILE_ECO),
                    ==, "eco");
    g_assert_cmpstr(lc_routing_profile_to_string(LC_ROUTING_PROFILE_AUTO),
                    ==, "auto");
    g_assert_cmpstr(lc_routing_profile_to_string(LC_ROUTING_PROFILE_PREMIUM),
                    ==, "premium");
    g_assert_cmpstr(lc_routing_profile_to_string(LC_ROUTING_PROFILE_FREE),
                    ==, "free");
}

static void
test_profile_from_string(void)
{
    g_assert_cmpint(lc_routing_profile_from_string("off"), ==,
                    LC_ROUTING_PROFILE_OFF);
    g_assert_cmpint(lc_routing_profile_from_string("eco"), ==,
                    LC_ROUTING_PROFILE_ECO);
    g_assert_cmpint(lc_routing_profile_from_string("auto"), ==,
                    LC_ROUTING_PROFILE_AUTO);
    g_assert_cmpint(lc_routing_profile_from_string("premium"), ==,
                    LC_ROUTING_PROFILE_PREMIUM);
    g_assert_cmpint(lc_routing_profile_from_string("free"), ==,
                    LC_ROUTING_PROFILE_FREE);
    /* Unknown defaults to OFF */
    g_assert_cmpint(lc_routing_profile_from_string("bogus"), ==,
                    LC_ROUTING_PROFILE_OFF);
}

/* ================================================================== */
/* LcTierMapping tests                                                 */
/* ================================================================== */

static void
test_tier_mapping_new(void)
{
    g_autoptr(LcTierMapping) m = NULL;

    m = lc_tier_mapping_new("haiku", "sonnet", "opus", "o1");
    g_assert_nonnull(m);
    g_assert_cmpstr(lc_tier_mapping_get_simple(m), ==, "haiku");
    g_assert_cmpstr(lc_tier_mapping_get_moderate(m), ==, "sonnet");
    g_assert_cmpstr(lc_tier_mapping_get_complex(m), ==, "opus");
    g_assert_cmpstr(lc_tier_mapping_get_reasoning(m), ==, "o1");
}

static void
test_tier_mapping_get_for_tier(void)
{
    g_autoptr(LcTierMapping) m = NULL;

    m = lc_tier_mapping_new("haiku", "sonnet", "opus", "o1");

    g_assert_cmpstr(
        lc_tier_mapping_get_for_tier(m, AI_PROMPT_TIER_SIMPLE),
        ==, "haiku");
    g_assert_cmpstr(
        lc_tier_mapping_get_for_tier(m, AI_PROMPT_TIER_MODERATE),
        ==, "sonnet");
    g_assert_cmpstr(
        lc_tier_mapping_get_for_tier(m, AI_PROMPT_TIER_COMPLEX),
        ==, "opus");
    g_assert_cmpstr(
        lc_tier_mapping_get_for_tier(m, AI_PROMPT_TIER_REASONING),
        ==, "o1");
}

static void
test_tier_mapping_copy(void)
{
    g_autoptr(LcTierMapping) m = NULL;
    g_autoptr(LcTierMapping) c = NULL;

    m = lc_tier_mapping_new("a", "b", "c", "d");
    c = lc_tier_mapping_copy(m);

    g_assert_nonnull(c);
    g_assert_cmpstr(lc_tier_mapping_get_simple(c), ==, "a");
    g_assert_cmpstr(lc_tier_mapping_get_moderate(c), ==, "b");
    g_assert_cmpstr(lc_tier_mapping_get_complex(c), ==, "c");
    g_assert_cmpstr(lc_tier_mapping_get_reasoning(c), ==, "d");
}

/* ================================================================== */
/* LcRoutingConfig tests                                               */
/* ================================================================== */

static void
test_routing_config_defaults(void)
{
    g_autoptr(LcRoutingConfig) rc = NULL;

    rc = lc_routing_config_new();
    g_assert_nonnull(rc);
    g_assert_false(lc_routing_config_get_enabled(rc));
    g_assert_false(lc_routing_config_get_debug_output(rc));
    g_assert_cmpint(lc_routing_config_get_default_profile(rc), ==,
                    LC_ROUTING_PROFILE_OFF);
}

static void
test_routing_config_setters(void)
{
    g_autoptr(LcRoutingConfig) rc = NULL;

    rc = lc_routing_config_new();

    lc_routing_config_set_enabled(rc, TRUE);
    g_assert_true(lc_routing_config_get_enabled(rc));

    lc_routing_config_set_debug_output(rc, TRUE);
    g_assert_true(lc_routing_config_get_debug_output(rc));

    lc_routing_config_set_default_profile(rc, LC_ROUTING_PROFILE_ECO);
    g_assert_cmpint(lc_routing_config_get_default_profile(rc), ==,
                    LC_ROUTING_PROFILE_ECO);
}

static void
test_routing_config_profile_mapping(void)
{
    g_autoptr(LcRoutingConfig) rc = NULL;
    g_autoptr(LcTierMapping)   m  = NULL;
    const LcTierMapping       *got;

    rc = lc_routing_config_new();
    m  = lc_tier_mapping_new("haiku", "sonnet", "opus", "o1");

    lc_routing_config_set_profile_mapping(rc, LC_ROUTING_PROFILE_AUTO, m);

    got = lc_routing_config_get_profile_mapping(rc,
                                                 LC_ROUTING_PROFILE_AUTO);
    g_assert_nonnull(got);
    g_assert_cmpstr(lc_tier_mapping_get_simple(got), ==, "haiku");

    /* Unconfigured profile should return NULL */
    got = lc_routing_config_get_profile_mapping(rc,
                                                 LC_ROUTING_PROFILE_ECO);
    g_assert_null(got);
}

static void
test_routing_config_copy(void)
{
    g_autoptr(LcRoutingConfig) rc  = NULL;
    g_autoptr(LcRoutingConfig) cpy = NULL;
    g_autoptr(LcTierMapping)   m   = NULL;

    rc = lc_routing_config_new();
    lc_routing_config_set_enabled(rc, TRUE);
    lc_routing_config_set_debug_output(rc, TRUE);
    lc_routing_config_set_default_profile(rc, LC_ROUTING_PROFILE_PREMIUM);

    m = lc_tier_mapping_new("h", "s", "o", "r");
    lc_routing_config_set_profile_mapping(rc, LC_ROUTING_PROFILE_PREMIUM, m);

    cpy = lc_routing_config_copy(rc);
    g_assert_nonnull(cpy);
    g_assert_true(lc_routing_config_get_enabled(cpy));
    g_assert_true(lc_routing_config_get_debug_output(cpy));
    g_assert_cmpint(lc_routing_config_get_default_profile(cpy), ==,
                    LC_ROUTING_PROFILE_PREMIUM);

    {
        const LcTierMapping *got;

        got = lc_routing_config_get_profile_mapping(
            cpy, LC_ROUTING_PROFILE_PREMIUM);
        g_assert_nonnull(got);
        g_assert_cmpstr(lc_tier_mapping_get_simple(got), ==, "h");
    }
}

/* ================================================================== */
/* lc_smart_router_route tests                                         */
/* ================================================================== */

static LcRoutingConfig *
make_test_routing_config(void)
{
    LcRoutingConfig *rc;
    LcTierMapping   *m;

    rc = lc_routing_config_new();
    lc_routing_config_set_enabled(rc, TRUE);
    lc_routing_config_set_default_profile(rc, LC_ROUTING_PROFILE_AUTO);

    m = lc_tier_mapping_new("haiku", "sonnet", "opus", "o1-pro");
    lc_routing_config_set_profile_mapping(rc, LC_ROUTING_PROFILE_AUTO, m);
    lc_tier_mapping_free(m);

    m = lc_tier_mapping_new("haiku", "haiku", "sonnet", "sonnet");
    lc_routing_config_set_profile_mapping(rc, LC_ROUTING_PROFILE_ECO, m);
    lc_tier_mapping_free(m);

    return rc;
}

static void
test_router_returns_null_when_disabled(void)
{
    g_autoptr(LcRoutingConfig) rc = NULL;
    LcRouteDecision *d;

    rc = lc_routing_config_new();
    /* enabled defaults to FALSE */

    d = lc_smart_router_route("hello", NULL, rc,
                               LC_ROUTING_PROFILE_AUTO, NULL);
    g_assert_null(d);
}

static void
test_router_returns_null_when_off(void)
{
    g_autoptr(LcRoutingConfig) rc = NULL;
    LcRouteDecision *d;

    rc = make_test_routing_config();

    d = lc_smart_router_route("hello", NULL, rc,
                               LC_ROUTING_PROFILE_OFF, NULL);
    g_assert_null(d);
}

static void
test_router_simple_prompt_routes_to_haiku(void)
{
    g_autoptr(LcRoutingConfig) rc = NULL;
    g_autoptr(LcRouteDecision) d  = NULL;

    rc = make_test_routing_config();

    d = lc_smart_router_route("hi there!", NULL, rc,
                               LC_ROUTING_PROFILE_AUTO, NULL);
    g_assert_nonnull(d);
    g_assert_cmpstr(lc_route_decision_get_provider_name(d), ==, "haiku");
    g_assert_cmpint(lc_route_decision_get_tier(d), ==,
                    AI_PROMPT_TIER_SIMPLE);
    g_assert_cmpint(lc_route_decision_get_profile(d), ==,
                    LC_ROUTING_PROFILE_AUTO);
}

static void
test_router_complex_prompt_routes_higher(void)
{
    g_autoptr(LcRoutingConfig) rc     = NULL;
    g_autoptr(LcRouteDecision) simple = NULL;
    g_autoptr(LcRouteDecision) complex = NULL;

    rc = make_test_routing_config();

    simple = lc_smart_router_route("hi", NULL, rc,
                                    LC_ROUTING_PROFILE_AUTO, NULL);
    complex = lc_smart_router_route(
        "Design a distributed system with event sourcing, CQRS, "
        "database sharding, and implement the core API gateway in "
        "Go with proper error handling, authentication middleware, "
        "rate limiting, and circuit breaker patterns. Include "
        "comprehensive tests and deployment configuration.",
        NULL, rc, LC_ROUTING_PROFILE_AUTO, NULL);
    g_assert_nonnull(simple);
    g_assert_nonnull(complex);
    /* Complex prompt should route to same or higher tier */
    g_assert_cmpint(lc_route_decision_get_tier(complex), >=,
                    lc_route_decision_get_tier(simple));
}

static void
test_router_eco_profile_caps_providers(void)
{
    g_autoptr(LcRoutingConfig) rc = NULL;
    g_autoptr(LcRouteDecision) d  = NULL;

    rc = make_test_routing_config();

    /* Even a complex prompt in eco mode should be capped at sonnet */
    d = lc_smart_router_route(
        "Design a microservices architecture with full implementation "
        "including database schema, API endpoints, authentication, "
        "deployment pipelines, monitoring, and scaling strategy.",
        NULL, rc, LC_ROUTING_PROFILE_ECO, NULL);
    g_assert_nonnull(d);
    /* Eco maps: simple=haiku, moderate=haiku, complex=sonnet, reasoning=sonnet */
    g_assert_true(
        g_strcmp0(lc_route_decision_get_provider_name(d), "haiku") == 0 ||
        g_strcmp0(lc_route_decision_get_provider_name(d), "sonnet") == 0);
}

static void
test_router_returns_null_no_mapping(void)
{
    g_autoptr(LcRoutingConfig) rc = NULL;
    LcRouteDecision *d;

    rc = lc_routing_config_new();
    lc_routing_config_set_enabled(rc, TRUE);
    /* No mappings configured for FREE profile */

    d = lc_smart_router_route("hello", NULL, rc,
                               LC_ROUTING_PROFILE_FREE, NULL);
    g_assert_null(d);
}

/* ================================================================== */
/* LcRouteDecision tests                                               */
/* ================================================================== */

static void
test_route_decision_copy(void)
{
    g_autoptr(LcRoutingConfig) rc = NULL;
    g_autoptr(LcRouteDecision) d  = NULL;
    g_autoptr(LcRouteDecision) c  = NULL;

    rc = make_test_routing_config();
    d  = lc_smart_router_route("hello", NULL, rc,
                                LC_ROUTING_PROFILE_AUTO, "opus");
    g_assert_nonnull(d);

    c = lc_route_decision_copy(d);
    g_assert_nonnull(c);
    g_assert_cmpstr(lc_route_decision_get_provider_name(c), ==,
                    lc_route_decision_get_provider_name(d));
    g_assert_cmpint(lc_route_decision_get_tier(c), ==,
                    lc_route_decision_get_tier(d));
    g_assert_cmpint(lc_route_decision_get_profile(c), ==,
                    lc_route_decision_get_profile(d));
}

static void
test_route_decision_format_debug(void)
{
    g_autoptr(LcRoutingConfig) rc = NULL;
    g_autoptr(LcRouteDecision) d  = NULL;
    g_autofree gchar *debug = NULL;

    rc = make_test_routing_config();
    d  = lc_smart_router_route("hello", NULL, rc,
                                LC_ROUTING_PROFILE_AUTO, "opus");
    g_assert_nonnull(d);

    debug = lc_route_decision_format_debug(d, NULL);
    g_assert_nonnull(debug);
    g_assert_true(strlen(debug) > 0);
    /* Should contain profile and provider info */
    g_assert_nonnull(strstr(debug, "auto"));
    g_assert_nonnull(strstr(debug, "haiku"));
}

/*
 * The price is the model's the provider runs, whatever the provider is
 * called, and a model with no price is not a free one.
 */
static void
test_route_decision_priced_by_model(void)
{
    g_autoptr(LcRoutingConfig) rc = make_test_routing_config();
    g_autoptr(LcRouteDecision) d = NULL;
    g_autoptr(LcRouteDecision) copy = NULL;
    g_autoptr(AiUsage) usage = ai_usage_new(1000000, 0);
    g_autofree gchar *named = NULL;
    g_autofree gchar *priced = NULL;
    g_autofree gchar *unknown = NULL;

    d = lc_smart_router_route("hello", NULL, rc, LC_ROUTING_PROFILE_AUTO,
                              "main");
    g_assert_nonnull(d);
    named = lc_route_decision_format_debug(d, usage);

    lc_route_decision_set_models(d, "sonnet", "opus");
    copy = lc_route_decision_copy(d);
    priced = lc_route_decision_format_debug(copy, usage);
    g_assert_cmpstr(priced, !=, named);
    g_assert_nonnull(strstr(priced, " vs $4.00000 main"));

    lc_route_decision_set_models(d, "some-new-model", "opus");
    unknown = lc_route_decision_format_debug(d, usage);
    g_assert_nonnull(strstr(unknown, "Cost: not known"));
    g_assert_null(strstr(unknown, "savings"));
}

static void
test_route_decision_scoring_result(void)
{
    g_autoptr(LcRoutingConfig) rc = NULL;
    g_autoptr(LcRouteDecision) d  = NULL;
    const AiScoringResult *scoring;

    rc = make_test_routing_config();
    d  = lc_smart_router_route("explain monads in haskell",
                                NULL, rc, LC_ROUTING_PROFILE_AUTO, "opus");
    g_assert_nonnull(d);

    scoring = lc_route_decision_get_scoring_result(d);
    g_assert_nonnull(scoring);
    /* Score is a weighted sum; verify it's a finite value */
    g_assert_cmpfloat(ai_scoring_result_get_confidence(scoring), <=, 1.0);
    g_assert_cmpfloat(ai_scoring_result_get_confidence(scoring), >=, 0.0);
}

/* ================================================================== */
/* Session routing integration tests                                   */
/* ================================================================== */

static void
test_session_set_routing(void)
{
    g_autoptr(LcSession) session = NULL;
    g_autoptr(LcRoutingConfig) rc = NULL;

    session = lc_session_new("test-key", "sonnet", NULL, NULL);
    rc = make_test_routing_config();

    lc_session_set_routing(session, rc, LC_ROUTING_PROFILE_ECO);
    /* No crash = success; routing fields are private */
}

static void
test_session_route_decision_roundtrip(void)
{
    g_autoptr(LcSession)       session = NULL;
    g_autoptr(LcRoutingConfig) rc      = NULL;
    g_autoptr(LcRouteDecision) d       = NULL;
    const LcRouteDecision     *got;

    session = lc_session_new("test-key", "sonnet", NULL, NULL);
    rc = make_test_routing_config();

    d = lc_smart_router_route("hello", NULL, rc,
                               LC_ROUTING_PROFILE_AUTO, "opus");
    g_assert_nonnull(d);

    lc_session_set_last_route_decision(session, d);
    got = lc_session_get_last_route_decision(session);
    g_assert_nonnull(got);
    g_assert_cmpstr(lc_route_decision_get_provider_name(got), ==,
                    lc_route_decision_get_provider_name(d));
}

static void
test_session_route_decision_clear(void)
{
    g_autoptr(LcSession)       session = NULL;
    g_autoptr(LcRoutingConfig) rc      = NULL;
    g_autoptr(LcRouteDecision) d       = NULL;
    const LcRouteDecision     *got;

    session = lc_session_new("test-key", "sonnet", NULL, NULL);
    rc = make_test_routing_config();

    d = lc_smart_router_route("hello", NULL, rc,
                               LC_ROUTING_PROFILE_AUTO, "opus");
    lc_session_set_last_route_decision(session, d);

    /* Clear it */
    lc_session_set_last_route_decision(session, NULL);
    got = lc_session_get_last_route_decision(session);
    g_assert_null(got);
}

/* ================================================================== */
/* lc_session_should_emit_debug_footer tests                           */
/*                                                                     */
/* Predicate: returns TRUE iff routing_config is set AND debug_output  */
/* is enabled AND last_route is recorded.  Used by the session         */
/* dispatch pipeline to decide whether EMPTY_OK responses should       */
/* produce a standalone debug-footer reply, and whether the footer     */
/* block should append a routing summary to text responses.            */
/*                                                                     */
/* Bug history: MR 5 (commit daec1f1) intended to fall through from    */
/* LC_RESPONSE_CLASS_EMPTY_OK to the footer block when the predicate   */
/* would be true, but wrote a C switch fall-through (into              */
/* LC_RESPONSE_CLASS_EMPTY_FAIL) instead of a `break;` -- inverting    */
/* the behaviour.  Extracting the predicate and testing it directly    */
/* guards against regressions where the two call sites drift apart.    */
/* ================================================================== */
static void
test_should_emit_debug_footer_no_routing_config(void)
{
    /*
     * Bare session with no routing set.  The session API guarantees
     * routing_config starts NULL so the predicate must short-circuit
     * to FALSE without dereferencing anything.
     */
    g_autoptr(LcSession) session = NULL;

    session = lc_session_new("test-key", "sonnet", NULL, NULL);
    g_assert_false(lc_session_should_emit_debug_footer(session));
}

static void
test_should_emit_debug_footer_debug_disabled(void)
{
    /*
     * routing_config present and a last_route set, but debug_output
     * is FALSE (the default).  The predicate must return FALSE even
     * when everything else is wired up -- operators who do not opt
     * in must never see a debug footer in their responses.
     */
    g_autoptr(LcSession)       session = NULL;
    g_autoptr(LcRoutingConfig) rc      = NULL;
    g_autoptr(LcRouteDecision) d       = NULL;

    session = lc_session_new("test-key", "sonnet", NULL, NULL);
    rc = make_test_routing_config();
    /* Default for debug_output is FALSE; assert to lock that in */
    g_assert_false(lc_routing_config_get_debug_output(rc));

    lc_session_set_routing(session, rc, LC_ROUTING_PROFILE_AUTO);

    d = lc_smart_router_route("hello", NULL, rc,
                               LC_ROUTING_PROFILE_AUTO, "opus");
    g_assert_nonnull(d);
    lc_session_set_last_route_decision(session, d);

    g_assert_false(lc_session_should_emit_debug_footer(session));
}

static void
test_should_emit_debug_footer_no_last_route(void)
{
    /*
     * routing_config with debug_output=TRUE but no last_route yet --
     * happens before the first message has been routed.  The
     * predicate must return FALSE so we don't try to format a footer
     * from a NULL decision.
     */
    g_autoptr(LcSession)       session = NULL;
    g_autoptr(LcRoutingConfig) rc      = NULL;

    session = lc_session_new("test-key", "sonnet", NULL, NULL);
    rc = make_test_routing_config();
    lc_routing_config_set_debug_output(rc, TRUE);
    lc_session_set_routing(session, rc, LC_ROUTING_PROFILE_AUTO);

    /* No lc_session_set_last_route_decision() -- starts NULL */
    g_assert_null(lc_session_get_last_route_decision(session));

    g_assert_false(lc_session_should_emit_debug_footer(session));
}

static void
test_should_emit_debug_footer_all_conditions_met(void)
{
    /*
     * Happy path: routing_config is set, debug_output is TRUE, and
     * last_route holds a real decision from a previous routing pass.
     * The predicate must return TRUE so the session pipeline emits
     * the footer (either as a standalone reply for EMPTY_OK responses
     * or appended to the text for TEXT responses).
     */
    g_autoptr(LcSession)       session = NULL;
    g_autoptr(LcRoutingConfig) rc      = NULL;
    g_autoptr(LcRouteDecision) d       = NULL;

    session = lc_session_new("test-key", "sonnet", NULL, NULL);
    rc = make_test_routing_config();
    lc_routing_config_set_debug_output(rc, TRUE);
    lc_session_set_routing(session, rc, LC_ROUTING_PROFILE_AUTO);

    d = lc_smart_router_route("hello", NULL, rc,
                               LC_ROUTING_PROFILE_AUTO, "opus");
    g_assert_nonnull(d);
    lc_session_set_last_route_decision(session, d);

    g_assert_true(lc_session_should_emit_debug_footer(session));
}

static void
test_should_emit_debug_footer_clearing_last_route_flips_false(void)
{
    /*
     * Start TRUE, then clear last_route via set_last_route_decision
     * with NULL.  Predicate must immediately flip to FALSE -- callers
     * rely on this to stop emitting footers after a session reset.
     */
    g_autoptr(LcSession)       session = NULL;
    g_autoptr(LcRoutingConfig) rc      = NULL;
    g_autoptr(LcRouteDecision) d       = NULL;

    session = lc_session_new("test-key", "sonnet", NULL, NULL);
    rc = make_test_routing_config();
    lc_routing_config_set_debug_output(rc, TRUE);
    lc_session_set_routing(session, rc, LC_ROUTING_PROFILE_AUTO);

    d = lc_smart_router_route("hello", NULL, rc,
                               LC_ROUTING_PROFILE_AUTO, "opus");
    lc_session_set_last_route_decision(session, d);
    g_assert_true(lc_session_should_emit_debug_footer(session));

    lc_session_set_last_route_decision(session, NULL);
    g_assert_false(lc_session_should_emit_debug_footer(session));
}

static void
test_should_emit_debug_footer_clearing_routing_flips_false(void)
{
    /*
     * Start TRUE, then tear down the routing config via
     * set_routing(NULL).  last_route remains set (the API allows it),
     * but the predicate must still flip to FALSE because we can no
     * longer read debug_output without dereferencing a NULL config.
     */
    g_autoptr(LcSession)       session = NULL;
    g_autoptr(LcRoutingConfig) rc      = NULL;
    g_autoptr(LcRouteDecision) d       = NULL;

    session = lc_session_new("test-key", "sonnet", NULL, NULL);
    rc = make_test_routing_config();
    lc_routing_config_set_debug_output(rc, TRUE);
    lc_session_set_routing(session, rc, LC_ROUTING_PROFILE_AUTO);

    d = lc_smart_router_route("hello", NULL, rc,
                               LC_ROUTING_PROFILE_AUTO, "opus");
    lc_session_set_last_route_decision(session, d);
    g_assert_true(lc_session_should_emit_debug_footer(session));

    lc_session_set_routing(session, NULL, LC_ROUTING_PROFILE_OFF);
    g_assert_false(lc_session_should_emit_debug_footer(session));
}

static void
test_should_emit_debug_footer_config_is_deep_copied(void)
{
    /*
     * lc_session_set_routing() deep-copies its routing_config argument
     * (see the lc_routing_config_copy call in set_routing).  Flipping
     * debug_output on the ORIGINAL config after set_routing must not
     * change the session's view -- it has its own copy.  A follow-up
     * set_routing with the mutated config is the only way to update
     * the session's predicate.
     *
     * This guards against a caller assuming they can toggle debug
     * output via a shared pointer; they cannot.
     */
    g_autoptr(LcSession)       session = NULL;
    g_autoptr(LcRoutingConfig) rc      = NULL;
    g_autoptr(LcRouteDecision) d       = NULL;

    session = lc_session_new("test-key", "sonnet", NULL, NULL);
    rc = make_test_routing_config();
    lc_routing_config_set_debug_output(rc, TRUE);
    lc_session_set_routing(session, rc, LC_ROUTING_PROFILE_AUTO);

    d = lc_smart_router_route("hello", NULL, rc,
                               LC_ROUTING_PROFILE_AUTO, "opus");
    lc_session_set_last_route_decision(session, d);
    g_assert_true(lc_session_should_emit_debug_footer(session));

    /* Mutate the caller's copy -- session still has its own */
    lc_routing_config_set_debug_output(rc, FALSE);
    g_assert_true(lc_session_should_emit_debug_footer(session));

    /* Pushing the mutated config back through set_routing updates it */
    lc_session_set_routing(session, rc, LC_ROUTING_PROFILE_AUTO);
    g_assert_false(lc_session_should_emit_debug_footer(session));
}

static void
test_should_emit_debug_footer_idempotent(void)
{
    /*
     * Predicate is pure -- repeated calls on an unchanged session must
     * return the same value.  Guards against any future implementation
     * accidentally caching state or mutating the session.
     */
    g_autoptr(LcSession)       session = NULL;
    g_autoptr(LcRoutingConfig) rc      = NULL;
    g_autoptr(LcRouteDecision) d       = NULL;

    session = lc_session_new("test-key", "sonnet", NULL, NULL);
    rc = make_test_routing_config();
    lc_routing_config_set_debug_output(rc, TRUE);
    lc_session_set_routing(session, rc, LC_ROUTING_PROFILE_AUTO);

    d = lc_smart_router_route("hello", NULL, rc,
                               LC_ROUTING_PROFILE_AUTO, "opus");
    lc_session_set_last_route_decision(session, d);

    g_assert_true(lc_session_should_emit_debug_footer(session));
    g_assert_true(lc_session_should_emit_debug_footer(session));
    g_assert_true(lc_session_should_emit_debug_footer(session));
}

static void
test_should_emit_debug_footer_survives_profile_off(void)
{
    /*
     * The predicate checks routing_config + debug_output + last_route,
     * NOT the active routing profile.  A session with profile=OFF but
     * a still-valid last_route (e.g., profile was flipped to OFF
     * after a message was routed) should still emit the footer so
     * operators can see the decision that was applied to the prior
     * message.
     *
     * In practice profile=OFF means lc_smart_router_route returns NULL
     * so last_route stays empty and the predicate naturally is FALSE;
     * this test documents what happens if a caller sets last_route
     * directly even with profile=OFF.
     */
    g_autoptr(LcSession)       session = NULL;
    g_autoptr(LcRoutingConfig) rc      = NULL;
    g_autoptr(LcRouteDecision) d       = NULL;

    session = lc_session_new("test-key", "sonnet", NULL, NULL);
    rc = make_test_routing_config();
    lc_routing_config_set_debug_output(rc, TRUE);
    lc_session_set_routing(session, rc, LC_ROUTING_PROFILE_OFF);

    d = lc_smart_router_route("hello", NULL, rc,
                               LC_ROUTING_PROFILE_AUTO, "opus");
    g_assert_nonnull(d);
    lc_session_set_last_route_decision(session, d);

    g_assert_true(lc_session_should_emit_debug_footer(session));
}

/* ================================================================== */
/* main                                                                */
/* ================================================================== */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* Profile enum */
    g_test_add_func("/smart-router/profile-to-string",
                    test_profile_to_string);
    g_test_add_func("/smart-router/profile-from-string",
                    test_profile_from_string);

    /* Tier mapping */
    g_test_add_func("/smart-router/tier-mapping-new",
                    test_tier_mapping_new);
    g_test_add_func("/smart-router/tier-mapping-get-for-tier",
                    test_tier_mapping_get_for_tier);
    g_test_add_func("/smart-router/tier-mapping-copy",
                    test_tier_mapping_copy);

    /* Routing config */
    g_test_add_func("/smart-router/routing-config-defaults",
                    test_routing_config_defaults);
    g_test_add_func("/smart-router/routing-config-setters",
                    test_routing_config_setters);
    g_test_add_func("/smart-router/routing-config-profile-mapping",
                    test_routing_config_profile_mapping);
    g_test_add_func("/smart-router/routing-config-copy",
                    test_routing_config_copy);

    /* Router */
    g_test_add_func("/smart-router/returns-null-when-disabled",
                    test_router_returns_null_when_disabled);
    g_test_add_func("/smart-router/returns-null-when-off",
                    test_router_returns_null_when_off);
    g_test_add_func("/smart-router/simple-routes-to-haiku",
                    test_router_simple_prompt_routes_to_haiku);
    g_test_add_func("/smart-router/complex-routes-higher",
                    test_router_complex_prompt_routes_higher);
    g_test_add_func("/smart-router/eco-caps-providers",
                    test_router_eco_profile_caps_providers);
    g_test_add_func("/smart-router/returns-null-no-mapping",
                    test_router_returns_null_no_mapping);

    /* Route decision */
    g_test_add_func("/smart-router/decision-copy",
                    test_route_decision_copy);
    g_test_add_func("/smart-router/decision-format-debug",
                    test_route_decision_format_debug);
    g_test_add_func("/smart-router/decision-priced-by-model",
                    test_route_decision_priced_by_model);
    g_test_add_func("/smart-router/decision-scoring-result",
                    test_route_decision_scoring_result);

    /* Session integration */
    g_test_add_func("/smart-router/session-set-routing",
                    test_session_set_routing);
    g_test_add_func("/smart-router/session-decision-roundtrip",
                    test_session_route_decision_roundtrip);
    g_test_add_func("/smart-router/session-decision-clear",
                    test_session_route_decision_clear);

    /* should_emit_debug_footer predicate */
    g_test_add_func(
        "/smart-router/should-emit-footer/no-routing-config",
        test_should_emit_debug_footer_no_routing_config);
    g_test_add_func(
        "/smart-router/should-emit-footer/debug-disabled",
        test_should_emit_debug_footer_debug_disabled);
    g_test_add_func(
        "/smart-router/should-emit-footer/no-last-route",
        test_should_emit_debug_footer_no_last_route);
    g_test_add_func(
        "/smart-router/should-emit-footer/all-conditions-met",
        test_should_emit_debug_footer_all_conditions_met);
    g_test_add_func(
        "/smart-router/should-emit-footer/clearing-last-route-flips-false",
        test_should_emit_debug_footer_clearing_last_route_flips_false);
    g_test_add_func(
        "/smart-router/should-emit-footer/clearing-routing-flips-false",
        test_should_emit_debug_footer_clearing_routing_flips_false);
    g_test_add_func(
        "/smart-router/should-emit-footer/config-is-deep-copied",
        test_should_emit_debug_footer_config_is_deep_copied);
    g_test_add_func(
        "/smart-router/should-emit-footer/idempotent",
        test_should_emit_debug_footer_idempotent);
    g_test_add_func(
        "/smart-router/should-emit-footer/survives-profile-off",
        test_should_emit_debug_footer_survives_profile_off);

    return g_test_run();
}
