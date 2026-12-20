/*
 * lc-delivery-queue.h - Dead letter queue for failed message deliveries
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
#include <gio/gio.h>

G_BEGIN_DECLS

#define LC_TYPE_DELIVERY_QUEUE (lc_delivery_queue_get_type())
G_DECLARE_FINAL_TYPE(LcDeliveryQueue, lc_delivery_queue, LC, DELIVERY_QUEUE, GObject)

#define LC_TYPE_DELIVERY_ENTRY (lc_delivery_entry_get_type())
GType lc_delivery_entry_get_type(void) G_GNUC_CONST;

/**
 * lc_delivery_entry_copy:
 * @entry: an #LcDeliveryEntry
 *
 * Deep-copies @entry.
 *
 * Returns: (transfer full): a new #LcDeliveryEntry
 */
LcDeliveryEntry *lc_delivery_entry_copy(const LcDeliveryEntry *entry);

/**
 * lc_delivery_entry_free:
 * @entry: (nullable): an #LcDeliveryEntry, or %NULL
 *
 * Frees the memory used by @entry.
 */
void lc_delivery_entry_free(LcDeliveryEntry *entry);

/**
 * lc_delivery_entry_get_message_id:
 * @entry: an #LcDeliveryEntry
 *
 * Returns: (transfer none): the unique message identifier
 */
const gchar *lc_delivery_entry_get_message_id(const LcDeliveryEntry *entry);

/**
 * lc_delivery_entry_get_channel_id:
 * @entry: an #LcDeliveryEntry
 *
 * Returns: (transfer none): the target channel identifier
 */
const gchar *lc_delivery_entry_get_channel_id(const LcDeliveryEntry *entry);

/**
 * lc_delivery_entry_get_room_id:
 * @entry: an #LcDeliveryEntry
 *
 * Returns: (transfer none) (nullable): the target room identifier
 */
const gchar *lc_delivery_entry_get_room_id(const LcDeliveryEntry *entry);

/**
 * lc_delivery_entry_get_attempt_count:
 * @entry: an #LcDeliveryEntry
 *
 * Returns: the number of delivery attempts so far
 */
guint lc_delivery_entry_get_attempt_count(const LcDeliveryEntry *entry);

/**
 * lc_delivery_entry_get_last_error:
 * @entry: an #LcDeliveryEntry
 *
 * Returns: (transfer none) (nullable): the last error message
 */
const gchar *lc_delivery_entry_get_last_error(const LcDeliveryEntry *entry);

/**
 * lc_delivery_entry_get_body:
 * @entry: an #LcDeliveryEntry
 *
 * Returns: (transfer none): the message body text
 */
const gchar *lc_delivery_entry_get_body(const LcDeliveryEntry *entry);

/**
 * lc_delivery_entry_get_html_body:
 * @entry: an #LcDeliveryEntry
 *
 * Returns: (transfer none) (nullable): the HTML message body
 */
const gchar *lc_delivery_entry_get_html_body(const LcDeliveryEntry *entry);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcDeliveryEntry, lc_delivery_entry_free)

/**
 * lc_delivery_queue_new:
 * @max_retries: maximum delivery attempts before giving up (0 = no retries)
 * @retry_base_seconds: base delay for exponential backoff (doubled each attempt)
 * @ttl_hours: hours to keep failed entries before pruning (0 = forever)
 *
 * Creates a new delivery queue for managing failed message sends.
 *
 * A building block, not a service: #LcApp does not construct one, and
 * no send of libreclaw's own is retried through it (VENTURE #802).  A
 * host that wants retries owns the queue, enqueues its own failures and
 * resends on #LcDeliveryQueue::retry-ready.
 *
 * Returns: (transfer full): a new #LcDeliveryQueue
 */
LcDeliveryQueue *
lc_delivery_queue_new(guint max_retries,
                      guint retry_base_seconds,
                      guint ttl_hours);

/**
 * lc_delivery_queue_enqueue:
 * @self: an #LcDeliveryQueue
 * @body: the message body text
 * @html_body: (nullable): the HTML message body
 * @channel_id: the target channel identifier
 * @room_id: (nullable): the target room identifier
 * @thread_id: (nullable): the target thread identifier
 * @error_msg: (nullable): the error that caused the failure
 *
 * Adds a failed message to the delivery queue for retry.
 *
 * Returns: (transfer none): the unique message ID assigned to this entry
 */
const gchar *
lc_delivery_queue_enqueue(LcDeliveryQueue *self,
                          const gchar     *body,
                          const gchar     *html_body,
                          const gchar     *channel_id,
                          const gchar     *room_id,
                          const gchar     *thread_id,
                          const gchar     *error_msg);

/**
 * lc_delivery_queue_mark_delivered:
 * @self: an #LcDeliveryQueue
 * @message_id: the entry to mark as delivered
 *
 * Removes a successfully delivered entry from the queue.
 *
 * Returns: %TRUE if the entry was found and removed
 */
gboolean
lc_delivery_queue_mark_delivered(LcDeliveryQueue *self,
                                const gchar     *message_id);

/**
 * lc_delivery_queue_record_attempt:
 * @self: an #LcDeliveryQueue
 * @message_id: the entry that was retried
 * @error_msg: (nullable): the new error message, or %NULL on success
 *
 * Records a retry attempt. If @error_msg is %NULL the entry is removed
 * (delivered). If max_retries is exceeded the entry is moved to DLQ
 * (kept but no longer retried).
 *
 * Returns: %TRUE if the entry should be retried again
 */
gboolean
lc_delivery_queue_record_attempt(LcDeliveryQueue *self,
                                 const gchar     *message_id,
                                 const gchar     *error_msg);

/**
 * lc_delivery_queue_get_pending:
 * @self: an #LcDeliveryQueue
 *
 * Returns entries that are due for retry (next_retry <= now).
 *
 * Returns: (transfer container) (element-type LcDeliveryEntry):
 *   a #GList of entries due for retry. Free with g_list_free();
 *   elements are owned by the queue.
 */
GList *
lc_delivery_queue_get_pending(LcDeliveryQueue *self);

/**
 * lc_delivery_queue_prune:
 * @self: an #LcDeliveryQueue
 *
 * Removes entries older than the configured TTL.
 *
 * Returns: the number of entries pruned
 */
guint
lc_delivery_queue_prune(LcDeliveryQueue *self);

/**
 * lc_delivery_queue_get_length:
 * @self: an #LcDeliveryQueue
 *
 * Returns: total number of entries in the queue
 */
guint
lc_delivery_queue_get_length(LcDeliveryQueue *self);

/**
 * lc_delivery_queue_list_entries:
 * @self: an #LcDeliveryQueue
 *
 * Returns: (transfer container) (element-type LcDeliveryEntry):
 *   all entries. Free list with g_list_free(); elements owned by queue.
 */
GList *
lc_delivery_queue_list_entries(LcDeliveryQueue *self);

/**
 * lc_delivery_queue_start_retry_timer:
 * @self: an #LcDeliveryQueue
 *
 * Starts the periodic retry timer. When entries become due, the
 * "retry-ready" signal is emitted.
 */
void
lc_delivery_queue_start_retry_timer(LcDeliveryQueue *self);

/**
 * lc_delivery_queue_stop_retry_timer:
 * @self: an #LcDeliveryQueue
 *
 * Stops the periodic retry timer.
 */
void
lc_delivery_queue_stop_retry_timer(LcDeliveryQueue *self);

G_END_DECLS
