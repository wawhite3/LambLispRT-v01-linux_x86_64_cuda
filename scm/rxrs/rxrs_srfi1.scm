;;; rxrs_srfi1.scm -- SRFI 1, the list library, in Scheme over the built-in list primitives.
;;; Copyright 2026 by Frobenius Norm LLC 2026-12-13
;;;
;;; Built in, and left as they are: iota make-list list-copy append! reverse! filter remove find
;;; member assoc map for-each.  Extended here to the N-list forms SRFI 1 requires, with the one-list
;;; case still handled by the built-in: fold-right any every.  Everything else is defined here.
;;;
;;; Every procedure that builds a list does it with a loop, not with recursion, so a long list
;;; cannot exhaust the C stack on a microcontroller.  The linear-update ("!") procedures are the
;;; same as their pure versions, which SRFI 1 permits.
;;;
;;; NOTE ON fold-left: the built-in calls (proc ELEMENT accumulator), which is SRFI 1 fold's order
;;; and not R6RS fold-left's.  It takes one list; `fold` below takes any number.

;;; ---- internal helpers --------------------------------------------------------------------------

;;; The cars of LISTS, or #f as soon as one list is empty.
(define (%srfi1-cars lists)
  (let lp ((ls lists) (acc '()))
    (cond ((null? ls) (reverse! acc))
          ((pair? (car ls)) (lp (cdr ls) (cons (caar ls) acc)))
          (else #f))))

(define (%srfi1-cdrs lists)
  (let lp ((ls lists) (acc '()))
    (if (null? ls) (reverse! acc) (lp (cdr ls) (cons (cdar ls) acc)))))

;;; Is X in LIS, compared as (= x element)?
(define (%srfi1-member = x lis)
  (let lp ((l lis))
    (cond ((null? l) #f)
          ((= x (car l)) #t)
          (else (lp (cdr l))))))

(define %srfi1-fold-right-1 fold-right)
(define %srfi1-any-1 any)
(define %srfi1-every-1 every)

;;; ---- constructors ------------------------------------------------------------------------------

(define (xcons d a) (cons a d))

(define (cons* x . rest)
  (if (null? rest)
      x
      (let lp ((acc (list x)) (r rest))
        (if (null? (cdr r))
            (let ((head (reverse! acc)))
              (set-cdr! (last-pair head) (car r))
              head)
            (lp (cons (car r) acc) (cdr r))))))

(define (list-tabulate n proc)
  (let lp ((i (- n 1)) (acc '()))
    (if (< i 0) acc (lp (- i 1) (cons (proc i) acc)))))

(define (circular-list x . rest)
  (let ((ans (cons x rest)))
    (set-cdr! (last-pair ans) ans)
    ans))

;;; ---- predicates --------------------------------------------------------------------------------

;;; The three classes of list, told apart by a two-speed walk so that a cycle ends the walk.
(define (%srfi1-shape x)
  (let lp ((x x) (lag x))
    (if (pair? x)
        (let ((x (cdr x)))
          (if (pair? x)
              (let ((x (cdr x)) (lag (cdr lag)))
                (if (eq? x lag) 'circular (lp x lag)))
              (if (null? x) 'proper 'dotted)))
        (if (null? x) 'proper 'dotted))))

(define (proper-list? x)   (eq? (%srfi1-shape x) 'proper))
(define (circular-list? x) (eq? (%srfi1-shape x) 'circular))
(define (dotted-list? x)   (eq? (%srfi1-shape x) 'dotted))
(define (not-pair? x) (not (pair? x)))

(define (null-list? l)
  (cond ((pair? l) #f)
        ((null? l) #t)
        (else (error "null-list?: not a list" l))))

(define (list= elt= . lists)
  (let outer ((ls lists))
    (if (or (null? ls) (null? (cdr ls)))
        #t
        (and (let inner ((a (car ls)) (b (cadr ls)))
               (cond ((null? a) (null? b))
                     ((null? b) #f)
                     (else (and (elt= (car a) (car b)) (inner (cdr a) (cdr b))))))
             (outer (cdr ls))))))

;;; ---- selectors ---------------------------------------------------------------------------------

(define (first x)   (car x))
(define (second x)  (cadr x))
(define (third x)   (caddr x))
(define (fourth x)  (cadddr x))
(define (fifth x)   (list-ref x 4))
(define (sixth x)   (list-ref x 5))
(define (seventh x) (list-ref x 6))
(define (eighth x)  (list-ref x 7))
(define (ninth x)   (list-ref x 8))
(define (tenth x)   (list-ref x 9))

(define (car+cdr p) (values (car p) (cdr p)))

(define (take lis k)
  (let lp ((l lis) (k k) (acc '()))
    (if (= k 0) (reverse! acc) (lp (cdr l) (- k 1) (cons (car l) acc)))))

(define (drop lis k)
  (let lp ((l lis) (k k))
    (if (= k 0) l (lp (cdr l) (- k 1)))))

(define (take-right lis k)
  (let lp ((lag lis) (lead (drop lis k)))
    (if (pair? lead) (lp (cdr lag) (cdr lead)) lag)))

(define (drop-right lis k)
  (let lp ((lag lis) (lead (drop lis k)) (acc '()))
    (if (pair? lead) (lp (cdr lag) (cdr lead) (cons (car lag) acc)) (reverse! acc))))

(define (split-at x k)
  (let lp ((l x) (k k) (acc '()))
    (if (= k 0) (values (reverse! acc) l) (lp (cdr l) (- k 1) (cons (car l) acc)))))

(define (last-pair lis)
  (let lp ((l lis))
    (if (pair? (cdr l)) (lp (cdr l)) l)))

(define (last lis) (car (last-pair lis)))

;;; ---- miscellaneous: length, append, reverse, zip, count -----------------------------------------

(define (length+ x)
  (let lp ((x x) (lag x) (n 0))
    (if (pair? x)
        (let ((x (cdr x)) (n (+ n 1)))
          (if (pair? x)
              (let ((x (cdr x)) (lag (cdr lag)) (n (+ n 1)))
                (if (eq? x lag) #f (lp x lag n)))
              n))
        n)))

(define (append-reverse rev-head tail)
  (let lp ((r rev-head) (acc tail))
    (if (pair? r) (lp (cdr r) (cons (car r) acc)) acc)))

;;; The last list is shared, as with append.
(define (concatenate lists)
  (if (null? lists)
      '()
      (let ((r (reverse lists)))
        (let lp ((ls (cdr r)) (acc (car r)))
          (if (null? ls) acc (lp (cdr ls) (append (car ls) acc)))))))

(define (zip lis . lists) (apply map list lis lists))

(define (unzip1 lis) (map car lis))
(define (unzip2 lis) (values (map car lis) (map cadr lis)))
(define (unzip3 lis) (values (map car lis) (map cadr lis) (map caddr lis)))
(define (unzip4 lis) (values (map car lis) (map cadr lis) (map caddr lis) (map cadddr lis)))
(define (unzip5 lis)
  (values (map car lis) (map cadr lis) (map caddr lis) (map cadddr lis)
          (map (lambda (x) (list-ref x 4)) lis)))

(define (count pred lis . lists)
  (if (null? lists)
      (let lp ((l lis) (n 0))
        (if (pair? l) (lp (cdr l) (if (pred (car l)) (+ n 1) n)) n))
      (let lp ((ls (cons lis lists)) (n 0))
        (let ((cars (%srfi1-cars ls)))
          (if cars (lp (%srfi1-cdrs ls) (if (apply pred cars) (+ n 1) n)) n)))))

;;; ---- fold, unfold, map -------------------------------------------------------------------------

;;; (kons element ... accumulator) -- the built-in fold-left's order, so one list goes straight to it.
(define (fold kons knil lis . lists)
  (if (null? lists)
      (fold-left kons knil lis)
      (let lp ((ls (cons lis lists)) (ans knil))
        (let ((cars (%srfi1-cars ls)))
          (if cars
              (lp (%srfi1-cdrs ls) (apply kons (append! cars (list ans))))
              ans)))))

(define (fold-right kons knil lis . lists)
  (if (null? lists)
      (%srfi1-fold-right-1 kons knil lis)
      (let lp ((rows (let collect ((ls (cons lis lists)) (acc '()))
                       (let ((cars (%srfi1-cars ls)))
                         (if cars (collect (%srfi1-cdrs ls) (cons cars acc)) acc))))
               (ans knil))
        (if (null? rows)
            ans
            (lp (cdr rows) (apply kons (append (car rows) (list ans))))))))

(define (pair-fold kons knil lis . lists)
  (if (null? lists)
      (let lp ((l lis) (ans knil))
        (if (pair? l)
            (let ((tail (cdr l))) (lp tail (kons l ans)))
            ans))
      (let lp ((ls (cons lis lists)) (ans knil))
        (if (%srfi1-any-1 null? ls)
            ans
            (let ((tails (%srfi1-cdrs ls)))
              (lp tails (apply kons (append ls (list ans)))))))))

(define (pair-fold-right kons knil lis . lists)
  (let lp ((rows (let collect ((ls (cons lis lists)) (acc '()))
                   (if (%srfi1-any-1 null? ls) acc (collect (%srfi1-cdrs ls) (cons ls acc)))))
           (ans knil))
    (if (null? rows) ans (lp (cdr rows) (apply kons (append (car rows) (list ans)))))))

(define (reduce f ridentity lis)
  (if (null? lis) ridentity (fold f (car lis) (cdr lis))))

(define (reduce-right f ridentity lis)
  (if (null? lis)
      ridentity
      (let ((r (reverse lis)))
        (let lp ((l (cdr r)) (acc (car r)))
          (if (pair? l) (lp (cdr l) (f (car l) acc)) acc)))))

(define (unfold p f g seed . maybe-tail-gen)
  (let lp ((seed seed) (acc '()))
    (if (p seed)
        (append-reverse! acc (if (pair? maybe-tail-gen) ((car maybe-tail-gen) seed) '()))
        (lp (g seed) (cons (f seed) acc)))))

(define (unfold-right p f g seed . maybe-tail)
  (let lp ((seed seed) (ans (if (pair? maybe-tail) (car maybe-tail) '())))
    (if (p seed) ans (lp (g seed) (cons (f seed) ans)))))

(define (map-in-order f lis . lists)
  (if (null? lists)
      (let lp ((l lis) (acc '()))
        (if (pair? l) (lp (cdr l) (cons (f (car l)) acc)) (reverse! acc)))
      (let lp ((ls (cons lis lists)) (acc '()))
        (let ((cars (%srfi1-cars ls)))
          (if cars (lp (%srfi1-cdrs ls) (cons (apply f cars) acc)) (reverse! acc))))))

(define (append-map f lis . lists)
  (concatenate (apply map-in-order f lis lists)))

(define (pair-for-each proc lis . lists)
  (if (null? lists)
      (let lp ((l lis))
        (if (pair? l) (let ((tail (cdr l))) (proc l) (lp tail))))
      (let lp ((ls (cons lis lists)))
        (if (not (%srfi1-any-1 null? ls))
            (let ((tails (%srfi1-cdrs ls))) (apply proc ls) (lp tails))))))

(define (filter-map f lis . lists)
  (if (null? lists)
      (let lp ((l lis) (acc '()))
        (if (pair? l)
            (let ((v (f (car l)))) (lp (cdr l) (if v (cons v acc) acc)))
            (reverse! acc)))
      (let lp ((ls (cons lis lists)) (acc '()))
        (let ((cars (%srfi1-cars ls)))
          (if cars
              (let ((v (apply f cars))) (lp (%srfi1-cdrs ls) (if v (cons v acc) acc)))
              (reverse! acc))))))

;;; ---- filtering and partitioning ----------------------------------------------------------------

(define (partition pred lis)
  (let lp ((l lis) (in '()) (out '()))
    (if (pair? l)
        (if (pred (car l))
            (lp (cdr l) (cons (car l) in) out)
            (lp (cdr l) in (cons (car l) out)))
        (values (reverse! in) (reverse! out)))))

;;; ---- searching ---------------------------------------------------------------------------------

(define (find-tail pred lis)
  (let lp ((l lis))
    (cond ((not (pair? l)) #f)
          ((pred (car l)) l)
          (else (lp (cdr l))))))

(define (take-while pred lis)
  (let lp ((l lis) (acc '()))
    (if (and (pair? l) (pred (car l))) (lp (cdr l) (cons (car l) acc)) (reverse! acc))))

(define (drop-while pred lis)
  (let lp ((l lis))
    (if (and (pair? l) (pred (car l))) (lp (cdr l)) l)))

(define (span pred lis)
  (let lp ((l lis) (acc '()))
    (if (and (pair? l) (pred (car l)))
        (lp (cdr l) (cons (car l) acc))
        (values (reverse! acc) l))))

(define (break pred lis) (span (lambda (x) (not (pred x))) lis))

(define (any pred lis . lists)
  (if (null? lists)
      (%srfi1-any-1 pred lis)
      (let lp ((ls (cons lis lists)))
        (let ((cars (%srfi1-cars ls)))
          (and cars (or (apply pred cars) (lp (%srfi1-cdrs ls))))))))

(define (every pred lis . lists)
  (if (null? lists)
      (%srfi1-every-1 pred lis)
      (let lp ((ls (cons lis lists)) (last #t))
        (let ((cars (%srfi1-cars ls)))
          (if cars
              (let ((v (apply pred cars))) (and v (lp (%srfi1-cdrs ls) v)))
              last)))))

(define (list-index pred lis . lists)
  (if (null? lists)
      (let lp ((l lis) (i 0))
        (cond ((not (pair? l)) #f)
              ((pred (car l)) i)
              (else (lp (cdr l) (+ i 1)))))
      (let lp ((ls (cons lis lists)) (i 0))
        (let ((cars (%srfi1-cars ls)))
          (cond ((not cars) #f)
                ((apply pred cars) i)
                (else (lp (%srfi1-cdrs ls) (+ i 1))))))))

;;; ---- deletion ----------------------------------------------------------------------------------

;;; Compared as (= x element).
(define (delete x lis . maybe-=)
  (let ((= (if (pair? maybe-=) (car maybe-=) equal?)))
    (filter (lambda (y) (not (= x y))) lis)))

;;; Keeps the first of each run of equal elements.  O(n^2), as SRFI 1 allows.
(define (delete-duplicates lis . maybe-=)
  (let ((= (if (pair? maybe-=) (car maybe-=) equal?)))
    (let lp ((l lis) (acc '()))
      (cond ((null? l) (reverse! acc))
            ((%srfi1-any-1 (lambda (a) (= a (car l))) acc) (lp (cdr l) acc))
            (else (lp (cdr l) (cons (car l) acc)))))))

;;; ---- association lists -------------------------------------------------------------------------

(define (alist-cons key datum alist) (cons (cons key datum) alist))

(define (alist-copy alist) (map (lambda (p) (cons (car p) (cdr p))) alist))

(define (alist-delete key alist . maybe-=)
  (let ((= (if (pair? maybe-=) (car maybe-=) equal?)))
    (filter (lambda (p) (not (= key (car p)))) alist)))

;;; ---- lists as sets -----------------------------------------------------------------------------
;;; Each takes the element equality first.  Results are in no particular order.

(define (lset<= = . lists)
  (let lp ((ls lists))
    (or (null? ls) (null? (cdr ls))
        (and (every (lambda (x) (%srfi1-member = x (cadr ls))) (car ls))
             (lp (cdr ls))))))

(define (lset= = . lists)
  (let lp ((ls lists))
    (or (null? ls) (null? (cdr ls))
        (and (every (lambda (x) (%srfi1-member = x (cadr ls))) (car ls))
             (every (lambda (x) (%srfi1-member = x (car ls))) (cadr ls))
             (lp (cdr ls))))))

(define (lset-adjoin = lis . elts)
  (let lp ((e elts) (ans lis))
    (cond ((null? e) ans)
          ((%srfi1-any-1 (lambda (x) (= x (car e))) ans) (lp (cdr e) ans))
          (else (lp (cdr e) (cons (car e) ans))))))

(define (lset-union = . lists)
  (let lp ((ls lists) (ans '()))
    (cond ((null? ls) ans)
          ((null? ans) (lp (cdr ls) (car ls)))
          ((eq? ans (car ls)) (lp (cdr ls) ans))
          (else (lp (cdr ls) (apply lset-adjoin = ans (car ls)))))))

(define (lset-intersection = lis1 . lists)
  (filter (lambda (x) (every (lambda (lis) (%srfi1-member = x lis)) lists)) lis1))

(define (lset-difference = lis1 . lists)
  (filter (lambda (x) (not (any (lambda (lis) (%srfi1-member = x lis)) lists))) lis1))

(define (lset-xor = . lists)
  (let lp ((ls lists) (a '()))
    (if (null? ls)
        a
        (let ((b (car ls)))
          (lp (cdr ls)
              (append (filter (lambda (x) (not (%srfi1-member = x b))) a)
                      (filter (lambda (y) (not (%srfi1-any-1 (lambda (x) (= x y)) a))) b)))))))

(define (lset-diff+intersection = lis1 . lists)
  (partition (lambda (x) (not (any (lambda (lis) (%srfi1-member = x lis)) lists))) lis1))

;;; ---- linear-update variants: the same as the pure ones ------------------------------------------

(define take! take)
(define drop-right! drop-right)
(define split-at! split-at)
(define concatenate! concatenate)
(define append-reverse! append-reverse)
(define append-map! append-map)
(define filter! filter)
(define partition! partition)
(define remove! remove)
(define take-while! take-while)
(define span! span)
(define break! break)
(define delete! delete)
(define delete-duplicates! delete-duplicates)
(define alist-delete! alist-delete)
(define lset-union! lset-union)
(define lset-intersection! lset-intersection)
(define lset-difference! lset-difference)
(define lset-xor! lset-xor)
(define lset-diff+intersection! lset-diff+intersection)
