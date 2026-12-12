/*
 * lc-audit-log-private.h - Library-internal LcAuditLog API.
 *
 * Not installed and not part of the GIR.  Holds the test seam for the
 * audit writer thread (VENTURE #397): a test slows every insert down and
 * watches the main loop keep running while a burst of events is
 * recorded.  Include after libreclaw.h.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_AUDIT_LOG_PRIVATE_H
#define LC_AUDIT_LOG_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/*
 * lc_audit_log_test_set_insert_delay_ms:
 * @delay_ms: how long every audit writer sleeps before each insert, or 0
 *
 * Process-wide.  Tests only.
 */
void lc_audit_log_test_set_insert_delay_ms(guint delay_ms);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_AUDIT_LOG_PRIVATE_H */
