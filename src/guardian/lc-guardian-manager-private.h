/*
 * lc-guardian-manager-private.h - Library-internal guardian manager seams
 *
 * Not installed and not part of the GIR.  Include after libreclaw.h.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_GUARDIAN_MANAGER_PRIVATE_H
#define LC_GUARDIAN_MANAGER_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/*
 * lc_guardian_manager_test_get_model_guardian:
 * @self: an #LcGuardianManager
 *
 * Test seam (VENTURE #909): the model guardian the manager would run
 * now, or %NULL when there is none.  Borrowed.
 */
gpointer lc_guardian_manager_test_get_model_guardian(LcGuardianManager *self);

/*
 * lc_guardian_manager_test_get_constraint_guardian:
 * @self: an #LcGuardianManager
 *
 * Test seam (VENTURE #909): the constraint guardian, or %NULL.
 * Borrowed.
 */
gpointer lc_guardian_manager_test_get_constraint_guardian(
    LcGuardianManager *self);

/*
 * lc_model_guardian_test_dup_system_prompt:
 * @guardian: an #LcModelGuardian
 *
 * Test seam: a copy of the prompt it classifies with now.
 */
gchar *lc_model_guardian_test_dup_system_prompt(gpointer guardian);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_GUARDIAN_MANAGER_PRIVATE_H */
