#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# test-emoji-table.sh - the committed src/util/lc-emoji-table.c is what
# tools/gen-emoji-table.sh makes from data/emoji/.  Skipped (exit 0 with
# a note) when yq is not installed, since the build itself needs no yq.

set -euo pipefail

main () {
	local root
	local fresh

	root="$(CDPATH="" cd -- "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

	if ! command -v yq >/dev/null 2>&1
	then
		echo 'test-emoji-table.sh: yq not installed, skipped'
		return 0
	fi

	fresh="$(mktemp)"
	# shellcheck disable=SC2064 # expand now: fresh is fixed from here on
	trap "rm -f -- '${fresh}'" EXIT

	bash "${root}/tools/gen-emoji-table.sh" - > "${fresh}"
	if ! cmp -s "${fresh}" "${root}/src/util/lc-emoji-table.c"
	then
		echo 'test-emoji-table.sh: src/util/lc-emoji-table.c is stale; run: make emoji-table' >&2
		return 1
	fi
	echo 'test-emoji-table.sh: emoji table matches data/emoji/'
}

main "$@"
