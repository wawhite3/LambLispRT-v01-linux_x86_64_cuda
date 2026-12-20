;;; ===========================================================================================
;;; DERIVED FROM THIRD-PARTY CODE, UNDER THE MIT LICENSE.  See NOTICE.md in this directory.
;;; ===========================================================================================
;;; A Scheme translation of tests/perf_bench/bm_pidigits.py from MicroPython v1.29.0.
;;; From python/pyperformance, MIT license.  Adapted from code of The Computer Language Benchmarks
;;; Game.
;;;
;;; The same procedures, data and steps as the original, one for one, except:
;;;   - a Python tuple is a vector.
;;; ===========================================================================================

;;; Upstream's own parameter for a processor of this class is 65 digits.

(define (pdb-compose a b)
  (let ((aq (vector-ref a 0)) (ar (vector-ref a 1)) (as (vector-ref a 2)) (at (vector-ref a 3))
        (bq (vector-ref b 0)) (br (vector-ref b 1)) (bs (vector-ref b 2)) (bt (vector-ref b 3)))
    (vector (* aq bq)
            (+ (* aq br) (* ar bt))
            (+ (* as bq) (* at bs))
            (+ (* as br) (* at bt)))))

(define (pdb-extract z j)
  (let ((q (vector-ref z 0)) (r (vector-ref z 1)) (s (vector-ref z 2)) (t (vector-ref z 3)))
    (floor-quotient (+ (* q j) r) (+ (* s j) t))))

(define (pdb-gen-pi-digits n)
  (let loop ((i 0) (z (vector 1 0 0 1)) (k 1) (digs (list)))
    (if (= i n)
        (reverse digs)
        (let again ((y (pdb-extract z 3)) (z z) (k k))
          (if (not (= y (pdb-extract z 4)))
              (let ((z (pdb-compose z (vector k (+ (* 4 k) 2) 0 (+ (* 2 k) 1)))))
                (again (pdb-extract z 3) z (+ k 1)))
              (loop (+ i 1)
                    (pdb-compose (vector 10 (* -10 y) 0 1) z)
                    k
                    (cons y digs)))))))

(define (pdb-run nloop ndig)
  (let loop ((i 0) (state #f))
    (if (= i nloop)
        state
        (loop (+ i 1) (pdb-gen-pi-digits ndig)))))
