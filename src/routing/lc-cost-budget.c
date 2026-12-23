/*
 * lc-cost-budget.c - Per-channel/per-room token spending limits
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* Internal: budget entry per channel/room                             */
/* ------------------------------------------------------------------ */

typedef struct {
	gchar  *key;             /* "channel:room" or "channel:*" */
	gint64  daily_limit;     /* 0 = unlimited */
	gint64  tokens_today;
	gint64  day_start;       /* epoch seconds, start of current day */
} BudgetEntry;

static BudgetEntry *
budget_entry_new(const gchar *key, gint64 daily_limit)
{
	BudgetEntry *be;
	GDateTime   *now_dt;
	GDateTime   *day_start_dt;

	be = g_slice_new0(BudgetEntry);
	be->key         = g_strdup(key);
	be->daily_limit = daily_limit;

	/* Compute start of current local day */
	now_dt       = g_date_time_new_now_local();
	day_start_dt = g_date_time_new_local(
	    g_date_time_get_year(now_dt),
	    g_date_time_get_month(now_dt),
	    g_date_time_get_day_of_month(now_dt),
	    0, 0, 0.0);
	be->day_start = g_date_time_to_unix(day_start_dt);
	g_date_time_unref(now_dt);
	g_date_time_unref(day_start_dt);

	return be;
}

static void
budget_entry_free(gpointer ptr)
{
	BudgetEntry *be = (BudgetEntry *)ptr;

	if (be == NULL)
		return;

	g_free(be->key);
	g_slice_free(BudgetEntry, be);
}

/**
 * maybe_roll_day:
 *
 * Checks if the current day has changed since day_start and resets
 * the daily counter if so.
 */
static void
maybe_roll_day(BudgetEntry *be)
{
	gint64 now;

	now = g_get_real_time() / G_USEC_PER_SEC;
	if (now >= be->day_start + 86400) {
		GDateTime *now_dt;
		GDateTime *day_start_dt;

		now_dt       = g_date_time_new_now_local();
		day_start_dt = g_date_time_new_local(
		    g_date_time_get_year(now_dt),
		    g_date_time_get_month(now_dt),
		    g_date_time_get_day_of_month(now_dt),
		    0, 0, 0.0);
		be->day_start    = g_date_time_to_unix(day_start_dt);
		be->tokens_today = 0;
		g_date_time_unref(now_dt);
		g_date_time_unref(day_start_dt);
	}
}

/* ------------------------------------------------------------------ */
/* LcCostBudget GObject                                                */
/* ------------------------------------------------------------------ */

struct _LcCostBudget {
	GObject     parent_instance;
	GHashTable *budgets;    /* gchar* key → BudgetEntry* */
};

enum {
	SIGNAL_BUDGET_EXCEEDED,
	N_SIGNALS
};

static guint cb_signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(LcCostBudget, lc_cost_budget, G_TYPE_OBJECT)

static void
lc_cost_budget_dispose(GObject *object)
{
	LcCostBudget *self = LC_COST_BUDGET(object);

	g_clear_pointer(&self->budgets, g_hash_table_unref);

	G_OBJECT_CLASS(lc_cost_budget_parent_class)->dispose(object);
}

static void
lc_cost_budget_class_init(LcCostBudgetClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lc_cost_budget_dispose;

	/**
	 * LcCostBudget::budget-exceeded:
	 * @budget: the cost budget tracker
	 * @channel: the channel that exceeded budget
	 * @room: (nullable): the room that exceeded budget
	 * @limit: the daily limit in tokens
	 * @consumed: the tokens consumed so far today
	 */
	cb_signals[SIGNAL_BUDGET_EXCEEDED] = g_signal_new(
	    "budget-exceeded",
	    G_TYPE_FROM_CLASS(klass),
	    G_SIGNAL_RUN_LAST,
	    0, NULL, NULL, NULL,
	    G_TYPE_NONE, 4,
	    G_TYPE_STRING,
	    G_TYPE_STRING,
	    G_TYPE_INT64,
	    G_TYPE_INT64);
}

static void
lc_cost_budget_init(LcCostBudget *self)
{
	self->budgets = g_hash_table_new_full(
	    g_str_hash, g_str_equal,
	    g_free, budget_entry_free);
}

/* ---- Internal helpers ---- */

static gchar *
make_key(const gchar *channel, const gchar *room)
{
	if (room != NULL)
		return g_strdup_printf("%s:%s", channel, room);
	return g_strdup_printf("%s:*", channel);
}

/**
 * find_budget:
 *
 * Looks up the budget for a specific channel/room. Checks room-specific
 * first, then falls back to channel-wide.
 */
static BudgetEntry *
find_budget(LcCostBudget *self,
            const gchar  *channel,
            const gchar  *room)
{
	BudgetEntry    *be;
	g_autofree gchar *room_key = NULL;
	g_autofree gchar *chan_key = NULL;

	/* Try room-specific first */
	if (room != NULL) {
		room_key = make_key(channel, room);
		be = (BudgetEntry *)g_hash_table_lookup(
		    self->budgets, room_key);
		if (be != NULL)
			return be;
	}

	/* Fall back to channel-wide */
	chan_key = make_key(channel, NULL);
	return (BudgetEntry *)g_hash_table_lookup(
	    self->budgets, chan_key);
}

/* ---- Public API ---- */

LcCostBudget *
lc_cost_budget_new(void)
{
	return (LcCostBudget *)g_object_new(
	    LC_TYPE_COST_BUDGET, NULL);
}

void
lc_cost_budget_set_limit(LcCostBudget *self,
                         const gchar  *channel,
                         const gchar  *room,
                         gint64        daily_limit_tokens)
{
	gchar       *key;
	BudgetEntry *be;

	g_return_if_fail(LC_IS_COST_BUDGET(self));
	g_return_if_fail(channel != NULL);

	key = make_key(channel, room);

	/* Remove old entry if exists */
	g_hash_table_remove(self->budgets, key);

	if (daily_limit_tokens > 0) {
		be = budget_entry_new(key, daily_limit_tokens);
		g_hash_table_insert(self->budgets, g_strdup(key), be);

		g_info("Cost budget: set %s limit = %" G_GINT64_FORMAT
		       " tokens/day", key, daily_limit_tokens);
	}

	g_free(key);
}

void
lc_cost_budget_set_limits(LcCostBudget *self,
                          GPtrArray    *limits)
{
	GHashTable *old;
	guint       i;

	g_return_if_fail(LC_IS_COST_BUDGET(self));

	old = self->budgets;
	self->budgets = g_hash_table_new_full(
	    g_str_hash, g_str_equal,
	    g_free, budget_entry_free);

	for (i = 0; limits != NULL && i < limits->len; i++) {
		LcConfigBudgetLimit *limit = g_ptr_array_index(limits, i);
		g_autofree gchar    *key = NULL;
		BudgetEntry         *was;
		BudgetEntry         *now;

		lc_cost_budget_set_limit(self, limit->channel, limit->room,
		                         limit->daily_token_limit);

		/* Saving the file is not a way to a second day's tokens. */
		key = make_key(limit->channel, limit->room);
		was = (BudgetEntry *)g_hash_table_lookup(old, key);
		now = (BudgetEntry *)g_hash_table_lookup(self->budgets, key);
		if (was != NULL && now != NULL) {
			now->tokens_today = was->tokens_today;
			now->day_start    = was->day_start;
		}
	}

	g_hash_table_unref(old);
}

void
lc_cost_budget_record_usage(LcCostBudget *self,
                            const gchar  *channel,
                            const gchar  *room,
                            gint64        tokens)
{
	BudgetEntry *be;

	g_return_if_fail(LC_IS_COST_BUDGET(self));
	g_return_if_fail(channel != NULL);

	be = find_budget(self, channel, room);
	if (be == NULL)
		return;

	maybe_roll_day(be);
	be->tokens_today += tokens;

	if (be->daily_limit > 0 && be->tokens_today > be->daily_limit) {
		g_warning("Cost budget: '%s' exceeded limit "
		          "(%" G_GINT64_FORMAT "/%" G_GINT64_FORMAT ")",
		          be->key, be->tokens_today, be->daily_limit);

		g_signal_emit(self, cb_signals[SIGNAL_BUDGET_EXCEEDED], 0,
		              channel, room,
		              be->daily_limit, be->tokens_today);
	}
}

gboolean
lc_cost_budget_check_budget(LcCostBudget *self,
                            const gchar  *channel,
                            const gchar  *room)
{
	BudgetEntry *be;

	g_return_val_if_fail(LC_IS_COST_BUDGET(self), TRUE);
	g_return_val_if_fail(channel != NULL, TRUE);

	be = find_budget(self, channel, room);
	if (be == NULL || be->daily_limit <= 0)
		return TRUE;

	maybe_roll_day(be);
	return be->tokens_today < be->daily_limit;
}

gint64
lc_cost_budget_get_remaining(LcCostBudget *self,
                             const gchar  *channel,
                             const gchar  *room)
{
	BudgetEntry *be;
	gint64       remaining;

	g_return_val_if_fail(LC_IS_COST_BUDGET(self), G_MAXINT64);
	g_return_val_if_fail(channel != NULL, G_MAXINT64);

	be = find_budget(self, channel, room);
	if (be == NULL || be->daily_limit <= 0)
		return G_MAXINT64;

	maybe_roll_day(be);
	remaining = be->daily_limit - be->tokens_today;
	return remaining > 0 ? remaining : 0;
}

gint64
lc_cost_budget_get_used(LcCostBudget *self,
                        const gchar  *channel,
                        const gchar  *room)
{
	BudgetEntry *be;

	g_return_val_if_fail(LC_IS_COST_BUDGET(self), 0);
	g_return_val_if_fail(channel != NULL, 0);

	be = find_budget(self, channel, room);
	if (be == NULL)
		return 0;

	maybe_roll_day(be);
	return be->tokens_today;
}

void
lc_cost_budget_reset_daily(LcCostBudget *self)
{
	GHashTableIter iter;
	gpointer       val;

	g_return_if_fail(LC_IS_COST_BUDGET(self));

	g_hash_table_iter_init(&iter, self->budgets);
	while (g_hash_table_iter_next(&iter, NULL, &val)) {
		BudgetEntry *be = (BudgetEntry *)val;
		be->tokens_today = 0;
	}

	g_info("Cost budget: all daily counters reset");
}
