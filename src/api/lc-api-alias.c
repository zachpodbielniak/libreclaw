/*
 * lc-api-alias.c - Boxed type for named channel+room shortcut
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

struct _LcApiAlias {
    gchar *name;
    gchar *channel;
    gchar *room;       /* nullable */
};

G_DEFINE_BOXED_TYPE(LcApiAlias, lc_api_alias,
                    lc_api_alias_copy,
                    lc_api_alias_free)

LcApiAlias *
lc_api_alias_new(
    const gchar *name,
    const gchar *channel,
    const gchar *room
){
    LcApiAlias *a;

    g_return_val_if_fail(name != NULL, NULL);
    g_return_val_if_fail(channel != NULL, NULL);

    a = g_slice_new0(LcApiAlias);
    a->name    = g_strdup(name);
    a->channel = g_strdup(channel);
    a->room    = g_strdup(room);

    return a;
}

LcApiAlias *
lc_api_alias_copy(const LcApiAlias *alias)
{
    g_return_val_if_fail(alias != NULL, NULL);
    return lc_api_alias_new(alias->name, alias->channel, alias->room);
}

void
lc_api_alias_free(LcApiAlias *alias)
{
    if (alias == NULL)
        return;

    g_free(alias->name);
    g_free(alias->channel);
    g_free(alias->room);
    g_slice_free(LcApiAlias, alias);
}

const gchar *
lc_api_alias_get_name(const LcApiAlias *alias)
{
    g_return_val_if_fail(alias != NULL, NULL);
    return alias->name;
}

const gchar *
lc_api_alias_get_channel(const LcApiAlias *alias)
{
    g_return_val_if_fail(alias != NULL, NULL);
    return alias->channel;
}

const gchar *
lc_api_alias_get_room(const LcApiAlias *alias)
{
    g_return_val_if_fail(alias != NULL, NULL);
    return alias->room;
}
