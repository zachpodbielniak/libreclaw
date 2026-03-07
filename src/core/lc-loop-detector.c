/*
 * lc-loop-detector.c - Detect and break message processing loops
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* Internal: per-hash tracking entry                                   */
/* ------------------------------------------------------------------ */

typedef struct {
	guint32  hash;
	GQueue  *timestamps;   /* gint64* timestamps within window */
} LoopEntry;

static LoopEntry *
loop_entry_new(guint32 hash)
{
	LoopEntry *le;

	le = g_slice_new0(LoopEntry);
	le->hash       = hash;
	le->timestamps = g_queue_new();

	return le;
}

static void
loop_entry_free(gpointer ptr)
{
	LoopEntry *le = (LoopEntry *)ptr;

	if (le == NULL)
		return;

	g_queue_free_full(le->timestamps, g_free);
	g_slice_free(LoopEntry, le);
}

/* ------------------------------------------------------------------ */
/* LcLoopDetector GObject                                              */
/* ------------------------------------------------------------------ */

struct _LcLoopDetector {
	GObject     parent_instance;
	GHashTable *entries;        /* guint32 hash → LoopEntry* */
	guint       window_seconds;
	guint       max_duplicates;
};

enum {
	SIGNAL_LOOP_DETECTED,
	N_SIGNALS
};

static guint ld_signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(LcLoopDetector, lc_loop_detector, G_TYPE_OBJECT)

static void
lc_loop_detector_dispose(GObject *object)
{
	LcLoopDetector *self = LC_LOOP_DETECTOR(object);

	g_clear_pointer(&self->entries, g_hash_table_unref);

	G_OBJECT_CLASS(lc_loop_detector_parent_class)->dispose(object);
}

static void
lc_loop_detector_class_init(LcLoopDetectorClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lc_loop_detector_dispose;

	/**
	 * LcLoopDetector::loop-detected:
	 * @detector: the loop detector
	 * @sender: (nullable): the sender that triggered the loop
	 * @room: (nullable): the room where the loop was detected
	 * @count: number of duplicates seen
	 */
	ld_signals[SIGNAL_LOOP_DETECTED] = g_signal_new(
	    "loop-detected",
	    G_TYPE_FROM_CLASS(klass),
	    G_SIGNAL_RUN_LAST,
	    0, NULL, NULL, NULL,
	    G_TYPE_NONE, 3,
	    G_TYPE_STRING,
	    G_TYPE_STRING,
	    G_TYPE_UINT);
}

static void
lc_loop_detector_init(LcLoopDetector *self)
{
	self->entries = g_hash_table_new_full(
	    g_direct_hash, g_direct_equal,
	    NULL, loop_entry_free);
	self->window_seconds = 60;
	self->max_duplicates = 5;
}

/* ---- Internal helpers ---- */

/**
 * compute_hash:
 *
 * Computes a hash from message body + sender + room for loop
 * detection. All three fields contribute to the hash so that
 * the same message from different senders isn't counted together.
 */
static guint32
compute_hash(const gchar *body,
             const gchar *sender,
             const gchar *room)
{
	GChecksum *checksum;
	guint32    result;
	guint8     digest[32];
	gsize      digest_len = sizeof(digest);

	checksum = g_checksum_new(G_CHECKSUM_SHA256);

	if (body != NULL)
		g_checksum_update(checksum, (const guchar *)body,
		                  (gssize)strlen(body));
	g_checksum_update(checksum, (const guchar *)"\0", 1);

	if (sender != NULL)
		g_checksum_update(checksum, (const guchar *)sender,
		                  (gssize)strlen(sender));
	g_checksum_update(checksum, (const guchar *)"\0", 1);

	if (room != NULL)
		g_checksum_update(checksum, (const guchar *)room,
		                  (gssize)strlen(room));

	g_checksum_get_digest(checksum, digest, &digest_len);
	g_checksum_free(checksum);

	/* Use first 4 bytes as the hash key */
	memcpy(&result, digest, sizeof(result));
	return result;
}

/**
 * prune_window:
 *
 * Removes timestamps outside the sliding window from a LoopEntry.
 */
static void
prune_window(LoopEntry *le, gint64 cutoff)
{
	while (!g_queue_is_empty(le->timestamps)) {
		gint64 *ts;

		ts = (gint64 *)g_queue_peek_head(le->timestamps);
		if (*ts < cutoff) {
			g_free(g_queue_pop_head(le->timestamps));
		} else {
			break;
		}
	}
}

/* ---- Public API ---- */

LcLoopDetector *
lc_loop_detector_new(guint window_seconds,
                     guint max_duplicates)
{
	LcLoopDetector *self;

	self = (LcLoopDetector *)g_object_new(
	    LC_TYPE_LOOP_DETECTOR, NULL);
	self->window_seconds = window_seconds > 0 ? window_seconds : 60;
	self->max_duplicates = max_duplicates > 0 ? max_duplicates : 5;

	return self;
}

gboolean
lc_loop_detector_check(LcLoopDetector *self,
                       const gchar    *body,
                       const gchar    *sender,
                       const gchar    *room)
{
	guint32    hash;
	LoopEntry *le;
	gint64     now;
	gint64     cutoff;
	gint64    *ts;
	guint      count;

	g_return_val_if_fail(LC_IS_LOOP_DETECTOR(self), FALSE);
	g_return_val_if_fail(body != NULL, FALSE);

	hash   = compute_hash(body, sender, room);
	now    = g_get_real_time() / G_USEC_PER_SEC;
	cutoff = now - (gint64)self->window_seconds;

	le = (LoopEntry *)g_hash_table_lookup(
	    self->entries, GUINT_TO_POINTER(hash));

	if (le == NULL) {
		le = loop_entry_new(hash);
		g_hash_table_insert(self->entries,
		                    GUINT_TO_POINTER(hash), le);
	}

	/* Prune timestamps outside the window */
	prune_window(le, cutoff);

	/* Record this occurrence */
	ts  = g_new(gint64, 1);
	*ts = now;
	g_queue_push_tail(le->timestamps, ts);

	count = g_queue_get_length(le->timestamps);

	if (count > self->max_duplicates) {
		g_warning("Loop detector: %u duplicate messages in %us "
		          "from sender=%s room=%s — loop detected",
		          count, self->window_seconds,
		          sender != NULL ? sender : "(null)",
		          room != NULL ? room : "(null)");

		g_signal_emit(self, ld_signals[SIGNAL_LOOP_DETECTED], 0,
		              sender, room, count);
		return TRUE;
	}

	return FALSE;
}

void
lc_loop_detector_reset(LcLoopDetector *self)
{
	g_return_if_fail(LC_IS_LOOP_DETECTOR(self));
	g_hash_table_remove_all(self->entries);
}

guint
lc_loop_detector_get_window_seconds(LcLoopDetector *self)
{
	g_return_val_if_fail(LC_IS_LOOP_DETECTOR(self), 0);
	return self->window_seconds;
}

guint
lc_loop_detector_get_max_duplicates(LcLoopDetector *self)
{
	g_return_val_if_fail(LC_IS_LOOP_DETECTOR(self), 0);
	return self->max_duplicates;
}
