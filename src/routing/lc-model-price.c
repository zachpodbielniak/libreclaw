/*
 * lc-model-price.c - Model pricing table and cost arithmetic
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

#include <math.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Built-in price table                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    const gchar *name;
    gdouble      in_per_m;    /* USD per million input tokens  */
    gdouble      out_per_m;   /* USD per million output tokens */
} BuiltinPrice;

/*
 * Kept in sync with the routing scorer's estimates.  Aliases are listed
 * alongside dated model IDs because config names providers by alias and
 * the router reports whichever it selected.
 */
static const BuiltinPrice BUILTIN_PRICES[] = {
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
    { "claude-opus-4-8",            5.00, 25.00 },
    { "claude-opus-4-7",            5.00, 25.00 },
    { "claude-opus-4-6",            5.00, 25.00 },
    { "claude-opus-4-5",            5.00, 25.00 },
    { "claude-sonnet-4-6",          3.00, 15.00 },
    { "claude-sonnet-4-5",          3.00, 15.00 },
    { "claude-opus-4-1",           15.00, 75.00 },
};

/* ------------------------------------------------------------------ */
/* Private structure                                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    gdouble  in_per_m;
    gdouble  out_per_m;
    gboolean is_free;
} PriceEntry;

struct _LcModelPriceTable {
    GObject     parent_instance;
    GHashTable *prices;   /* lowercased model name -> PriceEntry* */
};

G_DEFINE_FINAL_TYPE(LcModelPriceTable, lc_model_price_table, G_TYPE_OBJECT)

static void
price_entry_free(gpointer data)
{
    g_slice_free(PriceEntry, data);
}

/* ------------------------------------------------------------------ */
/* GObject lifecycle                                                   */
/* ------------------------------------------------------------------ */

static void
lc_model_price_table_dispose(GObject *object)
{
    LcModelPriceTable *self = LC_MODEL_PRICE_TABLE(object);

    g_clear_pointer(&self->prices, g_hash_table_unref);

    G_OBJECT_CLASS(lc_model_price_table_parent_class)->dispose(object);
}

static void
lc_model_price_table_class_init(LcModelPriceTableClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = lc_model_price_table_dispose;
}

static void
lc_model_price_table_init(LcModelPriceTable *self)
{
    self->prices = g_hash_table_new_full(g_str_hash, g_str_equal,
                                         g_free, price_entry_free);
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void
lc_model_price_table_set(
    LcModelPriceTable *self,
    const gchar       *model,
    gdouble            input_per_mtok,
    gdouble            output_per_mtok,
    gboolean           is_free
){
    PriceEntry *entry;

    g_return_if_fail(LC_IS_MODEL_PRICE_TABLE(self));
    g_return_if_fail(model != NULL && model[0] != '\0');

    entry = g_slice_new0(PriceEntry);
    entry->in_per_m  = input_per_mtok;
    entry->out_per_m = output_per_mtok;
    entry->is_free   = is_free;

    /* Lookups are case-insensitive; normalise on the way in so the hash
     * table itself can stay a plain g_str_hash. */
    g_hash_table_replace(self->prices, g_ascii_strdown(model, -1), entry);
}

LcModelPriceTable *
lc_model_price_table_new(void)
{
    LcModelPriceTable *self;
    gsize              i;

    self = g_object_new(LC_TYPE_MODEL_PRICE_TABLE, NULL);

    for (i = 0; i < G_N_ELEMENTS(BUILTIN_PRICES); i++) {
        lc_model_price_table_set(self,
                                 BUILTIN_PRICES[i].name,
                                 BUILTIN_PRICES[i].in_per_m,
                                 BUILTIN_PRICES[i].out_per_m,
                                 FALSE);
    }

    return self;
}

LcModelPriceTable *
lc_model_price_table_new_from_config(LcConfig *config)
{
    LcModelPriceTable *self;
    GPtrArray         *entries;   /* transfer none — owned by @config */
    guint              i;

    self = lc_model_price_table_new();

    if (config == NULL)
        return self;

    entries = lc_config_get_model_prices(config);
    if (entries == NULL)
        return self;

    for (i = 0; i < entries->len; i++) {
        LcConfigModelPrice *cp = g_ptr_array_index(entries, i);

        lc_model_price_table_set(self, cp->model,
                                 cp->input_per_mtok,
                                 cp->output_per_mtok,
                                 cp->is_free);
    }

    return self;
}

gboolean
lc_model_price_table_lookup(
    LcModelPriceTable *self,
    const gchar       *model,
    gdouble           *out_input_per_mtok,
    gdouble           *out_output_per_mtok,
    gboolean          *out_is_free
){
    g_autofree gchar *key = NULL;
    PriceEntry       *entry;

    g_return_val_if_fail(LC_IS_MODEL_PRICE_TABLE(self), FALSE);

    if (model == NULL || model[0] == '\0')
        return FALSE;

    key   = g_ascii_strdown(model, -1);
    entry = g_hash_table_lookup(self->prices, key);
    if (entry == NULL)
        return FALSE;

    if (out_input_per_mtok != NULL)
        *out_input_per_mtok = entry->in_per_m;
    if (out_output_per_mtok != NULL)
        *out_output_per_mtok = entry->out_per_m;
    if (out_is_free != NULL)
        *out_is_free = entry->is_free;

    return TRUE;
}

gint64
lc_model_price_table_cost_micros(
    LcModelPriceTable *self,
    const gchar       *model,
    gint64             input_tokens,
    gint64             output_tokens
){
    gdouble  in_per_m = 0.0;
    gdouble  out_per_m = 0.0;
    gboolean is_free = FALSE;
    gdouble  usd;

    g_return_val_if_fail(LC_IS_MODEL_PRICE_TABLE(self), 0);

    if (!lc_model_price_table_lookup(self, model, &in_per_m, &out_per_m,
                                     &is_free))
        return 0;

    if (is_free)
        return 0;

    /* Negative counts would be a bug upstream, but must not produce a
     * negative cost that silently offsets a running total. */
    if (input_tokens < 0)
        input_tokens = 0;
    if (output_tokens < 0)
        output_tokens = 0;

    usd = ((gdouble)input_tokens  / 1e6) * in_per_m
        + ((gdouble)output_tokens / 1e6) * out_per_m;

    return (gint64)llround(usd * 1e6);
}

gboolean
lc_model_price_table_is_priced(
    LcModelPriceTable *self,
    const gchar       *model
){
    gboolean is_free = FALSE;

    g_return_val_if_fail(LC_IS_MODEL_PRICE_TABLE(self), FALSE);

    if (!lc_model_price_table_lookup(self, model, NULL, NULL, &is_free))
        return FALSE;

    return !is_free;
}
