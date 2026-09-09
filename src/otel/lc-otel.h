/*
 * lc-otel.h - OpenTelemetry instrumentation for LibreClaw
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * When built with OTEL=1, spans are exported to an OTLP/HTTP collector
 * (default: http://localhost:4318).  When built without OTEL=1, all
 * functions are no-ops and compile away cleanly.
 *
 * Usage:
 *   LcOtelSpan *s = lc_otel_span_begin("libreclaw.message.process", NULL);
 *   lc_otel_set_str(s, "channel.id", channel_id);
 *   // ... do work ...
 *   lc_otel_span_end(s);
 *   lc_otel_span_unref(s);
 */

#pragma once

#include <glib-object.h>

G_BEGIN_DECLS

typedef struct _LcOtelSpan LcOtelSpan;

#define LC_TYPE_OTEL_SPAN (lc_otel_span_get_type())
GType lc_otel_span_get_type(void) G_GNUC_CONST;

/* ── Lifecycle ───────────────────────────────────────────────────────────── */

/**
 * lc_otel_init:
 * @endpoint: OTLP/HTTP base URL (e.g. "http://localhost:4318")
 * @service_name: service.name resource attribute
 *
 * Initialize the global OTel tracer.  No-op if OTEL support was not
 * compiled in.  Safe to call multiple times; only the first call takes
 * effect.
 */
void lc_otel_init(const gchar *endpoint, const gchar *service_name);

/**
 * lc_otel_shutdown:
 *
 * Flush any buffered spans and tear down the tracer.  Call on app exit.
 */
void lc_otel_shutdown(void);

/**
 * lc_otel_is_enabled:
 *
 * Returns %TRUE if OTel was compiled in and successfully initialized.
 */
gboolean lc_otel_is_enabled(void);

/* ── Span management ─────────────────────────────────────────────────────── */

/**
 * lc_otel_span_begin:
 * @name: span operation name
 * @parent: (nullable): parent span; if NULL this is a root span (new trace)
 *
 * Start a new span.  The span is reference-counted; call lc_otel_span_unref()
 * when you no longer need the pointer.  lc_otel_span_end() must be called
 * exactly once to record the end timestamp; unref does NOT end the span.
 *
 * Returns: (transfer full) (nullable): a new #LcOtelSpan, or %NULL if OTel is disabled.
 */
LcOtelSpan *lc_otel_span_begin(const gchar *name, LcOtelSpan *parent);

/**
 * lc_otel_span_end:
 * @span: (nullable): the span to end
 *
 * Record the end timestamp.  Must be called before lc_otel_span_unref().
 * The span is exported to the collector after this call.  No-op on NULL.
 */
void lc_otel_span_end(LcOtelSpan *span);

/**
 * lc_otel_span_ref:
 * @span: (nullable): span to retain
 *
 * Increment the reference count.  Use when passing a span across an
 * async boundary so the owner can safely call lc_otel_span_unref()
 * while the async path still holds a reference.
 *
 * Returns: (transfer full) (nullable): the same @span (convenience).
 */
LcOtelSpan *lc_otel_span_ref(LcOtelSpan *span);

/**
 * lc_otel_span_unref:
 * @span: (nullable): span to release
 *
 * Decrement the reference count.  Frees the span when it reaches zero.
 * No-op on NULL.
 */
void lc_otel_span_unref(LcOtelSpan *span);

/* ── Attribute setters ───────────────────────────────────────────────────── */

void lc_otel_set_str (LcOtelSpan *span, const gchar *key, const gchar *val);
void lc_otel_set_int (LcOtelSpan *span, const gchar *key, gint64 val);
void lc_otel_set_dbl (LcOtelSpan *span, const gchar *key, gdouble val);
void lc_otel_set_bool(LcOtelSpan *span, const gchar *key, gboolean val);

/**
 * lc_otel_set_error:
 * @span: the span
 * @message: error description
 *
 * Mark the span as failed and set the status description.
 */
void lc_otel_set_error(LcOtelSpan *span, const gchar *message);

G_END_DECLS
