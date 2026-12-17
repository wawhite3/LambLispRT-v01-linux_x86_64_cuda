;;; ===========================================================================================
;;; DERIVED FROM THIRD-PARTY CODE, UNDER THE MIT LICENSE.  See NOTICE.md in this directory.
;;; ===========================================================================================
;;; A Scheme translation of tests/perf_bench/bm_fannkuch.py from MicroPython v1.29.0.
;;; From python/pyperformance, MIT license.  The Computer Language Benchmarks Game.  Contributed by
;;; Sokolov Yura, modified by Tupteq.
;;;
;;; The same procedures, data and steps as the original, one for one, except:
;;;   - a Python list is a vector, and a slice assignment or insert/pop pair moves the same elements
;;;     within it.
;;; ===========================================================================================

;;; Upstream's own parameter for a processor of this class is 6.

(define (fkb-iota n start)
  (let ((v (make-vector n 0)))
    (do ((i 0 (+ i 1))) ((= i n) v)
      (vector-set! v i (+ i start)))))

;;; perm[:k + 1] = perm[k::-1]
(define (fkb-reverse! perm k)
  (let swap ((i 0) (j k))
    (if (< i j)
        (let ((t (vector-ref perm i)))
          (vector-set! perm i (vector-ref perm j))
          (vector-set! perm j t)
          (swap (+ i 1) (- j 1))))))

;;; perm1.insert(r, perm1.pop(0))
(define (fkb-rotate! perm1 r)
  (let ((first (vector-ref perm1 0)))
    (do ((i 0 (+ i 1))) ((= i r))
      (vector-set! perm1 i (vector-ref perm1 (+ i 1))))
    (vector-set! perm1 r first)))

(define (fkb-fannkuch n)
  (let ((count (fkb-iota n 1))
        (max-flips 0)
        (m (- n 1))
        (r n)
        (check 0)
        (perm1 (fkb-iota n 0)))
    (let again1 ()
      (if (< check 30)
          (set! check (+ check 1)))
      (let again ()
        (if (not (= r 1))
            (begin
              (vector-set! count (- r 1) r)
              (set! r (- r 1))
              (again))))
      (if (and (not (= (vector-ref perm1 0) 0))
               (not (= (vector-ref perm1 m) m)))
          (let ((perm (vector-copy perm1)))
            (let again ((flips-count 0) (k (vector-ref perm 0)))
              (if (not (= k 0))
                  (begin
                    (fkb-reverse! perm k)
                    (again (+ flips-count 1) (vector-ref perm 0)))
                  (if (> flips-count max-flips)
                      (set! max-flips flips-count))))))
      (let again ()
        (if (= r n)
            max-flips
            (begin
              (fkb-rotate! perm1 r)
              (vector-set! count r (- (vector-ref count r) 1))
              (if (> (vector-ref count r) 0)
                  (again1)
                  (begin
                    (set! r (+ r 1))
                    (again)))))))))
