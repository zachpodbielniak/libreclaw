/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-cost-budget.c - Unit tests for LcCostBudget
 *
 * These tests exercise the cost budget component: creation, limit
 * setting, usage recording, budget checking, remaining/used queries,
 * room-vs-channel precedence, channel fallback, daily reset, and
 * the no-limit sentinel behaviour.
 */

#include "libreclaw.h"

/* ========================================================================= */
/* Tests                                                                     */
/* ========================================================================= */

/**
 * test_cost_budget_new:
 *
 * Verifies that a newly created cost budget object is non-NULL.
 */
static void
test_cost_budget_new(void)
{
    LcCostBudget *budget;

    budget = lc_cost_budget_new();
    g_assert_nonnull(budget);

    g_object_unref(budget);
}

/**
 * test_cost_budget_no_limit:
 *
 * Verifies that a budget with no limit set always allows usage
 * (check_budget returns TRUE).
 */
static void
test_cost_budget_no_limit(void)
{
    LcCostBudget *budget;

    budget = lc_cost_budget_new();
    g_assert_nonnull(budget);

    /* No limit set — should always be allowed */
    g_assert_true(lc_cost_budget_check_budget(budget, "matrix", NULL));
    g_assert_true(lc_cost_budget_check_budget(budget, "matrix",
                                               "!room:example.com"));

    /* Even after recording usage, no limit means always allowed */
    lc_cost_budget_record_usage(budget, "matrix", NULL, 999999);
    g_assert_true(lc_cost_budget_check_budget(budget, "matrix", NULL));

    g_object_unref(budget);
}

/**
 * test_cost_budget_set_limit:
 *
 * Sets a daily limit and verifies that check_budget returns TRUE
 * while usage is below the limit.
 */
static void
test_cost_budget_set_limit(void)
{
    LcCostBudget *budget;

    budget = lc_cost_budget_new();
    g_assert_nonnull(budget);

    lc_cost_budget_set_limit(budget, "matrix", NULL, 1000);

    /* No usage yet — should be allowed */
    g_assert_true(lc_cost_budget_check_budget(budget, "matrix", NULL));

    /* Record some usage below the limit */
    lc_cost_budget_record_usage(budget, "matrix", NULL, 500);
    g_assert_true(lc_cost_budget_check_budget(budget, "matrix", NULL));

    /* Record more usage, still below the limit */
    lc_cost_budget_record_usage(budget, "matrix", NULL, 499);
    g_assert_true(lc_cost_budget_check_budget(budget, "matrix", NULL));

    g_object_unref(budget);
}

/**
 * test_cost_budget_exceeded:
 *
 * Sets a limit, records usage past it, and verifies that
 * check_budget returns FALSE.
 */
static void
test_cost_budget_exceeded(void)
{
    LcCostBudget *budget;

    budget = lc_cost_budget_new();
    g_assert_nonnull(budget);

    lc_cost_budget_set_limit(budget, "matrix", NULL, 1000);

    /* Record usage that exactly meets the limit */
    lc_cost_budget_record_usage(budget, "matrix", NULL, 1000);
    g_assert_false(lc_cost_budget_check_budget(budget, "matrix", NULL));

    g_object_unref(budget);

    /* Also test exceeding by going over */
    budget = lc_cost_budget_new();
    lc_cost_budget_set_limit(budget, "discord", NULL, 500);
    lc_cost_budget_record_usage(budget, "discord", NULL, 300);
    g_assert_true(lc_cost_budget_check_budget(budget, "discord", NULL));

    lc_cost_budget_record_usage(budget, "discord", NULL, 300);
    g_assert_false(lc_cost_budget_check_budget(budget, "discord", NULL));

    g_object_unref(budget);
}

/**
 * test_cost_budget_get_remaining:
 *
 * Sets a limit, records usage, and verifies that get_remaining
 * returns limit minus used.
 */
static void
test_cost_budget_get_remaining(void)
{
    LcCostBudget *budget;
    gint64 remaining;

    budget = lc_cost_budget_new();
    g_assert_nonnull(budget);

    lc_cost_budget_set_limit(budget, "matrix", NULL, 1000);

    /* No usage yet — remaining should equal the limit */
    remaining = lc_cost_budget_get_remaining(budget, "matrix", NULL);
    g_assert_cmpint(remaining, ==, 1000);

    /* Record some usage */
    lc_cost_budget_record_usage(budget, "matrix", NULL, 350);
    remaining = lc_cost_budget_get_remaining(budget, "matrix", NULL);
    g_assert_cmpint(remaining, ==, 650);

    /* Record more usage */
    lc_cost_budget_record_usage(budget, "matrix", NULL, 400);
    remaining = lc_cost_budget_get_remaining(budget, "matrix", NULL);
    g_assert_cmpint(remaining, ==, 250);

    g_object_unref(budget);
}

/**
 * test_cost_budget_get_used:
 *
 * Records multiple usage events and verifies that get_used returns
 * the cumulative total.
 */
static void
test_cost_budget_get_used(void)
{
    LcCostBudget *budget;
    gint64 used;

    budget = lc_cost_budget_new();
    g_assert_nonnull(budget);

    /* No limit set — get_used returns 0 (no tracking without a limit) */
    used = lc_cost_budget_get_used(budget, "matrix", NULL);
    g_assert_cmpint(used, ==, 0);

    /* Set a limit so usage is tracked */
    lc_cost_budget_set_limit(budget, "matrix", NULL, 10000);

    /* Record usage incrementally */
    lc_cost_budget_record_usage(budget, "matrix", NULL, 100);
    used = lc_cost_budget_get_used(budget, "matrix", NULL);
    g_assert_cmpint(used, ==, 100);

    lc_cost_budget_record_usage(budget, "matrix", NULL, 250);
    used = lc_cost_budget_get_used(budget, "matrix", NULL);
    g_assert_cmpint(used, ==, 350);

    lc_cost_budget_record_usage(budget, "matrix", NULL, 50);
    used = lc_cost_budget_get_used(budget, "matrix", NULL);
    g_assert_cmpint(used, ==, 400);

    g_object_unref(budget);
}

/**
 * test_cost_budget_room_precedence:
 *
 * Sets both a channel-wide limit and a room-specific limit.
 * Verifies that room-specific limit takes precedence when
 * querying for that room.
 */
static void
test_cost_budget_room_precedence(void)
{
    LcCostBudget *budget;

    budget = lc_cost_budget_new();
    g_assert_nonnull(budget);

    /* Channel-wide limit: 1000 tokens */
    lc_cost_budget_set_limit(budget, "matrix", NULL, 1000);

    /* Room-specific limit: 200 tokens (stricter) */
    lc_cost_budget_set_limit(budget, "matrix", "!room:example.com", 200);

    /* Record 150 tokens in the room — under room limit */
    lc_cost_budget_record_usage(budget, "matrix", "!room:example.com", 150);
    g_assert_true(lc_cost_budget_check_budget(budget, "matrix",
                                               "!room:example.com"));

    /* Record 100 more — now 250, over the room limit of 200 */
    lc_cost_budget_record_usage(budget, "matrix", "!room:example.com", 100);
    g_assert_false(lc_cost_budget_check_budget(budget, "matrix",
                                                "!room:example.com"));

    /* Channel-wide (no room) should still be under its 1000 limit */
    g_assert_true(lc_cost_budget_check_budget(budget, "matrix", NULL));

    g_object_unref(budget);
}

/**
 * test_cost_budget_channel_fallback:
 *
 * Sets a channel-wide limit only (no room-specific limit).
 * Verifies that querying for a specific room falls back to
 * the channel-wide limit.
 */
static void
test_cost_budget_channel_fallback(void)
{
    LcCostBudget *budget;

    budget = lc_cost_budget_new();
    g_assert_nonnull(budget);

    /* Only set a channel-wide limit */
    lc_cost_budget_set_limit(budget, "matrix", NULL, 500);

    /* Room query should fall back to channel limit */
    g_assert_true(lc_cost_budget_check_budget(budget, "matrix",
                                               "!room:example.com"));

    /* Record usage against the room */
    lc_cost_budget_record_usage(budget, "matrix", "!room:example.com", 400);
    g_assert_true(lc_cost_budget_check_budget(budget, "matrix",
                                               "!room:example.com"));

    /* Push past the channel limit */
    lc_cost_budget_record_usage(budget, "matrix", "!room:example.com", 200);
    g_assert_false(lc_cost_budget_check_budget(budget, "matrix",
                                                "!room:example.com"));

    g_object_unref(budget);
}

/**
 * test_cost_budget_reset_daily:
 *
 * Records usage, resets daily counters, and verifies that the
 * usage counters are back to zero.
 */
static void
test_cost_budget_reset_daily(void)
{
    LcCostBudget *budget;
    gint64 used;

    budget = lc_cost_budget_new();
    g_assert_nonnull(budget);

    lc_cost_budget_set_limit(budget, "matrix", NULL, 1000);
    lc_cost_budget_record_usage(budget, "matrix", NULL, 800);

    used = lc_cost_budget_get_used(budget, "matrix", NULL);
    g_assert_cmpint(used, ==, 800);

    /* Reset daily counters */
    lc_cost_budget_reset_daily(budget);

    /* Usage should be zero after reset */
    used = lc_cost_budget_get_used(budget, "matrix", NULL);
    g_assert_cmpint(used, ==, 0);

    /* Budget should be allowed again */
    g_assert_true(lc_cost_budget_check_budget(budget, "matrix", NULL));

    /* Remaining should be back to the full limit */
    g_assert_cmpint(lc_cost_budget_get_remaining(budget, "matrix", NULL),
                    ==, 1000);

    g_object_unref(budget);
}

/**
 * test_cost_budget_no_limit_returns_max:
 *
 * With no limit set, get_remaining should return G_MAXINT64 to
 * indicate effectively unlimited budget.
 */
static void
test_cost_budget_no_limit_returns_max(void)
{
    LcCostBudget *budget;
    gint64 remaining;

    budget = lc_cost_budget_new();
    g_assert_nonnull(budget);

    /* No limit set — remaining should be G_MAXINT64 */
    remaining = lc_cost_budget_get_remaining(budget, "matrix", NULL);
    g_assert_cmpint(remaining, ==, G_MAXINT64);

    remaining = lc_cost_budget_get_remaining(budget, "matrix",
                                              "!room:example.com");
    g_assert_cmpint(remaining, ==, G_MAXINT64);

    /* Even after recording usage, no limit means G_MAXINT64 remaining */
    lc_cost_budget_record_usage(budget, "matrix", NULL, 5000);
    remaining = lc_cost_budget_get_remaining(budget, "matrix", NULL);
    g_assert_cmpint(remaining, ==, G_MAXINT64);

    g_object_unref(budget);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

/*
 * A configuration read again: what stays keeps what it used today, what
 * is gone no longer limits anything.
 */
static void
test_cost_budget_set_limits(void)
{
    g_autoptr(LcCostBudget) budget = lc_cost_budget_new();
    g_autoptr(GPtrArray) limits = g_ptr_array_new();
    LcConfigBudgetLimit kept = { 0 };

    kept.channel = (gchar *)"matrix";
    kept.room = (gchar *)"!a:example.org";
    kept.daily_token_limit = 500;
    g_ptr_array_add(limits, &kept);

    lc_cost_budget_set_limit(budget, "matrix", "!a:example.org", 100);
    lc_cost_budget_set_limit(budget, "irc", NULL, 100);
    lc_cost_budget_record_usage(budget, "matrix", "!a:example.org", 120);
    lc_cost_budget_record_usage(budget, "irc", "#a", 120);
    g_assert_false(lc_cost_budget_check_budget(budget, "irc", "#a"));

    lc_cost_budget_set_limits(budget, limits);
    g_assert_cmpint(lc_cost_budget_get_used(budget, "matrix",
                                            "!a:example.org"), ==, 120);
    g_assert_cmpint(lc_cost_budget_get_remaining(budget, "matrix",
                                                 "!a:example.org"), ==, 380);
    g_assert_true(lc_cost_budget_check_budget(budget, "irc", "#a"));

    lc_cost_budget_set_limits(budget, NULL);
    g_assert_cmpint(lc_cost_budget_get_remaining(budget, "matrix",
                                                 "!a:example.org"), ==,
                    G_MAXINT64);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* Cost budget tests intentionally trigger g_warning when budgets
     * are exceeded. Override the fatal mask so warnings don't abort. */
    g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL);

    g_test_add_func("/cost-budget/new",
                    test_cost_budget_new);
    g_test_add_func("/cost-budget/no-limit",
                    test_cost_budget_no_limit);
    g_test_add_func("/cost-budget/set-limit",
                    test_cost_budget_set_limit);
    g_test_add_func("/cost-budget/exceeded",
                    test_cost_budget_exceeded);
    g_test_add_func("/cost-budget/get-remaining",
                    test_cost_budget_get_remaining);
    g_test_add_func("/cost-budget/get-used",
                    test_cost_budget_get_used);
    g_test_add_func("/cost-budget/room-precedence",
                    test_cost_budget_room_precedence);
    g_test_add_func("/cost-budget/channel-fallback",
                    test_cost_budget_channel_fallback);
    g_test_add_func("/cost-budget/set-limits",
                    test_cost_budget_set_limits);
    g_test_add_func("/cost-budget/reset-daily",
                    test_cost_budget_reset_daily);
    g_test_add_func("/cost-budget/no-limit-returns-max",
                    test_cost_budget_no_limit_returns_max);

    return g_test_run();
}
