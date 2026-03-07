/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-provider-health.c - Unit tests for LcProviderHealth
 *
 * These tests exercise the provider health tracker: creation,
 * success/failure recording, status transitions, availability
 * checks (with cooldown), reset, and custom thresholds.
 */

#include "libreclaw.h"

/* ========================================================================= */
/* Tests                                                                     */
/* ========================================================================= */

/**
 * test_provider_health_new:
 *
 * Verifies that a newly created health tracker has the expected
 * default thresholds when zeros are passed (failure_threshold=5,
 * cooldown_seconds=300, degraded_latency_ms=5000), and that an
 * unknown provider starts HEALTHY.
 */
static void
test_provider_health_new(void)
{
    g_autoptr(LcProviderHealth) health = NULL;
    LcHealthStatus status;

    /* Pass zeros to get defaults */
    health = lc_provider_health_new(0, 0, 0);
    g_assert_nonnull(health);

    /* Unknown provider should report HEALTHY */
    status = lc_provider_health_get_status(health, "openai");
    g_assert_cmpint(status, ==, LC_HEALTH_STATUS_HEALTHY);

    /* Unknown provider should have zero consecutive failures */
    g_assert_cmpuint(
        lc_provider_health_get_consecutive_failures(health, "openai"),
        ==, 0);

    /* Unknown provider should be available */
    g_assert_true(lc_provider_health_is_available(health, "openai"));
}

/**
 * test_provider_health_record_success:
 *
 * Records several successes with normal latency and verifies
 * the provider stays HEALTHY throughout.
 */
static void
test_provider_health_record_success(void)
{
    g_autoptr(LcProviderHealth) health = NULL;
    LcHealthStatus status;
    guint i;

    health = lc_provider_health_new(5, 60, 5000);

    for (i = 0; i < 10; i++) {
        lc_provider_health_record_success(health, "anthropic", 100.0);
    }

    status = lc_provider_health_get_status(health, "anthropic");
    g_assert_cmpint(status, ==, LC_HEALTH_STATUS_HEALTHY);

    g_assert_cmpuint(
        lc_provider_health_get_consecutive_failures(health, "anthropic"),
        ==, 0);

    g_assert_true(lc_provider_health_is_available(health, "anthropic"));
}

/**
 * test_provider_health_record_failure:
 *
 * Records failures below the threshold and verifies the provider
 * transitions to DEGRADED (at threshold/2) but not UNHEALTHY.
 */
static void
test_provider_health_record_failure(void)
{
    g_autoptr(LcProviderHealth) health = NULL;
    LcHealthStatus status;

    /* threshold=5, so degraded at >=2, unhealthy at >=5 */
    health = lc_provider_health_new(5, 60, 5000);

    /* One failure: still HEALTHY (1 < 5/2 = 2) */
    lc_provider_health_record_failure(health, "openai", "timeout");
    status = lc_provider_health_get_status(health, "openai");
    g_assert_cmpint(status, ==, LC_HEALTH_STATUS_HEALTHY);

    /* Second failure: should transition to DEGRADED (2 >= 5/2 = 2) */
    lc_provider_health_record_failure(health, "openai", "timeout");
    status = lc_provider_health_get_status(health, "openai");
    g_assert_cmpint(status, ==, LC_HEALTH_STATUS_DEGRADED);

    /* Third and fourth failures: still DEGRADED, not UNHEALTHY */
    lc_provider_health_record_failure(health, "openai", "error");
    lc_provider_health_record_failure(health, "openai", "error");
    status = lc_provider_health_get_status(health, "openai");
    g_assert_cmpint(status, ==, LC_HEALTH_STATUS_DEGRADED);

    /* Consecutive failures should be 4 */
    g_assert_cmpuint(
        lc_provider_health_get_consecutive_failures(health, "openai"),
        ==, 4);
}

/**
 * test_provider_health_unhealthy:
 *
 * Exceeds the failure threshold and verifies the provider
 * transitions to UNHEALTHY.
 */
static void
test_provider_health_unhealthy(void)
{
    g_autoptr(LcProviderHealth) health = NULL;
    LcHealthStatus status;
    guint i;

    health = lc_provider_health_new(5, 60, 5000);

    /* Record exactly 5 failures (= threshold) */
    for (i = 0; i < 5; i++) {
        lc_provider_health_record_failure(health, "openai",
                                          "server error");
    }

    status = lc_provider_health_get_status(health, "openai");
    g_assert_cmpint(status, ==, LC_HEALTH_STATUS_UNHEALTHY);

    g_assert_cmpuint(
        lc_provider_health_get_consecutive_failures(health, "openai"),
        ==, 5);
}

/**
 * test_provider_health_recovery:
 *
 * Drives a provider to UNHEALTHY, then records a success, and
 * verifies it transitions back to HEALTHY with zeroed failure count.
 */
static void
test_provider_health_recovery(void)
{
    g_autoptr(LcProviderHealth) health = NULL;
    LcHealthStatus status;
    guint i;

    health = lc_provider_health_new(5, 60, 5000);

    /* Drive to UNHEALTHY */
    for (i = 0; i < 5; i++) {
        lc_provider_health_record_failure(health, "openai", NULL);
    }
    status = lc_provider_health_get_status(health, "openai");
    g_assert_cmpint(status, ==, LC_HEALTH_STATUS_UNHEALTHY);

    /* Record a success with normal latency */
    lc_provider_health_record_success(health, "openai", 200.0);

    status = lc_provider_health_get_status(health, "openai");
    g_assert_cmpint(status, ==, LC_HEALTH_STATUS_HEALTHY);

    g_assert_cmpuint(
        lc_provider_health_get_consecutive_failures(health, "openai"),
        ==, 0);
}

/**
 * test_provider_health_is_available:
 *
 * Verifies that HEALTHY and DEGRADED providers are available,
 * while an UNHEALTHY provider within its cooldown period is not.
 */
static void
test_provider_health_is_available(void)
{
    g_autoptr(LcProviderHealth) health = NULL;
    guint i;

    /* Use a large cooldown so we stay within it during the test */
    health = lc_provider_health_new(5, 3600, 5000);

    /* HEALTHY: available */
    g_assert_true(
        lc_provider_health_is_available(health, "provider-a"));

    /* Record enough failures for DEGRADED (2 out of 5) */
    lc_provider_health_record_failure(health, "provider-b", "err");
    lc_provider_health_record_failure(health, "provider-b", "err");
    g_assert_cmpint(
        lc_provider_health_get_status(health, "provider-b"),
        ==, LC_HEALTH_STATUS_DEGRADED);
    g_assert_true(
        lc_provider_health_is_available(health, "provider-b"));

    /* Drive provider-c to UNHEALTHY */
    for (i = 0; i < 5; i++) {
        lc_provider_health_record_failure(health, "provider-c", "err");
    }
    g_assert_cmpint(
        lc_provider_health_get_status(health, "provider-c"),
        ==, LC_HEALTH_STATUS_UNHEALTHY);

    /* UNHEALTHY within cooldown: NOT available */
    g_assert_false(
        lc_provider_health_is_available(health, "provider-c"));
}

/**
 * test_provider_health_reset:
 *
 * Drives a provider to UNHEALTHY, then resets it and verifies
 * it returns to HEALTHY with zeroed failure count.
 */
static void
test_provider_health_reset(void)
{
    g_autoptr(LcProviderHealth) health = NULL;
    guint i;

    health = lc_provider_health_new(5, 60, 5000);

    /* Drive to UNHEALTHY */
    for (i = 0; i < 5; i++) {
        lc_provider_health_record_failure(health, "openai", "err");
    }
    g_assert_cmpint(
        lc_provider_health_get_status(health, "openai"),
        ==, LC_HEALTH_STATUS_UNHEALTHY);

    /* Reset */
    lc_provider_health_reset(health, "openai");

    g_assert_cmpint(
        lc_provider_health_get_status(health, "openai"),
        ==, LC_HEALTH_STATUS_HEALTHY);
    g_assert_cmpuint(
        lc_provider_health_get_consecutive_failures(health, "openai"),
        ==, 0);
    g_assert_true(
        lc_provider_health_is_available(health, "openai"));
}

/**
 * test_provider_health_consecutive_failures:
 *
 * Verifies that consecutive failure count increments correctly,
 * resets to zero on success, and tracks independently per provider.
 */
static void
test_provider_health_consecutive_failures(void)
{
    g_autoptr(LcProviderHealth) health = NULL;

    health = lc_provider_health_new(10, 60, 5000);

    /* Start at zero */
    g_assert_cmpuint(
        lc_provider_health_get_consecutive_failures(health, "prov-a"),
        ==, 0);

    /* Record 3 failures */
    lc_provider_health_record_failure(health, "prov-a", "err1");
    lc_provider_health_record_failure(health, "prov-a", "err2");
    lc_provider_health_record_failure(health, "prov-a", "err3");
    g_assert_cmpuint(
        lc_provider_health_get_consecutive_failures(health, "prov-a"),
        ==, 3);

    /* Success resets the counter */
    lc_provider_health_record_success(health, "prov-a", 50.0);
    g_assert_cmpuint(
        lc_provider_health_get_consecutive_failures(health, "prov-a"),
        ==, 0);

    /* Another failure starts fresh at 1 */
    lc_provider_health_record_failure(health, "prov-a", "err4");
    g_assert_cmpuint(
        lc_provider_health_get_consecutive_failures(health, "prov-a"),
        ==, 1);

    /* Different provider is independent */
    lc_provider_health_record_failure(health, "prov-b", "err");
    lc_provider_health_record_failure(health, "prov-b", "err");
    g_assert_cmpuint(
        lc_provider_health_get_consecutive_failures(health, "prov-b"),
        ==, 2);
    g_assert_cmpuint(
        lc_provider_health_get_consecutive_failures(health, "prov-a"),
        ==, 1);
}

/**
 * test_provider_health_custom_thresholds:
 *
 * Creates a tracker with custom failure_threshold and cooldown_seconds,
 * and verifies that UNHEALTHY transition uses the custom threshold.
 */
static void
test_provider_health_custom_thresholds(void)
{
    g_autoptr(LcProviderHealth) health = NULL;
    LcHealthStatus status;
    guint i;

    /* Custom: threshold=3, cooldown=120, degraded_latency=2000 */
    health = lc_provider_health_new(3, 120, 2000);

    /* 1 failure: DEGRADED (1 >= 3/2 = 1 in integer div) */
    lc_provider_health_record_failure(health, "custom", "err");
    status = lc_provider_health_get_status(health, "custom");
    g_assert_cmpint(status, ==, LC_HEALTH_STATUS_DEGRADED);

    /* 2nd failure: still DEGRADED (2 >= 1, but < 3) */
    lc_provider_health_record_failure(health, "custom", "err");
    status = lc_provider_health_get_status(health, "custom");
    g_assert_cmpint(status, ==, LC_HEALTH_STATUS_DEGRADED);

    /* 3rd failure: UNHEALTHY (3 >= 3) */
    lc_provider_health_record_failure(health, "custom", "err");
    status = lc_provider_health_get_status(health, "custom");
    g_assert_cmpint(status, ==, LC_HEALTH_STATUS_UNHEALTHY);

    g_assert_cmpuint(
        lc_provider_health_get_consecutive_failures(health, "custom"),
        ==, 3);

    /* With a large cooldown, provider should be unavailable */
    g_assert_false(
        lc_provider_health_is_available(health, "custom"));

    /* Verify a different threshold: threshold=2 */
    {
        g_autoptr(LcProviderHealth) health2 = NULL;

        health2 = lc_provider_health_new(2, 60, 5000);

        /* 1 failure: DEGRADED (1 >= 2/2 = 1) */
        lc_provider_health_record_failure(health2, "tiny", "err");
        status = lc_provider_health_get_status(health2, "tiny");
        g_assert_cmpint(status, ==, LC_HEALTH_STATUS_DEGRADED);

        /* 2nd failure: UNHEALTHY (2 >= 2) */
        lc_provider_health_record_failure(health2, "tiny", "err");
        status = lc_provider_health_get_status(health2, "tiny");
        g_assert_cmpint(status, ==, LC_HEALTH_STATUS_UNHEALTHY);
    }

    /* Verify that passing zeros gives defaults */
    {
        g_autoptr(LcProviderHealth) health3 = NULL;

        health3 = lc_provider_health_new(0, 0, 0);

        /* Need 5 failures (default threshold) to go UNHEALTHY */
        for (i = 0; i < 4; i++) {
            lc_provider_health_record_failure(health3, "def", "err");
        }
        status = lc_provider_health_get_status(health3, "def");
        g_assert_cmpint(status, !=, LC_HEALTH_STATUS_UNHEALTHY);

        lc_provider_health_record_failure(health3, "def", "err");
        status = lc_provider_health_get_status(health3, "def");
        g_assert_cmpint(status, ==, LC_HEALTH_STATUS_UNHEALTHY);
    }
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* Provider health tests intentionally trigger g_warning for every
     * recorded failure. Override the fatal mask so warnings don't abort. */
    g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL);

    g_test_add_func("/provider-health/new",
                    test_provider_health_new);
    g_test_add_func("/provider-health/record-success",
                    test_provider_health_record_success);
    g_test_add_func("/provider-health/record-failure",
                    test_provider_health_record_failure);
    g_test_add_func("/provider-health/unhealthy",
                    test_provider_health_unhealthy);
    g_test_add_func("/provider-health/recovery",
                    test_provider_health_recovery);
    g_test_add_func("/provider-health/is-available",
                    test_provider_health_is_available);
    g_test_add_func("/provider-health/reset",
                    test_provider_health_reset);
    g_test_add_func("/provider-health/consecutive-failures",
                    test_provider_health_consecutive_failures);
    g_test_add_func("/provider-health/custom-thresholds",
                    test_provider_health_custom_thresholds);

    return g_test_run();
}
