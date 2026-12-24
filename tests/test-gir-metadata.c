/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 * Check the binding contract against the actual shared library, including
 * bundled namespace symbols that ordinary C consumers never pull in. */
#include <glib.h>
#include <gmodule.h>

#ifdef LC_TEST_WITH_GIR
typedef struct {
	GModule *module;
	GHashTable *callables;
	guint symbols;
} MetadataCheck;

/* Attribute lookup uses the qualified XML name, independent of order. */
static const gchar *
attribute(const gchar **names, const gchar **values, const gchar *name)
{
	guint i;

	for (i = 0; names[i] != NULL; i++) {
		if (g_str_equal(names[i], name))
			return values[i];
	}
	return NULL;
}

/* Both callable symbols and registered type factories must resolve from
 * liblc: installing a typelib cannot create a symbol omitted by the linker. */
static void
start_element(GMarkupParseContext *context,
              const gchar *element,
              const gchar **names,
              const gchar **values,
              gpointer user_data,
              GError **error)
{
	MetadataCheck *check;
	const gchar *symbol;
	const gchar *visible;
	gpointer address;

	(void)context;
	(void)error;
	check = (MetadataCheck *)user_data;
	symbol = attribute(names, values, "glib:get-type");
	if (g_str_equal(element, "function") ||
	    g_str_equal(element, "method") ||
	    g_str_equal(element, "constructor")) {
		symbol = attribute(names, values, "c:identifier");
		visible = attribute(names, values, "introspectable");
		if (symbol != NULL && g_strcmp0(visible, "0") != 0)
			g_hash_table_add(check->callables, g_strdup(symbol));
	}
	if (symbol != NULL && !g_str_equal(symbol, "intern")) {
		if (!g_module_symbol(check->module, symbol, &address))
			g_error("GIR advertises missing symbol %s: %s", symbol, g_module_error());
		check->symbols++;
	}
}

#endif

/* These APIs previously disappeared from bindings due to unresolved types,
 * missing ownership, missing collection elements or unregistered records. */
static void
test_metadata(void)
{
#ifdef LC_TEST_WITH_GIR
	const gchar *namespaces[] = { "Lc", "AiGlib", "Podomation", "Mcp" };
	const gchar *required[] = {
		"lc_db_session_new", "lc_db_archived_session_new",
		"lc_db_message_new", "lc_db_audit_entry_new",
		"lc_db_skill_run_new", "lc_db_token_usage_new", "lc_db_inbox_item_new",
		"lc_database_load_sessions", "lc_database_load_archived_sessions",
		"lc_database_load_messages", "lc_database_query_audit",
		"lc_database_query_skill_runs", "lc_database_query_token_usage",
		"lc_database_sum_token_usage",
		"lc_database_get_inbox_item", "lc_outbound_message_get_mentions",
		"lc_webhook_target_get_rooms", "lc_webhook_target_get_users",
		"lc_audio_config_get_stt_options", "lc_api_key_get_scopes",
		"lc_skill_get_triggers", "lc_audio_manager_get_stt",
		"lc_app_get_config", "lc_app_get_cost_budget",
		"lc_app_get_provider_health", "lc_otel_span_begin", "lc_otel_span_ref",
		"lc_app_new_embedded", "lc_session_get_ai_client",
		"lc_session_set_routing", "lc_client_factory_new",
		"lc_bridge_proto_decode", "lc_bridge_proto_encode",
		"lc_bridge_proto_encode_error",
		"lc_bridge_client_add_mcp_endpoint", "lc_podomation_new_with_engine"
	};
	GMarkupParser parser = { start_element, NULL, NULL, NULL, NULL };
	MetadataCheck check;
	g_autoptr(GHashTable) callables = NULL;
	guint i;

	callables = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	check.module = g_module_open(BUILD_OUTDIR "/liblc-1.0.so", G_MODULE_BIND_LAZY);
	g_assert_nonnull(check.module);
	check.callables = callables;
	check.symbols = 0;
	for (i = 0; i < G_N_ELEMENTS(namespaces); i++) {
		g_autofree gchar *path = NULL;
		g_autofree gchar *contents = NULL;
		g_autoptr(GError) error = NULL;
		g_autoptr(GMarkupParseContext) context = NULL;
		gsize length;

		path = g_strdup_printf(BUILD_OUTDIR "/%s-1.0.gir", namespaces[i]);
		g_assert_true(g_file_get_contents(path, &contents, &length, &error));
		context = g_markup_parse_context_new(&parser, 0, &check, NULL);
		g_assert_true(g_markup_parse_context_parse(context, contents, length, &error));
		g_assert_true(g_markup_parse_context_end_parse(context, &error));
		g_assert_no_error(error);
	}
	for (i = 0; i < G_N_ELEMENTS(required); i++) {
		if (!g_hash_table_contains(callables, required[i]))
			g_error("Public API unavailable to bindings: %s", required[i]);
	}
	g_assert_cmpuint(check.symbols, >, G_N_ELEMENTS(required));
	g_test_message("Verified %u exported GIR symbols", check.symbols);
	g_module_close(check.module);
#else
	g_test_skip("GIR disabled for this build");
#endif
}

/* Normal make test covers metadata when GIR is enabled. */
int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/gir/public-symbols", test_metadata);
	return g_test_run();
}
