/*
 * lc-otel.c - OpenTelemetry OTLP/HTTP exporter for LibreClaw
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Implements a minimal OTLP/HTTP JSON exporter using libsoup and json-glib.
 * No external OTel SDK required.  Exports to POST /v1/traces on the
 * configured collector endpoint.
 *
 * Spans are exported asynchronously (fire-and-forget) on the GLib main loop.
 * Telemetry failures are logged at G_LOG_LEVEL_DEBUG and never surface to
 * the application.
 */

#include "lc-otel.h"
#include "util/lc-http.h"

#ifdef LC_OTEL_ENABLED

#include <fcntl.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <glib.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>

/* ── Internal types ──────────────────────────────────────────────────────── */

typedef enum {
    LC_OTEL_ATTR_STRING,
    LC_OTEL_ATTR_INT,
    LC_OTEL_ATTR_DOUBLE,
    LC_OTEL_ATTR_BOOL,
} LcOtelAttrType;

typedef struct {
    gchar         *key;
    LcOtelAttrType type;
    union {
        gchar   *s;
        gint64   i;
        gdouble  d;
        gboolean b;
    } v;
} LcOtelAttr;

struct _LcOtelSpan {
    gint     ref_count;   /* atomic */

    guint8   trace_id[16];
    guint8   span_id[8];
    guint8   parent_span_id[8];
    gboolean has_parent;

    gchar   *name;
    gint64   start_ns;   /* UNIX nanoseconds */
    gint64   end_ns;
    gboolean ended;
    gboolean is_error;
    gchar   *error_msg;

    GArray  *attrs;      /* element-type: LcOtelAttr */
};

typedef struct {
    gboolean     initialized;
    gchar       *endpoint;       /* e.g. "http://localhost:4318" */
    gchar       *service_name;
    SoupSession *http_session;
    GMutex       lock;
} LcOtelTracer;

static LcOtelTracer g_tracer = { 0 };

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static gint64
now_ns(void)
{
    return g_get_real_time() * 1000LL; /* usec → nsec */
}

static void
random_bytes(guint8 *buf, gsize len)
{
    /* GLib doesn't have a public random bytes API pre-2.74; use /dev/urandom */
    static int fd = -1;
    if (fd < 0)
        fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t r = read(fd, buf, len);
        if (r == (ssize_t)len)
            return;
    }
    /* Fallback: GRand (not cryptographic, but acceptable for trace IDs) */
    {
        gsize i;
        for (i = 0; i < len; i++)
            buf[i] = (guint8)g_random_int_range(0, 256);
    }
}

static gchar *
bytes_to_hex(const guint8 *buf, gsize len)
{
    GString *s = g_string_sized_new(len * 2);
    gsize    i;
    for (i = 0; i < len; i++)
        g_string_append_printf(s, "%02x", buf[i]);
    return g_string_free(s, FALSE);
}

/* ── Attribute helpers ───────────────────────────────────────────────────── */

static void
attr_clear(LcOtelAttr *a)
{
    g_free(a->key);
    if (a->type == LC_OTEL_ATTR_STRING)
        g_free(a->v.s);
}

static void
add_attr_str(LcOtelSpan *span, const gchar *key, const gchar *val)
{
    LcOtelAttr a = {
        .key  = g_strdup(key),
        .type = LC_OTEL_ATTR_STRING,
        .v.s  = g_strdup(val ? val : ""),
    };
    g_array_append_val(span->attrs, a);
}

static void
add_attr_int(LcOtelSpan *span, const gchar *key, gint64 val)
{
    LcOtelAttr a = { .key = g_strdup(key), .type = LC_OTEL_ATTR_INT, .v.i = val };
    g_array_append_val(span->attrs, a);
}

static void
add_attr_dbl(LcOtelSpan *span, const gchar *key, gdouble val)
{
    LcOtelAttr a = { .key = g_strdup(key), .type = LC_OTEL_ATTR_DOUBLE, .v.d = val };
    g_array_append_val(span->attrs, a);
}

static void
add_attr_bool(LcOtelSpan *span, const gchar *key, gboolean val)
{
    LcOtelAttr a = { .key = g_strdup(key), .type = LC_OTEL_ATTR_BOOL, .v.b = val };
    g_array_append_val(span->attrs, a);
}

/* ── OTLP/JSON serialization ─────────────────────────────────────────────── */

/*
 * build_attr_node:
 *
 * Build a single OTLP attribute JSON object:
 *   {"key": "k", "value": {"stringValue": "v"}}
 */
static void
build_attr_node(JsonBuilder *b, const LcOtelAttr *a)
{
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "key");
    json_builder_add_string_value(b, a->key);
    json_builder_set_member_name(b, "value");
    json_builder_begin_object(b);
    switch (a->type) {
    case LC_OTEL_ATTR_STRING:
        json_builder_set_member_name(b, "stringValue");
        json_builder_add_string_value(b, a->v.s);
        break;
    case LC_OTEL_ATTR_INT:
        json_builder_set_member_name(b, "intValue");
        json_builder_add_int_value(b, a->v.i);
        break;
    case LC_OTEL_ATTR_DOUBLE:
        json_builder_set_member_name(b, "doubleValue");
        json_builder_add_double_value(b, a->v.d);
        break;
    case LC_OTEL_ATTR_BOOL:
        json_builder_set_member_name(b, "boolValue");
        json_builder_add_boolean_value(b, a->v.b);
        break;
    }
    json_builder_end_object(b); /* value */
    json_builder_end_object(b); /* attr */
}

static gchar *
span_to_otlp_json(const LcOtelSpan *span)
{
    g_autofree gchar *trace_hex  = bytes_to_hex(span->trace_id, 16);
    g_autofree gchar *span_hex   = bytes_to_hex(span->span_id, 8);
    g_autofree gchar *parent_hex = span->has_parent
        ? bytes_to_hex(span->parent_span_id, 8) : NULL;
    g_autofree gchar *start_str  = g_strdup_printf("%" G_GINT64_FORMAT, span->start_ns);
    g_autofree gchar *end_str    = g_strdup_printf("%" G_GINT64_FORMAT, span->end_ns);

    JsonBuilder *b = json_builder_new();

    /* root */
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "resourceSpans");
    json_builder_begin_array(b);

      json_builder_begin_object(b); /* resourceSpan */

        /* resource attributes */
        json_builder_set_member_name(b, "resource");
        json_builder_begin_object(b);
          json_builder_set_member_name(b, "attributes");
          json_builder_begin_array(b);
            LcOtelAttr svc_attr = {
                .key  = (gchar *)"service.name",
                .type = LC_OTEL_ATTR_STRING,
                .v.s  = (gchar *)g_tracer.service_name,
            };
            build_attr_node(b, &svc_attr);
          json_builder_end_array(b);
        json_builder_end_object(b); /* resource */

        json_builder_set_member_name(b, "scopeSpans");
        json_builder_begin_array(b);

          json_builder_begin_object(b); /* scopeSpan */
            json_builder_set_member_name(b, "scope");
            json_builder_begin_object(b);
              json_builder_set_member_name(b, "name");
              json_builder_add_string_value(b, "libreclaw");
            json_builder_end_object(b);

            json_builder_set_member_name(b, "spans");
            json_builder_begin_array(b);

              json_builder_begin_object(b); /* span */
                json_builder_set_member_name(b, "traceId");
                json_builder_add_string_value(b, trace_hex);
                json_builder_set_member_name(b, "spanId");
                json_builder_add_string_value(b, span_hex);
                if (parent_hex != NULL) {
                    json_builder_set_member_name(b, "parentSpanId");
                    json_builder_add_string_value(b, parent_hex);
                }
                json_builder_set_member_name(b, "name");
                json_builder_add_string_value(b, span->name);
                json_builder_set_member_name(b, "kind");
                json_builder_add_int_value(b, 1); /* INTERNAL */
                json_builder_set_member_name(b, "startTimeUnixNano");
                json_builder_add_string_value(b, start_str);
                json_builder_set_member_name(b, "endTimeUnixNano");
                json_builder_add_string_value(b, end_str);

                /* attributes */
                json_builder_set_member_name(b, "attributes");
                json_builder_begin_array(b);
                  {
                      guint i;
                      for (i = 0; i < span->attrs->len; i++) {
                          const LcOtelAttr *a = &g_array_index(span->attrs, LcOtelAttr, i);
                          build_attr_node(b, a);
                      }
                  }
                json_builder_end_array(b);

                /* status */
                json_builder_set_member_name(b, "status");
                json_builder_begin_object(b);
                  json_builder_set_member_name(b, "code");
                  json_builder_add_int_value(b, span->is_error ? 2 : 1); /* ERROR=2, OK=1 */
                  if (span->is_error && span->error_msg != NULL) {
                      json_builder_set_member_name(b, "message");
                      json_builder_add_string_value(b, span->error_msg);
                  }
                json_builder_end_object(b); /* status */

              json_builder_end_object(b); /* span */

            json_builder_end_array(b);  /* spans */
          json_builder_end_object(b);   /* scopeSpan */

        json_builder_end_array(b);      /* scopeSpans */
      json_builder_end_object(b);       /* resourceSpan */

    json_builder_end_array(b);          /* resourceSpans */
    json_builder_end_object(b);         /* root */

    JsonNode *root = json_builder_get_root(b);
    gchar    *json = json_to_string(root, FALSE);
    json_node_unref(root);
    g_object_unref(b);

    return json;
}

/* ── Async HTTP export ───────────────────────────────────────────────────── */

static void
on_export_finish(GObject      *source,
                 GAsyncResult *result,
                 gpointer      user_data)
{
    GError *error = NULL;
    g_autoptr(GBytes) body = NULL;
    SoupMessage *msg = SOUP_MESSAGE(user_data);

    body = lc_http_send_and_read_finish(SOUP_SESSION(source), result, &error);

    if (error != NULL) {
        g_debug("OTel export failed: %s", error->message);
        g_error_free(error);
    } else {
        guint status = soup_message_get_status(msg);
        if (status < 200 || status >= 300)
            g_debug("OTel collector returned HTTP %u", status);
    }

    g_object_unref(msg);
}

static void
export_span(const LcOtelSpan *span)
{
    g_autofree gchar *json = span_to_otlp_json(span);
    g_autofree gchar *url  = g_strdup_printf("%s/v1/traces", g_tracer.endpoint);

    /* No auth header is ever set on an OTLP export. */
    SoupMessage *msg = lc_http_message_new("POST", url,
                                           LC_HTTP_NO_CREDENTIALS);
    GBytes      *body = g_bytes_new(json, strlen(json));

    soup_message_set_request_body_from_bytes(msg, "application/json", body);
    g_bytes_unref(body);

    soup_session_send_and_read_async(
        g_tracer.http_session, msg, G_PRIORITY_LOW,
        NULL, on_export_finish, g_object_ref(msg));

    g_object_unref(msg);
}

/* ── Public API ──────────────────────────────────────────────────────────── */

void
lc_otel_init(const gchar *endpoint, const gchar *service_name)
{
    g_mutex_lock(&g_tracer.lock);
    if (g_tracer.initialized) {
        g_mutex_unlock(&g_tracer.lock);
        return;
    }

    g_tracer.endpoint     = g_strdup(endpoint ? endpoint : "http://localhost:4318");
    g_tracer.service_name = g_strdup(service_name ? service_name : "libreclaw");
    g_tracer.http_session = soup_session_new();
    g_tracer.initialized  = TRUE;
    g_mutex_unlock(&g_tracer.lock);

    g_info("OTel tracer initialized: endpoint=%s service=%s",
           g_tracer.endpoint, g_tracer.service_name);
}

void
lc_otel_shutdown(void)
{
    g_mutex_lock(&g_tracer.lock);
    if (!g_tracer.initialized) {
        g_mutex_unlock(&g_tracer.lock);
        return;
    }
    g_clear_object(&g_tracer.http_session);
    g_clear_pointer(&g_tracer.endpoint, g_free);
    g_clear_pointer(&g_tracer.service_name, g_free);
    g_tracer.initialized = FALSE;
    g_mutex_unlock(&g_tracer.lock);
}

gboolean
lc_otel_is_enabled(void)
{
    return g_tracer.initialized;
}

LcOtelSpan *
lc_otel_span_begin(const gchar *name, LcOtelSpan *parent)
{
    if (!g_tracer.initialized)
        return NULL;

    LcOtelSpan *span = g_new0(LcOtelSpan, 1);
    span->ref_count  = 1;
    span->name       = g_strdup(name);
    span->start_ns   = now_ns();
    span->attrs      = g_array_new(FALSE, FALSE, sizeof(LcOtelAttr));
    g_array_set_clear_func(span->attrs, (GDestroyNotify)attr_clear);

    if (parent != NULL) {
        memcpy(span->trace_id, parent->trace_id, 16);
        memcpy(span->parent_span_id, parent->span_id, 8);
        span->has_parent = TRUE;
    } else {
        random_bytes(span->trace_id, 16);
    }
    random_bytes(span->span_id, 8);

    return span;
}

void
lc_otel_span_end(LcOtelSpan *span)
{
    if (span == NULL || span->ended)
        return;

    span->end_ns = now_ns();
    span->ended  = TRUE;

    if (g_tracer.initialized)
        export_span(span);
}

LcOtelSpan *
lc_otel_span_ref(LcOtelSpan *span)
{
    if (span != NULL)
        g_atomic_int_inc(&span->ref_count);
    return span;
}

void
lc_otel_span_unref(LcOtelSpan *span)
{
    if (span == NULL)
        return;

    if (g_atomic_int_dec_and_test(&span->ref_count)) {
        g_free(span->name);
        g_free(span->error_msg);
        g_array_unref(span->attrs);
        g_free(span);
    }
}

void
lc_otel_set_str(LcOtelSpan *span, const gchar *key, const gchar *val)
{
    if (span != NULL && key != NULL)
        add_attr_str(span, key, val);
}

void
lc_otel_set_int(LcOtelSpan *span, const gchar *key, gint64 val)
{
    if (span != NULL && key != NULL)
        add_attr_int(span, key, val);
}

void
lc_otel_set_dbl(LcOtelSpan *span, const gchar *key, gdouble val)
{
    if (span != NULL && key != NULL)
        add_attr_dbl(span, key, val);
}

void
lc_otel_set_bool(LcOtelSpan *span, const gchar *key, gboolean val)
{
    if (span != NULL && key != NULL)
        add_attr_bool(span, key, val);
}

void
lc_otel_set_error(LcOtelSpan *span, const gchar *message)
{
    if (span == NULL)
        return;
    span->is_error = TRUE;
    g_free(span->error_msg);
    span->error_msg = g_strdup(message);
}

#else /* !LC_OTEL_ENABLED — no-op stubs */

void        lc_otel_init(const gchar *e G_GNUC_UNUSED, const gchar *s G_GNUC_UNUSED) {}
void        lc_otel_shutdown(void) {}
gboolean    lc_otel_is_enabled(void) { return FALSE; }
LcOtelSpan *lc_otel_span_begin(const gchar *n G_GNUC_UNUSED, LcOtelSpan *p G_GNUC_UNUSED) { return NULL; }
void        lc_otel_span_end(LcOtelSpan *s G_GNUC_UNUSED) {}
LcOtelSpan *lc_otel_span_ref(LcOtelSpan *s) { return s; }
void        lc_otel_span_unref(LcOtelSpan *s G_GNUC_UNUSED) {}
void        lc_otel_set_str(LcOtelSpan *s G_GNUC_UNUSED, const gchar *k G_GNUC_UNUSED, const gchar *v G_GNUC_UNUSED) {}
void        lc_otel_set_int(LcOtelSpan *s G_GNUC_UNUSED, const gchar *k G_GNUC_UNUSED, gint64 v G_GNUC_UNUSED) {}
void        lc_otel_set_dbl(LcOtelSpan *s G_GNUC_UNUSED, const gchar *k G_GNUC_UNUSED, gdouble v G_GNUC_UNUSED) {}
void        lc_otel_set_bool(LcOtelSpan *s G_GNUC_UNUSED, const gchar *k G_GNUC_UNUSED, gboolean v G_GNUC_UNUSED) {}
void        lc_otel_set_error(LcOtelSpan *s G_GNUC_UNUSED, const gchar *m G_GNUC_UNUSED) {}

#endif /* LC_OTEL_ENABLED */

/* Span copies retain the same operation; ending a span is explicit and is
 * separate from releasing a binding's boxed reference. */
G_DEFINE_BOXED_TYPE(LcOtelSpan, lc_otel_span,
	lc_otel_span_ref, lc_otel_span_unref)
