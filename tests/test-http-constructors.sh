#!/usr/bin/env bash
#
# test-http-constructors.sh - Every SoupMessage goes through lc_http_message_new()
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# lc_http_message_new() makes the caller say whether a request carries a
# credential and refuses redirects when it does.  A bare
# soup_message_new() anywhere else is a request whose redirect behaviour
# nobody decided -- and libsoup's default is to follow, Authorization
# header, API key header and (on a 307/308) body included.  That is how a
# Matrix access token, the bridge bearer and every STT/TTS key could be
# handed to whatever host a server named in its Location.
#
# A unit test cannot see this: test-http exercises the helper and passes
# whatever the call sites do.  So the rule is checked, not remembered.
#
# What this cannot see: a message built inside a bundled dependency
# (ai-glib, podomation, mcp-glib) -- those carry their own guards -- or a
# message built by a libsoup constructor the pattern below does not name.
# tests/ is not scanned: a test talks to its own loopback server.

set -euo pipefail

root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
bad=0

# Comments are stripped first, so a paragraph explaining the rule -- as
# lc-http.h's does -- is not reported as a violation of it.  Only `/* */`,
# the only comment form the codebase uses.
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

pattern='\bsoup_message_new(_from_uri|_from_encoded_form|_from_multipart|_options_ping)?[[:space:]]*\('

while IFS= read -r file
do
    hits=$(strip_comments "${file}" | grep -nE "${pattern}" || true)

    if [[ -n "${hits}" ]]
    then
        printf 'http-constructors: %s\n' "${file#"${root}"/}" >&2
        printf '%s\n' "${hits}" | sed 's/^/http-constructors:   /' >&2
        bad=1
    fi
done < <(find "${root}/src" "${root}/clients" "${root}/plugins" \
              -name '*.[ch]' ! -path '*/util/lc-http.[ch]' | sort)

if [[ "${bad}" -ne 0 ]]
then
    cat >&2 <<'EOF'
http-constructors: FAILED
http-constructors: build the message with lc_http_message_new() from
http-constructors: util/lc-http.h and say whether it carries a credential
http-constructors: (LC_HTTP_CARRIES_CREDENTIALS refuses redirects), then
http-constructors: finish it with lc_http_send*() so a refused redirect
http-constructors: becomes an error naming where it pointed.
EOF
    exit 1
fi

# The helper must still be the one place that sets the flag; a refactor
# that drops it would leave every call site above looking compliant.
if ! grep -q 'SOUP_MESSAGE_NO_REDIRECT' "${root}/src/util/lc-http.c"
then
    echo 'http-constructors: src/util/lc-http.c no longer sets SOUP_MESSAGE_NO_REDIRECT' >&2
    exit 1
fi

echo 'http-constructors: OK (every SoupMessage decided whether it may be redirected)'
