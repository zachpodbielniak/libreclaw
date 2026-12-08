/*
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#pragma once

#ifndef __GI_SCANNER__

#include <glib.h>

G_BEGIN_DECLS

G_GNUC_INTERNAL
gint64 lc_db_token_usage_step(gint64 previous_total, gint64 total);

G_GNUC_INTERNAL
void lc_db_token_usage_restate_totals(GPtrArray  *rows,
                                      GHashTable *cli_sessions);

G_END_DECLS

#endif
