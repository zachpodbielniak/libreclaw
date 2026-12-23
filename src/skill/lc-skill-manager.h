/*
 * lc-skill-manager.h - Manager for skill files with live reload
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcSkillManager scans a directory for skill files (.md or .org),
 * parses them,
 * and watches for changes using GFileMonitor. When a message is
 * received, matching skills' content is returned for injection into
 * the AI prompt.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_SKILL_MANAGER (lc_skill_manager_get_type())
G_DECLARE_FINAL_TYPE(LcSkillManager, lc_skill_manager, LC, SKILL_MANAGER, GObject)

/**
 * lc_skill_manager_new:
 * @skills_dir: the directory to scan for skill files (.md or .org)
 *
 * Creates a new skill manager. Scans the directory immediately and
 * starts watching for changes.
 *
 * Returns: (transfer full): a new #LcSkillManager
 */
LcSkillManager *
lc_skill_manager_new(const gchar *skills_dir);

/**
 * lc_skill_manager_scan:
 * @self: an #LcSkillManager
 *
 * Re-scans the skills directory, loading new files and removing
 * deleted ones.  Reads the disk on the calling thread, which must be
 * the one the manager is used from: the list is not locked.  A file
 * change is picked up without this, read on a worker and swapped in on
 * the main context the manager was used on.
 */
void
lc_skill_manager_scan(LcSkillManager *self);

/**
 * lc_skill_manager_get_skill_count:
 * @self: an #LcSkillManager
 *
 * Returns the number of loaded skills.
 *
 * Returns: the skill count
 */
guint
lc_skill_manager_get_skill_count(LcSkillManager *self);

/**
 * lc_skill_manager_match:
 * @self: an #LcSkillManager
 * @body: the message body to match against
 *
 * Checks all loaded skills for trigger keyword matches against @body.
 * Returns concatenated content of all matching skills, each preceded
 * by a "# Skill: name" header. Returns %NULL if no skills match.
 *
 * Returns: (transfer full) (nullable): matched skill content, or %NULL
 */
gchar *
lc_skill_manager_match(LcSkillManager *self, const gchar *body);

/**
 * lc_skill_manager_match_full:
 * @self: an #LcSkillManager
 * @body: the inbound message body
 * @out_matched: (out) (optional) (transfer container) (element-type LcSkill):
 *   the skills that fired, in match order.  The array borrows its
 *   elements from the manager, so it must not outlive a rescan.
 *
 * Like lc_skill_manager_match(), but also reports *which* skills
 * matched so the activation can be recorded.  lc_skill_manager_match()
 * discards that, which is why skill runs could not be logged before.
 *
 * Returns: (transfer full) (nullable): the concatenated skill content
 *   to prepend, or %NULL when nothing matched
 *
 * Since: 0.24.0
 */
gchar *
lc_skill_manager_match_full(LcSkillManager  *self,
                            const gchar     *body,
                            GPtrArray      **out_matched);

/**
 * lc_skill_manager_get_skills:
 * @self: an #LcSkillManager
 *
 * Returns: (transfer none) (element-type LcSkill): every loaded skill.
 *   Borrowed from the manager and invalidated by a rescan.
 *
 * Since: 0.24.0
 */
GPtrArray *
lc_skill_manager_get_skills(LcSkillManager *self);

/**
 * lc_skill_manager_get_skill_by_name:
 * @self: an #LcSkillManager
 * @name: the skill name from its frontmatter, matched case-insensitively
 *
 * Returns: (transfer none) (nullable): the skill, or %NULL
 *
 * Since: 0.24.0
 */
const LcSkill *
lc_skill_manager_get_skill_by_name(LcSkillManager *self,
                                   const gchar    *name);

G_END_DECLS
