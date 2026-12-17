;;; ===========================================================================================
;;; DERIVED FROM THIRD-PARTY CODE, UNDER THE MIT LICENSE.  See NOTICE.md in this directory.
;;; ===========================================================================================
;;; A Scheme translation of tests/perf_bench/misc_pystone.py from MicroPython v1.29.0.
;;; "PYSTONE" Benchmark Program, version Python/1.2.  Author: Reinhold P. Weicker, CACM Vol 27,
;;; No 10, 10/84, pg. 1013.  Translated from ADA to C by Rick Richardson, from C to Python by Guido
;;; van Rossum.
;;;
;;; The same procedures, data and steps as the original, one for one, except:
;;;   - a Python object is a record, and a one-character string is a character;
;;;   - TRUE and FALSE are #t and #f.
;;; ===========================================================================================

;;; Upstream's own parameter for a processor of this class is 300 loops.

(define pys-ident1 1)
(define pys-ident2 2)
(define pys-ident3 3)
(define pys-ident4 4)
(define pys-ident5 5)

(define-record-type pys-record
  (pys-make-record ptr-comp discr enum-comp int-comp string-comp)
  pys-record?
  (ptr-comp    pys-ptr-comp    pys-set-ptr-comp!)
  (discr       pys-discr       pys-set-discr!)
  (enum-comp   pys-enum-comp   pys-set-enum-comp!)
  (int-comp    pys-int-comp    pys-set-int-comp!)
  (string-comp pys-string-comp pys-set-string-comp!))

(define (pys-copy r)
  (pys-make-record (pys-ptr-comp r) (pys-discr r) (pys-enum-comp r) (pys-int-comp r)
                   (pys-string-comp r)))

(define pys-int-glob 0)
(define pys-bool-glob #f)
(define pys-char1-glob #\a)
(define pys-char2-glob #\a)
(define pys-array1-glob #f)
(define pys-array2-glob #f)
(define pys-ptr-glb #f)
(define pys-ptr-glb-next #f)

(define (pys-setup)
  (set! pys-int-glob 0)
  (set! pys-bool-glob #f)
  (set! pys-char1-glob (integer->char 0))
  (set! pys-char2-glob (integer->char 0))
  (set! pys-array1-glob (make-vector 51 0))
  (set! pys-array2-glob (make-vector 51 0))
  (do ((i 0 (+ i 1))) ((= i 51))
    (vector-set! pys-array2-glob i (vector-copy pys-array1-glob))))

(define (pys-proc0 loops)
  (set! pys-ptr-glb-next (pys-make-record #f 0 0 0 0))
  (set! pys-ptr-glb (pys-make-record #f 0 0 0 0))
  (pys-set-ptr-comp! pys-ptr-glb pys-ptr-glb-next)
  (pys-set-discr! pys-ptr-glb pys-ident1)
  (pys-set-enum-comp! pys-ptr-glb pys-ident3)
  (pys-set-int-comp! pys-ptr-glb 40)
  (pys-set-string-comp! pys-ptr-glb "DHRYSTONE PROGRAM, SOME STRING")
  (let ((string1-loc "DHRYSTONE PROGRAM, 1'ST STRING"))
    (vector-set! (vector-ref pys-array2-glob 8) 7 10)
    (do ((i 0 (+ i 1))) ((= i loops))
      (pys-proc5)
      (pys-proc4)
      (let ((int-loc1 2)
            (int-loc2 3)
            (int-loc3 0)
            (string2-loc "DHRYSTONE PROGRAM, 2'ND STRING")
            (enum-loc pys-ident2))
        (set! pys-bool-glob (not (pys-func2 string1-loc string2-loc)))
        (let again ()
          (if (< int-loc1 int-loc2)
              (begin
                (set! int-loc3 (- (* 5 int-loc1) int-loc2))
                (set! int-loc3 (pys-proc7 int-loc1 int-loc2))
                (set! int-loc1 (+ int-loc1 1))
                (again))))
        (pys-proc8 pys-array1-glob pys-array2-glob int-loc1 int-loc3)
        (set! pys-ptr-glb (pys-proc1 pys-ptr-glb))
        (let again ((char-index #\A))
          (if (char<=? char-index pys-char2-glob)
              (begin
                (if (= enum-loc (pys-func1 char-index #\C))
                    (set! enum-loc (pys-proc6 pys-ident1)))
                (again (integer->char (+ (char->integer char-index) 1))))))
        (set! int-loc3 (* int-loc2 int-loc1))
        (set! int-loc2 (quotient int-loc3 int-loc1))
        (set! int-loc2 (- (* 7 (- int-loc3 int-loc2)) int-loc1))
        (set! int-loc1 (pys-proc2 int-loc1))))))

(define (pys-proc1 ptr-par-in)
  (let ((next-record (pys-copy pys-ptr-glb)))
    (pys-set-ptr-comp! ptr-par-in next-record)
    (pys-set-int-comp! ptr-par-in 5)
    (pys-set-int-comp! next-record (pys-int-comp ptr-par-in))
    (pys-set-ptr-comp! next-record (pys-ptr-comp ptr-par-in))
    (pys-set-ptr-comp! next-record (pys-proc3 (pys-ptr-comp next-record)))
    (if (= (pys-discr next-record) pys-ident1)
        (begin
          (pys-set-int-comp! next-record 6)
          (pys-set-enum-comp! next-record (pys-proc6 (pys-enum-comp ptr-par-in)))
          (pys-set-ptr-comp! next-record (pys-ptr-comp pys-ptr-glb))
          (pys-set-int-comp! next-record (pys-proc7 (pys-int-comp next-record) 10)))
        (set! ptr-par-in (pys-copy next-record)))
    (pys-set-ptr-comp! next-record #f)
    ptr-par-in))

(define (pys-proc2 int-par-io)
  (let again ((int-loc (+ int-par-io 10)) (enum-loc 0))
    (if (char=? pys-char1-glob #\A)
        (begin
          (set! int-loc (- int-loc 1))
          (set! int-par-io (- int-loc pys-int-glob))
          (set! enum-loc pys-ident1)))
    (if (= enum-loc pys-ident1)
        int-par-io
        (again int-loc enum-loc))))

(define (pys-proc3 ptr-par-out)
  (if pys-ptr-glb
      (set! ptr-par-out (pys-ptr-comp pys-ptr-glb))
      (set! pys-int-glob 100))
  (pys-set-int-comp! pys-ptr-glb (pys-proc7 10 pys-int-glob))
  ptr-par-out)

(define (pys-proc4)
  (let ((bool-loc (char=? pys-char1-glob #\A)))
    (set! bool-loc (or bool-loc pys-bool-glob))
    (set! pys-char2-glob #\B)))

(define (pys-proc5)
  (set! pys-char1-glob #\A)
  (set! pys-bool-glob #f))

(define (pys-proc6 enum-par-in)
  (let ((enum-par-out enum-par-in))
    (if (not (pys-func3 enum-par-in))
        (set! enum-par-out pys-ident4))
    (cond ((= enum-par-in pys-ident1) (set! enum-par-out pys-ident1))
          ((= enum-par-in pys-ident2)
           (if (> pys-int-glob 100)
               (set! enum-par-out pys-ident1)
               (set! enum-par-out pys-ident4)))
          ((= enum-par-in pys-ident3) (set! enum-par-out pys-ident2))
          ((= enum-par-in pys-ident4) #f)
          ((= enum-par-in pys-ident5) (set! enum-par-out pys-ident3)))
    enum-par-out))

(define (pys-proc7 int-par-i1 int-par-i2)
  (let* ((int-loc (+ int-par-i1 2))
         (int-par-out (+ int-par-i2 int-loc)))
    int-par-out))

(define (pys-proc8 array1-par array2-par int-par-i1 int-par-i2)
  (let ((int-loc (+ int-par-i1 5)))
    (vector-set! array1-par int-loc int-par-i2)
    (vector-set! array1-par (+ int-loc 1) (vector-ref array1-par int-loc))
    (vector-set! array1-par (+ int-loc 30) int-loc)
    (do ((int-index int-loc (+ int-index 1))) ((= int-index (+ int-loc 2)))
      (vector-set! (vector-ref array2-par int-loc) int-index int-loc))
    (vector-set! (vector-ref array2-par int-loc) (- int-loc 1)
                 (+ (vector-ref (vector-ref array2-par int-loc) (- int-loc 1)) 1))
    (vector-set! (vector-ref array2-par (+ int-loc 20)) int-loc (vector-ref array1-par int-loc))
    (set! pys-int-glob 5)))

(define (pys-func1 char-par1 char-par2)
  (let* ((char-loc1 char-par1)
         (char-loc2 char-loc1))
    (if (not (char=? char-loc2 char-par2)) pys-ident1 pys-ident2)))

(define (pys-func2 str-par-i1 str-par-i2)
  (let ((int-loc 1) (char-loc #\0))
    (let again ()
      (if (<= int-loc 1)
          (begin
            (if (= (pys-func1 (string-ref str-par-i1 int-loc)
                              (string-ref str-par-i2 (+ int-loc 1)))
                   pys-ident1)
                (begin
                  (set! char-loc #\A)
                  (set! int-loc (+ int-loc 1))))
            (again))))
    (if (and (char>=? char-loc #\W) (char<=? char-loc #\Z))
        (set! int-loc 7))
    (cond ((char=? char-loc #\X) #t)
          ((string>? str-par-i1 str-par-i2)
           (set! int-loc (+ int-loc 7))
           #t)
          (else #f))))

(define (pys-func3 enum-par-in)
  (let ((enum-loc enum-par-in))
    (if (= enum-loc pys-ident3) #t #f)))

;;; Upstream checks no answer.  This is the state its loop leaves: one array cell counts the loops,
;;; and the global integer and the last record's integer are fixed.
(define (pys-digest)
  (+ (* 1000 (vector-ref (vector-ref pys-array2-glob 8) 7))
     (* 100 pys-int-glob)
     (pys-int-comp pys-ptr-glb)))

(pys-setup)
