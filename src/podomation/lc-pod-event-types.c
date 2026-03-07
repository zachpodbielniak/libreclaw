/*
 * lc-pod-event-types.c - GType registration for podomation event types
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* LcPodVerdict enum GType                                             */
/* ------------------------------------------------------------------ */

GType
lc_pod_verdict_get_type(void)
{
	static gsize g_define_type_id__volatile = 0;

	if (g_once_init_enter(&g_define_type_id__volatile)) {
		static const GEnumValue values[] = {
			{ LC_POD_VERDICT_ALLOW,  "LC_POD_VERDICT_ALLOW",  "allow"  },
			{ LC_POD_VERDICT_BLOCK,  "LC_POD_VERDICT_BLOCK",  "block"  },
			{ LC_POD_VERDICT_MODIFY, "LC_POD_VERDICT_MODIFY", "modify" },
			{ 0, NULL, NULL }
		};
		GType id;

		id = g_enum_register_static("LcPodVerdict", values);
		g_once_init_leave(&g_define_type_id__volatile, id);
	}

	return g_define_type_id__volatile;
}

/* ------------------------------------------------------------------ */
/* LcPodInterceptCtx boxed type                                        */
/* ------------------------------------------------------------------ */

LcPodInterceptCtx *
lc_pod_intercept_ctx_new(void)
{
	LcPodInterceptCtx *ctx;

	ctx = g_slice_new0(LcPodInterceptCtx);
	ctx->verdict       = LC_POD_VERDICT_ALLOW;
	ctx->modified_body = NULL;
	ctx->block_reason  = NULL;

	return ctx;
}

LcPodInterceptCtx *
lc_pod_intercept_ctx_copy(const LcPodInterceptCtx *ctx)
{
	LcPodInterceptCtx *copy;

	if (ctx == NULL)
		return NULL;

	copy = g_slice_new0(LcPodInterceptCtx);
	copy->verdict       = ctx->verdict;
	copy->modified_body = g_strdup(ctx->modified_body);
	copy->block_reason  = g_strdup(ctx->block_reason);

	return copy;
}

void
lc_pod_intercept_ctx_free(LcPodInterceptCtx *ctx)
{
	if (ctx == NULL)
		return;

	g_free(ctx->modified_body);
	g_free(ctx->block_reason);
	g_slice_free(LcPodInterceptCtx, ctx);
}

G_DEFINE_BOXED_TYPE(LcPodInterceptCtx,
                    lc_pod_intercept_ctx,
                    lc_pod_intercept_ctx_copy,
                    lc_pod_intercept_ctx_free)
