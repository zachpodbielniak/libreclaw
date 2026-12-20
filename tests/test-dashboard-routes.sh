#!/usr/bin/env bash
#
# test-dashboard-routes.sh - The documented endpoint list is the real one
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# The block in data/default-config.yaml is what somebody reads before
# flipping `enabled: true` or widening `bind_address`.  It named four
# GETs -- /, /api/stats, /api/sessions, /api/audit -- while the server
# registered twenty-three routes, six of them POSTs that change
# something, one of which spawns a configured command through
# `/bin/sh -c`.  None of them checks a credential.
#
# So an operator could read that list, conclude the dashboard was a
# read-only status page, bind it to 0.0.0.0 and hand the network a
# command runner.  Every sentence in that block was true; the list was
# just four twenty-thirds of the answer.
#
# Hand-maintaining a list of something the code enumerates is the thing
# this codebase family keeps being bitten by, so it is checked rather
# than remembered.

set -eu

root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
config="${root}/data/default-config.yaml"
dashboard="${root}/src/dashboard"

# Every path the dashboard registers, from the registrations themselves.
registered=$(
    grep -ohE '(soup_server_add_handler|dash_route|htmx_router_(post|get))[[:space:]]*\([^,]+,[[:space:]]*"[^"]+"' \
         "${dashboard}"/*.c \
    | grep -oE '"[^"]+"' \
    | tr -d '"' \
    | sort -u
)

if [ -z "${registered}" ]
then
    # A check that finds nothing to compare has not passed, it has
    # stopped working -- the greps below would then agree about an empty
    # set and report OK.
    echo "dashboard-routes: found no registered routes; the grep no longer matches" >&2
    exit 1
fi

# The block, bounded at both ends.  A range that terminates on "the first
# non-comment line" runs most of the way down this file, which is
# commented-out YAML throughout -- it collected /bin/sh, /api/v1/status
# and a netmask, and reported thirty-nine phantom routes.
documented=$(
    awk '/^#   Pages \(GET\)/        { on = 1 }
         /^# This list used to name/  { on = 0 }
         on' "${config}" \
    | grep -oE '(^|[[:space:]])/[A-Za-z0-9/_-]*' \
    | sed 's/^[[:space:]]*//' \
    | sort -u
)

missing=0

for route in ${registered}
do
    if ! printf '%s\n' "${documented}" | grep -qxF "${route}"
    then
        printf 'dashboard-routes: %s is registered and not documented\n' \
               "${route}" >&2
        missing=1
    fi
done

for route in ${documented}
do
    if ! printf '%s\n' "${registered}" | grep -qxF "${route}"
    then
        printf 'dashboard-routes: %s is documented and not registered\n' \
               "${route}" >&2
        missing=1
    fi
done

if [ "${missing}" -ne 0 ]
then
    echo "dashboard-routes: FAILED" >&2
    echo "dashboard-routes: update the Endpoints block in" >&2
    echo "dashboard-routes: data/default-config.yaml.  It is what somebody" >&2
    echo "dashboard-routes: reads before widening bind_address; the writes" >&2
    echo "dashboard-routes: are guarded by a CSRF token, not a login." >&2
    exit 1
fi

printf 'dashboard-routes: OK (%s routes, documented and registered agree)\n' \
       "$(printf '%s\n' "${registered}" | wc -l)"
