;;; Copyright 2026 by Frobenius Norm LLC 2026-11-25
;;; Free for non-commercial use. Commercial use requires a license.
;;; srfi125.scm -- load SRFI 125 hash tables, and the libraries it is built on, as R7RS libraries.
;;;
;;;   (load "srfi125.scm")
;;;   (import (srfi 125))          ;; and/or (srfi 126), (srfi 128), (r6rs hashtables)
;;;
;;; The libraries themselves are the third-party reference implementations in scm/vendor/srfi/,
;;; loaded unmodified -- see NOTICE.md there for authorship and licences.  This file supplies only
;;; what those references IMPORT and LambLisp does not otherwise provide:
;;;
;;;   (srfi 1)       fold                      -- SRFI 126 folds over two lists at once
;;;                  lset= lset-adjoin          -- SRFI 126's test suite compares key sets
;;;   (srfi 27)      random-integer random-real -- SRFI 126 draws its hash salt from it
;;;   (r6rs enums)   define-enumeration         -- SRFI 126 declares its weakness symbols with it
;;;
;;; Each is the SUBSET the references use, not the whole library.
;;;
;;; The references must run as libraries, not be loaded flat: each layer wraps the one below it
;;; under the SAME names (SRFI 125's hash-table-ref over SRFI 69's, SRFI 126's hashtable-ref over
;;; R6RS's), so in one shared namespace the upper definition replaces the lower one it calls.
;;;
;;; Load order is dependency order.  (srfi 128) is loaded after (srfi 126) so that its
;;; cond-expand finds SRFI 126 and takes a real equal-hash rather than the reference's constant-0
;;; fallback.  Each `include` inside the references names a bare file, so these files must sit at
;;; the filesystem root.

(define-library (srfi 1)
  (export fold lset= lset-adjoin)
  (begin
    (define (%lset<= = a b) (every (lambda (x) (any (lambda (y) (= x y)) b)) a))
    (define (lset= = . lists)
      (or (null? lists) (null? (cdr lists))
          (and (%lset<= = (car lists) (cadr lists)) (%lset<= = (cadr lists) (car lists))
               (apply lset= = (cdr lists)))))
    (define (lset-adjoin = lst . elts)
      (let loop ((acc lst) (es elts))
        (cond ((null? es) acc)
              ((any (lambda (y) (= y (car es))) acc) (loop acc (cdr es)))
              (else (loop (cons (car es) acc) (cdr es))))))
    (define (fold kons knil lst . lsts)
      (if (null? lsts)
          (let loop ((acc knil) (l lst))
            (if (null? l) acc (loop (kons (car l) acc) (cdr l))))
          (let loop ((acc knil) (ls (cons lst lsts)))
            (if (any null? ls) acc
                (loop (apply kons (append (map car ls) (list acc))) (map cdr ls))))))))

(define-library (srfi 27)
  (export random-integer random-real)
  (begin
    (define (random-integer n) (modulo (Platform.random-integer) n))
    (define (random-real) (Platform.random-real))))

;;; R6RS 14.4: (define-enumeration <type-name> (<symbol> ...) <constructor-syntax>).
;;; (<type-name> sym) is sym, refused at expansion unless it is one of the declared symbols;
;;; (<constructor-syntax> sym ...) is the list of them.  This subset has no enum-set operations.
(define-library (r6rs enums)
  (export define-enumeration)
  (begin
    (define-syntax define-enumeration
      (syntax-rules ()
        ((_ type-name (sym ...) constructor)
         (begin
           (define-syntax type-name
             (syntax-rules (sym ...)
               ((_ sym) 'sym) ...))
           (define-syntax constructor
             (syntax-rules ()
               ((_ . syms) 'syms)))))))))

(load "hashtables.sld" 0)
(load "126.sld" 0)
(load "128.sld" 0)
(load "125.sld" 0)
