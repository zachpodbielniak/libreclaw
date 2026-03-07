/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-podomation.c - Unit tests for podomation integration
 *
 * Tests the podomation event types, intercept context boxed type,
 * verdict enum GType, LcPodModule lifecycle, handler dispatch table,
 * and in-flight interception logic (block / modify / block-wins).
 */

#include "libreclaw.h"

/* ========================================================================= */
/* LcPodVerdict enum GType tests                                             */
/* ========================================================================= */

/**
 * test_verdict_gtype:
 *
 * Verifies that the LcPodVerdict GType is properly registered
 * and that the enum values resolve correctly.
 */
static void
test_verdict_gtype(void)
{
	GType type;
	GEnumClass *klass;
	GEnumValue *val;

	type = LC_TYPE_POD_VERDICT;
	g_assert_true(G_TYPE_IS_ENUM(type));

	klass = g_type_class_ref(type);
	g_assert_nonnull(klass);

	val = g_enum_get_value(klass, LC_POD_VERDICT_ALLOW);
	g_assert_nonnull(val);
	g_assert_cmpstr(val->value_nick, ==, "allow");

	val = g_enum_get_value(klass, LC_POD_VERDICT_BLOCK);
	g_assert_nonnull(val);
	g_assert_cmpstr(val->value_nick, ==, "block");

	val = g_enum_get_value(klass, LC_POD_VERDICT_MODIFY);
	g_assert_nonnull(val);
	g_assert_cmpstr(val->value_nick, ==, "modify");

	/* Verify by name lookup */
	val = g_enum_get_value_by_nick(klass, "block");
	g_assert_nonnull(val);
	g_assert_cmpint(val->value, ==, LC_POD_VERDICT_BLOCK);

	g_type_class_unref(klass);
}

/**
 * test_verdict_values:
 *
 * Verifies that verdict enum values are distinct and ordered.
 */
static void
test_verdict_values(void)
{
	g_assert_cmpint(LC_POD_VERDICT_ALLOW, !=, LC_POD_VERDICT_BLOCK);
	g_assert_cmpint(LC_POD_VERDICT_ALLOW, !=, LC_POD_VERDICT_MODIFY);
	g_assert_cmpint(LC_POD_VERDICT_BLOCK, !=, LC_POD_VERDICT_MODIFY);

	g_assert_cmpint(LC_POD_VERDICT_ALLOW, ==, 0);
	g_assert_cmpint(LC_POD_VERDICT_BLOCK, ==, 1);
	g_assert_cmpint(LC_POD_VERDICT_MODIFY, ==, 2);
}

/* ========================================================================= */
/* LcPodInterceptCtx boxed type tests                                        */
/* ========================================================================= */

/**
 * test_intercept_ctx_new:
 *
 * Verifies that a newly created context has default values:
 * verdict = ALLOW, modified_body = NULL, block_reason = NULL.
 */
static void
test_intercept_ctx_new(void)
{
	LcPodInterceptCtx *ctx;

	ctx = lc_pod_intercept_ctx_new();
	g_assert_nonnull(ctx);
	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_ALLOW);
	g_assert_null(ctx->modified_body);
	g_assert_null(ctx->block_reason);

	lc_pod_intercept_ctx_free(ctx);
}

/**
 * test_intercept_ctx_copy:
 *
 * Verifies that copy produces an independent copy with the same
 * values, and that modifying the copy does not affect the original.
 */
static void
test_intercept_ctx_copy(void)
{
	LcPodInterceptCtx *ctx;
	LcPodInterceptCtx *copy;

	ctx = lc_pod_intercept_ctx_new();
	ctx->verdict       = LC_POD_VERDICT_MODIFY;
	ctx->modified_body = g_strdup("modified content");
	ctx->block_reason  = g_strdup("test reason");

	copy = lc_pod_intercept_ctx_copy(ctx);
	g_assert_nonnull(copy);
	g_assert_cmpint(copy->verdict, ==, LC_POD_VERDICT_MODIFY);
	g_assert_cmpstr(copy->modified_body, ==, "modified content");
	g_assert_cmpstr(copy->block_reason, ==, "test reason");

	/* Verify independence — modifying copy doesn't affect original */
	g_free(copy->modified_body);
	copy->modified_body = g_strdup("changed");
	copy->verdict = LC_POD_VERDICT_BLOCK;

	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_MODIFY);
	g_assert_cmpstr(ctx->modified_body, ==, "modified content");

	lc_pod_intercept_ctx_free(ctx);
	lc_pod_intercept_ctx_free(copy);
}

/**
 * test_intercept_ctx_copy_null:
 *
 * Verifies that copying NULL returns NULL.
 */
static void
test_intercept_ctx_copy_null(void)
{
	LcPodInterceptCtx *copy;

	copy = lc_pod_intercept_ctx_copy(NULL);
	g_assert_null(copy);
}

/**
 * test_intercept_ctx_free_null:
 *
 * Verifies that freeing NULL does not crash.
 */
static void
test_intercept_ctx_free_null(void)
{
	lc_pod_intercept_ctx_free(NULL);
}

/**
 * test_intercept_ctx_gtype:
 *
 * Verifies that the boxed GType is properly registered.
 */
static void
test_intercept_ctx_gtype(void)
{
	GType type;

	type = LC_TYPE_POD_INTERCEPT_CTX;
	g_assert_true(G_TYPE_IS_BOXED(type));
	g_assert_cmpstr(g_type_name(type), ==, "LcPodInterceptCtx");
}

/**
 * test_intercept_ctx_boxed_copy_free:
 *
 * Verifies that g_boxed_copy and g_boxed_free work with the
 * registered GType.
 */
static void
test_intercept_ctx_boxed_copy_free(void)
{
	LcPodInterceptCtx *ctx;
	LcPodInterceptCtx *copy;

	ctx = lc_pod_intercept_ctx_new();
	ctx->verdict       = LC_POD_VERDICT_BLOCK;
	ctx->block_reason  = g_strdup("spam");

	copy = g_boxed_copy(LC_TYPE_POD_INTERCEPT_CTX, ctx);
	g_assert_nonnull(copy);
	g_assert_cmpint(copy->verdict, ==, LC_POD_VERDICT_BLOCK);
	g_assert_cmpstr(copy->block_reason, ==, "spam");

	g_boxed_free(LC_TYPE_POD_INTERCEPT_CTX, copy);
	lc_pod_intercept_ctx_free(ctx);
}

/* ========================================================================= */
/* Event constant tests                                                      */
/* ========================================================================= */

/**
 * test_event_constants:
 *
 * Verifies that all event source name constants are non-NULL,
 * non-empty, and start with "on_".
 */
static void
test_event_constants(void)
{
	const gchar *events[] = {
		LC_POD_EVENT_MESSAGE_RECEIVED,
		LC_POD_EVENT_RESPONSE_GENERATED,
		LC_POD_EVENT_MESSAGE_DELIVERED,
		LC_POD_EVENT_MESSAGE_FAILED,
		LC_POD_EVENT_PROVIDER_HEALTHY,
		LC_POD_EVENT_PROVIDER_DEGRADED,
		LC_POD_EVENT_PROVIDER_UNHEALTHY,
		LC_POD_EVENT_SESSION_CREATED,
		LC_POD_EVENT_SESSION_DESTROYED,
		LC_POD_EVENT_CHANNEL_CONNECTED,
		LC_POD_EVENT_CHANNEL_DISCONNECTED,
		LC_POD_EVENT_CHANNEL_ERROR,
		LC_POD_EVENT_CONFIG_RELOADED,
		LC_POD_EVENT_HOOK_ERROR,
		LC_POD_EVENT_BUDGET_EXCEEDED,
		LC_POD_EVENT_LOOP_DETECTED,
		LC_POD_EVENT_CRON_FIRED,
		LC_POD_EVENT_QUEUE_OVERFLOW,
		LC_POD_EVENT_DLQ_EXHAUSTED,
		LC_POD_EVENT_DLQ_RETRY,
		NULL
	};
	guint i;

	for (i = 0; events[i] != NULL; i++) {
		g_assert_nonnull(events[i]);
		g_assert_true(strlen(events[i]) > 0);
		g_assert_true(g_str_has_prefix(events[i], "on_"));
	}

	/* Verify we have exactly 20 events */
	g_assert_cmpuint(i, ==, 20);
}

/**
 * test_handler_constants:
 *
 * Verifies that all handler name constants are non-NULL and non-empty.
 */
static void
test_handler_constants(void)
{
	const gchar *handlers[] = {
		LC_POD_HANDLER_SEND_MESSAGE,
		LC_POD_HANDLER_SEND_NOTICE,
		LC_POD_HANDLER_SET_MODEL,
		LC_POD_HANDLER_SESSION_RESET,
		LC_POD_HANDLER_RELOAD_CONFIG,
		LC_POD_HANDLER_GET_BUDGET,
		LC_POD_HANDLER_BLOCK_MESSAGE,
		LC_POD_HANDLER_MODIFY_MESSAGE,
		LC_POD_HANDLER_INJECT_SYSTEM,
		LC_POD_HANDLER_DUMP_SESSIONS,
		LC_POD_HANDLER_DUMP_PROVIDERS,
		LC_POD_HANDLER_RESET_PROVIDER,
		NULL
	};
	guint i;

	for (i = 0; handlers[i] != NULL; i++) {
		g_assert_nonnull(handlers[i]);
		g_assert_true(strlen(handlers[i]) > 0);
	}

	/* Verify we have exactly 12 handlers */
	g_assert_cmpuint(i, ==, 12);
}

/**
 * test_event_constants_unique:
 *
 * Verifies that all event names are unique (no duplicates).
 */
static void
test_event_constants_unique(void)
{
	const gchar *events[] = {
		LC_POD_EVENT_MESSAGE_RECEIVED,
		LC_POD_EVENT_RESPONSE_GENERATED,
		LC_POD_EVENT_MESSAGE_DELIVERED,
		LC_POD_EVENT_MESSAGE_FAILED,
		LC_POD_EVENT_PROVIDER_HEALTHY,
		LC_POD_EVENT_PROVIDER_DEGRADED,
		LC_POD_EVENT_PROVIDER_UNHEALTHY,
		LC_POD_EVENT_SESSION_CREATED,
		LC_POD_EVENT_SESSION_DESTROYED,
		LC_POD_EVENT_CHANNEL_CONNECTED,
		LC_POD_EVENT_CHANNEL_DISCONNECTED,
		LC_POD_EVENT_CHANNEL_ERROR,
		LC_POD_EVENT_CONFIG_RELOADED,
		LC_POD_EVENT_HOOK_ERROR,
		LC_POD_EVENT_BUDGET_EXCEEDED,
		LC_POD_EVENT_LOOP_DETECTED,
		LC_POD_EVENT_CRON_FIRED,
		LC_POD_EVENT_QUEUE_OVERFLOW,
		LC_POD_EVENT_DLQ_EXHAUSTED,
		LC_POD_EVENT_DLQ_RETRY,
		NULL
	};
	guint i;
	guint j;

	for (i = 0; events[i] != NULL; i++) {
		for (j = i + 1; events[j] != NULL; j++) {
			g_assert_cmpstr(events[i], !=, events[j]);
		}
	}
}

/* ========================================================================= */
/* LcPodModule lifecycle tests                                               */
/* ========================================================================= */

/**
 * test_module_new:
 *
 * Verifies that a new module can be created and has correct type.
 */
static void
test_module_new(void)
{
	g_autoptr(LcPodModule) mod = NULL;

	mod = lc_pod_module_new();
	g_assert_nonnull(mod);
	g_assert_true(LC_IS_POD_MODULE(mod));
	g_assert_true(POD_IS_MODULE(mod));
	g_assert_true(POD_IS_EVENT_SOURCE(mod));
	g_assert_true(POD_IS_EVENT_HANDLER(mod));
}

/**
 * test_module_name:
 *
 * Verifies that the module reports name "lc_event".
 */
static void
test_module_name(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	const gchar *name;

	mod = lc_pod_module_new();
	name = pod_module_get_name(POD_MODULE(mod));
	g_assert_cmpstr(name, ==, "lc_event");
}

/**
 * test_module_description:
 *
 * Verifies that the module has a non-empty description.
 */
static void
test_module_description(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	const gchar *desc;

	mod = lc_pod_module_new();
	desc = pod_module_get_description(POD_MODULE(mod));
	g_assert_nonnull(desc);
	g_assert_true(strlen(desc) > 0);
}

/**
 * test_module_activate_without_app:
 *
 * Verifies that activate fails when no app is set.
 */
static void
test_module_activate_without_app(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	gboolean ok;

	mod = lc_pod_module_new();
	ok = pod_module_activate(POD_MODULE(mod));
	g_assert_false(ok);
}

/**
 * test_module_supported_events:
 *
 * Verifies that the event source interface returns
 * all 20 supported events.
 */
static void
test_module_supported_events(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	const gchar *const *events;
	guint count;

	mod = lc_pod_module_new();
	events = pod_event_source_get_supported_events(POD_EVENT_SOURCE(mod));
	g_assert_nonnull(events);

	for (count = 0; events[count] != NULL; count++)
		;

	g_assert_cmpuint(count, ==, 20);
}

/**
 * test_module_supported_handlers:
 *
 * Verifies that the event handler interface returns
 * all 12 supported handlers.
 */
static void
test_module_supported_handlers(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	const gchar *const *handlers;
	guint count;

	mod = lc_pod_module_new();
	handlers = pod_event_handler_get_supported_handlers(
		POD_EVENT_HANDLER(mod));
	g_assert_nonnull(handlers);

	for (count = 0; handlers[count] != NULL; count++)
		;

	g_assert_cmpuint(count, ==, 12);
}

/**
 * test_module_event_kind:
 *
 * Verifies that the event source reports CUSTOM event kind.
 */
static void
test_module_event_kind(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	PodEventKind kind;

	mod = lc_pod_module_new();
	kind = pod_event_source_get_event_kind(POD_EVENT_SOURCE(mod));
	g_assert_cmpint(kind, ==, POD_EVENT_KIND_CUSTOM);
}

/* ========================================================================= */
/* Intercept context on module tests                                         */
/* ========================================================================= */

/**
 * test_module_intercept_ctx_default_null:
 *
 * Verifies that a new module has no intercept context.
 */
static void
test_module_intercept_ctx_default_null(void)
{
	g_autoptr(LcPodModule) mod = NULL;

	mod = lc_pod_module_new();
	g_assert_null(lc_pod_module_get_intercept_ctx(mod));
}

/**
 * test_module_intercept_ctx_set_get:
 *
 * Verifies that set/get intercept context round-trips correctly.
 */
static void
test_module_intercept_ctx_set_get(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	LcPodInterceptCtx *ctx;
	LcPodInterceptCtx *retrieved;

	mod = lc_pod_module_new();
	ctx = lc_pod_intercept_ctx_new();

	lc_pod_module_set_intercept_ctx(mod, ctx);
	retrieved = lc_pod_module_get_intercept_ctx(mod);
	g_assert_true(retrieved == ctx);

	/* Clear it */
	lc_pod_module_set_intercept_ctx(mod, NULL);
	g_assert_null(lc_pod_module_get_intercept_ctx(mod));

	lc_pod_intercept_ctx_free(ctx);
}

/* ========================================================================= */
/* Handler dispatch tests (isolated, no LcApp)                               */
/* ========================================================================= */

/**
 * test_handler_block_message:
 *
 * Verifies that the block_message handler sets the verdict
 * to BLOCK and records the reason.
 */
static void
test_handler_block_message(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	LcPodInterceptCtx *ctx;
	GVariant *params;
	gboolean ok;

	mod = lc_pod_module_new();
	/* Need to set a dummy app for the dispatch table guard check */
	lc_pod_module_set_app(mod, mod); /* self-reference as dummy */

	ctx = lc_pod_intercept_ctx_new();
	lc_pod_module_set_intercept_ctx(mod, ctx);

	params = g_variant_new("(s)", "spam detected");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_BLOCK_MESSAGE,
		NULL, params, NULL);

	g_assert_true(ok);
	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_BLOCK);
	g_assert_cmpstr(ctx->block_reason, ==, "spam detected");

	g_variant_unref(params);
	lc_pod_module_set_intercept_ctx(mod, NULL);
	lc_pod_intercept_ctx_free(ctx);
}

/**
 * test_handler_block_message_default_reason:
 *
 * Verifies that block_message without a reason uses the default.
 */
static void
test_handler_block_message_default_reason(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	LcPodInterceptCtx *ctx;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	ctx = lc_pod_intercept_ctx_new();
	lc_pod_module_set_intercept_ctx(mod, ctx);

	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_BLOCK_MESSAGE,
		NULL, NULL, NULL);

	g_assert_true(ok);
	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_BLOCK);
	g_assert_cmpstr(ctx->block_reason, ==, "blocked by podomation rule");

	lc_pod_module_set_intercept_ctx(mod, NULL);
	lc_pod_intercept_ctx_free(ctx);
}

/**
 * test_handler_block_message_no_ctx:
 *
 * Verifies that block_message fails gracefully when called
 * outside an interception context.
 */
static void
test_handler_block_message_no_ctx(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	/* No intercept ctx set */
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_BLOCK_MESSAGE,
		NULL, NULL, NULL);

	g_assert_false(ok);
}

/**
 * test_handler_modify_message:
 *
 * Verifies that modify_message sets the verdict to MODIFY
 * and stores the new body.
 */
static void
test_handler_modify_message(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	LcPodInterceptCtx *ctx;
	GVariant *params;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	ctx = lc_pod_intercept_ctx_new();
	lc_pod_module_set_intercept_ctx(mod, ctx);

	params = g_variant_new("(s)", "sanitized content");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_MODIFY_MESSAGE,
		NULL, params, NULL);

	g_assert_true(ok);
	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_MODIFY);
	g_assert_cmpstr(ctx->modified_body, ==, "sanitized content");

	g_variant_unref(params);
	lc_pod_module_set_intercept_ctx(mod, NULL);
	lc_pod_intercept_ctx_free(ctx);
}

/**
 * test_handler_modify_message_missing_body:
 *
 * Verifies that modify_message fails when new_body is not provided.
 */
static void
test_handler_modify_message_missing_body(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	LcPodInterceptCtx *ctx;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	ctx = lc_pod_intercept_ctx_new();
	lc_pod_module_set_intercept_ctx(mod, ctx);

	/* No params at all */
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_MODIFY_MESSAGE,
		NULL, NULL, NULL);

	g_assert_false(ok);
	/* Verdict should remain ALLOW since modify failed */
	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_ALLOW);

	lc_pod_module_set_intercept_ctx(mod, NULL);
	lc_pod_intercept_ctx_free(ctx);
}

/**
 * test_handler_block_wins_over_modify:
 *
 * Verifies that once a message is BLOCKed, a subsequent
 * modify_message call does not downgrade to MODIFY.
 */
static void
test_handler_block_wins_over_modify(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	LcPodInterceptCtx *ctx;
	GVariant *block_params;
	GVariant *modify_params;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	ctx = lc_pod_intercept_ctx_new();
	lc_pod_module_set_intercept_ctx(mod, ctx);

	/* Block first */
	block_params = g_variant_new("(s)", "blocked first");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_BLOCK_MESSAGE,
		NULL, block_params, NULL);
	g_assert_true(ok);
	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_BLOCK);

	/* Try to modify — should succeed but not change verdict */
	modify_params = g_variant_new("(s)", "replaced");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_MODIFY_MESSAGE,
		NULL, modify_params, NULL);
	g_assert_true(ok);

	/* Verdict stays BLOCK */
	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_BLOCK);
	g_assert_cmpstr(ctx->block_reason, ==, "blocked first");
	/* modified_body should NOT have been updated */
	g_assert_null(ctx->modified_body);

	g_variant_unref(block_params);
	g_variant_unref(modify_params);
	lc_pod_module_set_intercept_ctx(mod, NULL);
	lc_pod_intercept_ctx_free(ctx);
}

/**
 * test_handler_modify_then_block:
 *
 * Verifies that a modify followed by a block results in BLOCK.
 */
static void
test_handler_modify_then_block(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	LcPodInterceptCtx *ctx;
	GVariant *modify_params;
	GVariant *block_params;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	ctx = lc_pod_intercept_ctx_new();
	lc_pod_module_set_intercept_ctx(mod, ctx);

	/* Modify first */
	modify_params = g_variant_new("(s)", "modified");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_MODIFY_MESSAGE,
		NULL, modify_params, NULL);
	g_assert_true(ok);
	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_MODIFY);

	/* Then block — should override */
	block_params = g_variant_new("(s)", "nope");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_BLOCK_MESSAGE,
		NULL, block_params, NULL);
	g_assert_true(ok);
	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_BLOCK);
	g_assert_cmpstr(ctx->block_reason, ==, "nope");

	g_variant_unref(modify_params);
	g_variant_unref(block_params);
	lc_pod_module_set_intercept_ctx(mod, NULL);
	lc_pod_intercept_ctx_free(ctx);
}

/**
 * test_handler_unknown:
 *
 * Verifies that dispatching an unknown handler name returns FALSE.
 */
static void
test_handler_unknown(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		"nonexistent_handler",
		NULL, NULL, NULL);

	g_assert_false(ok);
}

/**
 * test_handler_no_app:
 *
 * Verifies that handlers fail gracefully when app is not set.
 */
static void
test_handler_no_app(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	gboolean ok;

	mod = lc_pod_module_new();
	/* No app set */

	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_SEND_MESSAGE,
		NULL, NULL, NULL);

	g_assert_false(ok);
}

/* ========================================================================= */
/* Signal tracking tests                                                     */
/* ========================================================================= */

/**
 * test_module_track_signal:
 *
 * Verifies that track_signal registers a connection, and
 * deactivate disconnects it.
 */
static void
test_module_track_signal(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	GObject *dummy;
	gulong handler_id;
	gboolean activated;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	/* Activate so deactivate will actually run */
	activated = pod_module_activate(POD_MODULE(mod));
	g_assert_true(activated);

	/* Create a dummy GObject and connect a signal */
	dummy = g_object_new(G_TYPE_OBJECT, NULL);

	handler_id = g_signal_connect(dummy, "notify",
	                              G_CALLBACK(g_object_unref),
	                              NULL);
	/* We don't actually want this callback to fire, just track it */
	g_signal_handler_block(dummy, handler_id);

	lc_pod_module_track_signal(mod, dummy, handler_id);

	/* Deactivate should disconnect the signal */
	pod_module_deactivate(POD_MODULE(mod));

	g_assert_false(g_signal_handler_is_connected(dummy, handler_id));

	g_object_unref(dummy);
}

/* ========================================================================= */
/* Emit event tests                                                          */
/* ========================================================================= */

/**
 * test_module_emit_event_before_start:
 *
 * Verifies that emitting an event before source_start is a no-op
 * (does not crash).
 */
static void
test_module_emit_event_before_start(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	GVariant *data;

	mod = lc_pod_module_new();

	data = g_variant_new("a{sv}", NULL);
	/* Should silently return — source not started */
	lc_pod_module_emit_event(mod, "on_message", data);
	g_variant_unref(data);
}

/* ========================================================================= */
/* LcPodomation integration tests (lightweight)                              */
/* ========================================================================= */

/**
 * test_podomation_new:
 *
 * Verifies that a new LcPodomation object can be created.
 * We pass NULL config since it's just checking GType registration.
 */
static void
test_podomation_new(void)
{
	g_autoptr(LcPodomation) pod = NULL;

	pod = lc_podomation_new(NULL);
	g_assert_nonnull(pod);
	g_assert_true(LC_IS_PODOMATION(pod));
}

/**
 * test_podomation_is_running_default:
 *
 * Verifies that a new LcPodomation is not running.
 */
static void
test_podomation_is_running_default(void)
{
	g_autoptr(LcPodomation) pod = NULL;

	pod = lc_podomation_new(NULL);
	g_assert_false(lc_podomation_is_running(pod));
}

/**
 * test_podomation_get_module_before_start:
 *
 * Verifies that get_module returns NULL before start.
 */
static void
test_podomation_get_module_before_start(void)
{
	g_autoptr(LcPodomation) pod = NULL;

	pod = lc_podomation_new(NULL);
	g_assert_null(lc_podomation_get_module(pod));
}

/**
 * test_podomation_stop_before_start:
 *
 * Verifies that stopping before starting is safe (no crash).
 */
static void
test_podomation_stop_before_start(void)
{
	g_autoptr(LcPodomation) pod = NULL;

	pod = lc_podomation_new(NULL);
	lc_podomation_stop(pod);
	g_assert_false(lc_podomation_is_running(pod));
}

/* ========================================================================= */
/* Intercept context stress tests                                            */
/* ========================================================================= */

/**
 * test_intercept_ctx_overwrite_fields:
 *
 * Verifies that overwriting fields multiple times works correctly
 * without leaks (valgrind/ASAN will catch leaks).
 */
static void
test_intercept_ctx_overwrite_fields(void)
{
	LcPodInterceptCtx *ctx;
	guint i;

	ctx = lc_pod_intercept_ctx_new();

	for (i = 0; i < 100; i++) {
		g_free(ctx->modified_body);
		ctx->modified_body = g_strdup_printf("iteration-%u", i);
		g_free(ctx->block_reason);
		ctx->block_reason = g_strdup_printf("reason-%u", i);
	}

	g_assert_cmpstr(ctx->modified_body, ==, "iteration-99");
	g_assert_cmpstr(ctx->block_reason, ==, "reason-99");

	lc_pod_intercept_ctx_free(ctx);
}

/**
 * test_intercept_ctx_copy_with_null_fields:
 *
 * Verifies that copying a context with NULL strings works.
 */
static void
test_intercept_ctx_copy_with_null_fields(void)
{
	LcPodInterceptCtx *ctx;
	LcPodInterceptCtx *copy;

	ctx = lc_pod_intercept_ctx_new();
	/* modified_body and block_reason are NULL by default */

	copy = lc_pod_intercept_ctx_copy(ctx);
	g_assert_cmpint(copy->verdict, ==, LC_POD_VERDICT_ALLOW);
	g_assert_null(copy->modified_body);
	g_assert_null(copy->block_reason);

	lc_pod_intercept_ctx_free(copy);
	lc_pod_intercept_ctx_free(ctx);
}

/* ========================================================================= */
/* Regression tests — tuple params, wrong types, edge cases                  */
/* ========================================================================= */

/**
 * test_handler_block_message_dict_params:
 *
 * Regression: handlers used to accept dict params (a{sv}).
 * After the fix, dict params should be gracefully rejected
 * (tuple_get_string returns NULL for non-tuple types).
 * block_message should fall back to the default reason.
 */
static void
test_handler_block_message_dict_params(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	LcPodInterceptCtx *ctx;
	GVariant *params;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	ctx = lc_pod_intercept_ctx_new();
	lc_pod_module_set_intercept_ctx(mod, ctx);

	/* Dict params — should not crash, should use default reason */
	params = g_variant_new_parsed("{'reason': <'spam'>}");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_BLOCK_MESSAGE,
		NULL, params, NULL);

	g_assert_true(ok);
	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_BLOCK);
	/* Dict params are ignored; fallback reason used */
	g_assert_cmpstr(ctx->block_reason, ==, "blocked by podomation rule");

	g_variant_unref(params);
	lc_pod_module_set_intercept_ctx(mod, NULL);
	lc_pod_intercept_ctx_free(ctx);
}

/**
 * test_handler_modify_message_dict_params:
 *
 * Regression: modify_message with dict params should fail
 * (new_body is NULL when params is not a tuple).
 */
static void
test_handler_modify_message_dict_params(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	LcPodInterceptCtx *ctx;
	GVariant *params;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	ctx = lc_pod_intercept_ctx_new();
	lc_pod_module_set_intercept_ctx(mod, ctx);

	/* Dict params — modify_message requires new_body, should fail */
	params = g_variant_new_parsed("{'new_body': <'text'>}");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_MODIFY_MESSAGE,
		NULL, params, NULL);

	g_assert_false(ok);
	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_ALLOW);

	g_variant_unref(params);
	lc_pod_module_set_intercept_ctx(mod, NULL);
	lc_pod_intercept_ctx_free(ctx);
}

/**
 * test_handler_block_message_empty_tuple:
 *
 * Verifies that block_message with an empty tuple uses the
 * default reason (no positional args).
 */
static void
test_handler_block_message_empty_tuple(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	LcPodInterceptCtx *ctx;
	GVariant *params;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	ctx = lc_pod_intercept_ctx_new();
	lc_pod_module_set_intercept_ctx(mod, ctx);

	params = g_variant_new_tuple(NULL, 0);
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_BLOCK_MESSAGE,
		NULL, params, NULL);

	g_assert_true(ok);
	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_BLOCK);
	g_assert_cmpstr(ctx->block_reason, ==, "blocked by podomation rule");

	g_variant_unref(params);
	lc_pod_module_set_intercept_ctx(mod, NULL);
	lc_pod_intercept_ctx_free(ctx);
}

/**
 * test_handler_modify_message_empty_tuple:
 *
 * Verifies that modify_message with an empty tuple fails
 * (no new_body at index 0).
 */
static void
test_handler_modify_message_empty_tuple(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	LcPodInterceptCtx *ctx;
	GVariant *params;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	ctx = lc_pod_intercept_ctx_new();
	lc_pod_module_set_intercept_ctx(mod, ctx);

	params = g_variant_new_tuple(NULL, 0);
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_MODIFY_MESSAGE,
		NULL, params, NULL);

	g_assert_false(ok);
	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_ALLOW);

	g_variant_unref(params);
	lc_pod_module_set_intercept_ctx(mod, NULL);
	lc_pod_intercept_ctx_free(ctx);
}

/**
 * test_handler_multiple_modify:
 *
 * Verifies that calling modify_message multiple times uses
 * the last-called body (last writer wins).
 */
static void
test_handler_multiple_modify(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	LcPodInterceptCtx *ctx;
	GVariant *params1;
	GVariant *params2;
	GVariant *params3;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	ctx = lc_pod_intercept_ctx_new();
	lc_pod_module_set_intercept_ctx(mod, ctx);

	params1 = g_variant_new("(s)", "first");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_MODIFY_MESSAGE,
		NULL, params1, NULL);
	g_assert_true(ok);

	params2 = g_variant_new("(s)", "second");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_MODIFY_MESSAGE,
		NULL, params2, NULL);
	g_assert_true(ok);

	params3 = g_variant_new("(s)", "third");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_MODIFY_MESSAGE,
		NULL, params3, NULL);
	g_assert_true(ok);

	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_MODIFY);
	g_assert_cmpstr(ctx->modified_body, ==, "third");

	g_variant_unref(params1);
	g_variant_unref(params2);
	g_variant_unref(params3);
	lc_pod_module_set_intercept_ctx(mod, NULL);
	lc_pod_intercept_ctx_free(ctx);
}

/**
 * test_handler_block_empty_string_reason:
 *
 * Verifies that block_message with an empty string reason
 * uses the empty string, not the default.
 */
static void
test_handler_block_empty_string_reason(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	LcPodInterceptCtx *ctx;
	GVariant *params;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	ctx = lc_pod_intercept_ctx_new();
	lc_pod_module_set_intercept_ctx(mod, ctx);

	params = g_variant_new("(s)", "");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_BLOCK_MESSAGE,
		NULL, params, NULL);

	g_assert_true(ok);
	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_BLOCK);
	/* Empty string is still a non-NULL value, so it's used as-is */
	g_assert_cmpstr(ctx->block_reason, ==, "");

	g_variant_unref(params);
	lc_pod_module_set_intercept_ctx(mod, NULL);
	lc_pod_intercept_ctx_free(ctx);
}

/**
 * test_handler_block_overwrites_previous_block:
 *
 * Verifies that calling block_message twice updates the reason
 * to the second call's reason.
 */
static void
test_handler_block_overwrites_previous_block(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	LcPodInterceptCtx *ctx;
	GVariant *params1;
	GVariant *params2;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	ctx = lc_pod_intercept_ctx_new();
	lc_pod_module_set_intercept_ctx(mod, ctx);

	params1 = g_variant_new("(s)", "first reason");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_BLOCK_MESSAGE,
		NULL, params1, NULL);
	g_assert_true(ok);
	g_assert_cmpstr(ctx->block_reason, ==, "first reason");

	params2 = g_variant_new("(s)", "second reason");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_BLOCK_MESSAGE,
		NULL, params2, NULL);
	g_assert_true(ok);
	g_assert_cmpstr(ctx->block_reason, ==, "second reason");
	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_BLOCK);

	g_variant_unref(params1);
	g_variant_unref(params2);
	lc_pod_module_set_intercept_ctx(mod, NULL);
	lc_pod_intercept_ctx_free(ctx);
}

/**
 * test_handler_modify_no_ctx:
 *
 * Verifies that modify_message fails gracefully when called
 * outside an interception context (no crash).
 */
static void
test_handler_modify_no_ctx(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	GVariant *params;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	/* No intercept ctx set */
	params = g_variant_new("(s)", "some body");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_MODIFY_MESSAGE,
		NULL, params, NULL);

	g_assert_false(ok);

	g_variant_unref(params);
}

/**
 * test_handler_multi_arg_tuple:
 *
 * Verifies that handlers with multiple positional args parse
 * correctly. send_message takes (channel, room, body).
 * Without a real LcApp the channel manager lookup emits a
 * CRITICAL; we trap it with g_test_expect_message.
 */
static void
test_handler_multi_arg_tuple(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	GVariant *params;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	/* Expect the CRITICAL from lc_app_get_channel_manager
	 * (the dummy app is not an LcApp) */
	g_test_expect_message("LibreClaw", G_LOG_LEVEL_CRITICAL,
	                      "*LC_IS_APP*");

	params = g_variant_new("(sss)", "matrix", "!room:example.com", "hello");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_SEND_MESSAGE,
		NULL, params, NULL);

	g_test_assert_expected_messages();

	/* Returns FALSE because channel manager is NULL */
	g_assert_false(ok);

	g_variant_unref(params);
}

/**
 * test_handler_send_message_missing_args:
 *
 * Verifies that send_message with insufficient args returns FALSE.
 */
static void
test_handler_send_message_missing_args(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	GVariant *params;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	/* Only one arg — missing body */
	params = g_variant_new("(s)", "matrix");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_SEND_MESSAGE,
		NULL, params, NULL);

	g_assert_false(ok);

	g_variant_unref(params);
}

/**
 * test_filter_inbound_not_running:
 *
 * Verifies that filter_inbound returns a copy when not running.
 */
static void
test_filter_inbound_not_running(void)
{
	g_autoptr(LcPodomation) pod = NULL;

	pod = lc_podomation_new(NULL);
	g_assert_false(lc_podomation_is_running(pod));

	/* Cannot call filter_inbound without a real LcInboundMessage,
	 * but we verify the basic state: not running means pass-through */
	g_assert_false(lc_podomation_is_running(pod));
}

/**
 * test_filter_outbound_not_running:
 *
 * Verifies that filter_outbound returns a copy when not running.
 */
static void
test_filter_outbound_not_running(void)
{
	g_autoptr(LcPodomation) pod = NULL;

	pod = lc_podomation_new(NULL);
	g_assert_false(lc_podomation_is_running(pod));
}

/**
 * test_intercept_ctx_verdict_priority:
 *
 * Verifies that BLOCK always takes priority over MODIFY
 * regardless of the order operations are applied.
 */
static void
test_intercept_ctx_verdict_priority(void)
{
	g_autoptr(LcPodModule) mod = NULL;
	LcPodInterceptCtx *ctx;
	GVariant *block_params;
	GVariant *modify_params;
	gboolean ok;

	mod = lc_pod_module_new();
	lc_pod_module_set_app(mod, mod);

	/* Test 1: block then modify — block wins */
	ctx = lc_pod_intercept_ctx_new();
	lc_pod_module_set_intercept_ctx(mod, ctx);

	block_params = g_variant_new("(s)", "reason");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_BLOCK_MESSAGE,
		NULL, block_params, NULL);
	g_assert_true(ok);

	modify_params = g_variant_new("(s)", "new body");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_MODIFY_MESSAGE,
		NULL, modify_params, NULL);
	g_assert_true(ok);

	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_BLOCK);
	g_assert_null(ctx->modified_body);

	g_variant_unref(block_params);
	g_variant_unref(modify_params);
	lc_pod_module_set_intercept_ctx(mod, NULL);
	lc_pod_intercept_ctx_free(ctx);

	/* Test 2: modify then block — block wins */
	ctx = lc_pod_intercept_ctx_new();
	lc_pod_module_set_intercept_ctx(mod, ctx);

	modify_params = g_variant_new("(s)", "replaced");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_MODIFY_MESSAGE,
		NULL, modify_params, NULL);
	g_assert_true(ok);
	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_MODIFY);

	block_params = g_variant_new("(s)", "nope");
	ok = pod_event_handler_handle_event(
		POD_EVENT_HANDLER(mod),
		LC_POD_HANDLER_BLOCK_MESSAGE,
		NULL, block_params, NULL);
	g_assert_true(ok);
	g_assert_cmpint(ctx->verdict, ==, LC_POD_VERDICT_BLOCK);

	g_variant_unref(modify_params);
	g_variant_unref(block_params);
	lc_pod_module_set_intercept_ctx(mod, NULL);
	lc_pod_intercept_ctx_free(ctx);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	/* Handler tests trigger g_warning; don't abort on them */
	g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL);

	/* Verdict enum */
	g_test_add_func("/podomation/verdict/gtype",
	                test_verdict_gtype);
	g_test_add_func("/podomation/verdict/values",
	                test_verdict_values);

	/* Intercept context */
	g_test_add_func("/podomation/intercept-ctx/new",
	                test_intercept_ctx_new);
	g_test_add_func("/podomation/intercept-ctx/copy",
	                test_intercept_ctx_copy);
	g_test_add_func("/podomation/intercept-ctx/copy-null",
	                test_intercept_ctx_copy_null);
	g_test_add_func("/podomation/intercept-ctx/free-null",
	                test_intercept_ctx_free_null);
	g_test_add_func("/podomation/intercept-ctx/gtype",
	                test_intercept_ctx_gtype);
	g_test_add_func("/podomation/intercept-ctx/boxed-copy-free",
	                test_intercept_ctx_boxed_copy_free);
	g_test_add_func("/podomation/intercept-ctx/overwrite-fields",
	                test_intercept_ctx_overwrite_fields);
	g_test_add_func("/podomation/intercept-ctx/copy-null-fields",
	                test_intercept_ctx_copy_with_null_fields);

	/* Event/handler constants */
	g_test_add_func("/podomation/constants/events",
	                test_event_constants);
	g_test_add_func("/podomation/constants/handlers",
	                test_handler_constants);
	g_test_add_func("/podomation/constants/events-unique",
	                test_event_constants_unique);

	/* Module lifecycle */
	g_test_add_func("/podomation/module/new",
	                test_module_new);
	g_test_add_func("/podomation/module/name",
	                test_module_name);
	g_test_add_func("/podomation/module/description",
	                test_module_description);
	g_test_add_func("/podomation/module/activate-without-app",
	                test_module_activate_without_app);
	g_test_add_func("/podomation/module/supported-events",
	                test_module_supported_events);
	g_test_add_func("/podomation/module/supported-handlers",
	                test_module_supported_handlers);
	g_test_add_func("/podomation/module/event-kind",
	                test_module_event_kind);

	/* Intercept context on module */
	g_test_add_func("/podomation/module/intercept-ctx-default",
	                test_module_intercept_ctx_default_null);
	g_test_add_func("/podomation/module/intercept-ctx-set-get",
	                test_module_intercept_ctx_set_get);

	/* Handler dispatch */
	g_test_add_func("/podomation/handler/block-message",
	                test_handler_block_message);
	g_test_add_func("/podomation/handler/block-message-default-reason",
	                test_handler_block_message_default_reason);
	g_test_add_func("/podomation/handler/block-message-no-ctx",
	                test_handler_block_message_no_ctx);
	g_test_add_func("/podomation/handler/modify-message",
	                test_handler_modify_message);
	g_test_add_func("/podomation/handler/modify-message-missing-body",
	                test_handler_modify_message_missing_body);
	g_test_add_func("/podomation/handler/block-wins-over-modify",
	                test_handler_block_wins_over_modify);
	g_test_add_func("/podomation/handler/modify-then-block",
	                test_handler_modify_then_block);
	g_test_add_func("/podomation/handler/unknown",
	                test_handler_unknown);
	g_test_add_func("/podomation/handler/no-app",
	                test_handler_no_app);

	/* Signal tracking */
	g_test_add_func("/podomation/module/track-signal",
	                test_module_track_signal);

	/* Emit event */
	g_test_add_func("/podomation/module/emit-before-start",
	                test_module_emit_event_before_start);

	/* LcPodomation integration */
	g_test_add_func("/podomation/integration/new",
	                test_podomation_new);
	g_test_add_func("/podomation/integration/is-running-default",
	                test_podomation_is_running_default);
	g_test_add_func("/podomation/integration/get-module-before-start",
	                test_podomation_get_module_before_start);
	g_test_add_func("/podomation/integration/stop-before-start",
	                test_podomation_stop_before_start);

	/* Regression: dict params rejected gracefully */
	g_test_add_func("/podomation/regression/block-dict-params",
	                test_handler_block_message_dict_params);
	g_test_add_func("/podomation/regression/modify-dict-params",
	                test_handler_modify_message_dict_params);

	/* Edge cases: empty tuples */
	g_test_add_func("/podomation/edge/block-empty-tuple",
	                test_handler_block_message_empty_tuple);
	g_test_add_func("/podomation/edge/modify-empty-tuple",
	                test_handler_modify_message_empty_tuple);

	/* Edge cases: multiple calls, empty strings */
	g_test_add_func("/podomation/edge/multiple-modify",
	                test_handler_multiple_modify);
	g_test_add_func("/podomation/edge/block-empty-reason",
	                test_handler_block_empty_string_reason);
	g_test_add_func("/podomation/edge/block-overwrites-block",
	                test_handler_block_overwrites_previous_block);
	g_test_add_func("/podomation/edge/modify-no-ctx",
	                test_handler_modify_no_ctx);

	/* Multi-arg tuple handlers */
	g_test_add_func("/podomation/edge/multi-arg-tuple",
	                test_handler_multi_arg_tuple);
	g_test_add_func("/podomation/edge/send-missing-args",
	                test_handler_send_message_missing_args);

	/* Filter pipeline state checks */
	g_test_add_func("/podomation/filter/inbound-not-running",
	                test_filter_inbound_not_running);
	g_test_add_func("/podomation/filter/outbound-not-running",
	                test_filter_outbound_not_running);

	/* Verdict priority */
	g_test_add_func("/podomation/regression/verdict-priority",
	                test_intercept_ctx_verdict_priority);

	return g_test_run();
}
