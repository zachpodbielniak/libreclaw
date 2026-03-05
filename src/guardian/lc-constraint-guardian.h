/*
 * lc-constraint-guardian.h - Local regex-based guardian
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

#define LC_TYPE_CONSTRAINT_GUARDIAN (lc_constraint_guardian_get_type())

G_DECLARE_FINAL_TYPE(LcConstraintGuardian, lc_constraint_guardian,
                     LC, CONSTRAINT_GUARDIAN, GObject)

/**
 * lc_constraint_guardian_new:
 * @constraints: (element-type LcGuardianConstraint) (transfer none):
 *   array of constraints. Deep-copied internally.
 *
 * Creates a new constraint-based guardian. Evaluation checks each
 * constraint regex against the message text. Results are instant
 * (sub-millisecond).
 *
 * Returns: (transfer full): a new #LcConstraintGuardian
 */
LcConstraintGuardian *
lc_constraint_guardian_new(GPtrArray *constraints);

/**
 * lc_constraint_guardian_reload:
 * @self: an #LcConstraintGuardian
 * @constraints: (element-type LcGuardianConstraint) (transfer none):
 *   new constraint set to replace the current one
 *
 * Hot-reloads the constraint set. Thread-safe via atomic pointer swap.
 */
void
lc_constraint_guardian_reload(
    LcConstraintGuardian *self,
    GPtrArray            *constraints
);

G_END_DECLS
