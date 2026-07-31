/*
 * lc-model-price.h - Model pricing table and cost arithmetic
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Prices are quoted in US dollars per million tokens, matching how
 * vendors publish them.  Computed costs are returned in *micro-dollars*
 * (millionths of a dollar) as a #gint64, because cost is summed across
 * thousands of rows in the usage log and floating point would drift.
 *
 * A built-in table covers the Anthropic models LibreClaw ships routing
 * profiles for.  Configuration may override any entry or add new ones
 * via the `pricing:` section; see lc_model_price_table_load_from_config().
 *
 * Models that are not priced are reported as *free* rather than as
 * costing $0.00 --- the two are indistinguishable in a total, and
 * conflating them silently understates spend.
 *
 * Since: 0.24.0
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_MODEL_PRICE_TABLE (lc_model_price_table_get_type())

G_DECLARE_FINAL_TYPE(LcModelPriceTable, lc_model_price_table,
                     LC, MODEL_PRICE_TABLE, GObject)

/**
 * lc_model_price_table_new:
 *
 * Creates a pricing table pre-populated with the built-in defaults.
 *
 * Returns: (transfer full): a new #LcModelPriceTable
 *
 * Since: 0.24.0
 */
LcModelPriceTable *
lc_model_price_table_new(void);

/**
 * lc_model_price_table_new_from_config:
 * @config: (nullable): an #LcConfig, or %NULL for defaults only
 *
 * Creates a pricing table seeded with the built-in defaults and then
 * overlaid with the `pricing:` config section, so an operator only has
 * to write the entries they want to change.
 *
 * Returns: (transfer full): a new #LcModelPriceTable
 *
 * Since: 0.24.0
 */
LcModelPriceTable *
lc_model_price_table_new_from_config(LcConfig *config);

/**
 * lc_model_price_table_set:
 * @self: an #LcModelPriceTable
 * @model: model name or config alias, matched case-insensitively
 * @input_per_mtok: USD per million input tokens
 * @output_per_mtok: USD per million output tokens
 * @is_free: %TRUE to mark the model as costing nothing
 *
 * Adds or replaces one entry.  Marking an entry @is_free records that
 * the model genuinely costs nothing, as distinct from an unknown model
 * whose price we merely do not have.
 *
 * Since: 0.24.0
 */
void
lc_model_price_table_set(LcModelPriceTable *self,
                         const gchar       *model,
                         gdouble            input_per_mtok,
                         gdouble            output_per_mtok,
                         gboolean           is_free);

/**
 * lc_model_price_table_lookup:
 * @self: an #LcModelPriceTable
 * @model: (nullable): model name to look up
 * @out_input_per_mtok: (out) (optional): USD per million input tokens
 * @out_output_per_mtok: (out) (optional): USD per million output tokens
 * @out_is_free: (out) (optional): whether the model is explicitly free
 *
 * Returns: %TRUE if @model is known to the table.
 *
 * Since: 0.24.0
 */
gboolean
lc_model_price_table_lookup(LcModelPriceTable *self,
                            const gchar       *model,
                            gdouble           *out_input_per_mtok,
                            gdouble           *out_output_per_mtok,
                            gboolean          *out_is_free);

/**
 * lc_model_price_table_cost_micros:
 * @self: an #LcModelPriceTable
 * @model: (nullable): the model that served the request
 * @input_tokens: input tokens consumed
 * @output_tokens: output tokens produced
 *
 * Computes the cost of one AI turn in micro-dollars, rounded to the
 * nearest micro-dollar.
 *
 * An unknown or explicitly-free model yields 0.  Use
 * lc_model_price_table_is_priced() to tell those two cases apart before
 * presenting a total.
 *
 * Returns: the cost in millionths of a US dollar
 *
 * Since: 0.24.0
 */
gint64
lc_model_price_table_cost_micros(LcModelPriceTable *self,
                                 const gchar       *model,
                                 gint64             input_tokens,
                                 gint64             output_tokens);

/**
 * lc_model_price_table_is_priced:
 * @self: an #LcModelPriceTable
 * @model: (nullable): model name
 *
 * Returns: %TRUE when @model has a non-free price in the table, so a
 * reported cost of zero means "cost nothing" rather than "we do not
 * know what this costs".
 *
 * Since: 0.24.0
 */
gboolean
lc_model_price_table_is_priced(LcModelPriceTable *self,
                               const gchar       *model);

G_END_DECLS
