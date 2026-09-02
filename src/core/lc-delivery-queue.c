/*
 * lc-delivery-queue.c - Dead letter queue for failed message deliveries
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "util/lc-source.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* LcDeliveryEntry boxed type                                          */
/* ------------------------------------------------------------------ */

struct _LcDeliveryEntry {
	gchar  *message_id;
	gchar  *body;
	gchar  *html_body;
	gchar  *channel_id;
	gchar  *room_id;
	gchar  *thread_id;
	gchar  *last_error;
	guint   attempt_count;
	gint64  first_failed;
	gint64  last_attempt;
	gint64  next_retry;
	gboolean exhausted;    /* TRUE if max retries exceeded (DLQ) */
};

LcDeliveryEntry *
lc_delivery_entry_copy(const LcDeliveryEntry *entry)
{
	LcDeliveryEntry *copy;

	g_return_val_if_fail(entry != NULL, NULL);

	copy = g_slice_new0(LcDeliveryEntry);
	copy->message_id    = g_strdup(entry->message_id);
	copy->body          = g_strdup(entry->body);
	copy->html_body     = g_strdup(entry->html_body);
	copy->channel_id    = g_strdup(entry->channel_id);
	copy->room_id       = g_strdup(entry->room_id);
	copy->thread_id     = g_strdup(entry->thread_id);
	copy->last_error    = g_strdup(entry->last_error);
	copy->attempt_count = entry->attempt_count;
	copy->first_failed  = entry->first_failed;
	copy->last_attempt  = entry->last_attempt;
	copy->next_retry    = entry->next_retry;
	copy->exhausted     = entry->exhausted;

	return copy;
}

void
lc_delivery_entry_free(LcDeliveryEntry *entry)
{
	if (entry == NULL)
		return;

	g_free(entry->message_id);
	g_free(entry->body);
	g_free(entry->html_body);
	g_free(entry->channel_id);
	g_free(entry->room_id);
	g_free(entry->thread_id);
	g_free(entry->last_error);
	g_slice_free(LcDeliveryEntry, entry);
}

G_DEFINE_BOXED_TYPE(LcDeliveryEntry, lc_delivery_entry,
                    lc_delivery_entry_copy,
                    lc_delivery_entry_free)

const gchar *
lc_delivery_entry_get_message_id(const LcDeliveryEntry *entry)
{
	g_return_val_if_fail(entry != NULL, NULL);
	return entry->message_id;
}

const gchar *
lc_delivery_entry_get_channel_id(const LcDeliveryEntry *entry)
{
	g_return_val_if_fail(entry != NULL, NULL);
	return entry->channel_id;
}

const gchar *
lc_delivery_entry_get_room_id(const LcDeliveryEntry *entry)
{
	g_return_val_if_fail(entry != NULL, NULL);
	return entry->room_id;
}

guint
lc_delivery_entry_get_attempt_count(const LcDeliveryEntry *entry)
{
	g_return_val_if_fail(entry != NULL, 0);
	return entry->attempt_count;
}

const gchar *
lc_delivery_entry_get_last_error(const LcDeliveryEntry *entry)
{
	g_return_val_if_fail(entry != NULL, NULL);
	return entry->last_error;
}

const gchar *
lc_delivery_entry_get_body(const LcDeliveryEntry *entry)
{
	g_return_val_if_fail(entry != NULL, NULL);
	return entry->body;
}

const gchar *
lc_delivery_entry_get_html_body(const LcDeliveryEntry *entry)
{
	g_return_val_if_fail(entry != NULL, NULL);
	return entry->html_body;
}

/* ------------------------------------------------------------------ */
/* LcDeliveryQueue GObject                                             */
/* ------------------------------------------------------------------ */

struct _LcDeliveryQueue {
	GObject    parent_instance;
	GPtrArray *entries;           /* element-type LcDeliveryEntry (owned) */
	guint      max_retries;
	guint      retry_base_seconds;
	guint      ttl_hours;
	guint      retry_timer_id;
	guint      next_id;           /* monotonic counter for message IDs */
};

enum {
	SIGNAL_RETRY_READY,
	N_SIGNALS
};

static guint dq_signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(LcDeliveryQueue, lc_delivery_queue, G_TYPE_OBJECT)

static void
lc_delivery_queue_dispose(GObject *object)
{
	LcDeliveryQueue *self = LC_DELIVERY_QUEUE(object);

	lc_delivery_queue_stop_retry_timer(self);
	g_clear_pointer(&self->entries, g_ptr_array_unref);

	G_OBJECT_CLASS(lc_delivery_queue_parent_class)->dispose(object);
}

static void
lc_delivery_queue_class_init(LcDeliveryQueueClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lc_delivery_queue_dispose;

	/**
	 * LcDeliveryQueue::retry-ready:
	 * @queue: the queue that emitted the signal
	 *
	 * Emitted when one or more entries are due for retry.
	 */
	dq_signals[SIGNAL_RETRY_READY] = g_signal_new(
	    "retry-ready",
	    G_TYPE_FROM_CLASS(klass),
	    G_SIGNAL_RUN_LAST,
	    0, NULL, NULL, NULL,
	    G_TYPE_NONE, 0);
}

static void
lc_delivery_queue_init(LcDeliveryQueue *self)
{
	self->entries = g_ptr_array_new_with_free_func(
	    (GDestroyNotify)lc_delivery_entry_free);
	self->max_retries       = 3;
	self->retry_base_seconds = 30;
	self->ttl_hours         = 168; /* 7 days */
	self->retry_timer_id    = 0;
	self->next_id           = 1;
}

/* ---- Internal helpers ---- */

static LcDeliveryEntry *
find_entry_by_id(LcDeliveryQueue *self, const gchar *message_id)
{
	guint i;

	for (i = 0; i < self->entries->len; i++) {
		LcDeliveryEntry *e;

		e = (LcDeliveryEntry *)g_ptr_array_index(self->entries, i);
		if (g_str_equal(e->message_id, message_id))
			return e;
	}
	return NULL;
}

static gboolean
on_retry_tick(gpointer user_data)
{
	LcDeliveryQueue *self = LC_DELIVERY_QUEUE(user_data);
	GList           *pending;

	pending = lc_delivery_queue_get_pending(self);
	if (pending != NULL) {
		g_signal_emit(self, dq_signals[SIGNAL_RETRY_READY], 0);
		g_list_free(pending);
	}
	return G_SOURCE_CONTINUE;
}

/* ---- Public API ---- */

LcDeliveryQueue *
lc_delivery_queue_new(guint max_retries,
                      guint retry_base_seconds,
                      guint ttl_hours)
{
	LcDeliveryQueue *self;

	self = (LcDeliveryQueue *)g_object_new(
	    LC_TYPE_DELIVERY_QUEUE, NULL);
	self->max_retries        = max_retries;
	self->retry_base_seconds = retry_base_seconds > 0
	                               ? retry_base_seconds : 30;
	self->ttl_hours          = ttl_hours;

	return self;
}

const gchar *
lc_delivery_queue_enqueue(LcDeliveryQueue *self,
                          const gchar     *body,
                          const gchar     *html_body,
                          const gchar     *channel_id,
                          const gchar     *room_id,
                          const gchar     *thread_id,
                          const gchar     *error_msg)
{
	LcDeliveryEntry *entry;
	gint64           now;

	g_return_val_if_fail(LC_IS_DELIVERY_QUEUE(self), NULL);
	g_return_val_if_fail(body != NULL, NULL);
	g_return_val_if_fail(channel_id != NULL, NULL);

	now = g_get_real_time() / G_USEC_PER_SEC;

	entry = g_slice_new0(LcDeliveryEntry);
	entry->message_id    = g_strdup_printf("dlq-%u", self->next_id++);
	entry->body          = g_strdup(body);
	entry->html_body     = g_strdup(html_body);
	entry->channel_id    = g_strdup(channel_id);
	entry->room_id       = g_strdup(room_id);
	entry->thread_id     = g_strdup(thread_id);
	entry->last_error    = g_strdup(error_msg);
	entry->attempt_count = 1;
	entry->first_failed  = now;
	entry->last_attempt  = now;
	entry->next_retry    = now + (gint64)self->retry_base_seconds;
	entry->exhausted     = (self->max_retries == 0);

	g_ptr_array_add(self->entries, entry);

	g_info("Delivery queue: enqueued '%s' for %s/%s (%s)",
	       entry->message_id, channel_id,
	       room_id != NULL ? room_id : "*",
	       error_msg != NULL ? error_msg : "unknown error");

	return entry->message_id;
}

gboolean
lc_delivery_queue_mark_delivered(LcDeliveryQueue *self,
                                const gchar     *message_id)
{
	guint i;

	g_return_val_if_fail(LC_IS_DELIVERY_QUEUE(self), FALSE);
	g_return_val_if_fail(message_id != NULL, FALSE);

	for (i = 0; i < self->entries->len; i++) {
		LcDeliveryEntry *e;

		e = (LcDeliveryEntry *)g_ptr_array_index(self->entries, i);
		if (g_str_equal(e->message_id, message_id)) {
			g_info("Delivery queue: '%s' delivered successfully "
			       "after %u attempt(s)", message_id,
			       e->attempt_count);
			g_ptr_array_remove_index(self->entries, i);
			return TRUE;
		}
	}
	return FALSE;
}

gboolean
lc_delivery_queue_record_attempt(LcDeliveryQueue *self,
                                 const gchar     *message_id,
                                 const gchar     *error_msg)
{
	LcDeliveryEntry *entry;
	gint64           now;
	guint            delay;

	g_return_val_if_fail(LC_IS_DELIVERY_QUEUE(self), FALSE);
	g_return_val_if_fail(message_id != NULL, FALSE);

	/* Success: remove from queue */
	if (error_msg == NULL)
		return !lc_delivery_queue_mark_delivered(self, message_id);

	entry = find_entry_by_id(self, message_id);
	if (entry == NULL)
		return FALSE;

	now = g_get_real_time() / G_USEC_PER_SEC;

	entry->attempt_count++;
	entry->last_attempt = now;
	g_free(entry->last_error);
	entry->last_error = g_strdup(error_msg);

	if (entry->attempt_count > self->max_retries) {
		entry->exhausted = TRUE;
		g_warning("Delivery queue: '%s' exhausted after %u attempts, "
		          "moved to DLQ: %s",
		          message_id, entry->attempt_count, error_msg);
		return FALSE;
	}

	/* Exponential backoff: base * 2^(attempt-1) */
	delay = self->retry_base_seconds;
	{
		guint i;
		for (i = 1; i < entry->attempt_count; i++)
			delay *= 2;
	}
	entry->next_retry = now + (gint64)delay;

	g_info("Delivery queue: '%s' attempt %u/%u failed, "
	       "next retry in %us: %s",
	       message_id, entry->attempt_count, self->max_retries,
	       delay, error_msg);

	return TRUE;
}

GList *
lc_delivery_queue_get_pending(LcDeliveryQueue *self)
{
	GList  *list;
	gint64  now;
	guint   i;

	g_return_val_if_fail(LC_IS_DELIVERY_QUEUE(self), NULL);

	now  = g_get_real_time() / G_USEC_PER_SEC;
	list = NULL;

	for (i = 0; i < self->entries->len; i++) {
		LcDeliveryEntry *e;

		e = (LcDeliveryEntry *)g_ptr_array_index(self->entries, i);
		if (!e->exhausted && e->next_retry <= now)
			list = g_list_prepend(list, e);
	}

	return g_list_reverse(list);
}

guint
lc_delivery_queue_prune(LcDeliveryQueue *self)
{
	gint64 now;
	gint64 cutoff;
	guint  pruned;
	guint  i;

	g_return_val_if_fail(LC_IS_DELIVERY_QUEUE(self), 0);

	if (self->ttl_hours == 0)
		return 0;

	now    = g_get_real_time() / G_USEC_PER_SEC;
	cutoff = now - ((gint64)self->ttl_hours * 3600);
	pruned = 0;

	for (i = self->entries->len; i > 0; i--) {
		LcDeliveryEntry *e;

		e = (LcDeliveryEntry *)g_ptr_array_index(self->entries, i - 1);
		if (e->first_failed < cutoff) {
			g_info("Delivery queue: pruning '%s' (age > %uh)",
			       e->message_id, self->ttl_hours);
			g_ptr_array_remove_index(self->entries, i - 1);
			pruned++;
		}
	}

	return pruned;
}

guint
lc_delivery_queue_get_length(LcDeliveryQueue *self)
{
	g_return_val_if_fail(LC_IS_DELIVERY_QUEUE(self), 0);
	return self->entries->len;
}

GList *
lc_delivery_queue_list_entries(LcDeliveryQueue *self)
{
	GList *list;
	guint  i;

	g_return_val_if_fail(LC_IS_DELIVERY_QUEUE(self), NULL);

	list = NULL;
	for (i = 0; i < self->entries->len; i++) {
		LcDeliveryEntry *e;

		e = (LcDeliveryEntry *)g_ptr_array_index(self->entries, i);
		list = g_list_prepend(list, e);
	}
	return g_list_reverse(list);
}

void
lc_delivery_queue_start_retry_timer(LcDeliveryQueue *self)
{
	g_return_if_fail(LC_IS_DELIVERY_QUEUE(self));

	if (self->retry_timer_id != 0)
		return;

	/* Check every retry_base_seconds for entries due */
	self->retry_timer_id = lc_timeout_add_seconds(
	    self->retry_base_seconds,
	    on_retry_tick,
	    self);

	g_info("Delivery queue: retry timer started (every %us)",
	       self->retry_base_seconds);
}

void
lc_delivery_queue_stop_retry_timer(LcDeliveryQueue *self)
{
	g_return_if_fail(LC_IS_DELIVERY_QUEUE(self));

	if (self->retry_timer_id != 0) {
		lc_source_remove(self->retry_timer_id);
		self->retry_timer_id = 0;
	}
}
