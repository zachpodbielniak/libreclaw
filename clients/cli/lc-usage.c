/*
 * lc-usage.c - usage subcommand: token and cost reporting
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Reads the token_usage table written by the daemon and prints an
 * aggregated spend report.  Like `libreclaw audit`, this opens its own
 * read-only connection from the configured provider rather than talking
 * to a running daemon, so it works against a stopped service.
 */

#include "libreclaw.h"
#include "lc-usage.h"
#include "lc-audit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ── CLI option variables ─────────────────────────────────── */

static gchar   *usage_config_path = NULL;
static gchar   *usage_group_by    = NULL;
static gchar   *usage_since       = NULL;
static gchar   *usage_model       = NULL;
static gchar   *usage_channel     = NULL;
static gint     usage_limit       = 0;

static GOptionEntry usage_entries[] = {
    {
        "config", 'c', 0, G_OPTION_ARG_FILENAME, &usage_config_path,
        "Path to configuration YAML file", "FILE"
    },
    {
        "group-by", 'g', 0, G_OPTION_ARG_STRING, &usage_group_by,
        "Aggregate by: model (default), provider, room, day", "KEY"
    },
    {
        "since", 's', 0, G_OPTION_ARG_STRING, &usage_since,
        "Only count usage on or after this date (YYYY-MM-DD)", "DATE"
    },
    {
        "model", 'm', 0, G_OPTION_ARG_STRING, &usage_model,
        "Only count usage for this model", "MODEL"
    },
    {
        "channel", 0, 0, G_OPTION_ARG_STRING, &usage_channel,
        "Only count usage from this channel", "CHANNEL"
    },
    {
        "limit", 'n', 0, G_OPTION_ARG_INT, &usage_limit,
        "Maximum rows to read (0 = all)", "N"
    },
    { NULL }
};

/* ── Aggregation ──────────────────────────────────────────── */

typedef struct {
    gint64 input_tokens;
    gint64 output_tokens;
    gint64 cost_usd_micros;
    gint64 requests;
} UsageBucket;

/*
 * Buckets by local day so a report lines up with the cost budget's
 * day boundary, which also rolls over at local midnight.
 */
static gchar *
day_label(gint64 epoch_secs)
{
    g_autoptr(GDateTime) dt = NULL;

    dt = g_date_time_new_from_unix_local(epoch_secs);
    if (dt == NULL)
        return g_strdup("unknown");

    return g_date_time_format(dt, "%Y-%m-%d");
}

static gchar *
bucket_key_for(const LcDbTokenUsage *r, const gchar *group_by)
{
    if (g_str_equal(group_by, "provider"))
        return g_strdup(r->provider != NULL ? r->provider : "(unknown)");

    if (g_str_equal(group_by, "room"))
        return g_strdup_printf("%s/%s",
                               r->channel != NULL ? r->channel : "(unknown)",
                               r->room != NULL ? r->room : "*");

    if (g_str_equal(group_by, "day"))
        return day_label(r->recorded_at);

    return g_strdup(r->model != NULL ? r->model : "(unknown)");
}

static gint
compare_keys(gconstpointer a, gconstpointer b)
{
    return g_strcmp0(*(const gchar * const *)a, *(const gchar * const *)b);
}

/* ── Entry point ──────────────────────────────────────────── */

gint
lc_usage_run(gint argc, gchar **argv)
{
    g_autoptr(GOptionContext) ctx = NULL;
    g_autoptr(GError)         error = NULL;
    g_autoptr(LcConfig)       config = NULL;
    g_autofree gchar         *config_path = NULL;
    g_autoptr(GPtrArray)      rows = NULL;
    g_autoptr(GHashTable)     buckets = NULL;
    g_autoptr(GPtrArray)      keys = NULL;
    GObject                  *db_obj = NULL;
    LcDatabase               *db = NULL;
    const gchar              *group_by;
    gint64                    since = 0;
    gint64                    total_in = 0, total_out = 0, total_cost = 0;
    guint                     i;
    gint                      ret = EXIT_FAILURE;

    /* ---- 1. Parse options ---- */
    ctx = g_option_context_new("- report token usage and cost");
    g_option_context_add_main_entries(ctx, usage_entries, NULL);
    g_option_context_set_summary(ctx,
        "Aggregates the token_usage table written by the daemon.\n"
        "\n"
        "Cost is derived from the pricing table (built-in defaults plus\n"
        "any 'pricing:' config overrides) at the time each turn ran.\n"
        "Models with no price are counted as free.");

    if (!g_option_context_parse(ctx, &argc, &argv, &error)) {
        g_printerr("usage: %s\n", error->message);
        return EXIT_FAILURE;
    }

    group_by = usage_group_by != NULL ? usage_group_by : "model";
    if (!g_str_equal(group_by, "model")    &&
        !g_str_equal(group_by, "provider") &&
        !g_str_equal(group_by, "room")     &&
        !g_str_equal(group_by, "day"))
    {
        g_printerr("usage: --group-by must be one of: "
                   "model, provider, room, day\n");
        return EXIT_FAILURE;
    }

    if (usage_since != NULL) {
        g_autoptr(GDateTime) dt = NULL;
        g_autofree gchar    *iso = NULL;

        iso = g_strdup_printf("%sT00:00:00Z", usage_since);
        dt  = g_date_time_new_from_iso8601(iso, NULL);
        if (dt == NULL) {
            g_printerr("usage: --since must be YYYY-MM-DD\n");
            return EXIT_FAILURE;
        }
        since = g_date_time_to_unix(dt);
    }

    /* ---- 2. Resolve and load config ---- */
    config_path = lc_audit_resolve_config_path(usage_config_path);
    if (config_path == NULL) {
        g_autofree gchar *dflt = g_build_filename(
            g_get_home_dir(), ".libreclaw", "config.yaml", NULL
        );
        g_printerr("usage: no config file found.\n");
        g_printerr("  Use:    libreclaw usage -c <config.yaml>\n");
        g_printerr("  Or create: %s\n", dflt);
        return EXIT_FAILURE;
    }

    config = lc_config_new();
    if (!lc_config_load_from_path(config, config_path, &error)) {
        g_printerr("usage: failed to load config '%s': %s\n",
                    config_path, error->message);
        return EXIT_FAILURE;
    }

    /* ---- 3. Open database (provider-aware) ---- */
    db = lc_audit_open_database(config, "usage", &db_obj, &error);
    if (db == NULL) {
        if (error != NULL)
            g_printerr("usage: %s\n", error->message);
        return EXIT_FAILURE;
    }

    /* ---- 4. Query and aggregate ---- */
    rows = lc_database_query_token_usage(db, usage_model, usage_channel,
                                         since, usage_limit, &error);
    if (rows == NULL) {
        g_printerr("usage: query failed: %s\n",
                    error != NULL ? error->message : "unknown error");
        goto out;
    }

    buckets = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

    for (i = 0; i < rows->len; i++) {
        LcDbTokenUsage   *r = g_ptr_array_index(rows, i);
        g_autofree gchar *key = NULL;
        UsageBucket      *b;

        key = bucket_key_for(r, group_by);
        b   = g_hash_table_lookup(buckets, key);
        if (b == NULL) {
            b = g_new0(UsageBucket, 1);
            g_hash_table_insert(buckets, g_strdup(key), b);
        }

        b->input_tokens    += r->input_tokens;
        b->output_tokens   += r->output_tokens;
        b->cost_usd_micros += r->cost_usd_micros;
        b->requests        += 1;

        total_in   += r->input_tokens;
        total_out  += r->output_tokens;
        total_cost += r->cost_usd_micros;
    }

    /* ---- 5. Print, sorted so output is stable across runs ---- */
    if (rows->len == 0) {
        g_print("No usage recorded%s.\n",
                since > 0 ? " in the selected period" : "");
        ret = EXIT_SUCCESS;
        goto out;
    }

    keys = g_ptr_array_new();
    {
        GHashTableIter iter;
        gpointer       k, v;

        g_hash_table_iter_init(&iter, buckets);
        while (g_hash_table_iter_next(&iter, &k, &v))
            g_ptr_array_add(keys, k);
    }
    g_ptr_array_sort(keys, compare_keys);

    g_print("%-34s %8s %12s %12s %12s\n",
            group_by, "turns", "input", "output", "cost USD");
    g_print("%-34s %8s %12s %12s %12s\n",
            "----------------------------------", "--------",
            "------------", "------------", "------------");

    for (i = 0; i < keys->len; i++) {
        const gchar *key = g_ptr_array_index(keys, i);
        UsageBucket *b   = g_hash_table_lookup(buckets, key);

        g_print("%-34s %8" G_GINT64_FORMAT " %12" G_GINT64_FORMAT
                " %12" G_GINT64_FORMAT " %12.4f\n",
                key, b->requests, b->input_tokens, b->output_tokens,
                (gdouble)b->cost_usd_micros / 1e6);
    }

    g_print("%-34s %8s %12s %12s %12s\n",
            "----------------------------------", "--------",
            "------------", "------------", "------------");
    g_print("%-34s %8u %12" G_GINT64_FORMAT " %12" G_GINT64_FORMAT
            " %12.4f\n",
            "TOTAL", rows->len, total_in, total_out,
            (gdouble)total_cost / 1e6);

    if (total_cost == 0 && (total_in > 0 || total_out > 0)) {
        g_print("\nNote: every turn used a model with no price in the "
                "table, so this total is\n"
                "      \"nothing priced\", not \"nothing spent\". Add a "
                "'pricing:' section to\n"
                "      config.yaml to price them.\n");
    }

    ret = EXIT_SUCCESS;

out:
    if (db != NULL) {
        lc_database_close(db);
        g_object_unref(db_obj);
    }
    g_clear_pointer(&usage_config_path, g_free);
    g_clear_pointer(&usage_group_by, g_free);
    g_clear_pointer(&usage_since, g_free);
    g_clear_pointer(&usage_model, g_free);
    g_clear_pointer(&usage_channel, g_free);
    return ret;
}
