<!-- Copyright 2026 by Frobenius Norm LLC 2026-11-25 -->

# THIRD-PARTY SRFI REFERENCE IMPLEMENTATIONS -- NOT FROBENIUS NORM LLC WORK

Every file in this directory except this `NOTICE.md` is **third-party code**: the reference
implementations of SRFI 125 (intermediate hash tables), SRFI 126 (R6RS-based hash tables), SRFI 128
(comparators) and the R6RS hashtables layer that SRFI 126 is built on, together with their own test
suites.

**FROBENIUS NORM LLC CLAIMS NO OWNERSHIP OF THESE FILES.**  They are redistributed under the terms
their authors set, which are reproduced in `LICENSES/` and in each file's own header.

**The line `Free for non-commercial use.  Commercial use requires a license.` states OUR terms for
OUR code.  It does not appear in these files and must never be added to them.**  The full `scm/`
library ships in every customer package, so anything written here is published.

## Provenance

Retrieved 2026-11-25 from `github.com/scheme-requests-for-implementation`:

| file(s) | repository | commit | author / licence |
|---|---|---|---|
| `125.sld`, `125.body.scm` | `srfi-125` | `d80d0e9` | William D Clinger -- LicenseRef-Clinger |
| `tests/125-tables-test.sps` (was `tables-test.sps`) | `srfi-125` | `d80d0e9` | William D Clinger -- MIT |
| `126.sld`, `126.body.scm` | `srfi-126` | `aac89b3` | Taylan Kammer -- MIT |
| `tests/126-test-suite.body.scm` (was `test-suite.body.scm`) | `srfi-126` | `aac89b3` | Taylan Kammer -- MIT |
| `hashtables.sld` (was `r6rs/hashtables.sld`) | `srfi-126` | `aac89b3` | William D Clinger, Lars T Hansen, Lightship Software -- LicenseRef-Twobit-Larceny |
| `hashtables.body69.scm` (was under `r6rs/`) | `srfi-126` | `aac89b3` | SRFI 69 reference implementation, Panu Kalliokoski -- MIT |
| `hashtables.atop69.scm` (was under `r6rs/`) | `srfi-126` | `aac89b3` | William D Clinger -- LicenseRef-Clinger |
| `128.sld`, `128.body1.scm`, `128.body2.scm` | `srfi-128` | `3ec3336` | John Cowan -- MIT (`LICENSES/srfi-128-LICENSE`) |

The Twobit/Larceny licence requires that any redistribution bear its copyright notices and the
following legend, which is reproduced here as well as in `hashtables.sld`:

> The Twobit compiler and the Larceny runtime system were developed by William Clinger and Lars
> Hansen with the assistance of Lightship Software and the College of Computer Science of
> Northeastern University.  This acknowledges that Clinger et al remain the sole copyright holders
> to Twobit and Larceny and that no rights pursuant to that status are waived or conveyed.

## What was changed

**Nothing inside any file.**  Three files were renamed and the `srfi/` and `r6rs/` directories were
flattened into this one, because LambLisp's `include` resolves a bare name against the filesystem
root and the device filesystem is flat.  The test files were given a `125-`/`126-` prefix so the
two suites cannot be confused.

The glue that makes these run on LambLisp is ours and lives elsewhere:
`scm/rxrs/srfi125.scm` (the loader, plus the small `(srfi 1)`, `(srfi 27)` and `(r6rs enums)`
libraries the references import) and `scm/tests/ll_tests/srfi125-tests.scm` (the test runner).

**Nobody may edit the original notices in these files.**  They are someone else's copyright, the
same rule this tree applies to the vendored chibi and CMSIS sources.

**No warranty of any kind is offered for these files, by Frobenius Norm LLC or otherwise.**
