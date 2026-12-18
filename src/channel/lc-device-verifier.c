/*
 * lc-device-verifier.c - Verifying a channel's device with a person:
 *                        SAS flows and cross-signing, channel-neutral
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * VENTURE #595.  liblc never links matrix-glib (lc-matrix-backend.c says
 * why), yet LcApp and the clawtilla link have to carry a verification
 * between the matrix-glib channel and the operator.  This file is the
 * neutral half both sides speak: a snapshot type (LcVerification) and an
 * interface (LcDeviceVerifier) the channel implements.  Nothing in it
 * does I/O, and nothing in a snapshot is key material.
 */

#include "libreclaw.h"
#include "channel/lc-device-verifier.h"

#include <string.h>

/* ========================================================================= */
/* Enums, errors, names                                                      */
/* ========================================================================= */

GType
lc_verification_state_get_type(void)
{
    static gsize type_id = 0;

    if (g_once_init_enter(&type_id)) {
        static const GEnumValue values[] = {
            { LC_VERIFICATION_STATE_REQUESTED, "LC_VERIFICATION_STATE_REQUESTED", "requested" },
            { LC_VERIFICATION_STATE_READY, "LC_VERIFICATION_STATE_READY", "ready" },
            { LC_VERIFICATION_STATE_STARTED, "LC_VERIFICATION_STATE_STARTED", "started" },
            { LC_VERIFICATION_STATE_SAS, "LC_VERIFICATION_STATE_SAS", "sas" },
            { LC_VERIFICATION_STATE_CONFIRMED, "LC_VERIFICATION_STATE_CONFIRMED", "confirmed" },
            { LC_VERIFICATION_STATE_DONE, "LC_VERIFICATION_STATE_DONE", "done" },
            { LC_VERIFICATION_STATE_CANCELLED, "LC_VERIFICATION_STATE_CANCELLED", "cancelled" },
            { 0, NULL, NULL }
        };
        GType id = g_enum_register_static(
            g_intern_static_string("LcVerificationState"), values);

        g_once_init_leave(&type_id, id);
    }
    return (GType)type_id;
}

GType
lc_verification_decision_get_type(void)
{
    static gsize type_id = 0;

    if (g_once_init_enter(&type_id)) {
        static const GEnumValue values[] = {
            { LC_VERIFICATION_DECISION_ACCEPT, "LC_VERIFICATION_DECISION_ACCEPT", "accept" },
            { LC_VERIFICATION_DECISION_MATCH, "LC_VERIFICATION_DECISION_MATCH", "match" },
            { LC_VERIFICATION_DECISION_MISMATCH, "LC_VERIFICATION_DECISION_MISMATCH", "mismatch" },
            { LC_VERIFICATION_DECISION_CANCEL, "LC_VERIFICATION_DECISION_CANCEL", "cancel" },
            { 0, NULL, NULL }
        };
        GType id = g_enum_register_static(
            g_intern_static_string("LcVerificationDecision"), values);

        g_once_init_leave(&type_id, id);
    }
    return (GType)type_id;
}

G_DEFINE_QUARK(lc-verification-error-quark, lc_verification_error)

/* The wire names, by enum value. */
static const gchar *const STATE_NAMES[] = {
    "requested", "ready", "started", "sas", "confirmed", "done", "cancelled"
};

static const gchar *const DECISION_NAMES[] = {
    "accept", "match", "mismatch", "cancel"
};

static const gchar *const ERROR_REASONS[] = {
    "not_connected", "not_found", "wrong_state", "invalid", "exists",
    "failed", "busy", "plaintext_refused"
};

const gchar *
lc_verification_state_to_string(LcVerificationState state)
{
    if ((guint)state >= G_N_ELEMENTS(STATE_NAMES))
        return "unknown";
    return STATE_NAMES[state];
}

gboolean
lc_verification_decision_from_string(
    const gchar            *name,
    LcVerificationDecision *decision
){
    guint i;

    g_return_val_if_fail(decision != NULL, FALSE);

    if (name == NULL)
        return FALSE;
    for (i = 0; i < G_N_ELEMENTS(DECISION_NAMES); i++) {
        if (g_str_equal(name, DECISION_NAMES[i])) {
            *decision = (LcVerificationDecision)i;
            return TRUE;
        }
    }
    return FALSE;
}

const gchar *
lc_verification_error_reason(const GError *error)
{
    if (error == NULL || error->domain != LC_VERIFICATION_ERROR ||
        error->code < 0 || (guint)error->code >= G_N_ELEMENTS(ERROR_REASONS))
        return "failed";
    return ERROR_REASONS[error->code];
}

/* Characters that reorder or hide text on a terminal or in a card. */
static gboolean
is_format_char(gunichar c)
{
    return (c >= 0x200B && c <= 0x200F) ||   /* zero width, LRM, RLM */
           (c >= 0x202A && c <= 0x202E) ||   /* embeddings, overrides */
           (c >= 0x2060 && c <= 0x2069) ||   /* word joiner, isolates */
           c == 0xFEFF;                      /* zero width no-break */
}

gchar *
lc_verification_escape(const gchar *text)
{
    GString *out;
    const gchar *p;
    const gchar *end;

    if (text == NULL)
        return NULL;

    out = g_string_sized_new(strlen(text));
    p = text;
    end = text + strlen(text);
    while (p < end) {
        gunichar c = g_utf8_get_char_validated(p, end - p);

        if (c == (gunichar)-1 || c == (gunichar)-2) {
            /* Not UTF-8: the byte, escaped. */
            g_string_append_printf(out, "\\x%02X", (guint)(guchar)*p);
            p++;
            continue;
        }
        if (c < 0x20 || c == 0x7F || (c >= 0x80 && c <= 0x9F))
            g_string_append_printf(out, "\\x%02X", (guint)c);
        else if (is_format_char(c))
            g_string_append_printf(out, "\\u{%04X}", (guint)c);
        else if (c == '\\')
            g_string_append(out, "\\\\");
        else
            g_string_append_len(out, p, g_utf8_next_char(p) - p);
        p = g_utf8_next_char(p);
    }
    return g_string_free(out, FALSE);
}

void
lc_verification_secret_free(gchar *secret)
{
    if (secret == NULL)
        return;
    /* explicit_bzero(3): a wipe the compiler may not drop. */
    explicit_bzero(secret, strlen(secret));
    g_free(secret);
}

/* ========================================================================= */
/* LcVerification                                                            */
/* ========================================================================= */

struct _LcVerification {
    GObject parent_instance;

    gchar               *id;
    gchar               *channel_id;
    LcVerificationState  state;
    gchar               *other_user_id;
    gchar               *other_device_id;
    gchar               *room_id;
    gboolean             we_started;
    GStrv                sas_symbols;   /* NULL until known */
    GStrv                sas_names;
    gboolean             has_decimals;
    guint16              decimals[LC_VERIFICATION_SAS_DECIMAL_COUNT];
    gchar               *cancel_code;
    gchar               *cancel_reason;
    gchar               *hint;
};

G_DEFINE_FINAL_TYPE(LcVerification, lc_verification, G_TYPE_OBJECT)

static void
lc_verification_finalize(GObject *object)
{
    LcVerification *self = LC_VERIFICATION(object);

    g_free(self->id);
    g_free(self->channel_id);
    g_free(self->other_user_id);
    g_free(self->other_device_id);
    g_free(self->room_id);
    g_strfreev(self->sas_symbols);
    g_strfreev(self->sas_names);
    g_free(self->cancel_code);
    g_free(self->cancel_reason);
    g_free(self->hint);

    G_OBJECT_CLASS(lc_verification_parent_class)->finalize(object);
}

static void
lc_verification_class_init(LcVerificationClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = lc_verification_finalize;
}

static void
lc_verification_init(LcVerification *self)
{
    (void)self;
}

LcVerification *
lc_verification_new(
    const gchar         *id,
    const gchar         *channel_id,
    LcVerificationState  state,
    const gchar         *other_user_id,
    const gchar         *other_device_id,
    const gchar         *room_id,
    gboolean             we_started
){
    LcVerification *self;

    g_return_val_if_fail(id != NULL, NULL);
    g_return_val_if_fail(channel_id != NULL, NULL);
    g_return_val_if_fail(other_user_id != NULL, NULL);

    /*
     * Everything the other side chose is escaped here, once, so no
     * consumer of a snapshot -- the link, a terminal, a log, the audit
     * log -- can be handed control characters or reordering marks
     * (VENTURE #595 review).  A snapshot's strings are for showing.
     */
    self = g_object_new(LC_TYPE_VERIFICATION, NULL);
    self->id              = lc_verification_escape(id);
    self->channel_id      = g_strdup(channel_id);
    self->state           = state;
    self->other_user_id   = lc_verification_escape(other_user_id);
    self->other_device_id = lc_verification_escape(other_device_id);
    self->room_id         = lc_verification_escape(room_id);
    self->we_started      = we_started;
    return self;
}

void
lc_verification_set_sas(
    LcVerification     *self,
    const gchar *const *symbols,
    const gchar *const *names,
    const guint16      *decimals
){
    g_return_if_fail(LC_IS_VERIFICATION(self));
    g_return_if_fail(symbols != NULL && names != NULL);
    g_return_if_fail(g_strv_length((gchar **)symbols) ==
                     LC_VERIFICATION_SAS_EMOJI_COUNT);
    g_return_if_fail(g_strv_length((gchar **)names) ==
                     LC_VERIFICATION_SAS_EMOJI_COUNT);

    g_strfreev(self->sas_symbols);
    g_strfreev(self->sas_names);
    self->sas_symbols = g_strdupv((gchar **)symbols);
    self->sas_names   = g_strdupv((gchar **)names);
    if (decimals != NULL) {
        memcpy(self->decimals, decimals, sizeof(self->decimals));
        self->has_decimals = TRUE;
    }
}

void
lc_verification_set_cancelled(
    LcVerification *self,
    const gchar    *code,
    const gchar    *reason
){
    g_return_if_fail(LC_IS_VERIFICATION(self));

    g_free(self->cancel_code);
    g_free(self->cancel_reason);
    self->cancel_code   = lc_verification_escape(code);
    self->cancel_reason = lc_verification_escape(reason);
}

/**
 * lc_verification_get_id:
 * @self: a snapshot
 *
 * The flow's id, which a decision names.  The channel's own, never the
 * protocol's transaction id.
 *
 * Returns: (transfer none): the id
 *
 * Since: 0.42.0
 */
const gchar *
lc_verification_get_id(LcVerification *self)
{
    g_return_val_if_fail(LC_IS_VERIFICATION(self), NULL);
    return self->id;
}

/**
 * lc_verification_get_channel_id:
 * @self: a snapshot
 *
 * Returns: (transfer none): the channel the flow runs on
 *
 * Since: 0.42.0
 */
const gchar *
lc_verification_get_channel_id(LcVerification *self)
{
    g_return_val_if_fail(LC_IS_VERIFICATION(self), NULL);
    return self->channel_id;
}

/**
 * lc_verification_get_state:
 * @self: a snapshot
 *
 * Returns: where the flow stood when the snapshot was taken
 *
 * Since: 0.42.0
 */
LcVerificationState
lc_verification_get_state(LcVerification *self)
{
    g_return_val_if_fail(LC_IS_VERIFICATION(self),
                         LC_VERIFICATION_STATE_CANCELLED);
    return self->state;
}

/**
 * lc_verification_get_other_user_id:
 * @self: a snapshot
 *
 * Returns: (transfer none): the user on the other side
 *
 * Since: 0.42.0
 */
const gchar *
lc_verification_get_other_user_id(LcVerification *self)
{
    g_return_val_if_fail(LC_IS_VERIFICATION(self), NULL);
    return self->other_user_id;
}

/**
 * lc_verification_get_other_device_id:
 * @self: a snapshot
 *
 * Returns: (transfer none) (nullable): their device, once known
 *
 * Since: 0.42.0
 */
const gchar *
lc_verification_get_other_device_id(LcVerification *self)
{
    g_return_val_if_fail(LC_IS_VERIFICATION(self), NULL);
    return self->other_device_id;
}

/**
 * lc_verification_get_room_id:
 * @self: a snapshot
 *
 * Returns: (transfer none) (nullable): the room an in-room flow runs in
 *
 * Since: 0.42.0
 */
const gchar *
lc_verification_get_room_id(LcVerification *self)
{
    g_return_val_if_fail(LC_IS_VERIFICATION(self), NULL);
    return self->room_id;
}

/**
 * lc_verification_get_we_started:
 * @self: a snapshot
 *
 * Returns: %TRUE when this side asked
 *
 * Since: 0.42.0
 */
gboolean
lc_verification_get_we_started(LcVerification *self)
{
    g_return_val_if_fail(LC_IS_VERIFICATION(self), FALSE);
    return self->we_started;
}

/**
 * lc_verification_get_cancel_code:
 * @self: a snapshot
 *
 * Returns: (transfer none) (nullable): why a cancelled flow ended, as a
 *   code (`m.user`, `m.mismatched_sas`, `m.timeout`, ...)
 *
 * Since: 0.42.0
 */
const gchar *
lc_verification_get_cancel_code(LcVerification *self)
{
    g_return_val_if_fail(LC_IS_VERIFICATION(self), NULL);
    return self->cancel_code;
}

/**
 * lc_verification_get_cancel_reason:
 * @self: a snapshot
 *
 * Returns: (transfer none) (nullable): why a cancelled flow ended, in words
 *
 * Since: 0.42.0
 */
const gchar *
lc_verification_get_cancel_reason(LcVerification *self)
{
    g_return_val_if_fail(LC_IS_VERIFICATION(self), NULL);
    return self->cancel_reason;
}

void
lc_verification_set_hint(
    LcVerification *self,
    const gchar    *hint
){
    g_return_if_fail(LC_IS_VERIFICATION(self));

    g_free(self->hint);
    self->hint = lc_verification_escape(hint);
}

const gchar *
lc_verification_get_hint(LcVerification *self)
{
    g_return_val_if_fail(LC_IS_VERIFICATION(self), NULL);
    return self->hint;
}

const gchar *const *
lc_verification_get_sas_symbols(LcVerification *self)
{
    g_return_val_if_fail(LC_IS_VERIFICATION(self), NULL);
    return (const gchar *const *)self->sas_symbols;
}

const gchar *const *
lc_verification_get_sas_names(LcVerification *self)
{
    g_return_val_if_fail(LC_IS_VERIFICATION(self), NULL);
    return (const gchar *const *)self->sas_names;
}

gboolean
lc_verification_get_sas_decimals(
    LcVerification *self,
    guint16        *decimals
){
    g_return_val_if_fail(LC_IS_VERIFICATION(self), FALSE);
    g_return_val_if_fail(decimals != NULL, FALSE);

    if (!self->has_decimals)
        return FALSE;
    memcpy(decimals, self->decimals, sizeof(self->decimals));
    return TRUE;
}

gboolean
lc_verification_is_final(LcVerification *self)
{
    g_return_val_if_fail(LC_IS_VERIFICATION(self), TRUE);
    return self->state == LC_VERIFICATION_STATE_DONE ||
           self->state == LC_VERIFICATION_STATE_CANCELLED;
}

JsonObject *
lc_verification_to_json(LcVerification *self)
{
    JsonObject *obj;
    guint i;

    g_return_val_if_fail(LC_IS_VERIFICATION(self), NULL);

    obj = json_object_new();
    json_object_set_string_member(obj, "id", self->id);
    json_object_set_string_member(obj, "channel", self->channel_id);
    json_object_set_string_member(obj, "state",
                                  lc_verification_state_to_string(self->state));
    json_object_set_string_member(obj, "other_user", self->other_user_id);
    if (self->other_device_id != NULL)
        json_object_set_string_member(obj, "other_device",
                                      self->other_device_id);
    if (self->room_id != NULL)
        json_object_set_string_member(obj, "room_id", self->room_id);
    json_object_set_boolean_member(obj, "we_started", self->we_started);

    /* What the short authentication string shows, and nothing more. */
    if (self->sas_symbols != NULL && self->sas_names != NULL) {
        JsonArray *emoji = json_array_new();

        for (i = 0; self->sas_symbols[i] != NULL &&
                    self->sas_names[i] != NULL; i++) {
            JsonObject *one = json_object_new();

            json_object_set_string_member(one, "symbol", self->sas_symbols[i]);
            json_object_set_string_member(one, "name", self->sas_names[i]);
            json_array_add_object_element(emoji, one);
        }
        json_object_set_array_member(obj, "emoji", emoji);
    }
    if (self->has_decimals) {
        JsonArray *decimals = json_array_new();

        for (i = 0; i < LC_VERIFICATION_SAS_DECIMAL_COUNT; i++)
            json_array_add_int_element(decimals, self->decimals[i]);
        json_object_set_array_member(obj, "decimals", decimals);
    }

    if (self->cancel_code != NULL)
        json_object_set_string_member(obj, "cancel_code", self->cancel_code);
    if (self->cancel_reason != NULL)
        json_object_set_string_member(obj, "cancel_reason",
                                      self->cancel_reason);
    if (self->hint != NULL)
        json_object_set_string_member(obj, "hint", self->hint);
    return obj;
}

/* ========================================================================= */
/* LcDeviceVerifier                                                          */
/* ========================================================================= */

G_DEFINE_INTERFACE(LcDeviceVerifier, lc_device_verifier, G_TYPE_OBJECT)

static void
lc_device_verifier_default_init(LcDeviceVerifierInterface *iface)
{
    /**
     * LcDeviceVerifier::verification-changed:
     * @self: the verifier
     * @verification: (type LcVerification): a snapshot of the flow
     *
     * A flow was opened (either side asked), moved on, or ended.  Emitted
     * on the channel's main context, once per state; the snapshot of a
     * flow showing its emoji carries them.  After a final snapshot (done,
     * cancelled) the flow is gone and its id names nothing.
     *
     * Since: 0.42.0
     */
    g_signal_new("verification-changed",
                 G_TYPE_FROM_INTERFACE(iface),
                 G_SIGNAL_RUN_LAST,
                 0, NULL, NULL, NULL,
                 G_TYPE_NONE, 1, LC_TYPE_VERIFICATION);
}

GPtrArray *
lc_device_verifier_list_verifications(LcDeviceVerifier *self)
{
    LcDeviceVerifierInterface *iface;

    g_return_val_if_fail(LC_IS_DEVICE_VERIFIER(self), NULL);

    iface = LC_DEVICE_VERIFIER_GET_IFACE(self);
    if (iface->list_verifications == NULL)
        return g_ptr_array_new_with_free_func(g_object_unref);
    return iface->list_verifications(self);
}

void
lc_device_verifier_start_verification_async(
    LcDeviceVerifier   *self,
    const gchar        *user_id,
    const gchar        *device_id,
    GCancellable       *cancellable,
    GAsyncReadyCallback callback,
    gpointer            user_data
){
    LcDeviceVerifierInterface *iface;

    g_return_if_fail(LC_IS_DEVICE_VERIFIER(self));
    g_return_if_fail(user_id != NULL);

    iface = LC_DEVICE_VERIFIER_GET_IFACE(self);
    if (iface->start_verification_async == NULL) {
        g_task_report_new_error(self, callback, user_data,
                                lc_device_verifier_start_verification_async,
                                LC_VERIFICATION_ERROR,
                                LC_VERIFICATION_ERROR_NOT_CONNECTED,
                                "this channel cannot start a verification");
        return;
    }
    iface->start_verification_async(self, user_id, device_id, cancellable,
                                     callback, user_data);
}

LcVerification *
lc_device_verifier_start_verification_finish(
    LcDeviceVerifier *self,
    GAsyncResult     *result,
    GError          **error
){
    LcDeviceVerifierInterface *iface;

    g_return_val_if_fail(LC_IS_DEVICE_VERIFIER(self), NULL);

    if (g_async_result_is_tagged(result,
                                 lc_device_verifier_start_verification_async))
        return g_task_propagate_pointer(G_TASK(result), error);

    iface = LC_DEVICE_VERIFIER_GET_IFACE(self);
    return iface->start_verification_finish(self, result, error);
}

gboolean
lc_device_verifier_decide_verification(
    LcDeviceVerifier       *self,
    const gchar            *id,
    LcVerificationDecision  decision,
    GError                **error
){
    LcDeviceVerifierInterface *iface;

    g_return_val_if_fail(LC_IS_DEVICE_VERIFIER(self), FALSE);
    g_return_val_if_fail(id != NULL, FALSE);

    iface = LC_DEVICE_VERIFIER_GET_IFACE(self);
    if (iface->decide_verification == NULL) {
        g_set_error_literal(error, LC_VERIFICATION_ERROR,
                            LC_VERIFICATION_ERROR_NOT_FOUND,
                            "this channel has no verifications");
        return FALSE;
    }
    return iface->decide_verification(self, id, decision, error);
}

void
lc_device_verifier_bootstrap_cross_signing_async(
    LcDeviceVerifier   *self,
    const gchar        *password,
    gboolean            reset,
    GCancellable       *cancellable,
    GAsyncReadyCallback callback,
    gpointer            user_data
){
    LcDeviceVerifierInterface *iface;

    g_return_if_fail(LC_IS_DEVICE_VERIFIER(self));
    g_return_if_fail(password != NULL);

    iface = LC_DEVICE_VERIFIER_GET_IFACE(self);
    if (iface->bootstrap_cross_signing_async == NULL) {
        g_task_report_new_error(self, callback, user_data,
                                lc_device_verifier_bootstrap_cross_signing_async,
                                LC_VERIFICATION_ERROR,
                                LC_VERIFICATION_ERROR_NOT_CONNECTED,
                                "this channel has no cross-signing");
        return;
    }
    iface->bootstrap_cross_signing_async(self, password, reset, cancellable,
                                         callback, user_data);
}

gchar *
lc_device_verifier_bootstrap_cross_signing_finish(
    LcDeviceVerifier *self,
    GAsyncResult     *result,
    gchar           **recovery_key_path,
    GError          **error
){
    LcDeviceVerifierInterface *iface;

    g_return_val_if_fail(LC_IS_DEVICE_VERIFIER(self), NULL);

    if (recovery_key_path != NULL)
        *recovery_key_path = NULL;
    if (g_async_result_is_tagged(
            result, lc_device_verifier_bootstrap_cross_signing_async))
        return g_task_propagate_pointer(G_TASK(result), error);

    iface = LC_DEVICE_VERIFIER_GET_IFACE(self);
    return iface->bootstrap_cross_signing_finish(self, result,
                                                 recovery_key_path, error);
}

gboolean
lc_device_verifier_has_cross_signing(LcDeviceVerifier *self)
{
    LcDeviceVerifierInterface *iface;

    g_return_val_if_fail(LC_IS_DEVICE_VERIFIER(self), FALSE);

    iface = LC_DEVICE_VERIFIER_GET_IFACE(self);
    if (iface->has_cross_signing == NULL)
        return FALSE;
    return iface->has_cross_signing(self);
}
