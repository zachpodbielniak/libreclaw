/*
 * lc-api-alias.h - Boxed type for named channel+room shortcut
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

#define LC_TYPE_API_ALIAS (lc_api_alias_get_type())

GType lc_api_alias_get_type(void) G_GNUC_CONST;

/**
 * lc_api_alias_new:
 * @name: short alias name (e.g. "main", "alerts")
 * @channel: channel ID (e.g. "matrix", "email")
 * @room: (nullable): room ID for room-based channels
 *
 * Creates a named shortcut for a channel+room pair.
 * All parameters are copied.
 *
 * Returns: (transfer full): a new #LcApiAlias
 */
LcApiAlias *
lc_api_alias_new(
    const gchar *name,
    const gchar *channel,
    const gchar *room
);

LcApiAlias *  lc_api_alias_copy(const LcApiAlias *alias);
void          lc_api_alias_free(LcApiAlias *alias);

const gchar * lc_api_alias_get_name(const LcApiAlias *alias);
const gchar * lc_api_alias_get_channel(const LcApiAlias *alias);
const gchar * lc_api_alias_get_room(const LcApiAlias *alias);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LcApiAlias, lc_api_alias_free)

G_END_DECLS
