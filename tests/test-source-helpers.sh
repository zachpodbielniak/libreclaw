#!/usr/bin/env bash
#
# test-source-helpers.sh - Timers must go through the context-aware helpers
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# g_timeout_add(), g_timeout_add_seconds() and g_idle_add() attach to the
# global default main context, and so does g_source_attach(src, NULL).  A
# pushed thread-default does not change that -- it changes g_task_new()
# and the *_async() family and nothing else.
#
# lc_app_new_embedded() exists so a host can drive its own loop, and
# under it twenty-two timers therefore attached to a loop nobody runs:
# the matrix reconnect and sync watchdog, the email poll, the session
# reap, the cron minute tick, the delivery-queue retry, the
# clawtilla-channel reconnect, the subagent sweep and three heartbeats.
# Nothing logged, and each one looked correct in isolation.
#
# So the rule is checked rather than remembered.  A unit test cannot see
# this: it exercises lc_timeout_add() and passes whatever the call sites
# do.
#
# g_source_remove() is in the same list because it is the other half.  It
# searches the global default only, and the helpers return a token of
# their own rather than a GLib source id -- so passing one to
# g_source_remove() would critical, and passing a GLib id to
# lc_source_remove() would silently leave the timer armed.

set -eu

root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
bad=0

# Comments are stripped first.  A grep-based check that does not is a
# check that reports a violation for a paragraph explaining the rule --
# which is exactly what the two corrected comments in lc-app.c are, and
# what the accurate one in lc-session.c has always been.
#
# src/util/lc-source.c is the implementation and names them on purpose.
# Only `/*  */`, because that is the only comment form the codebase uses.
strip_comments () {
    awk '
    {
        line = $0
        out = ""

        while (length(line) > 0) {
            if (incomment) {
                p = index(line, "*/")
                if (p == 0) { line = "" }
                else { incomment = 0; line = substr(line, p + 2) }
            } else {
                p = index(line, "/*")
                if (p == 0) { out = out line; line = "" }
                else {
                    out = out substr(line, 1, p - 1)
                    incomment = 1
                    line = substr(line, p + 2)
                }
            }
        }

        print out
    }' "$@"
}

while IFS= read -r file
do
    hits=$(strip_comments "${file}" \
        | grep -nE '\bg_(timeout_add(_seconds)?(_full)?|idle_add(_full)?|source_remove)[[:space:]]*\(' \
        || true)

    if [ -n "${hits}" ]
    then
        printf 'source-helpers: %s\n' "${file}" >&2
        printf '%s\n' "${hits}" | sed 's/^/source-helpers:   /' >&2
        bad=1
    fi
done < <(find "${root}/src" -name '*.c' ! -path '*/util/lc-source.c' | sort)

if [ "${bad}" -ne 0 ]
then
    cat >&2 <<'EOF'
source-helpers: FAILED
source-helpers: use lc_timeout_add_seconds(), lc_timeout_add(),
source-helpers: lc_idle_add() and lc_source_remove() from
source-helpers: util/lc-source.h.  They read the thread-default in the
source-helpers: function that attaches the source, which is the only
source-helpers: place that cannot forget it.
source-helpers: A GSource held directly and attached with an explicit
source-helpers: context is also fine -- see lc-session.c's turn
source-helpers: watchdog -- but a bare g_timeout_add() is not.
EOF
    exit 1
fi

echo "source-helpers: OK (no timer attached to the global default by accident)"
