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
 * deleted ones.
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

G_END_DECLS
