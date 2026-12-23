/*
 * lc-cost-budget.h - Per-channel/per-room token spending limits
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_COST_BUDGET (lc_cost_budget_get_type())
G_DECLARE_FINAL_TYPE(LcCostBudget, lc_cost_budget, LC, COST_BUDGET, GObject)

/**
 * lc_cost_budget_new:
 *
 * Creates a new cost budget tracker. Disabled by default; call
 * lc_cost_budget_set_limit() to configure per-channel or per-room
 * budgets.
 *
 * Returns: (transfer full): a new #LcCostBudget
 */
LcCostBudget *
lc_cost_budget_new(void);

/**
 * lc_cost_budget_set_limit:
 * @self: an #LcCostBudget
 * @channel: the channel identifier
 * @room: (nullable): the room identifier, or %NULL for channel-wide limit
 * @daily_limit_tokens: maximum tokens per day (0 = unlimited)
 *
 * Sets a daily token budget. Use @room = %NULL to set a channel-wide
 * limit; set both for a room-specific limit. Room-specific limits
 * take precedence over channel-wide limits.
 */
void
lc_cost_budget_set_limit(LcCostBudget *self,
                         const gchar  *channel,
                         const gchar  *room,
                         gint64        daily_limit_tokens);

/**
 * lc_cost_budget_set_limits:
 * @self: an #LcCostBudget
 * @limits: (nullable) (element-type LcConfigBudgetLimit): every limit
 *   there is, as lc_config_get_budget_limits() returns them, or %NULL
 *   for none
 *
 * Replaces the whole set of limits, for a configuration that was read
 * again.  A channel or room that keeps a limit keeps what it has used
 * today; one that is new here starts at zero.
 *
 * Since: 0.47.0
 */
void
lc_cost_budget_set_limits(LcCostBudget *self,
                          GPtrArray    *limits);

/**
 * lc_cost_budget_record_usage:
 * @self: an #LcCostBudget
 * @channel: the channel identifier
 * @room: (nullable): the room identifier
 * @tokens: number of tokens consumed
 *
 * Records token consumption against the applicable budget.
 */
void
lc_cost_budget_record_usage(LcCostBudget *self,
                            const gchar  *channel,
                            const gchar  *room,
                            gint64        tokens);

/**
 * lc_cost_budget_check_budget:
 * @self: an #LcCostBudget
 * @channel: the channel identifier
 * @room: (nullable): the room identifier
 *
 * Checks whether spending is within the configured budget.
 * If no budget is configured for this channel/room, returns %TRUE.
 *
 * Returns: %TRUE if within budget or no budget is set
 */
gboolean
lc_cost_budget_check_budget(LcCostBudget *self,
                            const gchar  *channel,
                            const gchar  *room);

/**
 * lc_cost_budget_get_remaining:
 * @self: an #LcCostBudget
 * @channel: the channel identifier
 * @room: (nullable): the room identifier
 *
 * Returns the number of tokens remaining in the daily budget.
 * Returns %G_MAXINT64 if no budget is configured.
 *
 * Returns: tokens remaining, or %G_MAXINT64 if unlimited
 */
gint64
lc_cost_budget_get_remaining(LcCostBudget *self,
                             const gchar  *channel,
                             const gchar  *room);

/**
 * lc_cost_budget_get_used:
 * @self: an #LcCostBudget
 * @channel: the channel identifier
 * @room: (nullable): the room identifier
 *
 * Returns: tokens consumed today for this channel/room
 */
gint64
lc_cost_budget_get_used(LcCostBudget *self,
                        const gchar  *channel,
                        const gchar  *room);

/**
 * lc_cost_budget_reset_daily:
 * @self: an #LcCostBudget
 *
 * Resets all daily counters. Call when the day rolls over.
 */
void
lc_cost_budget_reset_daily(LcCostBudget *self);

G_END_DECLS
