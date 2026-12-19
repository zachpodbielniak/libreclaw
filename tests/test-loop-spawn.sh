#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026
#
# test-loop-spawn.sh - Nothing forks a child from the main loop's files
#
# VENTURE #596: a config `commands:` shell_command was started with
# g_subprocess_new() inside the inbound handler.  That call forks and
# execs before it returns -- and on the fork+exec path it waits for the
# exec to report -- so the wait was every channel's, every timer's and
# the API's.  #712 found g_spawn_sync() on the same path (post_receive
# hooks).  Every child LcApp and the dashboard start is now started on a
# worker by lc_spawn_communicate_utf8_async() (util/lc-spawn.h), and the
# hooks run on workers through lc_hooks_run_async().
#
# lc-app.c and the dashboard are the files whose functions run on the
# loop; a worker function in them that has to spawn calls a blocking
# helper elsewhere (lc_hooks_run(), the TTS and STT providers).  So a
# direct spawn here is a spawn on the loop, and no unit test can see a
# call site that drifted back: the heartbeat tests exercise the paths
# that exist today.

set -eu

root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
bad=0

# Comments name the old calls on purpose; strip them first.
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
        | grep -nE '\bg_(subprocess_newv?|subprocess_launcher_spawnv?|spawn_(sync|async[a-z_]*|command_line_(sync|async)))[[:space:]]*\(' \
        || true)

    if [ -n "${hits}" ]
    then
        printf 'loop-spawn: %s\n' "${file}" >&2
        printf '%s\n' "${hits}" | sed 's/^/loop-spawn:   /' >&2
        bad=1
    fi
done < <(find "${root}/src/core/lc-app.c" "${root}/src/dashboard" -name '*.c' | sort)

if [ "${bad}" -ne 0 ]
then
    cat >&2 <<'EOF'
loop-spawn: FAILED
loop-spawn: start the child with lc_spawn_communicate_utf8_async()
loop-spawn: (util/lc-spawn.h), which forks on a worker and communicates
loop-spawn: from the caller's context with the caller's own callback.
EOF
    exit 1
fi

echo "loop-spawn: OK (no child forked on the main loop)"
