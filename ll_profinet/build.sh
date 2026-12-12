#!/bin/bash
# Copyright 2026 by Frobenius Norm LLC 2026-08-22
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Builds the GPLv3 PROFINET daemon side: p-net core + osal + our pnal port.
# Produces libprofinet.a and a link-proof binary that calls pnet_init().
#
# NOTHING BUILT HERE MAY BE LINKED INTO liblamblisp.a.  See README.md.
# w3_make_release_one aborts if p-net symbols ever reach a shipped package.
#
# The public p-net drop has NO CMakeLists, so this script IS the build.
#
# Usage:  w3_profinet/build.sh [srcdir]      (default: ./extern)
#   srcdir must contain  p-net/  and  osal/  cloned from:
#     git clone --depth 1 https://github.com/rtlabs-com/p-net.git
#     git clone --depth 1 https://github.com/rtlabs-com/osal.git
set -eu

HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="${1:-${HERE}/extern}"
# ABSOLUTE, ALWAYS.  A relative srcdir used to poison the object NAMES: `$f` became
# `./pn_fetch/p-net/src/common/pf_dcp.c`, the name is the path with `/`->`_`, so the
# object was `._pn_fetch_..._pf_dcp.o` -- a DOTFILE, which `obj/*.o` does not match.
# Every file compiled, nothing errored, and `ar` archived ONE object of 35; the only
# symptom was `undefined reference to pnet_init` at the link, pointing at the daemon
# rather than at the archive.  Measured on aarch64 with `./pn_fetch` while the x86
# run passed an absolute path and was clean.  [B1269]
if [ -d "${SRC}" ]; then SRC="$(cd "${SRC}" && pwd)"; fi
OUT="${HERE}/build"
PNAL="${HERE}/pnal"

[ -d "${SRC}/p-net" ] || { echo "build.sh: no ${SRC}/p-net -- clone it (see header)"; exit 1; }
[ -d "${SRC}/osal" ]  || { echo "build.sh: no ${SRC}/osal -- clone it (see header)";  exit 1; }

mkdir -p "${OUT}/obj" "${OUT}/gen"

# WHICH REVISION IS IN ${SRC} IS `fetch.sh`'S DECISION, NOT THIS SCRIPT'S.  [B1269]
# This script used to carry the pinned shas and refuse anything else; that put the
# same two revisions in two files.  `fetch.sh` holds them (in `pnet.pins`), tries
# upstream's LATEST first and falls back to the known-good pair, and it decides that
# by RUNNING THIS SCRIPT -- so the compatibility checks below are the predicate the
# fallback turns on, and must fail loudly rather than warn.
# -- GENERATE THE OPTION HEADER FROM UPSTREAM'S OWN TEMPLATE -------------------
# [B1269] This used to `cp` a hand-written `pnal/pnet_options.h.example`, a full COPY
# of the header that had to track every option upstream added, removed or renamed --
# and silently did not: measured against p-net 67301c5 it was missing 6 of the
# template's placeholders, missing 7 option macros the sources `#if` on, carried ~5
# defines upstream no longer has, and defined PNET_MAX_AR, which upstream now DERIVES
# in pnet_api.h.  Now the SHAPE comes from upstream's pinned `pnet_options.h.in` and
# only the NUMBERS are ours (`pnal/pnet_options.values`), so a new upstream option
# cannot be missed -- it survives substitution as `@NAME@` and is refused below.
# README.md has the two values with hard ceilings (ALARM_PAYLOAD <= 1408,
# DIAG_MANUF <= 1396).
_vals="${PNAL}/pnet_options.values"
[ -f "${_vals}" ] || { echo "build.sh: no ${_vals}" >&2; exit 1; }
# The template speaks TWO dialects and both must be handled, which is the thing that
# was not obvious: `@NAME@` placeholders for sizes and log levels, and
# `#cmakedefine01 NAME` for the 15 feature options.  A `#cmakedefine01` left alone is
# not an undefined macro -- it is an INVALID PREPROCESSING DIRECTIVE, so it fails at
# the first p-net source that includes the header rather than where the value is
# missing.  (This is how the first cut of this fix was caught: it substituted only
# placeholders and believed the options came from CMake `-D`.)
awk -v valfile="${_vals}" '
BEGIN { while ((getline ln < valfile) > 0) {
            sub(/#.*/, "", ln); gsub(/[ \t]/, "", ln)
            if (ln == "") continue
            e = index(ln, "="); if (e == 0) continue
            val[substr(ln, 1, e-1)] = substr(ln, e+1) } }
/^#cmakedefine01[ \t]/ {
      nm = $2
      if (nm in val) { printf "#define %s %s\n", nm, val[nm] }
      else           { printf "#cmakedefine01 %s\n", nm }      # left for the check below
      next }
/^#cmakedefine[ \t]/ {
      nm = $2
      if (nm in val && val[nm] != "0") { printf "#define %s %s\n", nm, val[nm] }
      else if (nm in val)              { printf "/* #undef %s */\n", nm }
      else                             { printf "#cmakedefine %s\n", nm }
      next }
{ while (match($0, /@[A-Z_0-9]+@/)) {
      nm = substr($0, RSTART+1, RLENGTH-2)
      if (!(nm in val)) break
      $0 = substr($0, 1, RSTART-1) val[nm] substr($0, RSTART+RLENGTH) }
  print }
' "${SRC}/p-net/pnet_options.h.in" > "${OUT}/gen/pnet_options.body"

# Values for names the template does NOT mention at all -- today the two LAN9662
# driver options, which p-net's sources test for but its template leaves to the
# driver's own build.  Emitted FIRST so the template's own `#if` checks see them.
_tmplnames="$( { grep -oE '@[A-Z_0-9]+@' "${SRC}/p-net/pnet_options.h.in" | tr -d '@'
                 awk '/^#cmakedefine/ { print $2 }' "${SRC}/p-net/pnet_options.h.in"; } | sort -u )"
{
    echo "/* generated by build.sh from pnal/pnet_options.values -- do not edit */"
    awk -v known="${_tmplnames}" '
      BEGIN { n = split(known, a, "\n"); for (i = 1; i <= n; i++) kn[a[i]] = 1 }
      { sub(/#.*/, ""); gsub(/[ \t]/, "")
        if ($0 == "") next
        e = index($0, "="); if (e == 0) next
        k = substr($0, 1, e-1)
        # ONLY the option family.  A SIZE the template does not ask for must NOT be
        # emitted: PNET_MAX_AR is a setting at the known-good revision and a DERIVED
        # macro at the upstream tip, where pnet_api.h defines it as IO_AR + DA_AR, so
        # emitting it there redefines a macro we do not own.  No apostrophes in this
        # comment: it sits inside a single-quoted awk program, and one ends it.  [B1269]
        if (!(k in kn) && k ~ /^(PNET_OPTION_|PNET_USE_)/) printf "#define %s %s\n", k, substr($0, e+1) }' "${_vals}"
    cat "${OUT}/gen/pnet_options.body"
} > "${OUT}/gen/pnet_options.h"
rm -f "${OUT}/gen/pnet_options.body"

# REFUSE on anything the template asked for that the values file did not answer --
# in EITHER dialect.  That IS upstream having added or renamed an option.
_left="$( { grep -oE '@[A-Z_0-9]+@' "${OUT}/gen/pnet_options.h" | tr -d '@'
            awk '/^#cmakedefine/ { print $2 }' "${OUT}/gen/pnet_options.h"; } | sort -u | tr '\n' ' ' )"
if [ -n "${_left}" ]; then
    echo "build.sh: upstream's pnet_options.h.in asks for options this build has no value for:" >&2
    echo "build.sh:   ${_left}" >&2
    echo "build.sh: add them to ${_vals} -- see [B1269].  Refusing rather than compiling:" >&2
    echo "build.sh: an unsubstituted placeholder is a stray identifier and a surviving" >&2
    echo "build.sh: #cmakedefine is an invalid directive, both reported far from the cause." >&2
    exit 1
fi
# REFUSE on a value given in final-macro form instead of placeholder form: the template
# writes (LOG_STATE_@PNET_LOG@), so `PNET_LOG=(LOG_STATE_ON)` yields LOG_STATE_(LOG_STATE_ON).
if grep -qE 'LOG_(STATE|LEVEL)_\(' "${OUT}/gen/pnet_options.h"; then
    echo "build.sh: a log value in ${_vals} is in final-macro form, not placeholder form" >&2
    grep -nE 'LOG_(STATE|LEVEL)_\(' "${OUT}/gen/pnet_options.h" | head -3 >&2
    echo "build.sh: write e.g. PNET_LOG=ON, not PNET_LOG=(LOG_STATE_ON)  [B1269]" >&2
    exit 1
fi
# REPORT an option the SOURCES test for that nothing defines.  Not fatal: undefined is
# a legal 0 and this predicate reads comments too, so it is a worklist, not a verdict.
_undef=""
for _o in $(grep -rhoE 'PNET_(OPTION|USE)_[A-Z_0-9]+' "${SRC}/p-net/src" "${SRC}/p-net/include" 2>/dev/null | sort -u); do
    grep -q "define ${_o}" "${OUT}/gen/pnet_options.h" || _undef="${_undef} ${_o}"
done
[ -n "${_undef}" ] && echo "build.sh: NOTE these options are referenced by p-net and defined nowhere (so 0):${_undef}" >&2
# #cmakedefine must become a real #define, not survive as a directive.
sed -e 's/@[A-Za-z_]*@/1/g' \
    -e 's/^#cmakedefine01 \([A-Za-z_][A-Za-z0-9_]*\)/#define \1 0/' \
    -e 's/^#cmakedefine \([A-Za-z_][A-Za-z0-9_]*\)/#define \1/' \
    "${SRC}/p-net/pnet_version.h.in" > "${OUT}/gen/pnet_version.h"
cat > "${OUT}/gen/pnet_export.h" <<'HDR'
#ifndef PNET_EXPORT_H
#define PNET_EXPORT_H
#define PNET_EXPORT
#define PNET_NO_EXPORT
#endif
HDR

INC="-I ${SRC}/p-net/include -I ${SRC}/p-net/src -I ${SRC}/p-net/src/common"
INC="${INC} -I ${SRC}/p-net/src/device -I ${SRC}/p-net/src/drivers -I ${OUT}/gen"
INC="${INC} -I ${SRC}/osal/include -I ${SRC}/osal/src/linux -I ${SRC}/osal/src/linux/sys -I ${PNAL}"

rm -f "${OUT}/obj"/*.o
# -- SOURCES WHOSE FEATURE IS OFF ARE NOT COMPILED, DERIVED FROM THE OPTION VALUES.
# Upstream's CMake drops these files when the option is 0; this script globs the
# source directories, so it has to do the same.  It used to exclude exactly one file
# by a hand-written `grep -v pf_snmp.c`, and [B1269] is what that costs: upstream
# added MRP, the glob picked `pf_mrp.c` up, and with PNET_OPTION_MRP=0 the fields it
# uses are not in the struct -- 20+ errors of the form "pf_port_t has no member named
# mrp", which read as a broken checkout rather than as a file that should not be in
# the build at all.  Keyed off the SAME values file the option header comes from, so
# the two cannot disagree.
#   PNET_OPTION_SNMP  pf_snmp.c   SNMP/LLDP-MIB, Conformance Class B; CC-A omits it
#   PNET_OPTION_MRP   pf_mrp.c    ring redundancy; needs 2 physical ports, we declare 1
#   PNET_OPTION_SR    pf_cmsrl.c  system redundancy (AR sets); off, so pf_ar_t has
#                                 no ar_set/cmsrl members for it to use
_skip=""
for _pair in PNET_OPTION_SNMP:pf_snmp.c PNET_OPTION_MRP:pf_mrp.c PNET_OPTION_SR:pf_cmsrl.c; do
    _opt="${_pair%%:*}"; _file="${_pair##*:}"
    if grep -qE "^[[:space:]]*#define ${_opt}[[:space:]]+1([[:space:]]|$)" "${OUT}/gen/pnet_options.h"; then
        continue
    fi
    [ -e "${SRC}/p-net/src/common/${_file}" ] || [ -e "${SRC}/p-net/src/device/${_file}" ] || continue
    _skip="${_skip}${_skip:+|}${_file}"
done
if [ -n "${_skip}" ]; then
    echo "build.sh: not compiling (feature off): $(printf '%s' "${_skip}" | tr '|' ' ')" >&2
    _filter="grep -vE ${_skip}"
else
    _filter=cat
fi
_want=0
for f in $(ls "${SRC}"/p-net/src/common/*.c "${SRC}"/p-net/src/device/*.c | ${_filter}) \
         "${SRC}"/osal/src/linux/osal.c "${SRC}"/osal/src/linux/osal_log.c \
         "${PNAL}/pnal_linux.c"; do
    # Leading dots stripped as well as the SRC normalisation above: belt and braces,
    # because a hidden object is invisible to every later step including the count.
    o="${OUT}/obj/$(echo "$f" | tr '/' '_' | sed -e 's/^[._]*//' -e 's/\.c$/.o/')"
    if ! gcc -c -std=gnu99 -O2 -Wall ${INC} "$f" -o "$o"; then
        echo "build.sh: FAILED to compile ${f} -- stopping" >&2
        exit 1
    fi
    _want=$((_want + 1))
done
# THE ARCHIVE MUST HOLD EVERY OBJECT THAT WAS COMPILED.  Counted, not assumed: a
# partially-populated archive links with "undefined reference" errors that name the
# CALLER, so the reader looks at the daemon and not at the library.  [B1269], and the
# same shape as [B1232] -- an archiver that produces a bad library without saying so.
_got=$(ls -1 "${OUT}/obj"/*.o 2>/dev/null | wc -l)
if [ "${_got}" -ne "${_want}" ]; then
    echo "build.sh: compiled ${_want} objects but only ${_got} are in ${OUT}/obj -- refusing" >&2
    echo "build.sh: (an object whose name begins with a dot is invisible to obj/*.o)" >&2
    exit 1
fi
if [ "${_got}" -lt 10 ]; then
    echo "build.sh: only ${_got} objects -- p-net has ~35 sources, so this is not a build" >&2
    exit 1
fi
# REMOVE IT FIRST.  `ar rcs` REPLACES the members it is given and KEEPS every other
# member already in the archive, so an archive from an earlier run keeps objects whose
# names no longer match -- including objects built from a DIFFERENT upstream revision,
# which is exactly what fetch.sh does when it falls back.  Caught by the archive being
# 1,037,350 bytes while the count said 37 objects (a clean build is 518,778).  [B1269]
rm -f "${OUT}/libprofinet.a"
ar rcs "${OUT}/libprofinet.a" "${OUT}/obj"/*.o
_members=$(ar t "${OUT}/libprofinet.a" | wc -l)
if [ "${_members}" -ne "${_got}" ]; then
    echo "build.sh: archive holds ${_members} members but ${_got} objects were built -- refusing" >&2
    exit 1
fi
echo "build.sh: ${OUT}/libprofinet.a  (${_got} objects)"

# The daemon itself.  -I ../src for ll_vm_profinet_ipc.h: the IPC protocol
# header is shared with the LambLisp side and is NOT GPLv3 -- it is the
# interface definition, which is exactly what the p-net licence carve-out
# contemplates.  No p-net header is visible from the LambLisp side.
if [ -f "${HERE}/pnd_main.c" ]; then
    gcc -std=gnu99 ${INC} -I "${HERE}/../src" "${HERE}/pnd_main.c" \
        "${OUT}/libprofinet.a" -lpthread -lrt -o "${OUT}/pnd"
    echo "build.sh: ${OUT}/pnd -- the daemon"
fi

if [ -f "${HERE}/linktest.c" ]; then
    gcc -std=gnu99 ${INC} "${HERE}/linktest.c" "${OUT}/libprofinet.a" \
        -lpthread -lrt -o "${OUT}/linktest"
    echo "build.sh: ${OUT}/linktest -- run it to call pnet_init()"
    echo "build.sh: raw Ethernet needs CAP_NET_RAW:"
    echo "          sudo setcap cap_net_raw+ep ${OUT}/linktest"
fi
