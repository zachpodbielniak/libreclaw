/*
 * test-matrix-backend.c - Which Matrix channel LcApp gets (VENTURE #472)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Built in every configuration.  liblc on its own (what an embedding
 * host links) gives the libsoup channel and refuses one that asks for
 * encryption, with a message naming the process runtime; an installed
 * factory is what the libreclaw executable adds.
 *
 *   /matrix-backend/default-is-libsoup
 *   /matrix-backend/encryption-refused-without-factory
 *   /matrix-backend/named-backend-refused-without-factory
 *   /matrix-backend/unknown-backend-refused
 *   /matrix-backend/factory-used-when-installed
 *   /matrix-backend/apply-config-reloads
 *   /matrix-backend/embedded-app-refuses-encryption
 */

#include "libreclaw.h"

#include <glib/gstdio.h>
#include <string.h>

static gchar *test_dir = NULL;

/* Writes @yaml under the test directory and loads it. */
static LcConfig *
config_from(
    const gchar  *name,
    const gchar  *yaml,
    gchar       **out_path
){
    g_autoptr(GError) error = NULL;
    g_autofree gchar *path = NULL;
    LcConfig *config;

    path = g_build_filename(test_dir, name, NULL);
    g_assert_true(g_file_set_contents(path, yaml, -1, &error));
    g_assert_no_error(error);

    config = lc_config_new();
    g_assert_true(lc_config_load_from_path(config, path, &error));
    g_assert_no_error(error);

    if (out_path != NULL)
        *out_path = g_steal_pointer(&path);
    return config;
}

#define MATRIX_YAML(extra) \
    "agent:\n" \
    "  name: backend-test\n" \
    "ai:\n" \
    "  model: sonnet\n" \
    "channels:\n" \
    "  matrix:\n" \
    "    enabled: true\n" \
    "    homeserver: https://matrix.example.org\n" \
    "    user_id: \"@bot:example.org\"\n" \
    "    access_token: secret\n" \
    extra

/* No encryption, no backend: the libsoup channel, as before #472. */
static void
test_default_is_libsoup(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(LcChannel) channel = NULL;

    config = config_from("default.yaml", MATRIX_YAML(""), NULL);
    channel = lc_matrix_backend_create(config, "/x/config.yaml", &error);
    g_assert_no_error(error);
    g_assert_true(LC_IS_MATRIX_CHANNEL(channel));
    g_assert_true(LC_IS_MATRIX_BACKEND(channel));
    g_assert_cmpstr(lc_channel_get_id(channel), ==, "matrix");
    g_assert_cmpstr(lc_matrix_backend_get_user_id(LC_MATRIX_BACKEND(channel)),
                    ==, "@bot:example.org");
    g_assert_false(lc_matrix_backend_wants_matrix_glib(config));
}

/*
 * An embedding host never carries the encrypted channel.  It must say
 * so -- with the fix -- and must not hand back the libsoup channel, which
 * cannot read an encrypted room.
 */
static void
test_encryption_refused_without_factory(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError) error = NULL;
    LcChannel *channel;

    g_assert_false(lc_matrix_backend_has_factory());
    config = config_from("enc.yaml", MATRIX_YAML("    encryption: true\n"),
                         NULL);
    g_assert_true(lc_matrix_backend_wants_matrix_glib(config));

    channel = lc_matrix_backend_create(config, NULL, &error);
    g_assert_null(channel);
    g_assert_error(error, LC_ERROR, LC_ERROR_UNSUPPORTED);
    g_assert_nonnull(strstr(error->message, "MATRIX_GLIB=1"));
    g_assert_nonnull(strstr(error->message, "runtime: process"));
}

static void
test_named_backend_refused_without_factory(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError) error = NULL;
    LcChannel *channel;

    config = config_from("named.yaml",
                         MATRIX_YAML("    backend: matrix-glib\n"), NULL);
    channel = lc_matrix_backend_create(config, NULL, &error);
    g_assert_null(channel);
    g_assert_error(error, LC_ERROR, LC_ERROR_UNSUPPORTED);
}

/* A typo is not a request for the default. */
static void
test_unknown_backend_refused(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError) error = NULL;
    LcChannel *channel;

    config = config_from("typo.yaml", MATRIX_YAML("    backend: matrx\n"),
                         NULL);
    channel = lc_matrix_backend_create(config, NULL, &error);
    g_assert_null(channel);
    g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID);

    /* The libsoup channel by name is the default one. */
    g_clear_error(&error);
    g_clear_object(&config);
    config = config_from("soup.yaml", MATRIX_YAML("    backend: libsoup\n"),
                         NULL);
    channel = lc_matrix_backend_create(config, NULL, &error);
    g_assert_no_error(error);
    g_assert_true(LC_IS_MATRIX_CHANNEL(channel));
    g_object_unref(channel);
}

typedef struct {
    guint  calls;
    gchar *config_path;
} FakeFactory;

static LcChannel *
fake_factory(
    LcConfig     *config,
    const gchar  *config_path,
    gpointer      user_data,
    GError      **error
){
    FakeFactory *fake = user_data;

    fake->calls++;
    g_free(fake->config_path);
    fake->config_path = g_strdup(config_path);
    return lc_matrix_channel_new_from_config(config, config_path, error);
}

static void
fake_factory_free(gpointer data)
{
    FakeFactory *fake = data;

    /* Freed by lc_matrix_backend_set_factory(NULL): count it. */
    fake->calls += 100;
}

/* What the executable does in main(): its factory gets the request. */
static void
test_factory_used_when_installed(void)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(LcChannel) channel = NULL;
    FakeFactory fake = { 0, NULL };

    config = config_from("factory.yaml",
                         MATRIX_YAML("    encryption: true\n"), NULL);

    lc_matrix_backend_set_factory(fake_factory, &fake, fake_factory_free);
    g_assert_true(lc_matrix_backend_has_factory());
    channel = lc_matrix_backend_create(config, "/etc/agent.yaml", &error);
    g_assert_no_error(error);
    g_assert_nonnull(channel);
    g_assert_cmpuint(fake.calls, ==, 1);
    g_assert_cmpstr(fake.config_path, ==, "/etc/agent.yaml");

    /* Removing it frees its data and the refusal is back. */
    lc_matrix_backend_set_factory(NULL, NULL, NULL);
    g_assert_cmpuint(fake.calls, ==, 101);
    g_assert_false(lc_matrix_backend_has_factory());
    g_free(fake.config_path);
}

static void
count_message(
    LcChannel        *channel,
    LcInboundMessage *msg,
    gpointer          user_data
){
    (void)channel;
    (void)msg;
    (*(guint *)user_data)++;
}

/* One message event from @sender saying @body. */
static JsonArray *
one_event(
    const gchar *event_id,
    const gchar *body
){
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *json = NULL;

    json = g_strdup_printf(
        "[{\"type\":\"m.room.message\",\"event_id\":\"%s\","
        "\"sender\":\"@alice:example.org\",\"origin_server_ts\":1000,"
        "\"content\":{\"msgtype\":\"m.text\",\"body\":\"%s\"}}]",
        event_id, body);
    g_assert_true(json_parser_load_from_data(parser, json, -1, NULL));
    return json_array_ref(json_node_get_array(json_parser_get_root(parser)));
}

/* A reload reaches the live channel through the interface. */
static void
test_apply_config_reloads(void)
{
    g_autoptr(LcConfig) strict = NULL;
    g_autoptr(LcConfig) relaxed = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(LcChannel) channel = NULL;
    g_autoptr(JsonArray) first = NULL;
    g_autoptr(JsonArray) second = NULL;
    guint delivered = 0;

    strict = config_from("strict.yaml", MATRIX_YAML(""), NULL);
    relaxed = config_from("relaxed.yaml",
                          MATRIX_YAML("    require_mention: false\n"), NULL);

    channel = lc_matrix_backend_create(strict, NULL, &error);
    g_assert_no_error(error);
    g_signal_connect(channel, "message-received",
                     G_CALLBACK(count_message), &delivered);

    first = one_event("$one", "hello room");
    lc_matrix_channel_process_timeline(LC_MATRIX_CHANNEL(channel),
                                       "!room:example.org", first);
    g_assert_cmpuint(delivered, ==, 0);

    lc_matrix_backend_apply_config(LC_MATRIX_BACKEND(channel), relaxed);
    second = one_event("$two", "hello again");
    lc_matrix_channel_process_timeline(LC_MATRIX_CHANNEL(channel),
                                       "!room:example.org", second);
    g_assert_cmpuint(delivered, ==, 1);
}

static guint refused_seen = 0;
static guint other_warnings = 0;

/*
 * on_warning:
 *
 * Counts the refusal LcApp must log, and any other warning, which the
 * test then fails on.  Installed with warnings made non-fatal for the
 * length of the start: GLib reports a fatal warning as a failed test
 * before any handler can say it was expected.
 */
static void
on_warning(
    const gchar    *log_domain,
    GLogLevelFlags  log_level,
    const gchar    *message,
    gpointer        user_data
){
    (void)log_domain;
    (void)log_level;
    (void)user_data;

    if (g_str_has_prefix(message, "Matrix channel refused:") &&
        strstr(message, "runtime: process") != NULL)
        refused_seen++;
    else {
        g_printerr("unexpected warning: %s\n", message);
        other_warnings++;
    }
}

/*
 * The embedded runtime (clawtilla, cmacs) with an encrypted Matrix
 * configuration: the app still starts, without a Matrix channel, and
 * says why.  liblc alone has no factory, which is the embedded case.
 */
static void
test_embedded_app_refuses_encryption(void)
{
    g_autoptr(LcApp) app = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *yaml = NULL;
    GLogLevelFlags fatal;
    gboolean started;
    guint handler;

    yaml = g_strdup_printf(
        "agent:\n"
        "  name: embedded-test\n"
        "  workspace: %s\n"
        "ai:\n"
        "  model: sonnet\n"
        "channels:\n"
        "  matrix:\n"
        "    enabled: true\n"
        "    homeserver: https://matrix.example.org\n"
        "    user_id: \"@bot:example.org\"\n"
        "    access_token: secret\n"
        "    encryption: true\n",
        test_dir);
    path = g_build_filename(test_dir, "embedded.yaml", NULL);
    g_assert_true(g_file_set_contents(path, yaml, -1, NULL));

    app = lc_app_new_embedded(path, NULL, NULL);
    refused_seen = 0;
    other_warnings = 0;
    fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
    handler = g_log_set_handler("LibreClaw", G_LOG_LEVEL_WARNING,
                                on_warning, NULL);
    started = lc_app_start_embedded(app, &error);
    g_log_remove_handler("LibreClaw", handler);
    g_log_set_always_fatal(fatal);

    g_assert_true(started);
    g_assert_no_error(error);
    g_assert_cmpuint(refused_seen, ==, 1);
    g_assert_cmpuint(other_warnings, ==, 0);

    g_assert_null(lc_channel_manager_get_channel(
        lc_app_get_channel_manager(app), "matrix"));
    lc_app_stop_embedded(app);
}

int
main(int argc, char *argv[])
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-matrix-backend-XXXXXX", NULL);
    int rc;

    /* The app writes state; keep it out of $HOME.  Before g_test_init(). */
    g_setenv("HOME", dir, TRUE);
    g_setenv("XDG_CONFIG_HOME", dir, TRUE);
    g_setenv("XDG_DATA_HOME", dir, TRUE);
    g_setenv("XDG_STATE_HOME", dir, TRUE);
    g_setenv("XDG_CACHE_HOME", dir, TRUE);
    test_dir = dir;

    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/matrix-backend/default-is-libsoup",
                    test_default_is_libsoup);
    g_test_add_func("/matrix-backend/encryption-refused-without-factory",
                    test_encryption_refused_without_factory);
    g_test_add_func("/matrix-backend/named-backend-refused-without-factory",
                    test_named_backend_refused_without_factory);
    g_test_add_func("/matrix-backend/unknown-backend-refused",
                    test_unknown_backend_refused);
    g_test_add_func("/matrix-backend/factory-used-when-installed",
                    test_factory_used_when_installed);
    g_test_add_func("/matrix-backend/apply-config-reloads",
                    test_apply_config_reloads);
    g_test_add_func("/matrix-backend/embedded-app-refuses-encryption",
                    test_embedded_app_refuses_encryption);

    rc = g_test_run();
    return rc;
}
