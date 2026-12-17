#!/bin/bash
# Copyright 2026 by Frobenius Norm LLC 2026-12-09
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Fetches the GPLv3 PROFINET stack this daemon needs, and builds it.
#
# Usage:  ./fetch.sh [srcdir]            (default: ./extern)
#         ./fetch.sh --known-good [srcdir]   skip the attempt at the latest
#         ./fetch.sh --fetch-only [srcdir]   clone/checkout, do not build
#
# IT TRIES UPSTREAM'S LATEST, THEN FALLS BACK TO A KNOWN-GOOD PAIR.  The revisions
# are in `pnet.pins`.  p-net and osal are other people's repositories and their
# option set moves: the latest is what a customer should get while it works, and the
# known-good pair is what this pnal port was written against.
#
# THE FALLBACK IS DECIDED BY BUILDING, NOT BY INSPECTION, and that is the point.
# `build.sh` refuses when upstream asks for an option value this tree has none for,
# and the compiler refuses when the API has moved underneath the port -- so "does the
# latest work" is answered by running it, not by a version comparison that cannot see
# a renamed struct field.  [B1269]
#
# WHY THIS SCRIPT EXISTS AT ALL.  The README used to carry two `git clone` commands
# for a human to copy.  They had no revision, so every customer got whatever upstream
# pushed that morning; when rt-labs split PNET_MAX_AR into PNET_MAX_IO_AR and
# PNET_MAX_DA_AR on 2026-11-24, the shipped recipe stopped working for everyone and
# nothing in this tree had changed.  A list of commands cannot carry a fallback,
# cannot check what it got, and cannot be fixed for a customer who already ran it.
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
ONLY_KNOWN_GOOD=0
FETCH_ONLY=0
while [ $# -gt 0 ]; do
    case "$1" in
        --known-good) ONLY_KNOWN_GOOD=1; shift ;;
        --fetch-only) FETCH_ONLY=1; shift ;;
        -h|--help)    sed -n '5,12p' "$0"; exit 0 ;;
        *)            break ;;
    esac
done
SRC="${1:-${HERE}/extern}"

PINS="${HERE}/pnet.pins"
[ -f "${PINS}" ] || { echo "fetch.sh: no ${PINS}" >&2; exit 1; }
# shellcheck disable=SC1090
. "${PINS}"

mkdir -p "${SRC}" || exit 1

# -- clone once, FULL (not --depth 1): a shallow clone cannot check out a sha, which
# -- is the whole mechanism the fallback needs.
for r in p-net osal; do
    case "${r}" in p-net) url="${PNET_URL}";; osal) url="${OSAL_URL}";; esac
    if [ -d "${SRC}/${r}/.git" ]; then
        echo "fetch.sh: updating ${SRC}/${r}"
        git -C "${SRC}/${r}" fetch -q --all --tags || { echo "fetch.sh: fetch of ${r} FAILED" >&2; exit 1; }
    else
        echo "fetch.sh: cloning ${url} -> ${SRC}/${r}"
        git clone -q "${url}" "${SRC}/${r}" || { echo "fetch.sh: clone of ${r} FAILED" >&2; exit 1; }
    fi
done

_checkout() {    # $1=pnet rev  $2=osal rev
    git -C "${SRC}/p-net" -c advice.detachedHead=false checkout -q "$1" 2>/dev/null \
      || { echo "fetch.sh: cannot check out p-net $1" >&2; return 1; }
    git -C "${SRC}/osal"  -c advice.detachedHead=false checkout -q "$2" 2>/dev/null \
      || { echo "fetch.sh: cannot check out osal $2" >&2; return 1; }
    return 0
}
_report() {
    printf 'fetch.sh:   p-net %s  (%s)\n' \
        "$(git -C "${SRC}/p-net" rev-parse --short HEAD)" "$(git -C "${SRC}/p-net" log -1 --format=%ad --date=short)"
    printf 'fetch.sh:   osal  %s  (%s)\n' \
        "$(git -C "${SRC}/osal" rev-parse --short HEAD)"  "$(git -C "${SRC}/osal"  log -1 --format=%ad --date=short)"
}

# Return codes are DISTINCT on purpose: 2 = could not even check the revision out,
# 1 = checked out and did not build.  Collapsing them let the script print "the
# latest does not build" about code it had never compiled, because `origin/main` does
# not exist in either repository.  A fallback that cannot say WHY it fell back is a
# fallback that will eventually lie about upstream.  [B1269]
_try() {         # $1=label  $2=pnet rev  $3=osal rev  -> 0 builds, 1 build failed, 2 no such rev
    _checkout "$2" "$3" || return 2
    echo "fetch.sh: trying ${1}:"
    _report
    if [ "${FETCH_ONLY}" = 1 ]; then return 0; fi
    local log="${HERE}/build/fetch-${1}.log"
    mkdir -p "${HERE}/build"
    if bash "${HERE}/build.sh" "${SRC}" > "${log}" 2>&1; then
        echo "fetch.sh: ${1} BUILDS -- log ${log}"
        return 0
    fi
    echo "fetch.sh: ${1} does NOT build (see ${log}); first refusals and errors:" >&2
    grep -aE '^build\.sh:|error:' "${log}" | head -6 | sed 's/^/    /' >&2
    return 1
}

rc=1
latest_why=""
if [ "${ONLY_KNOWN_GOOD}" = 0 ]; then
    _try latest "origin/${PNET_LATEST}" "origin/${OSAL_LATEST}"
    case "$?" in
        0) rc=0; used=latest ;;
        2) latest_why="could not be checked out" ;;
        *) latest_why="does not build against this port" ;;
    esac
fi
if [ "${rc}" != 0 ]; then
    [ "${ONLY_KNOWN_GOOD}" = 0 ] && echo "fetch.sh: falling back to the known-good pair" >&2
    if _try known-good "${PNET_KNOWN_GOOD}" "${OSAL_KNOWN_GOOD}"; then rc=0; used=known-good; fi
fi

if [ "${rc}" != 0 ]; then
    echo "fetch.sh: NEITHER the latest nor the known-good pair builds -- not usable" >&2
    echo "fetch.sh: both logs are in ${HERE}/build/.  This is a defect in THIS tree," >&2
    echo "fetch.sh: not in your setup: please report it with those two logs." >&2
    exit 1
fi

echo "fetch.sh: using ${used}"
_report
if [ "${used}" = known-good ] && [ "${ONLY_KNOWN_GOOD}" = 0 ] && [ "${FETCH_ONLY}" = 0 ]; then
    echo "fetch.sh: NOTE the latest upstream ${latest_why}." >&2
    echo "fetch.sh: the daemon you have is good; see [B1269]." >&2
fi
exit 0
