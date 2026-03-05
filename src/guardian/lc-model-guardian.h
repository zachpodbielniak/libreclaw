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
 * @system_prompt: the new system prompt
 *
 * Updates the system prompt used for classification. Thread-safe.
 */
void
lc_model_guardian_set_system_prompt(
    LcModelGuardian *self,
    const gchar     *system_prompt
);

G_END_DECLS
