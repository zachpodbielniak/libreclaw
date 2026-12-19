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
static gchar    *opt_expect    = NULL;
static gchar    *opt_expect_device = NULL;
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
    { "expect", 'e', 0, G_OPTION_ARG_STRING, &opt_expect,
      "When waiting: offer only requests from this user", "@USER:SERVER" },
    { "expect-device", 0, 0, G_OPTION_ARG_STRING, &opt_expect_device,
      "With --expect: offer only requests from this device of theirs",
      "DEVICE" },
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
    PROMPT_PICK,
    PROMPT_CONFIRM_PICK,
    PROMPT_MATCH
} Prompt;

typedef struct {
    GMainLoop        *loop;
    LcChannel        *channel;
    GDataInputStream *input;
    GCancellable     *input_cancel;
    Prompt            prompt;
    gboolean          reading;     /* a read_line_async() is outstanding */
    gchar            *flow_id;     /* the flow this run follows */
    GPtrArray        *waiting;     /* LcVerification: requests to pick from */
    GHashTable       *labels;      /* flow id -> its number, never reused */
    guint             next_label;  /* the number the next request gets */
    gchar            *picked_id;   /* picked, waiting for "Accept ...?" */
    GHashTable       *hinted;      /* flow ids whose hint was printed */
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

    /* A question still open is replaced by the new one; the read already
     * waiting takes the answer (a stream has one read at a time). */
    g_print("%s", question);
    fflush(stdout);
    v->prompt = prompt;
    if (v->reading)
        return;
    v->reading = TRUE;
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

/* ---- choosing among requests ---- */

/* Shows the requests waiting and asks which one to take. */
static void
offer_waiting(Verify *v)
{
    guint i;

    if (v->waiting->len == 0)
        return;
    /* A pick being confirmed is not interrupted by the list. */
    if (v->picked_id != NULL)
        return;
    g_print("\nRequests to verify this agent's device:\n");
    for (i = 0; i < v->waiting->len; i++) {
        LcVerification *w = g_ptr_array_index(v->waiting, i);
        const gchar *device = lc_verification_get_other_device_id(w);

        g_print("  %u) %s, device %s\n",
                GPOINTER_TO_UINT(g_hash_table_lookup(
                    v->labels, lc_verification_get_id(w))),
                lc_verification_get_other_user_id(w),
                device != NULL ? device : "(not named)");
    }
    ask(v, PROMPT_PICK,
        "Verify which one? [number, or Enter to wait for more] ");
}

/* Declines every waiting request but @keep (nullable). */
static void
decline_waiting(
    Verify      *v,
    const gchar *keep
){
    guint i;

    for (i = 0; i < v->waiting->len; i++) {
        LcVerification *w = g_ptr_array_index(v->waiting, i);
        g_autoptr(GError) error = NULL;

        if (g_strcmp0(lc_verification_get_id(w), keep) == 0)
            continue;
        g_print("(Declined the request from %s.)\n",
                lc_verification_get_other_user_id(w));
        lc_device_verifier_decide_verification(
            LC_DEVICE_VERIFIER(v->channel), lc_verification_get_id(w),
            LC_VERIFICATION_DECISION_CANCEL, &error);
    }
    g_ptr_array_set_size(v->waiting, 0);
}

/* The waiting request with @id, or NULL when it is gone. */
static LcVerification *
find_waiting(
    Verify      *v,
    const gchar *id
){
    guint i;

    for (i = 0; id != NULL && i < v->waiting->len; i++) {
        LcVerification *w = g_ptr_array_index(v->waiting, i);

        if (g_strcmp0(lc_verification_get_id(w), id) == 0)
            return w;
    }
    return NULL;
}

/* A request newly waiting gets the next number; a number is never given
 * to another request, so one typed against an older list names the
 * request it named then, or nothing. */
static void
label_waiting(
    Verify         *v,
    LcVerification *flow
){
    const gchar *id = lc_verification_get_id(flow);

    if (!g_hash_table_contains(v->labels, id))
        g_hash_table_insert(v->labels, g_strdup(id),
                            GUINT_TO_POINTER(++v->next_label));
}

/*
 * The operator's pick: a number names a request by the label it was
 * listed with (VENTURE #605).  The list used to be numbered by position,
 * so a request withdrawn while the operator typed renumbered the rest
 * and the read already waiting accepted a different request than the
 * one on the screen.  A label is never reused, a pick of a request that
 * is gone is refused, and the pick is confirmed by user and device
 * before anything is accepted.  An empty answer waits for more.
 */
static void
pick(
    Verify      *v,
    const gchar *line
){
    guint64 n = 0;
    guint i;
    LcVerification *chosen = NULL;
    g_autofree gchar *question = NULL;
    const gchar *device;

    if (line == NULL) {
        finish(v, EXIT_FAILURE);
        return;
    }
    if (line[0] == '\0')
        return;
    if (g_ascii_string_to_unsigned(line, 10, 1, G_MAXUINT, &n, NULL)) {
        for (i = 0; i < v->waiting->len; i++) {
            LcVerification *w = g_ptr_array_index(v->waiting, i);

            if (GPOINTER_TO_UINT(g_hash_table_lookup(
                    v->labels, lc_verification_get_id(w))) == (guint)n) {
                chosen = w;
                break;
            }
        }
    }
    if (chosen == NULL) {
        g_print("No request waiting has that number (it may have been "
                "withdrawn).\n");
        offer_waiting(v);
        return;
    }

    v->picked_id = g_strdup(lc_verification_get_id(chosen));
    device = lc_verification_get_other_device_id(chosen);
    question = g_strdup_printf("Accept %s, device %s? [y/N] ",
                               lc_verification_get_other_user_id(chosen),
                               device != NULL ? device : "(not named)");
    ask(v, PROMPT_CONFIRM_PICK, question);
}

/* The answer to "Accept <user>, device <device>?". */
static void
confirm_pick(
    Verify      *v,
    const gchar *line
){
    g_autofree gchar *picked = g_steal_pointer(&v->picked_id);

    if (line == NULL) {
        finish(v, EXIT_FAILURE);
        return;
    }
    if (!is_yes(line)) {
        offer_waiting(v);
        return;
    }
    /* Withdrawn while the question was open: nothing to accept. */
    if (find_waiting(v, picked) == NULL) {
        g_print("That request was withdrawn meanwhile.\n");
        offer_waiting(v);
        return;
    }
    v->flow_id = g_steal_pointer(&picked);
    decline_waiting(v, v->flow_id);
    decide(v, LC_VERIFICATION_DECISION_ACCEPT);
}

/* Whether @flow is the request --expect named. */
static gboolean
is_expected(LcVerification *flow)
{
    g_autofree gchar *user = lc_verification_escape(opt_expect);
    g_autofree gchar *device = lc_verification_escape(opt_expect_device);

    return g_strcmp0(lc_verification_get_other_user_id(flow), user) == 0 &&
           (device == NULL ||
            g_strcmp0(lc_verification_get_other_device_id(flow),
                      device) == 0);
}

/* The flow ended or moved on: no longer waiting to be picked. */
static void
forget_waiting(
    Verify      *v,
    const gchar *id
){
    guint i;

    for (i = 0; i < v->waiting->len; i++) {
        if (g_strcmp0(lc_verification_get_id(
                          g_ptr_array_index(v->waiting, i)), id) == 0) {
            g_ptr_array_remove_index(v->waiting, i);
            g_hash_table_remove(v->labels, id);
            return;
        }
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
    v->reading = FALSE;
    if (error != NULL &&
        g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        return;

    prompt = v->prompt;
    v->prompt = PROMPT_NONE;
    /* A password is taken exactly as typed: spaces are part of it. */
    if (line != NULL && prompt != PROMPT_PASSWORD)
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

    case PROMPT_PICK:
        pick(v, line);
        break;

    case PROMPT_CONFIRM_PICK:
        confirm_pick(v, line);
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

    /* Every line is wiped, the password's above all: the whole length
     * read_line() returned (and its NUL), not strlen(). */
    if (line != NULL) {
        explicit_bzero(line, length + 1);
        g_free(line);
    }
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

    /* Why a flow will not get anywhere (the peer verifies in plaintext),
     * once per flow, whichever flow it is.  Escaped by the snapshot. */
    if (lc_verification_get_hint(flow) != NULL &&
        !g_hash_table_contains(v->hinted, lc_verification_get_id(flow))) {
        g_hash_table_add(v->hinted, g_strdup(lc_verification_get_id(flow)));
        g_print("Note: %s\n", lc_verification_get_hint(flow));
    } else if (lc_verification_get_hint(flow) == NULL &&
               g_hash_table_remove(v->hinted, lc_verification_get_id(flow))) {
        /* matrix-glib took the refusal back: the flow's own device spoke
         * up, authenticated.  The note above no longer holds. */
        g_print("(The plaintext note above no longer applies: %s answered "
                "over an encrypted channel.)\n",
                lc_verification_get_other_user_id(flow));
    }

    /* --user: the flow this run asked for. */
    if (v->flow_id == NULL && opt_user != NULL &&
        lc_verification_get_we_started(flow) &&
        !lc_verification_is_final(flow))
        v->flow_id = g_strdup(lc_verification_get_id(flow));

    /*
     * Waiting: never the first request that happens to arrive (VENTURE
     * #595 review).  With --expect only the named user (and device) is
     * offered and anyone else is declined; without it every request is
     * listed and the operator picks one.
     */
    if (v->flow_id == NULL && opt_user == NULL &&
        !lc_verification_get_we_started(flow)) {
        if (lc_verification_is_final(flow) ||
            lc_verification_get_state(flow) !=
                LC_VERIFICATION_STATE_REQUESTED) {
            forget_waiting(v, lc_verification_get_id(flow));
            offer_waiting(v);
            return;
        }
        if (opt_expect != NULL) {
            if (is_expected(flow)) {
                v->flow_id = g_strdup(lc_verification_get_id(flow));
            } else {
                g_print("(Declined a request from %s, device %s: not the "
                        "one --expect names.)\n",
                        lc_verification_get_other_user_id(flow),
                        device != NULL ? device : "(not named)");
                lc_device_verifier_decide_verification(
                    verifier, lc_verification_get_id(flow),
                    LC_VERIFICATION_DECISION_CANCEL, &error);
                return;
            }
        } else {
            forget_waiting(v, lc_verification_get_id(flow));
            g_ptr_array_add(v->waiting, g_object_ref(flow));
            label_waiting(v, flow);
            offer_waiting(v);
            return;
        }
    }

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

    case LC_VERIFICATION_STATE_SAS: {
        g_autofree gchar *question = NULL;

        /* Named, so the emoji are compared with the right screen. */
        show_sas(flow);
        question = g_strdup_printf(
            "Do they match what %s sees on device %s? "
            "[y = match, n = they differ] ",
            lc_verification_get_other_user_id(flow),
            device != NULL ? device : "(not named)");
        ask(v, PROMPT_MATCH, question);
        break;
    }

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
        "agent's profile, Sessions, Verify).  With --expect it offers only\n"
        "that user's request (and with --expect-device only that device's)\n"
        "and declines any other; without it, it lists every request that\n"
        "comes in and you pick one by number.  Stop the agent first: it\n"
        "must not run on the same encryption state at the same time (the\n"
        "state is locked; a second process is refused).\n"
        "\n"
        "Under the default (encryption_verify_allow_plaintext: false) verify\n"
        "from an encrypted direct chat with the agent: a to-device\n"
        "verification travels in the clear and is refused, and this tool\n"
        "says so (\"... is verifying in plaintext\").  Element's \"verify\n"
        "this session\" is to-device: it needs\n"
        "encryption_verify_allow_plaintext: true.  --user asks in an\n"
        "encrypted room shared with the user, or a new encrypted direct\n"
        "chat; to-device only with plaintext allowed and --device.\n"
        "\n"
        "Examples:\n"
        "  libreclaw matrix-verify -c ~/.libreclaw/config.yaml\n"
        "  libreclaw matrix-verify -c ~/.libreclaw/config.yaml \\\n"
        "      --expect @zach:example.org --expect-device ABCDEFGHIJ\n"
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
    if (opt_expect_device != NULL && opt_expect == NULL) {
        g_printerr("Error: --expect-device needs --expect\n");
        return EXIT_FAILURE;
    }
    if (opt_expect != NULL && (opt_user != NULL || opt_bootstrap)) {
        g_printerr("Error: --expect is for waiting to be asked, not with "
                   "--user or --bootstrap\n");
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
    v.waiting = g_ptr_array_new_with_free_func(g_object_unref);
    v.hinted = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    v.labels = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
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
    g_ptr_array_unref(v.waiting);
    g_hash_table_unref(v.hinted);
    g_hash_table_unref(v.labels);
    g_free(v.picked_id);
    g_main_loop_unref(v.loop);
    return v.status;
}

#endif /* LC_HAVE_MATRIX_GLIB */
