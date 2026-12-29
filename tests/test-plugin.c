/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-plugin.c - Unit tests for the plugin system types
 */

#include "libreclaw.h"
#include <string.h>

/* ------------------------------------------------------------------ */
/* Mock plugin: derives from LcPlugin and implements LcCommandHandler */
/* ------------------------------------------------------------------ */

#define TEST_TYPE_MOCK_PLUGIN (test_mock_plugin_get_type())
G_DECLARE_FINAL_TYPE(TestMockPlugin, test_mock_plugin, TEST, MOCK_PLUGIN, LcPlugin)

struct _TestMockPlugin {
    LcPlugin parent_instance;
    gboolean activated;
    gboolean deactivated;
};

static void mock_command_iface_init(LcCommandHandlerInterface *iface);

G_DEFINE_TYPE_WITH_CODE(
    TestMockPlugin, test_mock_plugin, LC_TYPE_PLUGIN,
    G_IMPLEMENT_INTERFACE(LC_TYPE_COMMAND_HANDLER,
                          mock_command_iface_init)
)

static const gchar *
mock_get_name(LcPlugin *self)
{
    (void)self;
    return "Mock Plugin";
}

static const gchar *
mock_get_version(LcPlugin *self)
{
    (void)self;
    return "1.0.0";
}

static const gchar *
mock_get_description(LcPlugin *self)
{
    (void)self;
    return "A test mock plugin";
}

static gboolean
mock_activate(LcPlugin *self)
{
    TEST_MOCK_PLUGIN(self)->activated = TRUE;
    return TRUE;
}

static void
mock_deactivate(LcPlugin *self)
{
    TEST_MOCK_PLUGIN(self)->deactivated = TRUE;
}

static void
test_mock_plugin_class_init(TestMockPluginClass *klass)
{
    LcPluginClass *plugin_class = LC_PLUGIN_CLASS(klass);

    plugin_class->get_name        = mock_get_name;
    plugin_class->get_version     = mock_get_version;
    plugin_class->get_description = mock_get_description;
    plugin_class->activate        = mock_activate;
    plugin_class->deactivate      = mock_deactivate;
}

static void
test_mock_plugin_init(TestMockPlugin *self)
{
    self->activated   = FALSE;
    self->deactivated = FALSE;
}

/* LcCommandHandler interface */
static const gchar *
mock_get_command_prefix(LcCommandHandler *handler)
{
    (void)handler;
    return "!test";
}

static LcOutboundMessage *
mock_handle_command(
    LcCommandHandler       *handler,
    const LcInboundMessage *msg
){
    (void)handler;
    (void)msg;
    return lc_outbound_message_new("test", NULL, NULL,
                                   "test response", NULL, NULL);
}

static void
mock_command_iface_init(LcCommandHandlerInterface *iface)
{
    iface->get_command_prefix = mock_get_command_prefix;
    iface->handle_command     = mock_handle_command;
}

/* ------------------------------------------------------------------ */
/* Mock filter plugin                                                  */
/* ------------------------------------------------------------------ */

#define TEST_TYPE_MOCK_FILTER (test_mock_filter_get_type())
G_DECLARE_FINAL_TYPE(TestMockFilter, test_mock_filter, TEST, MOCK_FILTER, LcPlugin)

struct _TestMockFilter {
    LcPlugin parent_instance;
};

static void mock_filter_iface_init(LcMessageFilterInterface *iface);

G_DEFINE_TYPE_WITH_CODE(
    TestMockFilter, test_mock_filter, LC_TYPE_PLUGIN,
    G_IMPLEMENT_INTERFACE(LC_TYPE_MESSAGE_FILTER,
                          mock_filter_iface_init)
)

static const gchar *
filter_get_name(LcPlugin *self)
{
    (void)self;
    return "Mock Filter";
}

static void
test_mock_filter_class_init(TestMockFilterClass *klass)
{
    LC_PLUGIN_CLASS(klass)->get_name = filter_get_name;
}

static void
test_mock_filter_init(TestMockFilter *self)
{
    (void)self;
}

static gint
mock_get_priority(LcMessageFilter *self)
{
    (void)self;
    return 50;
}

static LcInboundMessage *
mock_filter_inbound(
    LcMessageFilter        *self,
    const LcInboundMessage *msg
){
    (void)self;
    /* pass through unchanged */
    return lc_inbound_message_copy(msg);
}

static void
mock_filter_iface_init(LcMessageFilterInterface *iface)
{
    iface->get_priority    = mock_get_priority;
    iface->filter_inbound  = mock_filter_inbound;
}

/* ------------------------------------------------------------------ */
/* Tests                                                               */
/* ------------------------------------------------------------------ */

/**
 * test_plugin_type_hierarchy:
 *
 * Verifies the mock plugin is a proper LcPlugin subtype and that
 * interface detection via g_type_is_a() works correctly.
 */
static void
test_plugin_type_hierarchy(void)
{
    g_autoptr(TestMockPlugin) plugin = NULL;

    plugin = (TestMockPlugin *)g_object_new(TEST_TYPE_MOCK_PLUGIN, NULL);

    g_assert_true(LC_IS_PLUGIN(plugin));
    g_assert_true(LC_IS_COMMAND_HANDLER(plugin));
    g_assert_false(LC_IS_MESSAGE_FILTER(plugin));
    g_assert_false(LC_IS_CHANNEL(plugin));

    /* type-level checks */
    g_assert_true(g_type_is_a(TEST_TYPE_MOCK_PLUGIN, LC_TYPE_PLUGIN));
    g_assert_true(g_type_is_a(TEST_TYPE_MOCK_PLUGIN, LC_TYPE_COMMAND_HANDLER));
    g_assert_false(g_type_is_a(TEST_TYPE_MOCK_PLUGIN, LC_TYPE_MESSAGE_FILTER));
}

/**
 * test_plugin_vfuncs:
 *
 * Verifies that the LcPlugin convenience wrappers delegate to the
 * mock subclass vfuncs correctly.
 */
static void
test_plugin_vfuncs(void)
{
    g_autoptr(TestMockPlugin) plugin = NULL;

    plugin = (TestMockPlugin *)g_object_new(TEST_TYPE_MOCK_PLUGIN, NULL);

    g_assert_cmpstr(lc_plugin_get_name(LC_PLUGIN(plugin)), ==, "Mock Plugin");
    g_assert_cmpstr(lc_plugin_get_version(LC_PLUGIN(plugin)), ==, "1.0.0");
    g_assert_cmpstr(lc_plugin_get_description(LC_PLUGIN(plugin)), ==,
                    "A test mock plugin");
}

/**
 * test_plugin_configure:
 *
 * Verifies that lc_plugin_configure stores the plugin ID and that
 * lc_plugin_get_id returns it.
 */
static void
test_plugin_configure(void)
{
    g_autoptr(TestMockPlugin) plugin = NULL;

    plugin = (TestMockPlugin *)g_object_new(TEST_TYPE_MOCK_PLUGIN, NULL);

    g_assert_null(lc_plugin_get_id(LC_PLUGIN(plugin)));

    lc_plugin_configure(LC_PLUGIN(plugin), NULL, "test-plugin");

    g_assert_cmpstr(lc_plugin_get_id(LC_PLUGIN(plugin)), ==, "test-plugin");
}

/**
 * test_plugin_lifecycle:
 *
 * Verifies that activate/deactivate vfuncs are called and tracked.
 */
static void
test_plugin_lifecycle(void)
{
    g_autoptr(TestMockPlugin) plugin = NULL;

    plugin = (TestMockPlugin *)g_object_new(TEST_TYPE_MOCK_PLUGIN, NULL);

    g_assert_false(plugin->activated);
    g_assert_false(plugin->deactivated);

    g_assert_true(lc_plugin_activate(LC_PLUGIN(plugin)));
    g_assert_true(plugin->activated);

    lc_plugin_deactivate(LC_PLUGIN(plugin));
    g_assert_true(plugin->deactivated);
}

/**
 * test_command_handler_interface:
 *
 * Verifies that the LcCommandHandler interface wrappers work through
 * the mock plugin.
 */
static void
test_command_handler_interface(void)
{
    g_autoptr(TestMockPlugin)   plugin   = NULL;
    g_autoptr(LcOutboundMessage) response = NULL;
    LcInboundMessage            *msg;

    plugin = (TestMockPlugin *)g_object_new(TEST_TYPE_MOCK_PLUGIN, NULL);

    g_assert_cmpstr(
        lc_command_handler_get_command_prefix(LC_COMMAND_HANDLER(plugin)),
        ==, "!test"
    );

    msg = lc_inbound_message_new("test", "user1", "User", NULL, NULL,
                                  "!test hello", 0);

    response = lc_command_handler_handle_command(
        LC_COMMAND_HANDLER(plugin), msg);

    g_assert_nonnull(response);
    g_assert_cmpstr(lc_outbound_message_get_body(response), ==,
                    "test response");

    lc_inbound_message_free(msg);
}

/**
 * test_message_filter_interface:
 *
 * Verifies that the LcMessageFilter interface wrappers work through
 * the mock filter plugin.
 */
static void
test_message_filter_interface(void)
{
    g_autoptr(TestMockFilter) filter = NULL;
    LcInboundMessage         *msg;
    LcInboundMessage         *filtered;

    filter = (TestMockFilter *)g_object_new(TEST_TYPE_MOCK_FILTER, NULL);

    g_assert_true(LC_IS_MESSAGE_FILTER(filter));
    g_assert_cmpint(
        lc_message_filter_get_priority(LC_MESSAGE_FILTER(filter)), ==, 50);

    msg = lc_inbound_message_new("test", "user1", "User", NULL, NULL,
                                  "hello world", 0);

    filtered = lc_message_filter_filter_inbound(
        LC_MESSAGE_FILTER(filter), msg);

    g_assert_nonnull(filtered);
    g_assert_cmpstr(lc_inbound_message_get_body(filtered), ==,
                    "hello world");

    lc_inbound_message_free(msg);
    lc_inbound_message_free(filtered);
}

/**
 * test_plugin_manager_empty:
 *
 * Verifies that a plugin manager with no search dirs returns empty
 * arrays and handles scanning gracefully.
 */
static void
test_plugin_manager_empty(void)
{
    g_autoptr(LcPluginManager) mgr = NULL;

    mgr = lc_plugin_manager_new();
    g_assert_nonnull(mgr);

    /* scan with no dirs should succeed */
    g_assert_true(lc_plugin_manager_scan(mgr, NULL, NULL));

    /* all arrays should be empty */
    g_assert_cmpuint(lc_plugin_manager_get_plugins(mgr)->len, ==, 0);
    g_assert_cmpuint(lc_plugin_manager_get_filter_plugins(mgr)->len, ==, 0);
    g_assert_cmpuint(lc_plugin_manager_get_command_plugins(mgr)->len, ==, 0);
    g_assert_cmpuint(lc_plugin_manager_get_channel_plugins(mgr)->len, ==, 0);
}

/**
 * test_plugin_manager_search_dirs:
 *
 * Verifies that adding search directories works and scanning
 * non-existent directories is silently handled.
 */
static void
test_plugin_manager_search_dirs(void)
{
    g_autoptr(LcPluginManager) mgr = NULL;

    mgr = lc_plugin_manager_new();

    lc_plugin_manager_add_search_dir(mgr, "/nonexistent/path");
    lc_plugin_manager_add_search_dir(mgr, "/another/nonexistent");

    /* scanning non-existent dirs should not fail */
    g_assert_true(lc_plugin_manager_scan(mgr, NULL, NULL));
    g_assert_cmpuint(lc_plugin_manager_get_plugins(mgr)->len, ==, 0);
}

/**
 * test_plugin_error_codes:
 *
 * Verifies that plugin error codes are registered in the LcError enum.
 */
static void
test_plugin_error_codes(void)
{
    g_assert_cmpint(LC_ERROR_PLUGIN_LOAD, >, 0);
    g_assert_cmpint(LC_ERROR_PLUGIN_REGISTER, >, LC_ERROR_PLUGIN_LOAD);
    g_assert_cmpint(LC_ERROR_PLUGIN_ACTIVATE, >, LC_ERROR_PLUGIN_REGISTER);
}

/**
 * test_plugin_manager_env_path_relative_rejected:
 *
 * Regression test for the LC_PLUGIN_PATH absolute-path validation fix.
 *
 * Before the fix, any path from LC_PLUGIN_PATH was added to the scan
 * order verbatim.  A relative path like "../evil_plugins" would be
 * resolved against the process CWD, letting an attacker load a malicious
 * .so by controlling either the env var or the working directory.
 *
 * After the fix, non-absolute paths are silently skipped with a warning.
 * Scan must still succeed (relative paths are not a fatal error) and must
 * load zero plugins.
 */
static void
test_plugin_manager_env_path_relative_rejected(void)
{
    g_autoptr(LcPluginManager) mgr = NULL;

    /* Set LC_PLUGIN_PATH to relative paths only */
    g_setenv("LC_PLUGIN_PATH", "../relative_plugins:relative_too", TRUE);

    /*
     * The security fix emits a g_warning() for each rejected relative path.
     * Declare them here so the GLib test harness does not treat them as
     * fatal assertions.  The wildcard "*" matches both the domain name and
     * the detailed message text produced by the plugin manager.
     */
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*'../relative_plugins'*not an absolute path*");
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*'relative_too'*not an absolute path*");

    mgr = lc_plugin_manager_new();

    /* Scan must succeed (relative dirs are silently skipped, not fatal) */
    g_assert_true(lc_plugin_manager_scan(mgr, NULL, NULL));

    /* No plugins should be loaded from rejected relative paths */
    g_assert_cmpuint(lc_plugin_manager_get_plugins(mgr)->len, ==, 0);

    g_unsetenv("LC_PLUGIN_PATH");

    /* Confirm the two warnings were actually emitted */
    g_test_assert_expected_messages();
}

/**
 * test_plugin_manager_env_path_absolute_accepted:
 *
 * Verifies that absolute paths in LC_PLUGIN_PATH are accepted and
 * passed to the scanner (nonexistent absolute dirs are already silently
 * skipped, so this should produce zero plugins without error).
 */
static void
test_plugin_manager_env_path_absolute_accepted(void)
{
    g_autoptr(LcPluginManager) mgr = NULL;

    /* Use a guaranteed-nonexistent absolute path */
    g_setenv("LC_PLUGIN_PATH", "/nonexistent/absolute/plugin/dir", TRUE);

    mgr = lc_plugin_manager_new();
    g_assert_true(lc_plugin_manager_scan(mgr, NULL, NULL));

    /* Zero plugins (dir does not exist), but the scan must not fail */
    g_assert_cmpuint(lc_plugin_manager_get_plugins(mgr)->len, ==, 0);

    g_unsetenv("LC_PLUGIN_PATH");
}

static guint activation_warnings;

/* Counts the refused-activation warning; any other fails the test. */
static void
tolerate_activation_warning(
    const gchar    *log_domain,
    GLogLevelFlags  log_level,
    const gchar    *message,
    gpointer        user_data
){
    (void)user_data;

    if (strstr(message, "activation failed") != NULL) {
        activation_warnings++;
        return;
    }
    g_log_default_handler(log_domain, log_level, message, NULL);
    g_test_fail();
}

/**
 * test_plugin_manager_failed_activation_not_filed:
 *
 * VENTURE #853: a plugin whose activate() returns FALSE was filed into
 * the filter, command and audit-hook arrays before activation and
 * freed after it, so every array kept a dangling pointer the app
 * walked on the first inbound message.  The fixture plugin implements
 * all three interfaces and always refuses to activate; none of the
 * arrays may hold it afterwards.
 */
static void
test_plugin_manager_failed_activation_not_filed(void)
{
    g_autoptr(LcPluginManager) mgr = NULL;
    g_autofree gchar *so_path = NULL;
    GLogLevelFlags old_fatal;
    guint handler;

    so_path = g_build_filename(TEST_PLUGIN_DIR,
                               "liblc-plugin-fail-activate.so", NULL);
    g_assert_true(g_file_test(so_path, G_FILE_TEST_IS_REGULAR));

    /* only our directory: no system plugins can join the counts */
    g_setenv("LC_PLUGIN_PATH", TEST_PLUGIN_DIR, TRUE);
    mgr = lc_plugin_manager_new();

    /*
     * The refused activation is reported as a warning.  A handler of
     * our own with warnings made non-fatal around the scan, rather than
     * g_test_expect_message(), which makes every other message fatal.
     */
    activation_warnings = 0;
    old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK |
                                       G_LOG_LEVEL_CRITICAL);
    handler = g_log_set_handler("LibreClaw", G_LOG_LEVEL_WARNING,
                                tolerate_activation_warning, NULL);
    lc_plugin_manager_scan(mgr, NULL, NULL);
    g_log_remove_handler("LibreClaw", handler);
    g_log_set_always_fatal(old_fatal);
    g_assert_cmpuint(activation_warnings, ==, 1);

    g_assert_cmpuint(lc_plugin_manager_get_plugins(mgr)->len, ==, 0);
    g_assert_cmpuint(lc_plugin_manager_get_filter_plugins(mgr)->len, ==, 0);
    g_assert_cmpuint(lc_plugin_manager_get_command_plugins(mgr)->len, ==, 0);
    g_assert_cmpuint(lc_plugin_manager_get_audit_hook_plugins(mgr)->len,
                     ==, 0);

    g_unsetenv("LC_PLUGIN_PATH");
}

/**
 * test_plugin_manager_loads_example:
 *
 * VENTURE #1100: `make plugins` did not compile and no test built a
 * plugin with it.  The example it builds loads, activates and answers
 * its command.
 */
static void
test_plugin_manager_loads_example(void)
{
    g_autoptr(LcPluginManager) mgr = NULL;
    g_autoptr(LcOutboundMessage) reply = NULL;
    g_autoptr(GError) error = NULL;
    LcInboundMessage *msg;
    GPtrArray *commands;
    LcPlugin *plugin;

    g_setenv("LC_PLUGIN_PATH", TEST_SHIPPED_DIR, TRUE);
    mgr = lc_plugin_manager_new();
    g_assert_true(lc_plugin_manager_scan(mgr, NULL, &error));
    g_assert_no_error(error);
    g_unsetenv("LC_PLUGIN_PATH");

    commands = lc_plugin_manager_get_command_plugins(mgr);
    g_assert_cmpuint(commands->len, ==, 1);
    plugin = LC_PLUGIN(g_ptr_array_index(commands, 0));
    g_assert_cmpstr(lc_plugin_get_name(plugin), ==, "Example Ping");

    msg = lc_inbound_message_new("test", "user1", "User", NULL, NULL,
                                 "!ping", 0);
    reply = lc_command_handler_handle_command(LC_COMMAND_HANDLER(plugin),
                                              msg);
    g_assert_nonnull(reply);
    g_assert_cmpstr(lc_outbound_message_get_body(reply), ==,
                    "pong! (from User)");
    lc_inbound_message_free(msg);
}

/* ================================================================= */
/* main                                                               */
/* ================================================================= */

int
main(int argc, char *argv[])
{
    /* isolated XDG dirs: the scan also reads ~/.config/libreclaw/plugins */
    g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);

    g_test_add_func("/plugin/type-hierarchy", test_plugin_type_hierarchy);
    g_test_add_func("/plugin/vfuncs", test_plugin_vfuncs);
    g_test_add_func("/plugin/configure", test_plugin_configure);
    g_test_add_func("/plugin/lifecycle", test_plugin_lifecycle);
    g_test_add_func("/plugin/command-handler", test_command_handler_interface);
    g_test_add_func("/plugin/message-filter", test_message_filter_interface);
    g_test_add_func("/plugin/manager-empty", test_plugin_manager_empty);
    g_test_add_func("/plugin/manager-search-dirs", test_plugin_manager_search_dirs);
    g_test_add_func("/plugin/error-codes", test_plugin_error_codes);
    g_test_add_func("/plugin/manager-env-path-relative-rejected",
                    test_plugin_manager_env_path_relative_rejected);
    g_test_add_func("/plugin/manager-failed-activation-not-filed",
                    test_plugin_manager_failed_activation_not_filed);
    g_test_add_func("/plugin/manager-env-path-absolute-accepted",
                    test_plugin_manager_env_path_absolute_accepted);
    g_test_add_func("/plugin/manager-loads-example",
                    test_plugin_manager_loads_example);

    return g_test_run();
}
