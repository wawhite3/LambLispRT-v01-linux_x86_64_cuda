;;; Copyright 2026 by Frobenius Norm LLC 2026-11-25
;;; Free for non-commercial use. Commercial use requires a license.
;;; srfi128.scm -- load SRFI 128 comparators as an R7RS library:
;;;
;;;   (load "srfi128.scm")
;;;   (import (srfi 128))
;;;
;;; The library is the third-party reference implementation in scm/vendor/srfi/ (128.sld and its
;;; two bodies), loaded unmodified -- see NOTICE.md there.  Loaded alone, its equal-hash is the
;;; reference's constant-0 fallback, which is correct and useless for hashing lists and vectors;
;;; load srfi125.scm instead, which loads (srfi 128) after (srfi 126) so it takes a real one.

(load "128.sld" 0)
