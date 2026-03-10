/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-otel.c - Unit tests for the OTel tracer API and config section
 *
 * Tests are split into two suites:
 *
 *   /otel-api/...      Public LcOtel API: lifecycle, reference counting,
 *                     attribute setters, and NULL-safety.  Tests that
 *                     require a real tracer are guarded with
 *                     #ifdef LC_OTEL_ENABLED and are skipped in non-OTEL
 *                     builds.  NULL-safety and pre-init behaviour tests
 *                     run in both OTEL and non-OTEL builds.
 *
 *   /otel-config/...  LcConfig otel: section parsing.  Always compiled
 *                     and run regardless of OTEL build flag.
 *
 * NOTE: Tests that call lc_otel_init() must call lc_otel_shutdown() on
 * all paths to reset the global tracer for subsequent tests.
 */

#include "libreclaw.h"
#include <glib/gstdio.h>
#include <unistd.h>

/* ── Helpers ─────────────────────────────────────────────────────────────── */

/*
 * write_config_str:
 * @yaml: YAML text to write
 * @out_path: (out): path of created temp file (caller must g_unlink + g_free)
 * @error: error return
 *
 * Writes @yaml to a uniquely named temp file and returns the path.
 */
static gboolean
write_config_str(const gchar *yaml, gchar **out_path, GError **error)
{
    gint     fd;
    gchar   *path = NULL;
    gboolean ret;

    fd = g_file_open_tmp("lc-test-otel-XXXXXX.yaml", &path, error);
    if (fd < 0)
        return FALSE;
    close(fd);

    ret = g_file_set_contents(path, yaml, -1, error);
    if (!ret) {
        g_unlink(path);
        g_free(path);
        return FALSE;
    }

    *out_path = path;
    return TRUE;
}

/* =========================================================================
 * Minimal YAML boilerplate shared by all config tests
 * ========================================================================= */

#define CONFIG_BASE \
    "agent:\n" \
    "  name: test\n" \
    "  workspace: /tmp\n" \
    "ai:\n" \
    "  model: sonnet\n" \
    "session:\n" \
    "  max_sessions: 5\n" \
    "  timeout_minutes: 30\n"

/* =========================================================================
 * OTel API — always-valid tests (OTEL and non-OTEL builds)
 * ========================================================================= */

/*
 * test_otel_disabled_before_init:
 *
 * lc_otel_is_enabled() must return FALSE before the tracer is
 * initialized in both OTEL and non-OTEL builds.
 */
static void
test_otel_disabled_before_init(void)
{
    lc_otel_shutdown(); /* guarantee clean state */
    g_assert_false(lc_otel_is_enabled());
}

/*
 * test_otel_span_begin_before_init:
 *
 * lc_otel_span_begin() must return NULL when the tracer is not
 * initialized (true in both OTEL and non-OTEL builds).
 */
static void
test_otel_span_begin_before_init(void)
{
    LcOtelSpan *s;

    lc_otel_shutdown();
    s = lc_otel_span_begin("test.span", NULL);
    g_assert_null(s);
}

/*
 * test_otel_null_safety_span_end:
 *
 * lc_otel_span_end(NULL) must be a silent no-op.
 */
static void
test_otel_null_safety_span_end(void)
{
    lc_otel_span_end(NULL);
}

/*
 * test_otel_null_safety_span_ref:
 *
 * lc_otel_span_ref(NULL) must return NULL.
 */
static void
test_otel_null_safety_span_ref(void)
{
    LcOtelSpan *r = lc_otel_span_ref(NULL);
    g_assert_null(r);
}

/*
 * test_otel_null_safety_span_unref:
 *
 * lc_otel_span_unref(NULL) must be a silent no-op.
 */
static void
test_otel_null_safety_span_unref(void)
{
    lc_otel_span_unref(NULL);
}

/*
 * test_otel_null_safety_set_str:
 *
 * lc_otel_set_str() with NULL span and/or NULL key must be a no-op.
 */
static void
test_otel_null_safety_set_str(void)
{
    lc_otel_set_str(NULL, "key",  "val");
    lc_otel_set_str(NULL, NULL,   "val");
    lc_otel_set_str(NULL, "key",  NULL);
    lc_otel_set_str(NULL, NULL,   NULL);
}

/*
 * test_otel_null_safety_set_int:
 */
static void
test_otel_null_safety_set_int(void)
{
    lc_otel_set_int(NULL, "key", 42);
    lc_otel_set_int(NULL, NULL,  0);
}

/*
 * test_otel_null_safety_set_dbl:
 */
static void
test_otel_null_safety_set_dbl(void)
{
    lc_otel_set_dbl(NULL, "key", 3.14);
    lc_otel_set_dbl(NULL, NULL,  0.0);
}

/*
 * test_otel_null_safety_set_bool:
 */
static void
test_otel_null_safety_set_bool(void)
{
    lc_otel_set_bool(NULL, "key", TRUE);
    lc_otel_set_bool(NULL, NULL,  FALSE);
}

/*
 * test_otel_null_safety_set_error:
 */
static void
test_otel_null_safety_set_error(void)
{
    lc_otel_set_error(NULL, "something broke");
    lc_otel_set_error(NULL, NULL);
}

/* =========================================================================
 * OTel API — full-implementation tests (LC_OTEL_ENABLED only)
 *
 * These tests call lc_otel_init() which creates a SoupSession.  Without
 * a running GMainLoop the async HTTP export callbacks are never invoked,
 * which is fine — we are testing the tracer API, not HTTP delivery.
 * lc_otel_shutdown() cancels and cleans up the SoupSession at the end
 * of each test.
 * ========================================================================= */

#ifdef LC_OTEL_ENABLED

/*
 * test_otel_init_enables_tracer:
 *
 * lc_otel_is_enabled() returns TRUE after init and FALSE after shutdown.
 */
static void
test_otel_init_enables_tracer(void)
{
    lc_otel_shutdown();
    g_assert_false(lc_otel_is_enabled());

    lc_otel_init("http://localhost:4318", "test-service");
    g_assert_true(lc_otel_is_enabled());

    lc_otel_shutdown();
    g_assert_false(lc_otel_is_enabled());
}

/*
 * test_otel_init_idempotent:
 *
 * A second call to lc_otel_init() while already initialized must be a
 * no-op: no crash, tracer still enabled.
 */
static void
test_otel_init_idempotent(void)
{
    lc_otel_shutdown();
    lc_otel_init("http://localhost:4318", "svc");
    lc_otel_init("http://other:9999",     "other-svc"); /* no-op */
    g_assert_true(lc_otel_is_enabled());
    lc_otel_shutdown();
}

/*
 * test_otel_init_null_args:
 *
 * NULL endpoint and service_name must fall back to the hardcoded
 * defaults and the tracer must still initialize successfully.
 */
static void
test_otel_init_null_args(void)
{
    lc_otel_shutdown();
    lc_otel_init(NULL, NULL);
    g_assert_true(lc_otel_is_enabled());
    lc_otel_shutdown();
}

/*
 * test_otel_shutdown_idempotent:
 *
 * Calling lc_otel_shutdown() when not initialized must be a no-op.
 */
static void
test_otel_shutdown_idempotent(void)
{
    lc_otel_shutdown();
    lc_otel_shutdown(); /* second call — no-op */
    g_assert_false(lc_otel_is_enabled());
}

/*
 * test_otel_span_lifecycle:
 *
 * Normal lifecycle: begin → set attributes → end → unref.
 */
static void
test_otel_span_lifecycle(void)
{
    LcOtelSpan *s;

    lc_otel_init("http://localhost:4318", "test");

    s = lc_otel_span_begin("libreclaw.message.process", NULL);
    g_assert_nonnull(s);

    lc_otel_set_str(s, "channel.id",  "!room:example.com");
    lc_otel_set_str(s, "sender",      "@user:example.com");
    lc_otel_set_str(s, "session_key", "!room@user");

    lc_otel_span_end(s);
    lc_otel_span_unref(s);

    lc_otel_shutdown();
}

/*
 * test_otel_span_empty_name:
 *
 * Span with an empty string name must be created and destroyed cleanly.
 */
static void
test_otel_span_empty_name(void)
{
    LcOtelSpan *s;

    lc_otel_init("http://localhost:4318", "test");
    s = lc_otel_span_begin("", NULL);
    g_assert_nonnull(s);
    lc_otel_span_end(s);
    lc_otel_span_unref(s);
    lc_otel_shutdown();
}

/*
 * test_otel_span_double_end:
 *
 * Calling lc_otel_span_end() twice must be idempotent: the second call
 * must not crash, export a duplicate, or corrupt the span.
 */
static void
test_otel_span_double_end(void)
{
    LcOtelSpan *s;

    lc_otel_init("http://localhost:4318", "test");
    s = lc_otel_span_begin("test.double-end", NULL);
    g_assert_nonnull(s);
    lc_otel_span_end(s);
    lc_otel_span_end(s); /* idempotent — no-op */
    lc_otel_span_unref(s);
    lc_otel_shutdown();
}

/*
 * test_otel_span_ref_unref_balance:
 *
 * lc_otel_span_ref() returns the same pointer.  Balanced ref/unref
 * must leave the span live until the final unref.
 */
static void
test_otel_span_ref_unref_balance(void)
{
    LcOtelSpan *s;
    LcOtelSpan *s2;

    lc_otel_init("http://localhost:4318", "test");
    s = lc_otel_span_begin("test.refcount", NULL);
    g_assert_nonnull(s);

    s2 = lc_otel_span_ref(s);
    g_assert_true(s2 == s); /* same pointer */

    lc_otel_span_end(s);

    /* ref-count is 2; first unref brings it to 1 (no free yet) */
    lc_otel_span_unref(s);
    /* ref-count is 1; second unref brings it to 0 and frees */
    lc_otel_span_unref(s2);

    lc_otel_shutdown();
}

/*
 * test_otel_span_unref_without_end:
 *
 * Freeing a span without calling span_end() first must not crash.
 * The span is simply freed without being exported.
 */
static void
test_otel_span_unref_without_end(void)
{
    LcOtelSpan *s;

    lc_otel_init("http://localhost:4318", "test");
    s = lc_otel_span_begin("test.no-end", NULL);
    g_assert_nonnull(s);
    lc_otel_span_unref(s); /* end() not called */
    lc_otel_shutdown();
}

/*
 * test_otel_span_attributes_str:
 *
 * String attributes: normal values, empty string, NULL value (stored as
 * empty string), and NULL key (no-op, no crash).
 */
static void
test_otel_span_attributes_str(void)
{
    LcOtelSpan *s;

    lc_otel_init("http://localhost:4318", "test");
    s = lc_otel_span_begin("test.attr.str", NULL);
    g_assert_nonnull(s);

    lc_otel_set_str(s, "channel.id",  "!room:example.com");
    lc_otel_set_str(s, "sender",      "@user:example.com");
    lc_otel_set_str(s, "empty",       "");
    lc_otel_set_str(s, "null-value",  NULL);  /* stored as "" */
    lc_otel_set_str(s, NULL, "no-key-no-op"); /* no-op */

    lc_otel_span_end(s);
    lc_otel_span_unref(s);
    lc_otel_shutdown();
}

/*
 * test_otel_span_attributes_int:
 *
 * Integer attributes including zero, negative, and G_MAXINT64.
 */
static void
test_otel_span_attributes_int(void)
{
    LcOtelSpan *s;

    lc_otel_init("http://localhost:4318", "test");
    s = lc_otel_span_begin("test.attr.int", NULL);
    g_assert_nonnull(s);

    lc_otel_set_int(s, "ai.tokens.input",      1024);
    lc_otel_set_int(s, "ai.tokens.output",     256);
    lc_otel_set_int(s, "zero",                 0);
    lc_otel_set_int(s, "negative",             -1);
    lc_otel_set_int(s, "max",                  G_MAXINT64);
    lc_otel_set_int(s, NULL,                   99);  /* no-op */

    lc_otel_span_end(s);
    lc_otel_span_unref(s);
    lc_otel_shutdown();
}

/*
 * test_otel_span_attributes_dbl:
 *
 * Double attributes including 0.0, negative, and values outside [0, 1].
 */
static void
test_otel_span_attributes_dbl(void)
{
    LcOtelSpan *s;

    lc_otel_init("http://localhost:4318", "test");
    s = lc_otel_span_begin("test.attr.dbl", NULL);
    g_assert_nonnull(s);

    lc_otel_set_dbl(s, "routing.score",      0.75);
    lc_otel_set_dbl(s, "routing.confidence", 0.0);
    lc_otel_set_dbl(s, "guardian.confidence", 1.0);
    lc_otel_set_dbl(s, "negative",           -0.5);
    lc_otel_set_dbl(s, "large",              1e9);
    lc_otel_set_dbl(s, NULL,                 3.14); /* no-op */

    lc_otel_span_end(s);
    lc_otel_span_unref(s);
    lc_otel_shutdown();
}

/*
 * test_otel_span_attributes_bool:
 *
 * Boolean attributes (TRUE and FALSE).
 */
static void
test_otel_span_attributes_bool(void)
{
    LcOtelSpan *s;

    lc_otel_init("http://localhost:4318", "test");
    s = lc_otel_span_begin("test.attr.bool", NULL);
    g_assert_nonnull(s);

    lc_otel_set_bool(s, "flag.true",  TRUE);
    lc_otel_set_bool(s, "flag.false", FALSE);
    lc_otel_set_bool(s, NULL,         TRUE);  /* no-op */

    lc_otel_span_end(s);
    lc_otel_span_unref(s);
    lc_otel_shutdown();
}

/*
 * test_otel_span_set_error:
 *
 * Mark a span as failed.  Calling set_error() multiple times must
 * replace the message rather than crash.  NULL message must be safe.
 */
static void
test_otel_span_set_error(void)
{
    LcOtelSpan *s;

    lc_otel_init("http://localhost:4318", "test");
    s = lc_otel_span_begin("test.error", NULL);
    g_assert_nonnull(s);

    lc_otel_set_error(s, "AI call failed: timeout");
    lc_otel_set_error(s, "replaced with new error"); /* replaces */
    lc_otel_set_error(s, NULL);                      /* NULL OK */

    lc_otel_span_end(s);
    lc_otel_span_unref(s);
    lc_otel_shutdown();
}

/*
 * test_otel_span_set_error_null_key_safe:
 *
 * Attribute setters with a non-NULL span but NULL key must be no-ops.
 */
static void
test_otel_span_null_key_on_live_span(void)
{
    LcOtelSpan *s;

    lc_otel_init("http://localhost:4318", "test");
    s = lc_otel_span_begin("test.null-key", NULL);
    g_assert_nonnull(s);

    lc_otel_set_str (s, NULL, "v");
    lc_otel_set_int (s, NULL, 0);
    lc_otel_set_dbl (s, NULL, 0.0);
    lc_otel_set_bool(s, NULL, FALSE);

    lc_otel_span_end(s);
    lc_otel_span_unref(s);
    lc_otel_shutdown();
}

/*
 * test_otel_span_child:
 *
 * A child span created with a non-NULL parent must itself be non-NULL.
 * Both parent and child are ended and freed cleanly.
 */
static void
test_otel_span_child(void)
{
    LcOtelSpan *parent;
    LcOtelSpan *child;

    lc_otel_init("http://localhost:4318", "test");

    parent = lc_otel_span_begin("libreclaw.message.process", NULL);
    g_assert_nonnull(parent);

    child = lc_otel_span_begin("libreclaw.ai.call", parent);
    g_assert_nonnull(child);

    lc_otel_set_str(parent, "channel.id",  "!room:example.com");
    lc_otel_set_str(child,  "ai.model",    "claude-opus-4-6");
    lc_otel_set_int(child,  "ai.tokens.input",  1200);
    lc_otel_set_int(child,  "ai.tokens.output",  300);

    lc_otel_span_end(child);
    lc_otel_span_unref(child);

    lc_otel_span_end(parent);
    lc_otel_span_unref(parent);

    lc_otel_shutdown();
}

/*
 * test_otel_span_many_attributes:
 *
 * Add a large number of attributes to exercise GArray growth and verify
 * no corruption or crash occurs.  400 attrs (100 iters × 4 types).
 */
static void
test_otel_span_many_attributes(void)
{
    LcOtelSpan *s;
    gchar       key[48];
    gint        i;

    lc_otel_init("http://localhost:4318", "test");
    s = lc_otel_span_begin("test.many-attrs", NULL);
    g_assert_nonnull(s);

    for (i = 0; i < 100; i++) {
        g_snprintf(key, sizeof(key), "attr.str.%d",  i);
        lc_otel_set_str(s, key, "value");
        g_snprintf(key, sizeof(key), "attr.int.%d",  i);
        lc_otel_set_int(s, key, (gint64)i);
        g_snprintf(key, sizeof(key), "attr.dbl.%d",  i);
        lc_otel_set_dbl(s, key, (gdouble)i * 0.01);
        g_snprintf(key, sizeof(key), "attr.bool.%d", i);
        lc_otel_set_bool(s, key, (i % 2) == 0);
    }

    lc_otel_span_end(s);
    lc_otel_span_unref(s);
    lc_otel_shutdown();
}

/*
 * test_otel_span_attributes_after_end:
 *
 * Setting attributes after lc_otel_span_end() must not crash.  The
 * attributes accumulate in the struct but won't be re-exported (that
 * is the defined behaviour).
 */
static void
test_otel_span_attributes_after_end(void)
{
    LcOtelSpan *s;

    lc_otel_init("http://localhost:4318", "test");
    s = lc_otel_span_begin("test.post-end-attrs", NULL);
    g_assert_nonnull(s);

    lc_otel_set_str(s, "before-end", "yes");
    lc_otel_span_end(s);

    /* all of these are post-end — must not crash */
    lc_otel_set_str (s, "after-end-str",  "yes");
    lc_otel_set_int (s, "after-end-int",  1);
    lc_otel_set_dbl (s, "after-end-dbl",  1.0);
    lc_otel_set_bool(s, "after-end-bool", TRUE);
    lc_otel_set_error(s, "after-end-err");

    lc_otel_span_unref(s);
    lc_otel_shutdown();
}

/*
 * test_otel_shutdown_then_begin:
 *
 * After shutdown, lc_otel_span_begin() must return NULL again.
 */
static void
test_otel_shutdown_then_begin(void)
{
    LcOtelSpan *s;

    lc_otel_init("http://localhost:4318", "test");
    lc_otel_shutdown();
    g_assert_false(lc_otel_is_enabled());

    s = lc_otel_span_begin("should-be-null", NULL);
    g_assert_null(s);
}

/*
 * test_otel_reinit_after_shutdown:
 *
 * Init → shutdown → init must work.  The tracer must be enabled again
 * after the second init.
 */
static void
test_otel_reinit_after_shutdown(void)
{
    lc_otel_shutdown();
    lc_otel_init("http://localhost:4318", "first");
    g_assert_true(lc_otel_is_enabled());
    lc_otel_shutdown();

    g_assert_false(lc_otel_is_enabled());

    lc_otel_init("http://localhost:4318", "second");
    g_assert_true(lc_otel_is_enabled());
    lc_otel_shutdown();

    g_assert_false(lc_otel_is_enabled());
}

/*
 * test_otel_span_repr_typical_message:
 *
 * End-to-end simulation of the attributes set on a
 * libreclaw.message.process span during normal operation.
 * Exercises the real attribute names used in lc-app.c.
 */
static void
test_otel_span_repr_typical_message(void)
{
    LcOtelSpan *s;

    lc_otel_init("http://localhost:4318", "libreclaw");

    s = lc_otel_span_begin("libreclaw.message.process", NULL);
    g_assert_nonnull(s);

    /* channel / session context */
    lc_otel_set_str(s, "channel.id",   "matrix");
    lc_otel_set_str(s, "room.id",      "!ops:example.com");
    lc_otel_set_str(s, "sender",       "@zach:example.com");
    lc_otel_set_str(s, "session_key",  "!ops:example.com@zach:example.com");

    /* routing decision */
    lc_otel_set_str(s, "routing.provider",         "claude-opus");
    lc_otel_set_str(s, "routing.tier",             "complex");
    lc_otel_set_str(s, "routing.profile",          "auto");
    lc_otel_set_dbl(s, "routing.score",            0.72);
    lc_otel_set_dbl(s, "routing.confidence",       0.88);
    lc_otel_set_int(s, "routing.estimated_tokens", 800);

    /* guardian verdict */
    lc_otel_set_str(s, "guardian.verdict",     "allow");
    lc_otel_set_dbl(s, "guardian.confidence",  0.0);

    /* AI call results */
    lc_otel_set_str(s, "ai.model",          "claude-opus-4-6");
    lc_otel_set_int(s, "ai.tokens.input",   1100);
    lc_otel_set_int(s, "ai.tokens.output",  420);
    lc_otel_set_int(s, "ai.tokens.total",   1520);
    lc_otel_set_str(s, "ai.stop_reason",    "end_turn");

    lc_otel_span_end(s);
    lc_otel_span_unref(s);

    lc_otel_shutdown();
}

/*
 * test_otel_span_repr_guardian_block:
 *
 * Simulation of a span where the guardian blocked the message.
 * The ai.* attributes are absent (no AI call was made).
 */
static void
test_otel_span_repr_guardian_block(void)
{
    LcOtelSpan *s;

    lc_otel_init("http://localhost:4318", "libreclaw");

    s = lc_otel_span_begin("libreclaw.message.process", NULL);
    g_assert_nonnull(s);

    lc_otel_set_str(s, "channel.id",   "matrix");
    lc_otel_set_str(s, "room.id",      "!pub:example.com");
    lc_otel_set_str(s, "sender",       "@bad:example.com");
    lc_otel_set_str(s, "session_key",  "!pub:example.com@bad:example.com");

    lc_otel_set_str(s, "guardian.verdict",     "block");
    lc_otel_set_dbl(s, "guardian.confidence",  0.97);

    lc_otel_set_error(s, "Message blocked by guardian");

    lc_otel_span_end(s);
    lc_otel_span_unref(s);

    lc_otel_shutdown();
}

#endif /* LC_OTEL_ENABLED */

/* =========================================================================
 * Config OTel section tests (always compiled and run)
 * ========================================================================= */

/*
 * test_otel_config_absent_defaults:
 *
 * When the otel: section is absent the config must return safe
 * defaults: disabled, "http://localhost:4318", "libreclaw".
 */
static void
test_otel_config_absent_defaults(void)
{
    static const gchar *yaml = CONFIG_BASE;

    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_config_str(yaml, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_false(lc_config_get_otel_enabled(config));
    g_assert_cmpstr(lc_config_get_otel_endpoint(config), ==,
                    "http://localhost:4318");
    g_assert_cmpstr(lc_config_get_otel_service_name(config), ==,
                    "libreclaw");

    g_unlink(path);
}

/*
 * test_otel_config_enabled_true:
 *
 * otel.enabled: true → get_otel_enabled() returns TRUE.
 */
static void
test_otel_config_enabled_true(void)
{
    static const gchar *yaml =
        CONFIG_BASE
        "otel:\n"
        "  enabled: true\n";

    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_config_str(yaml, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_true(lc_config_get_otel_enabled(config));

    g_unlink(path);
}

/*
 * test_otel_config_enabled_false:
 *
 * otel.enabled: false → get_otel_enabled() returns FALSE.
 */
static void
test_otel_config_enabled_false(void)
{
    static const gchar *yaml =
        CONFIG_BASE
        "otel:\n"
        "  enabled: false\n";

    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_config_str(yaml, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_false(lc_config_get_otel_enabled(config));

    g_unlink(path);
}

/*
 * test_otel_config_enabled_1:
 *
 * otel.enabled: "1" (string "1") is an accepted truthy value.
 */
static void
test_otel_config_enabled_1(void)
{
    static const gchar *yaml =
        CONFIG_BASE
        "otel:\n"
        "  enabled: \"1\"\n";

    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_config_str(yaml, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_true(lc_config_get_otel_enabled(config));

    g_unlink(path);
}

/*
 * test_otel_config_enabled_case_insensitive:
 *
 * "TRUE" and "True" must both be accepted as truthy values.
 */
static void
test_otel_config_enabled_case_insensitive(void)
{
    static const gchar *yaml_upper =
        CONFIG_BASE
        "otel:\n"
        "  enabled: TRUE\n";

    static const gchar *yaml_title =
        CONFIG_BASE
        "otel:\n"
        "  enabled: True\n";

    g_autoptr(LcConfig) cfg_upper = NULL;
    g_autoptr(LcConfig) cfg_title = NULL;
    g_autoptr(GError)   err_upper = NULL;
    g_autoptr(GError)   err_title = NULL;
    g_autofree gchar   *path_upper = NULL;
    g_autofree gchar   *path_title = NULL;
    gboolean            ret;

    ret = write_config_str(yaml_upper, &path_upper, &err_upper);
    g_assert_no_error(err_upper);
    g_assert_true(ret);
    cfg_upper = lc_config_new();
    ret = lc_config_load_from_path(cfg_upper, path_upper, &err_upper);
    g_assert_no_error(err_upper);
    g_assert_true(ret);
    g_assert_true(lc_config_get_otel_enabled(cfg_upper));
    g_unlink(path_upper);

    ret = write_config_str(yaml_title, &path_title, &err_title);
    g_assert_no_error(err_title);
    g_assert_true(ret);
    cfg_title = lc_config_new();
    ret = lc_config_load_from_path(cfg_title, path_title, &err_title);
    g_assert_no_error(err_title);
    g_assert_true(ret);
    g_assert_true(lc_config_get_otel_enabled(cfg_title));
    g_unlink(path_title);
}

/*
 * test_otel_config_custom_endpoint:
 *
 * A custom endpoint URL must be returned verbatim.
 */
static void
test_otel_config_custom_endpoint(void)
{
    static const gchar *yaml =
        CONFIG_BASE
        "otel:\n"
        "  enabled: true\n"
        "  endpoint: \"http://grafana-alloy.internal:4318\"\n";

    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_config_str(yaml, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_cmpstr(lc_config_get_otel_endpoint(config), ==,
                    "http://grafana-alloy.internal:4318");

    g_unlink(path);
}

/*
 * test_otel_config_endpoint_default_when_absent:
 *
 * otel: section present but endpoint key absent → default URL.
 */
static void
test_otel_config_endpoint_default_when_absent(void)
{
    static const gchar *yaml =
        CONFIG_BASE
        "otel:\n"
        "  enabled: true\n";

    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_config_str(yaml, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_cmpstr(lc_config_get_otel_endpoint(config), ==,
                    "http://localhost:4318");

    g_unlink(path);
}

/*
 * test_otel_config_custom_service_name:
 *
 * A custom service_name must be returned verbatim.
 */
static void
test_otel_config_custom_service_name(void)
{
    static const gchar *yaml =
        CONFIG_BASE
        "otel:\n"
        "  enabled: true\n"
        "  service_name: \"my-clawdbot\"\n";

    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_config_str(yaml, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_cmpstr(lc_config_get_otel_service_name(config), ==,
                    "my-clawdbot");

    g_unlink(path);
}

/*
 * test_otel_config_service_name_default_when_absent:
 *
 * otel: section present, service_name absent → "libreclaw".
 */
static void
test_otel_config_service_name_default_when_absent(void)
{
    static const gchar *yaml =
        CONFIG_BASE
        "otel:\n"
        "  enabled: true\n"
        "  endpoint: \"http://localhost:4318\"\n";

    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_config_str(yaml, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_cmpstr(lc_config_get_otel_service_name(config), ==, "libreclaw");

    g_unlink(path);
}

/*
 * test_otel_config_all_fields:
 *
 * All three otel fields present simultaneously must all parse correctly.
 */
static void
test_otel_config_all_fields(void)
{
    static const gchar *yaml =
        CONFIG_BASE
        "otel:\n"
        "  enabled: true\n"
        "  endpoint: \"http://otel-collector:4318\"\n"
        "  service_name: \"prod-clawdbot\"\n";

    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_config_str(yaml, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_true(lc_config_get_otel_enabled(config));
    g_assert_cmpstr(lc_config_get_otel_endpoint(config), ==,
                    "http://otel-collector:4318");
    g_assert_cmpstr(lc_config_get_otel_service_name(config), ==,
                    "prod-clawdbot");

    g_unlink(path);
}

/*
 * test_otel_config_section_present_but_empty:
 *
 * otel: key present with no children → disabled, defaults for endpoint
 * and service_name.
 */
static void
test_otel_config_section_present_but_empty(void)
{
    static const gchar *yaml =
        CONFIG_BASE
        "otel: {}\n";

    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_config_str(yaml, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_false(lc_config_get_otel_enabled(config));
    g_assert_cmpstr(lc_config_get_otel_endpoint(config), ==,
                    "http://localhost:4318");
    g_assert_cmpstr(lc_config_get_otel_service_name(config), ==,
                    "libreclaw");

    g_unlink(path);
}

/*
 * test_otel_config_service_name_with_spaces:
 *
 * A service_name containing spaces and special characters must be
 * returned unmodified.
 */
static void
test_otel_config_service_name_with_spaces(void)
{
    static const gchar *yaml =
        CONFIG_BASE
        "otel:\n"
        "  enabled: true\n"
        "  service_name: \"My Claw Bot v2.0 (prod)\"\n";

    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError)   error  = NULL;
    g_autofree gchar   *path   = NULL;
    gboolean            ret;

    ret = write_config_str(yaml, &path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    config = lc_config_new();
    ret = lc_config_load_from_path(config, path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_cmpstr(lc_config_get_otel_service_name(config), ==,
                    "My Claw Bot v2.0 (prod)");

    g_unlink(path);
}

/* =========================================================================
 * main
 * ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* OTel API — always-valid (both OTEL and non-OTEL builds) */
    g_test_add_func("/otel-api/disabled-before-init",
                    test_otel_disabled_before_init);
    g_test_add_func("/otel-api/span-begin-before-init",
                    test_otel_span_begin_before_init);
    g_test_add_func("/otel-api/null-safety/span-end",
                    test_otel_null_safety_span_end);
    g_test_add_func("/otel-api/null-safety/span-ref",
                    test_otel_null_safety_span_ref);
    g_test_add_func("/otel-api/null-safety/span-unref",
                    test_otel_null_safety_span_unref);
    g_test_add_func("/otel-api/null-safety/set-str",
                    test_otel_null_safety_set_str);
    g_test_add_func("/otel-api/null-safety/set-int",
                    test_otel_null_safety_set_int);
    g_test_add_func("/otel-api/null-safety/set-dbl",
                    test_otel_null_safety_set_dbl);
    g_test_add_func("/otel-api/null-safety/set-bool",
                    test_otel_null_safety_set_bool);
    g_test_add_func("/otel-api/null-safety/set-error",
                    test_otel_null_safety_set_error);

#ifdef LC_OTEL_ENABLED
    /* OTel API — full implementation (OTEL=1 build only) */
    g_test_add_func("/otel-api/init-enables-tracer",
                    test_otel_init_enables_tracer);
    g_test_add_func("/otel-api/init-idempotent",
                    test_otel_init_idempotent);
    g_test_add_func("/otel-api/init-null-args",
                    test_otel_init_null_args);
    g_test_add_func("/otel-api/shutdown-idempotent",
                    test_otel_shutdown_idempotent);
    g_test_add_func("/otel-api/span-lifecycle",
                    test_otel_span_lifecycle);
    g_test_add_func("/otel-api/span-empty-name",
                    test_otel_span_empty_name);
    g_test_add_func("/otel-api/span-double-end",
                    test_otel_span_double_end);
    g_test_add_func("/otel-api/span-ref-unref-balance",
                    test_otel_span_ref_unref_balance);
    g_test_add_func("/otel-api/span-unref-without-end",
                    test_otel_span_unref_without_end);
    g_test_add_func("/otel-api/span-attributes-str",
                    test_otel_span_attributes_str);
    g_test_add_func("/otel-api/span-attributes-int",
                    test_otel_span_attributes_int);
    g_test_add_func("/otel-api/span-attributes-dbl",
                    test_otel_span_attributes_dbl);
    g_test_add_func("/otel-api/span-attributes-bool",
                    test_otel_span_attributes_bool);
    g_test_add_func("/otel-api/span-set-error",
                    test_otel_span_set_error);
    g_test_add_func("/otel-api/span-null-key-on-live-span",
                    test_otel_span_null_key_on_live_span);
    g_test_add_func("/otel-api/span-child",
                    test_otel_span_child);
    g_test_add_func("/otel-api/span-many-attributes",
                    test_otel_span_many_attributes);
    g_test_add_func("/otel-api/span-attributes-after-end",
                    test_otel_span_attributes_after_end);
    g_test_add_func("/otel-api/shutdown-then-begin",
                    test_otel_shutdown_then_begin);
    g_test_add_func("/otel-api/reinit-after-shutdown",
                    test_otel_reinit_after_shutdown);
    g_test_add_func("/otel-api/span-repr-typical-message",
                    test_otel_span_repr_typical_message);
    g_test_add_func("/otel-api/span-repr-guardian-block",
                    test_otel_span_repr_guardian_block);
#endif /* LC_OTEL_ENABLED */

    /* Config OTel section — always compiled and run */
    g_test_add_func("/otel-config/absent-defaults",
                    test_otel_config_absent_defaults);
    g_test_add_func("/otel-config/enabled-true",
                    test_otel_config_enabled_true);
    g_test_add_func("/otel-config/enabled-false",
                    test_otel_config_enabled_false);
    g_test_add_func("/otel-config/enabled-1",
                    test_otel_config_enabled_1);
    g_test_add_func("/otel-config/enabled-case-insensitive",
                    test_otel_config_enabled_case_insensitive);
    g_test_add_func("/otel-config/custom-endpoint",
                    test_otel_config_custom_endpoint);
    g_test_add_func("/otel-config/endpoint-default-when-absent",
                    test_otel_config_endpoint_default_when_absent);
    g_test_add_func("/otel-config/custom-service-name",
                    test_otel_config_custom_service_name);
    g_test_add_func("/otel-config/service-name-default-when-absent",
                    test_otel_config_service_name_default_when_absent);
    g_test_add_func("/otel-config/all-fields",
                    test_otel_config_all_fields);
    g_test_add_func("/otel-config/section-present-but-empty",
                    test_otel_config_section_present_but_empty);
    g_test_add_func("/otel-config/service-name-with-spaces",
                    test_otel_config_service_name_with_spaces);

    return g_test_run();
}
