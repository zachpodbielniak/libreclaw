/*
 * lc-matrix-verify.c - `libreclaw matrix-verify`: verify an agent's
 *                      Matrix device from a terminal
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * VENTURE #595.  The standalone way to do what clawtilla's decision
 * cards do over the link: connect the agent's matrix-glib channel on its
 * own crypto state, then
 *
 *   - wait for a person to ask (Element: "Verify session"), show who and
 *     ask y/n, show the seven emoji with their names (and the numbers),
 *     and ask whether they match;
 *   - or, with --user (and --device), ask them;
 *   - or, with --bootstrap, make the account's cross-signing keys (the
 *     password is read with echo off, used once, never stored) and print
 *     the recovery key once; it is also written 0600 under the agent's
 *     state directory.
 *
 * Everything runs on one main loop.  The terminal is read with
 * g_data_input_stream_read_line_async(), never a blocking read; the
 * channel does its own I/O off this thread (lc-matrix-glib-channel.c).
 * The agent itself must be stopped: two processes on one crypto state
 * would each move its keys under the other.
 */

#include "libreclaw.h"
#include "lc-matrix-verify.h"

#ifdef LC_HAVE_MATRIX_GLIB

#include "matrix/lc-matrix-glib-channel.h"

#include <gio/gunixinputstream.h>
#include <glib-unix.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

/* How long the loop keeps running after the outcome, so a cancel or the
 * last message of the flow leaves before the channel is dropped. */
#define VERIFY_GRACE_MS (500)

static gchar    *opt_config    = NULL;
static gchar    *opt_user      = NULL;
static gchar    *opt_device    = NULL;
static gboolean  opt_bootstrap = FALSE;
static gboolean  opt_reset     = FALSE;
static gboolean  opt_license   = FALSE;

static GOptionEntry verify_entries[] = {
    { "config", 'c', 0, G_OPTION_ARG_FILENAME, &opt_config,
      "The agent's configuration YAML file", "FILE" },
    { "user", 'u', 0, G_OPTION_ARG_STRING, &opt_user,
      "Ask this user to verify (otherwise wait to be asked)", "@USER:SERVER" },
    { "device", 'd', 0, G_OPTION_ARG_STRING, &opt_device,
      "With --user: ask this device of theirs", "DEVICE" },
    { "bootstrap", 0, 0, G_OPTION_ARG_NONE, &opt_bootstrap,
      "Create the account's cross-signing keys and a recovery key", NULL },
    { "reset", 0, 0, G_OPTION_ARG_NONE, &opt_reset,
      "With --bootstrap: replace cross-signing keys the account already has",
      NULL },
    { "license", 0, 0, G_OPTION_ARG_NONE, &opt_license,
      "Print the license and exit", NULL },
    { NULL }
};

typedef enum {
    PROMPT_NONE,
    PROMPT_PASSWORD,
    PROMPT_ACCEPT,
    PROMPT_MATCH
} Prompt;

typedef struct {
    GMainLoop        *loop;
    LcChannel        *channel;
    GDataInputStream *input;
    GCancellable     *input_cancel;
    Prompt            prompt;
    gchar            *flow_id;     /* the flow this run follows */
    gboolean          finishing;
    gint              status;
    gboolean          echo_off;
    struct termios    saved_termios;
} Verify;

/* ---- the terminal ---- */

static void
echo_restore(Verify *v)
{
    if (v->echo_off) {
        tcsetattr(STDIN_FILENO, TCSANOW, &v->saved_termios);
        v->echo_off = FALSE;
    }
}

/* Echo off for the password, when stdin is a terminal. */
static void
echo_disable(Verify *v)
{
    struct termios quiet;

    if (!isatty(STDIN_FILENO) ||
        tcgetattr(STDIN_FILENO, &v->saved_termios) != 0)
        return;
    quiet = v->saved_termios;
    quiet.c_lflag &= ~(tcflag_t)ECHO;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &quiet) == 0)
        v->echo_off = TRUE;
}

/* The grace is over: out of the loop, to shut down. */
static gboolean
on_grace_over(gpointer user_data)
{
    Verify *v = user_data;

    g_main_loop_quit(v->loop);
    return G_SOURCE_REMOVE;
}

/* The outcome is known: stop asking, and quit after a short grace. */
static void
finish(
    Verify *v,
    gint    status
){
    if (v->finishing)
        return;
    v->finishing = TRUE;
    v->status = status;
    v->prompt = PROMPT_NONE;
    echo_restore(v);
    g_cancellable_cancel(v->input_cancel);
    g_timeout_add(VERIFY_GRACE_MS, on_grace_over, v);
}

static void on_line(GObject *source, GAsyncResult *result, gpointer data);

/* Prints @question and reads one answer, without blocking the loop. */
static void
ask(
    Verify      *v,
    Prompt       prompt,
    const gchar *question
){
    if (v->finishing)
        return;

    /* A question still open is replaced by the new one. */
    if (v->prompt != PROMPT_NONE) {
        g_cancellable_cancel(v->input_cancel);
        g_clear_object(&v->input_cancel);
        v->input_cancel = g_cancellable_new();
    }
    g_print("%s", question);
    fflush(stdout);
    v->prompt = prompt;
    g_data_input_stream_read_line_async(v->input, G_PRIORITY_DEFAULT,
                                        v->input_cancel, on_line, v);
}

static gboolean
is_yes(const gchar *line)
{
    return line != NULL &&
           (g_ascii_strcasecmp(line, "y") == 0 ||
            g_ascii_strcasecmp(line, "yes") == 0);
}

static gboolean
is_no(const gchar *line)
{
    return line != NULL &&
           (g_ascii_strcasecmp(line, "n") == 0 ||
            g_ascii_strcasecmp(line, "no") == 0);
}

static void
decide(
    Verify                 *v,
    LcVerificationDecision  decision
){
    g_autoptr(GError) error = NULL;

    if (v->flow_id == NULL)
        return;
    if (!lc_device_verifier_decide_verification(
            LC_DEVICE_VERIFIER(v->channel), v->flow_id, decision, &error)) {
        g_printerr("Error: %s\n", error->message);
        finish(v, EXIT_FAILURE);
    }
}

/* ---- cross-signing ---- */

static void
on_bootstrapped(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    Verify *v = user_data;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *path = NULL;
    gchar *key;

    key = lc_device_verifier_bootstrap_cross_signing_finish(
        LC_DEVICE_VERIFIER(source), result, &path, &error);
    if (key == NULL) {
        g_printerr("Error: %s\n", error->message);
        if (g_error_matches(error, LC_VERIFICATION_ERROR,
                            LC_VERIFICATION_ERROR_EXISTS))
            g_printerr("Pass --reset to replace them.\n");
        finish(v, EXIT_FAILURE);
        return;
    }

    g_print("Cross-signing is set up for this agent's account.\n\n"
            "Recovery key -- shown this once; keep it somewhere safe:\n\n"
            "    %s\n\n", key);
    if (path != NULL)
        g_print("It is also saved, readable by you only, in %s\n", path);
    else
        g_print("It could NOT be saved (see the log): write it down now.\n");
    lc_verification_secret_free(key);
    finish(v, EXIT_SUCCESS);
}

/* ---- answers from the terminal ---- */

static void
on_line(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    Verify *v = user_data;
    g_autoptr(GError) error = NULL;
    gchar *line;
    gsize length = 0;
    Prompt prompt;

    line = g_data_input_stream_read_line_finish(G_DATA_INPUT_STREAM(source),
                                                result, &length, &error);
    if (error != NULL &&
        g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        return;

    prompt = v->prompt;
    v->prompt = PROMPT_NONE;
    if (line != NULL)
        g_strstrip(line);

    switch (prompt) {
    case PROMPT_PASSWORD:
        echo_restore(v);
        g_print("\n");
        if (line == NULL || line[0] == '\0') {
            g_printerr("Error: no password given\n");
            finish(v, EXIT_FAILURE);
            break;
        }
        g_print("Creating the cross-signing keys...\n");
        lc_device_verifier_bootstrap_cross_signing_async(
            LC_DEVICE_VERIFIER(v->channel), line, opt_reset, NULL,
            on_bootstrapped, v);
        break;

    case PROMPT_ACCEPT:
        decide(v, is_yes(line) ? LC_VERIFICATION_DECISION_ACCEPT
                               : LC_VERIFICATION_DECISION_CANCEL);
        break;

    case PROMPT_MATCH:
        if (is_yes(line))
            decide(v, LC_VERIFICATION_DECISION_MATCH);
        else if (is_no(line))
            decide(v, LC_VERIFICATION_DECISION_MISMATCH);
        else
            decide(v, LC_VERIFICATION_DECISION_CANCEL);
        break;

    case PROMPT_NONE:
    default:
        break;
    }

    /* The password's line is wiped, like every other. */
    if (line != NULL)
        lc_verification_secret_free(line);
}

/* ---- the flow ---- */

static void
show_sas(LcVerification *flow)
{
    const gchar *const *symbols = lc_verification_get_sas_symbols(flow);
    const gchar *const *names = lc_verification_get_sas_names(flow);
    guint16 decimals[LC_VERIFICATION_SAS_DECIMAL_COUNT];
    guint i;

    g_print("\nCompare these emoji with what %s sees:\n\n",
            lc_verification_get_other_user_id(flow));
    for (i = 0; symbols != NULL && names != NULL && symbols[i] != NULL; i++)
        g_print("    %s  %s\n", symbols[i], names[i]);
    if (lc_verification_get_sas_decimals(flow, decimals))
        g_print("\nor these numbers: %u %u %u\n", decimals[0], decimals[1],
                decimals[2]);
    g_print("\n");
}

static void
on_flow(
    LcDeviceVerifier *verifier,
    LcVerification   *flow,
    gpointer          user_data
){
    Verify *v = user_data;
    const gchar *device = lc_verification_get_other_device_id(flow);
    g_autoptr(GError) error = NULL;

    /* A bootstrap run follows no flow; requests wait for another run. */
    if (v->finishing || opt_bootstrap)
        return;

    /* The first flow is the one this run follows: an incoming request
     * when waiting, the one this run asked for with --user. */
    if (v->flow_id == NULL &&
        lc_verification_get_we_started(flow) == (opt_user != NULL) &&
        !lc_verification_is_final(flow))
        v->flow_id = g_strdup(lc_verification_get_id(flow));

    if (g_strcmp0(v->flow_id, lc_verification_get_id(flow)) != 0) {
        if (!lc_verification_is_final(flow) &&
            lc_verification_get_state(flow) ==
                LC_VERIFICATION_STATE_REQUESTED) {
            g_print("(Declined another request, from %s.)\n",
                    lc_verification_get_other_user_id(flow));
            lc_device_verifier_decide_verification(
                verifier, lc_verification_get_id(flow),
                LC_VERIFICATION_DECISION_CANCEL, &error);
        }
        return;
    }

    switch (lc_verification_get_state(flow)) {
    case LC_VERIFICATION_STATE_REQUESTED:
        if (lc_verification_get_we_started(flow)) {
            g_print("Asked %s%s%s to verify; accept it on their side.\n",
                    lc_verification_get_other_user_id(flow),
                    device != NULL ? " on " : "",
                    device != NULL ? device : "");
        } else {
            g_autofree gchar *question = NULL;

            question = g_strdup_printf(
                "%s (device %s) asks to verify this agent's device.\n"
                "Accept? [y/N] ", lc_verification_get_other_user_id(flow),
                device != NULL ? device : "unknown");
            ask(v, PROMPT_ACCEPT, question);
        }
        break;

    case LC_VERIFICATION_STATE_READY:
    case LC_VERIFICATION_STATE_STARTED:
        g_print("Exchanging keys...\n");
        break;

    case LC_VERIFICATION_STATE_SAS:
        show_sas(flow);
        ask(v, PROMPT_MATCH, "Do they match? [y = match, n = they differ] ");
        break;

    case LC_VERIFICATION_STATE_CONFIRMED:
        g_print("Confirmed; waiting for %s to confirm too...\n",
                lc_verification_get_other_user_id(flow));
        break;

    case LC_VERIFICATION_STATE_DONE:
        g_print("Verified: %s%s%s.  The agent now trusts it.\n",
                lc_verification_get_other_user_id(flow),
                device != NULL ? " on " : "", device != NULL ? device : "");
        finish(v, EXIT_SUCCESS);
        break;

    case LC_VERIFICATION_STATE_CANCELLED:
    default:
        g_print("Verification cancelled: %s (%s).  Nothing was verified.\n",
                lc_verification_get_cancel_reason(flow) != NULL ?
                    lc_verification_get_cancel_reason(flow) : "no reason",
                lc_verification_get_cancel_code(flow) != NULL ?
                    lc_verification_get_cancel_code(flow) : "-");
        finish(v, EXIT_FAILURE);
        break;
    }
}

static void
on_started(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    Verify *v = user_data;
    g_autoptr(LcVerification) flow = NULL;
    g_autoptr(GError) error = NULL;

    flow = lc_device_verifier_start_verification_finish(
        LC_DEVICE_VERIFIER(source), result, &error);
    if (flow == NULL) {
        g_printerr("Error: %s\n", error->message);
        finish(v, EXIT_FAILURE);
    }
}

static void
on_connected(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    Verify *v = user_data;
    g_autoptr(GError) error = NULL;

    if (!lc_channel_connect_finish(LC_CHANNEL(source), result, &error)) {
        g_printerr("Error connecting to Matrix: %s\n", error->message);
        finish(v, EXIT_FAILURE);
        return;
    }

    if (opt_bootstrap) {
        echo_disable(v);
        ask(v, PROMPT_PASSWORD, "Password of the agent's Matrix account: ");
    } else if (opt_user != NULL) {
        lc_device_verifier_start_verification_async(
            LC_DEVICE_VERIFIER(v->channel), opt_user, opt_device, NULL,
            on_started, v);
    } else {
        g_print("Waiting for somebody to ask to verify this agent's device "
                "(Ctrl-C to stop)...\n");
    }
}

/* Ctrl-C or a TERM: the open flow is cancelled, and nothing verified. */
static gboolean
on_signal(gpointer user_data)
{
    Verify *v = user_data;

    echo_restore(v);
    if (v->flow_id != NULL && !v->finishing)
        decide(v, LC_VERIFICATION_DECISION_CANCEL);
    g_print("\n");
    finish(v, 130);
    return G_SOURCE_CONTINUE;
}

static void
on_shut_down(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    Verify *v = user_data;
    g_autoptr(GError) error = NULL;

    if (!lc_matrix_glib_channel_shutdown_finish(LC_MATRIX_GLIB_CHANNEL(source),
                                                result, &error)) {
        g_printerr("Error: the agent's encryption state was not saved: %s\n",
                   error->message);
        v->status = EXIT_FAILURE;
    }
    g_main_loop_quit(v->loop);
}

gint
lc_matrix_verify_run(
    gint    argc,
    gchar **argv
){
    g_autoptr(GOptionContext) context = NULL;
    g_autoptr(LcConfig) cfg = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *state_dir = NULL;
    g_autofree gchar *agent_id = NULL;
    g_autoptr(GInputStream) stdin_stream = NULL;
    Verify v;
    guint sigint_id;
    guint sigterm_id;

    context = g_option_context_new("- verify an agent's Matrix device");
    g_option_context_add_main_entries(context, verify_entries, NULL);
    g_option_context_set_description(context,
        "Verifies the agent's end-to-end encrypted Matrix device with a\n"
        "person by comparing emoji (SAS), or sets up its cross-signing.\n"
        "Without --user it waits for somebody to ask (in Element: the\n"
        "agent's profile, Sessions, Verify).  Stop the agent first: it must\n"
        "not run on the same encryption state at the same time.\n"
        "\n"
        "Examples:\n"
        "  libreclaw matrix-verify -c ~/.libreclaw/config.yaml\n"
        "  libreclaw matrix-verify -c ~/.libreclaw/config.yaml \\\n"
        "      --user @zach:example.org --device ABCDEFGHIJ\n"
        "  libreclaw matrix-verify -c ~/.libreclaw/config.yaml --bootstrap\n"
        "\n"
        "License: AGPL-3.0-or-later\n");
    if (!g_option_context_parse(context, &argc, &argv, &error)) {
        g_printerr("Error: %s\n", error->message);
        return EXIT_FAILURE;
    }
    if (opt_license) {
        g_print("AGPL-3.0-or-later\n");
        return EXIT_SUCCESS;
    }
    if (opt_device != NULL && opt_user == NULL) {
        g_printerr("Error: --device needs --user\n");
        return EXIT_FAILURE;
    }
    if (opt_bootstrap && opt_user != NULL) {
        g_printerr("Error: --bootstrap and --user are separate runs\n");
        return EXIT_FAILURE;
    }
    if (opt_reset && !opt_bootstrap) {
        g_printerr("Error: --reset goes with --bootstrap\n");
        return EXIT_FAILURE;
    }

    path = g_steal_pointer(&opt_config);
    if (path == NULL)
        path = g_build_filename(g_get_home_dir(), ".libreclaw", "config.yaml",
                                NULL);

    /* The configuration is read before any loop runs, as every other
     * one-shot command here does. */
    cfg = lc_config_new();
    if (!lc_config_load_from_path(cfg, path, &error)) {
        g_printerr("Error loading config %s: %s\n", path, error->message);
        return EXIT_FAILURE;
    }
    if (!lc_matrix_glib_crypto_state_location(cfg, path, &state_dir,
                                              &agent_id, &error)) {
        g_printerr("Error: %s\n", error->message);
        return EXIT_FAILURE;
    }

    memset(&v, 0, sizeof(v));
    v.status = EXIT_FAILURE;
    v.channel = lc_matrix_glib_channel_new_from_config(cfg, path, NULL,
                                                       &error);
    if (v.channel == NULL) {
        g_printerr("Error: %s\n", error->message);
        return EXIT_FAILURE;
    }
    if (!LC_IS_DEVICE_VERIFIER(v.channel)) {
        g_printerr("Error: this Matrix channel cannot verify devices\n");
        g_object_unref(v.channel);
        return EXIT_FAILURE;
    }

    v.loop = g_main_loop_new(NULL, FALSE);
    v.input_cancel = g_cancellable_new();
    stdin_stream = g_unix_input_stream_new(STDIN_FILENO, FALSE);
    v.input = g_data_input_stream_new(stdin_stream);
    g_signal_connect(v.channel, "verification-changed", G_CALLBACK(on_flow),
                     &v);
    sigint_id = g_unix_signal_add(SIGINT, on_signal, &v);
    sigterm_id = g_unix_signal_add(SIGTERM, on_signal, &v);

    lc_channel_connect_async(v.channel, NULL, on_connected, &v);
    g_main_loop_run(v.loop);

    /* Down, and what the run recorded on disk before the process ends:
     * matrix-glib's store writes from a thread of its own. */
    g_signal_handlers_disconnect_by_data(v.channel, &v);
    lc_matrix_glib_channel_shutdown_async(LC_MATRIX_GLIB_CHANNEL(v.channel),
                                          NULL, on_shut_down, &v);
    g_main_loop_run(v.loop);
    g_clear_object(&v.channel);

    g_source_remove(sigint_id);
    g_source_remove(sigterm_id);
    echo_restore(&v);
    g_clear_object(&v.input);
    g_clear_object(&v.input_cancel);
    g_free(v.flow_id);
    g_main_loop_unref(v.loop);
    return v.status;
}

#endif /* LC_HAVE_MATRIX_GLIB */
