#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# test-matrix-forget.sh - `libreclaw matrix-forget` deletes one agent's
# Matrix encryption state and nothing else (VENTURE #467).
#
# Deleting an agent must delete <state_dir>/agents/<agent>/matrix: its
# device keys, room keys and root key.  libreclaw has no agent deletion of
# its own and an embedding host cannot link the crypto state, so the
# executable (MATRIX_GLIB=1) does it.  This checks that without --yes
# nothing is deleted, that with it the agent's directory is gone, and that
# another agent's directory beside it is left alone.
#
# Usage: test-matrix-forget.sh <path to the libreclaw executable>

set -euo pipefail

usage () {
    echo 'Usage: test-matrix-forget.sh <libreclaw executable>'
    echo ''
    echo 'Fails unless "libreclaw matrix-forget" deletes exactly the'
    echo 'configured agent'"'"'s Matrix crypto state, and only with --yes.'
    echo ''
    echo 'Example: bash tests/test-matrix-forget.sh build/release/libreclaw'
}

if [[ $# -ne 1 ]]
then
    usage >&2
    exit 2
fi

case "${1}" in
    -h|--help)
        usage
        exit 0
        ;;
    --license)
        echo 'AGPL-3.0-or-later'
        exit 0
        ;;
esac

bin="${1}"

if [[ ! -x "${bin}" ]]
then
    echo "test-matrix-forget: ${bin} is not an executable" >&2
    exit 1
fi

tmp=$(mktemp -d "${TMPDIR:-/tmp}/lc-forget-XXXXXX")
trap 'rm -rf "${tmp}"' EXIT

fail () {
    echo "test-matrix-forget: FAIL: ${1}" >&2
    exit 1
}

# Two agents' state under one root; the config names the first.
state="${tmp}/state"
for agent in forgetme keepme
do
    mkdir -p "${state}/agents/${agent}/matrix/secrets"
    head -c 32 /dev/urandom > "${state}/agents/${agent}/matrix/store.key"
    chmod 0700 "${state}/agents/${agent}/matrix" "${state}/agents/${agent}/matrix/secrets"
    chmod 0600 "${state}/agents/${agent}/matrix/store.key"
    echo 'not really a store' > "${state}/agents/${agent}/matrix/store.db"
done

cat > "${tmp}/config.yaml" <<EOF
agent:
  name: forgetme
ai:
  model: sonnet
session:
  persist_dir: ${state}
EOF

# HOME away from the real one, as every other test.
export HOME="${tmp}/home"
mkdir -p "${HOME}"

# Without --yes: says what it would delete, deletes nothing, fails.
if out=$("${bin}" matrix-forget -c "${tmp}/config.yaml" 2>&1)
then
    fail "matrix-forget without --yes succeeded: ${out}"
fi
[[ "${out}" == *"${state}/agents/forgetme/matrix"* ]] \
    || fail "the dry run did not name the directory: ${out}"
[[ -f "${state}/agents/forgetme/matrix/store.key" ]] \
    || fail "the dry run deleted the state"

# With --yes: the agent's state is gone, the other agent's is not.
out=$("${bin}" matrix-forget -c "${tmp}/config.yaml" --yes 2>&1) \
    || fail "matrix-forget --yes failed: ${out}"
[[ ! -e "${state}/agents/forgetme" ]] \
    || fail "the agent's state is still there: $(find "${state}/agents/forgetme")"
[[ -f "${state}/agents/keepme/matrix/store.key" ]] \
    || fail "another agent's state was deleted"

# Again: nothing left to delete is not an error.
out=$("${bin}" matrix-forget -c "${tmp}/config.yaml" --yes 2>&1) \
    || fail "a second matrix-forget --yes failed: ${out}"

echo "test-matrix-forget: ok"
