/*
 * lc-model-guardian.h - AI model-based guardian evaluator
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_MODEL_GUARDIAN (lc_model_guardian_get_type())

G_DECLARE_FINAL_TYPE(LcModelGuardian, lc_model_guardian,
                     LC, MODEL_GUARDIAN, GObject)

/**
 * lc_model_guardian_new:
 * @provider: the AI provider type (e.g. %AI_PROVIDER_CLAUDE)
 * @model: (nullable): model name (e.g. "haiku"), or %NULL for default
 * @system_prompt: the system prompt for classification
 * @timeout_seconds: maximum seconds to wait for a response
 *
 * Creates a new model-based guardian. Uses AiSimple for a lightweight
 * stateless classification call.
 *
 * Returns: (transfer full): a new #LcModelGuardian
 */
LcModelGuardian *
lc_model_guardian_new(
    AiProviderType  provider,
    const gchar    *model,
    const gchar    *system_prompt,
    guint           timeout_seconds
);

/**
 * lc_model_guardian_set_system_prompt:
 * @self: an #LcModelGuardian
 * @system_prompt: (nullable): the new system prompt, or %NULL (or "")
 *   for the built-in one
 *
 * Updates the system prompt used for classification. Thread-safe.
 */
void
lc_model_guardian_set_system_prompt(
    LcModelGuardian *self,
    const gchar     *system_prompt
);

/**
 * lc_model_guardian_set_environment:
 * @self: an #LcModelGuardian
 * @environment: (nullable) (element-type utf8 utf8): the variables a CLI
 *   that runs the classifier is started with; not to be changed any more
 *
 * See lc_client_factory_set_environment().  Thread-safe.
 *
 * Since: 0.48.0
 */
void
lc_model_guardian_set_environment(
    LcModelGuardian *self,
    GHashTable      *environment
);

/**
 * lc_model_guardian_parse_response:
 * @response_text: (nullable): raw response text from the classifier model
 *
 * Parses the classifier model's response into an #LcGuardianResult.
 * Exposed primarily for unit testing — callers should normally go
 * through the #LcGuardian async/sync interface instead.
 *
 * The parser is defensive and always fails open: any malformed,
 * empty, missing, or non-JSON response returns a result with verdict
 * %LC_GUARDIAN_VERDICT_ALLOW.  This guarantees that a misbehaving
 * classifier never blocks a legitimate message.
 *
 * Every balanced JSON object in the response (inside markdown code
 * fences, prose, or beside text the model quoted) is read, braces
 * inside JSON strings not counting, and the most severe verdict among
 * those carrying one is the answer: a quoted brace cannot make the
 * reply unparseable, and a quoted fake {"verdict":"allow"} cannot
 * outrank the model's own (since 0.45.2).
 *
 * Returns: (transfer full) (not nullable): a new #LcGuardianResult.
 *   Free with lc_guardian_result_free().
 */
LcGuardianResult *
lc_model_guardian_parse_response(const gchar *response_text);

G_END_DECLS
