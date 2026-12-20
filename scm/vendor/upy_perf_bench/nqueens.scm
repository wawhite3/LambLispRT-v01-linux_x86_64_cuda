;;; ===========================================================================================
;;; DERIVED FROM THIRD-PARTY CODE, UNDER THE MIT LICENSE.  See NOTICE.md in this directory.
;;; ===========================================================================================
;;; A Scheme translation of tests/perf_bench/bm_nqueens.py from MicroPython v1.29.0.
;;; From python/pyperformance, MIT license.  Author: Collin Winter.  n_queens function: copyright
;;; 2009 Raymond Hettinger.
;;;
;;; The same procedures, data and steps as the original, one for one, except:
;;;   - Python's generators are procedures that hand each result to a procedure;
;;;   - a Python set is a list without duplicates.
;;; ===========================================================================================

;;; Upstream's own parameter for a processor of this class is 6 queens.

(define (nqb-permutations pool r yield)
  (let* ((n       (vector-length pool))
         (indices (nqb-range 0 n))
         (cycles  (nqb-range 0 r)))
    (do ((i 0 (+ i 1))) ((= i r)) (vector-set! cycles i (- n i)))
    (yield (nqb-pick pool indices r))
    (let again ()
      (let step ((i (- r 1)))
        (if (>= i 0)
            (begin
              (vector-set! cycles i (- (vector-ref cycles i) 1))
              (if (= (vector-ref cycles i) 0)
                  (let ((first (vector-ref indices i)))
                    (do ((k i (+ k 1))) ((= k (- n 1)))
                      (vector-set! indices k (vector-ref indices (+ k 1))))
                    (vector-set! indices (- n 1) first)
                    (vector-set! cycles i (- n i))
                    (step (- i 1)))
                  (let* ((j (- n (vector-ref cycles i)))
                         (t (vector-ref indices i)))
                    (vector-set! indices i (vector-ref indices j))
                    (vector-set! indices j t)
                    (yield (nqb-pick pool indices r))
                    (again)))))))))

(define (nqb-range lo hi)
  (let ((v (make-vector (- hi lo) 0)))
    (do ((i lo (+ i 1))) ((= i hi) v)
      (vector-set! v (- i lo) i))))

(define (nqb-pick pool indices r)
  (let ((v (make-vector r 0)))
    (do ((i 0 (+ i 1))) ((= i r) v)
      (vector-set! v i (vector-ref pool (vector-ref indices i))))))

;;; How many different values op gives over a solution's columns: len(set(vec[i] op i for i in cols)).
(define (nqb-distinct vec n sign)
  (let loop ((i 0) (set (list)) (count 0))
    (if (= i n)
        count
        (let ((x (+ (vector-ref vec i) (* sign i))))
          (if (memv x set)
              (loop (+ i 1) set count)
              (loop (+ i 1) (cons x set) (+ count 1)))))))

(define (nqb-n-queens queen-count yield)
  (nqb-permutations (nqb-range 0 queen-count) queen-count
    (lambda (vec)
      (if (and (= queen-count (nqb-distinct vec queen-count 1))
               (= queen-count (nqb-distinct vec queen-count -1)))
          (yield vec)))))

(define (nqb-run loops queen-count)
  (let ((res 0))
    (do ((i 0 (+ i 1))) ((= i loops) res)
      (let ((solutions (list)))
        (nqb-n-queens queen-count (lambda (vec) (set! solutions (cons vec solutions))))
        (set! res (length solutions))))))
