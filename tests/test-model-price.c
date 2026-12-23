/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-model-price.c - Unit tests for LcModelPriceTable
 *
 * Cost is money, and this is the only place tokens become money, so the
 * edges matter more than usual:
 *
 *   - unknown models must be distinguishable from free ones
 *   - rounding must be to the nearest micro-dollar, not truncated
 *   - a config override must beat the built-in default
 *   - lookups must be case-insensitive (config writes aliases, the
 *     router reports whatever the provider called itself)
 *   - negative token counts must never produce a negative cost that
 *     silently offsets a running total
 */

#include "libreclaw.h"
#include <ai-glib.h>

/* ================================================================= */
/* Built-in table                                                     */
/* ================================================================= */

static void
test_builtin_prices_present(void)
{
    g_autoptr(LcModelPriceTable) t = lc_model_price_table_new();
    gdouble  in = 0, out = 0;
    gboolean is_free = TRUE;

    g_assert_true(lc_model_price_table_lookup(t, "claude-opus-5",
                                              &in, &out, &is_free));
    g_assert_cmpfloat(in, ==, 5.00);
    g_assert_cmpfloat(out, ==, 25.00);
    g_assert_false(is_free);

    /* Config aliases resolve too — the router reports these. */
    g_assert_true(lc_model_price_table_lookup(t, "haiku", &in, &out, NULL));
    g_assert_cmpfloat(in, ==, 0.10);
    g_assert_cmpfloat(out, ==, 0.50);
}

/*
 * Every model ai-glib lists for Claude Code has a price: one without is
 * reported as "not priced", and a turn on it counts for nothing in the
 * routing estimate.  The list is ai-glib's, so a new model fails here
 * instead of being forgotten.  An alias costs what its newest model does.
 */
static void
on_models(GObject *source, GAsyncResult *result, gpointer user_data)
{
    GList **models = user_data;
    g_autoptr(GError) error = NULL;

    *models = ai_provider_list_models_finish(AI_PROVIDER(source), result,
                                             &error);
    g_assert_no_error(error);
}

static void
test_builtin_prices_cover_claude_code(void)
{
    static const gchar *const newest[][2] = {
        { "fable",  "claude-fable-5-2" },
        { "opus",   "claude-opus-5-6" },
        { "sonnet", "claude-sonnet-5-6" },
        { "haiku",  "claude-haiku-5-5" }
    };
    g_autoptr(LcModelPriceTable) t = lc_model_price_table_new();
    g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
    GList *models = NULL;
    GList *l;
    gint64 start = g_get_monotonic_time();
    guint i;

    ai_provider_list_models_async(AI_PROVIDER(client), NULL, on_models,
                                  &models);
    while (models == NULL &&
           g_get_monotonic_time() - start < 10 * G_USEC_PER_SEC)
        g_main_context_iteration(NULL, FALSE);
    g_assert_nonnull(models);

    for (l = models; l != NULL; l = l->next) {
        if (!lc_model_price_table_is_priced(t, l->data))
            g_error("%s has no price", (const gchar *)l->data);
    }
    g_list_free_full(models, g_free);

    for (i = 0; i < G_N_ELEMENTS(newest); i++) {
        gdouble in = 0, out = 0, alias_in = 1, alias_out = 1;

        g_assert_true(lc_model_price_table_lookup(t, newest[i][0],
                                                  &alias_in, &alias_out,
                                                  NULL));
        g_assert_true(lc_model_price_table_lookup(t, newest[i][1],
                                                  &in, &out, NULL));
        g_assert_cmpfloat(alias_in, ==, in);
        g_assert_cmpfloat(alias_out, ==, out);
    }
}

static void
test_lookup_is_case_insensitive(void)
{
    g_autoptr(LcModelPriceTable) t = lc_model_price_table_new();
    gdouble in = 0;

    g_assert_true(lc_model_price_table_lookup(t, "CLAUDE-OPUS-5",
                                              &in, NULL, NULL));
    g_assert_cmpfloat(in, ==, 5.00);

    g_assert_true(lc_model_price_table_lookup(t, "OpUs", NULL, NULL, NULL));
}

static void
test_lookup_unknown_model(void)
{
    g_autoptr(LcModelPriceTable) t = lc_model_price_table_new();

    g_assert_false(lc_model_price_table_lookup(t, "gpt-9-ultra",
                                               NULL, NULL, NULL));
    g_assert_false(lc_model_price_table_lookup(t, NULL, NULL, NULL, NULL));
    g_assert_false(lc_model_price_table_lookup(t, "", NULL, NULL, NULL));
}

/* ================================================================= */
/* Cost arithmetic                                                    */
/* ================================================================= */

static void
test_cost_basic(void)
{
    g_autoptr(LcModelPriceTable) t = lc_model_price_table_new();
    gint64 micros;

    /* 1M in @ $5 + 1M out @ $25 = $30.00 = 30_000_000 micro-dollars */
    micros = lc_model_price_table_cost_micros(t, "claude-opus-5",
                                              1000000, 1000000);
    g_assert_cmpint(micros, ==, 30000000);

    /* 1000 in + 500 out on Haiku 4.5:
     *   1000/1e6 * 1.00  = 0.001
     *    500/1e6 * 5.00  = 0.0025
     *   total $0.0035    = 3500 micro-dollars */
    micros = lc_model_price_table_cost_micros(t, "claude-haiku-4-5", 1000, 500);
    g_assert_cmpint(micros, ==, 3500);
}

/* Sub-micro-dollar amounts must round, not truncate to zero. */
static void
test_cost_rounds_to_nearest_micro(void)
{
    g_autoptr(LcModelPriceTable) t = lc_model_price_table_new();
    gint64 micros;

    /* 1 input token on Haiku 4.5 ($1/Mtok) = $0.000001 = exactly 1 micro. */
    micros = lc_model_price_table_cost_micros(t, "claude-haiku-4-5", 1, 0);
    g_assert_cmpint(micros, ==, 1);

    /* 1 output token on Haiku 4.5 ($5/Mtok) = $0.000005 = 5 micros. */
    micros = lc_model_price_table_cost_micros(t, "claude-haiku-4-5", 0, 1);
    g_assert_cmpint(micros, ==, 5);
}

static void
test_cost_unknown_model_is_zero(void)
{
    g_autoptr(LcModelPriceTable) t = lc_model_price_table_new();

    g_assert_cmpint(lc_model_price_table_cost_micros(t, "mystery-model",
                                                     1000000, 1000000),
                    ==, 0);
    g_assert_cmpint(lc_model_price_table_cost_micros(t, NULL, 100, 100),
                    ==, 0);
}

/*
 * The distinction that makes a zero total meaningful: an unknown model
 * is NOT priced, an explicitly-free one IS priced (at nothing).
 */
static void
test_free_vs_unknown_are_distinguishable(void)
{
    g_autoptr(LcModelPriceTable) t = lc_model_price_table_new();

    lc_model_price_table_set(t, "grok-code-fast-1", 0.0, 0.0, TRUE);

    g_assert_true(lc_model_price_table_lookup(t, "grok-code-fast-1",
                                              NULL, NULL, NULL));
    g_assert_false(lc_model_price_table_is_priced(t, "grok-code-fast-1"));
    g_assert_cmpint(lc_model_price_table_cost_micros(t, "grok-code-fast-1",
                                                     999999, 999999),
                    ==, 0);

    /* Unknown: not in the table at all. */
    g_assert_false(lc_model_price_table_lookup(t, "who-knows",
                                               NULL, NULL, NULL));
    g_assert_false(lc_model_price_table_is_priced(t, "who-knows"));

    /* A real priced model is priced. */
    g_assert_true(lc_model_price_table_is_priced(t, "claude-opus-5"));
}

/* A free model must stay free even if prices were also supplied. */
static void
test_free_flag_beats_prices(void)
{
    g_autoptr(LcModelPriceTable) t = lc_model_price_table_new();

    lc_model_price_table_set(t, "promo-model", 99.0, 99.0, TRUE);

    g_assert_cmpint(lc_model_price_table_cost_micros(t, "promo-model",
                                                     1000000, 1000000),
                    ==, 0);
    g_assert_false(lc_model_price_table_is_priced(t, "promo-model"));
}

/* Negative counts would be an upstream bug; they must not credit back. */
static void
test_cost_clamps_negative_tokens(void)
{
    g_autoptr(LcModelPriceTable) t = lc_model_price_table_new();

    g_assert_cmpint(lc_model_price_table_cost_micros(t, "claude-opus-5",
                                                     -1000000, -1000000),
                    ==, 0);

    /* One negative, one positive: only the positive side counts. */
    g_assert_cmpint(lc_model_price_table_cost_micros(t, "claude-opus-5",
                                                     -1000000, 1000000),
                    ==, 25000000);
}

static void
test_cost_zero_tokens(void)
{
    g_autoptr(LcModelPriceTable) t = lc_model_price_table_new();

    g_assert_cmpint(lc_model_price_table_cost_micros(t, "claude-opus-5",
                                                     0, 0),
                    ==, 0);
}

/* Large but realistic totals must not overflow or lose precision. */
static void
test_cost_large_token_counts(void)
{
    g_autoptr(LcModelPriceTable) t = lc_model_price_table_new();
    gint64 micros;

    /* 1e9 input tokens on opus = 1000 * $5 = $5000 = 5e9 micros. */
    micros = lc_model_price_table_cost_micros(t, "claude-opus-5",
                                              G_GINT64_CONSTANT(1000000000),
                                              0);
    g_assert_cmpint(micros, ==, G_GINT64_CONSTANT(5000000000));
}

/* ================================================================= */
/* Overrides                                                          */
/* ================================================================= */

static void
test_set_overrides_builtin(void)
{
    g_autoptr(LcModelPriceTable) t = lc_model_price_table_new();
    gdouble in = 0, out = 0;

    lc_model_price_table_set(t, "claude-opus-5", 1.0, 2.0, FALSE);

    g_assert_true(lc_model_price_table_lookup(t, "claude-opus-5",
                                              &in, &out, NULL));
    g_assert_cmpfloat(in, ==, 1.0);
    g_assert_cmpfloat(out, ==, 2.0);

    /* 1M + 1M at the new rate = $3.00 */
    g_assert_cmpint(lc_model_price_table_cost_micros(t, "claude-opus-5",
                                                     1000000, 1000000),
                    ==, 3000000);
}

static void
test_set_adds_new_model(void)
{
    g_autoptr(LcModelPriceTable) t = lc_model_price_table_new();

    g_assert_false(lc_model_price_table_lookup(t, "custom-llm",
                                               NULL, NULL, NULL));

    lc_model_price_table_set(t, "custom-llm", 2.0, 4.0, FALSE);

    g_assert_true(lc_model_price_table_is_priced(t, "custom-llm"));
    g_assert_cmpint(lc_model_price_table_cost_micros(t, "custom-llm",
                                                     1000000, 0),
                    ==, 2000000);
}

/* Overriding twice keeps the last value, not the first. */
static void
test_set_is_idempotent_last_wins(void)
{
    g_autoptr(LcModelPriceTable) t = lc_model_price_table_new();
    gdouble in = 0;

    lc_model_price_table_set(t, "x", 1.0, 1.0, FALSE);
    lc_model_price_table_set(t, "x", 7.0, 7.0, FALSE);

    g_assert_true(lc_model_price_table_lookup(t, "x", &in, NULL, NULL));
    g_assert_cmpfloat(in, ==, 7.0);
}

static void
test_new_from_null_config(void)
{
    g_autoptr(LcModelPriceTable) t = NULL;

    /* NULL config must still yield the built-in defaults. */
    t = lc_model_price_table_new_from_config(NULL);
    g_assert_nonnull(t);
    g_assert_true(lc_model_price_table_is_priced(t, "claude-opus-5"));
}

/* ================================================================= */
/* Config integration                                                 */
/* ================================================================= */

static gchar *
write_temp_config(const gchar *yaml)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    gchar            *path;

    dir = g_dir_make_tmp("lc-price-test-XXXXXX", &error);
    g_assert_no_error(error);

    path = g_build_filename(dir, "config.yaml", NULL);
    g_assert_true(g_file_set_contents(path, yaml, -1, &error));
    g_assert_no_error(error);

    return path;
}

static void
test_config_overrides_and_free_flag(void)
{
    g_autoptr(LcConfig)          config = NULL;
    g_autoptr(LcModelPriceTable) t = NULL;
    g_autoptr(GError)            error = NULL;
    g_autofree gchar            *path = NULL;
    gdouble                      in = 0, out = 0;

    path = write_temp_config(
        "pricing:\n"
        "  models:\n"
        "    - model: claude-opus-5\n"
        "      input_per_mtok: 9.5\n"
        "      output_per_mtok: 19.5\n"
        "    - model: grok-code-fast-1\n"
        "      free: true\n"
        "    - model: brand-new-model\n"
        "      input_per_mtok: 0.25\n"
        "      output_per_mtok: 0.75\n");

    config = lc_config_new();
    g_assert_true(lc_config_load_from_path(config, path, &error));
    g_assert_no_error(error);

    t = lc_model_price_table_new_from_config(config);

    /* Override beats the built-in. */
    g_assert_true(lc_model_price_table_lookup(t, "claude-opus-5",
                                              &in, &out, NULL));
    g_assert_cmpfloat(in, ==, 9.5);
    g_assert_cmpfloat(out, ==, 19.5);

    /* Explicit free flag. */
    g_assert_false(lc_model_price_table_is_priced(t, "grok-code-fast-1"));
    g_assert_cmpint(lc_model_price_table_cost_micros(t, "grok-code-fast-1",
                                                     1000000, 1000000),
                    ==, 0);

    /* New model added by config. */
    g_assert_true(lc_model_price_table_is_priced(t, "brand-new-model"));
    g_assert_cmpint(lc_model_price_table_cost_micros(t, "brand-new-model",
                                                     1000000, 1000000),
                    ==, 1000000);

    /* Untouched built-ins survive. */
    g_assert_true(lc_model_price_table_is_priced(t, "claude-haiku-4-5"));
}

/* An entry with no prices and no free flag is a typo; treat as free but
 * do not silently price it at zero as if we knew. */
static void
test_config_entry_without_prices_is_free(void)
{
    g_autoptr(LcConfig)          config = NULL;
    g_autoptr(LcModelPriceTable) t = NULL;
    g_autoptr(GError)            error = NULL;
    g_autofree gchar            *path = NULL;

    path = write_temp_config(
        "pricing:\n"
        "  models:\n"
        "    - model: typo-model\n");

    config = lc_config_new();
    g_assert_true(lc_config_load_from_path(config, path, &error));

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*has no prices and is not marked free*");
    t = lc_model_price_table_new_from_config(config);
    g_test_assert_expected_messages();

    g_assert_false(lc_model_price_table_is_priced(t, "typo-model"));
}

static void
test_config_without_pricing_section(void)
{
    g_autoptr(LcConfig)          config = NULL;
    g_autoptr(LcModelPriceTable) t = NULL;
    g_autoptr(GError)            error = NULL;
    g_autofree gchar            *path = NULL;

    path = write_temp_config("agent:\n  name: test\n");

    config = lc_config_new();
    g_assert_true(lc_config_load_from_path(config, path, &error));
    g_assert_no_error(error);

    g_assert_null(lc_config_get_model_prices(config));

    t = lc_model_price_table_new_from_config(config);
    g_assert_true(lc_model_price_table_is_priced(t, "claude-opus-5"));
}

/* ================================================================= */
/* Budget limits config                                               */
/* ================================================================= */

/*
 * The documented schema is nested per-channel with an optional "rooms"
 * sub-mapping, not a flat list -- see data/default-config.yaml.
 */
static void
test_config_budget_limits(void)
{
    g_autoptr(LcConfig)  config = NULL;
    g_autoptr(GError)    error = NULL;
    g_autofree gchar    *path = NULL;
    GPtrArray           *limits;
    guint                i;
    gboolean             saw_channel_wide = FALSE;
    gboolean             saw_expensive = FALSE;
    gboolean             saw_cheap = FALSE;

    path = write_temp_config(
        "cost_budget:\n"
        "  matrix:\n"
        "    daily_limit_tokens: 2000000\n"
        "    rooms:\n"
        "      \"!expensive:example.com\":\n"
        "        daily_limit_tokens: 100000\n"
        "      \"!cheap:example.com\":\n"
        "        daily_limit_tokens: 10000\n"
        "  local:\n"
        "    daily_limit_tokens: 0\n");

    config = lc_config_new();
    g_assert_true(lc_config_load_from_path(config, path, &error));
    g_assert_no_error(error);

    limits = lc_config_get_budget_limits(config);
    g_assert_nonnull(limits);

    /* matrix channel-wide + two matrix rooms.  local is 0 = unlimited,
     * which must NOT produce an entry. */
    g_assert_cmpuint(limits->len, ==, 3);

    for (i = 0; i < limits->len; i++) {
        LcConfigBudgetLimit *b = g_ptr_array_index(limits, i);

        g_assert_cmpstr(b->channel, ==, "matrix");

        if (b->room == NULL) {
            saw_channel_wide = TRUE;
            g_assert_cmpint(b->daily_token_limit, ==, 2000000);
        } else if (g_str_equal(b->room, "!expensive:example.com")) {
            saw_expensive = TRUE;
            g_assert_cmpint(b->daily_token_limit, ==, 100000);
        } else if (g_str_equal(b->room, "!cheap:example.com")) {
            saw_cheap = TRUE;
            g_assert_cmpint(b->daily_token_limit, ==, 10000);
        }
    }

    g_assert_true(saw_channel_wide);
    g_assert_true(saw_expensive);
    g_assert_true(saw_cheap);
}

/* 0 means unlimited, so an all-zero section yields no limits at all
 * rather than a set of zero-token (instantly-exceeded) budgets. */
static void
test_config_budget_limits_zero_is_unlimited(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error = NULL;
    g_autofree gchar   *path = NULL;

    path = write_temp_config(
        "cost_budget:\n"
        "  matrix:\n"
        "    daily_limit_tokens: 0\n"
        "  local:\n"
        "    daily_limit_tokens: 0\n");

    config = lc_config_new();
    g_assert_true(lc_config_load_from_path(config, path, &error));

    g_assert_null(lc_config_get_budget_limits(config));
}

/* Garbage and negative values are ignored rather than becoming a
 * zero-token budget that blocks every request. */
static void
test_config_budget_limits_ignores_bad_values(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error = NULL;
    g_autofree gchar   *path = NULL;
    GPtrArray          *limits;

    path = write_temp_config(
        "cost_budget:\n"
        "  matrix:\n"
        "    daily_limit_tokens: not-a-number\n"
        "  slack:\n"
        "    daily_limit_tokens: -5\n"
        "  good:\n"
        "    daily_limit_tokens: 42\n");

    config = lc_config_new();
    g_assert_true(lc_config_load_from_path(config, path, &error));

    limits = lc_config_get_budget_limits(config);
    g_assert_nonnull(limits);
    g_assert_cmpuint(limits->len, ==, 1);
    g_assert_cmpstr(((LcConfigBudgetLimit *)
                     g_ptr_array_index(limits, 0))->channel, ==, "good");
}

static void
test_config_without_budget_section(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error = NULL;
    g_autofree gchar   *path = NULL;

    path = write_temp_config("agent:\n  name: test\n");

    config = lc_config_new();
    g_assert_true(lc_config_load_from_path(config, path, &error));

    g_assert_null(lc_config_get_budget_limits(config));
}

/* ================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/model-price/builtin-present",
                    test_builtin_prices_present);
    g_test_add_func("/model-price/builtin-covers-claude-code",
                    test_builtin_prices_cover_claude_code);
    g_test_add_func("/model-price/lookup-case-insensitive",
                    test_lookup_is_case_insensitive);
    g_test_add_func("/model-price/lookup-unknown",
                    test_lookup_unknown_model);

    g_test_add_func("/model-price/cost-basic",
                    test_cost_basic);
    g_test_add_func("/model-price/cost-rounds-to-nearest-micro",
                    test_cost_rounds_to_nearest_micro);
    g_test_add_func("/model-price/cost-unknown-is-zero",
                    test_cost_unknown_model_is_zero);
    g_test_add_func("/model-price/free-vs-unknown",
                    test_free_vs_unknown_are_distinguishable);
    g_test_add_func("/model-price/free-flag-beats-prices",
                    test_free_flag_beats_prices);
    g_test_add_func("/model-price/cost-clamps-negative",
                    test_cost_clamps_negative_tokens);
    g_test_add_func("/model-price/cost-zero-tokens",
                    test_cost_zero_tokens);
    g_test_add_func("/model-price/cost-large-counts",
                    test_cost_large_token_counts);

    g_test_add_func("/model-price/set-overrides-builtin",
                    test_set_overrides_builtin);
    g_test_add_func("/model-price/set-adds-new-model",
                    test_set_adds_new_model);
    g_test_add_func("/model-price/set-last-wins",
                    test_set_is_idempotent_last_wins);
    g_test_add_func("/model-price/new-from-null-config",
                    test_new_from_null_config);

    g_test_add_func("/model-price/config-overrides",
                    test_config_overrides_and_free_flag);
    g_test_add_func("/model-price/config-entry-without-prices",
                    test_config_entry_without_prices_is_free);
    g_test_add_func("/model-price/config-no-pricing-section",
                    test_config_without_pricing_section);

    g_test_add_func("/model-price/config-budget-limits",
                    test_config_budget_limits);
    g_test_add_func("/model-price/config-budget-limits-zero-unlimited",
                    test_config_budget_limits_zero_is_unlimited);
    g_test_add_func("/model-price/config-budget-limits-bad-values",
                    test_config_budget_limits_ignores_bad_values);
    g_test_add_func("/model-price/config-no-budget-section",
                    test_config_without_budget_section);

    return g_test_run();
}
