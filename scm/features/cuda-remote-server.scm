;;; Copyright 2026 by Frobenius Norm LLC 2026-12-05 14:00:00
;;; cuda-remote-server.scm -- the GPU side of remote CUDA [P90 section 12].
;;;
;;; Loaded on a CUDA build beside Cuda.scm and llip-server.scm.  A board running cuda-remote.scm
;;; sends `(eval (crs-... ))` requests over one LLIP connection; this file keeps, per session, a table
;;; from small integer ids to the kernels and GPU arrays the board holds proxies for.  Arrays that
;;; travel with a launch arrive by `au` under the handle (SID . K) and go back by `ad`.
;;;
;;;   (cuda-remote-serve port token secs [idle-s])   serve for secs seconds (#f: forever); a connection
;;;                                                  silent for idle-s seconds (default 30) is dropped
;;;
;;; A session ends when its connection is dropped -- `(bye)`, a closed socket, or idle-s of silence (a
;;; session may set its own limit) -- and everything it held is freed.  The board pings while idle.

(define crs--next 0)
(define crs--sessions '())                     ;;!< alist SID -> #(conn objects), objects alist ID -> obj

(define (crs--new-id) (set! crs--next (+ crs--next 1)) crs--next)

(define (crs--session sid)
  (let ((s (assv sid crs--sessions)))
    (if s (cdr s) (error "no such session" sid))))

;;; -- sessions and objects --------------------------------------------------------------------
(define crs--idle-ms #f)                       ;;!< the connected session's idle limit, #f: the server's

(define (crs-open . idle-s)
  (if (pair? idle-s) (set! crs--idle-ms (* 1000 (car idle-s))))
  (let ((sid (crs--new-id))
        (conn (and llip--current-srv (llip-srv-conn llip--current-srv))))
    (set! crs--sessions (cons (cons sid (vector conn '())) crs--sessions))
    sid))

(define (crs--add! sid obj)
  (let ((s (crs--session sid)) (id (crs--new-id)))
    (vector-set! s 1 (cons (cons id obj) (vector-ref s 1)))
    id))

(define (crs-obj sid id)
  (let ((hit (assv id (vector-ref (crs--session sid) 1))))
    (if hit (cdr hit) (error "no object under that id" id))))

(define (crs--free-obj o)
  (guard (e (#t #f))
    (cond ((cuda-kernel? o) (cuda-release! o))
          ((cuda-array? o)  (cuda-free! o)))))

(define (crs-release sid ids)
  (let ((s (assv sid crs--sessions)))
    (when s
      (vector-set! (cdr s) 1
        (let loop ((l (vector-ref (cdr s) 1)))
          (cond ((null? l) '())
                ((memv (caar l) ids) (crs--free-obj (cdar l)) (loop (cdr l)))
                (else (cons (car l) (loop (cdr l))))))))
    (length ids)))

(define (crs-close sid)
  (let ((s (assv sid crs--sessions)))
    (when s
      (for-each (lambda (p) (crs--free-obj (cdr p))) (vector-ref (cdr s) 1))
      (set! crs--sessions (let loop ((l crs--sessions))
                            (cond ((null? l) '()) ((eqv? (caar l) sid) (cdr l)) (else (cons (car l) (loop (cdr l)))))))
      (set! llip--arrays (let loop ((l llip--arrays))
                           (cond ((null? l) '())
                                 ((and (pair? (caar l)) (eqv? (car (caar l)) sid)) (loop (cdr l)))
                                 (else (cons (car l) (loop (cdr l))))))))
    #t))

;;; Objects held, in one session or in all of them -- what the tests read.
(define (crs-count . sid)
  (if (pair? sid)
      (let ((s (assv (car sid) crs--sessions))) (if s (length (vector-ref (cdr s) 1)) 0))
      (apply + (map (lambda (s) (length (vector-ref (cdr s) 1))) crs--sessions))))
(define (crs-sessions) (length crs--sessions))

(define (crs--drop-conn conn)
  (for-each (lambda (s) (if (eq? (vector-ref (cdr s) 0) conn) (crs-close (car s))))
            crs--sessions))
(set! llip-drop-hooks (cons crs--drop-conn llip-drop-hooks))

;;; -- source and kernels --------------------------------------------------------------------------
;;; forms: the board's recorded (define ...) forms, helpers first, and (define g v) for each numeric
;;; global a kernel reads -- evaluated in the interaction environment, where the compiler finds them.
(define (crs-define forms)
  (for-each (lambda (f) (eval f (interaction-environment))) forms)
  #t)

(define (crs--proc name) (eval name (interaction-environment)))

(define (crs-compile sid kind spec) (crs--wrap (lambda () (crs--compile sid kind spec))))
(define (crs--compile sid kind spec)
  (crs--add! sid
    (case kind
      ((elementwise) (cuda-compile (crs--proc (car spec)) (cadr spec) (caddr spec)))
      ((indexed)     (cuda-compile-indexed (crs--proc (car spec)) (cadr spec)))
      ((block)       (cuda-compile-block (crs--proc (car spec)) (cadr spec)))
      ((reduce)      (if (pair? (cdddr spec))
                         (cuda-compile-reduce (crs--proc (car spec)) (cadr spec) (caddr spec)
                                              (crs--proc (cadddr spec)) (car (cddddr spec)))
                         (cuda-compile-reduce (crs--proc (car spec)) (cadr spec) (caddr spec))))
      (else (error "unknown kernel kind" kind)))))

;;; An argument reference: (arr . HANDLE) an array uploaded with this request, (obj . ID) an object
;;; the session holds, anything else a scalar.
(define (crs--arg sid x)
  (cond ((and (pair? x) (eq? (car x) 'arr)) (llip-array (cdr x)))
        ((and (pair? x) (eq? (car x) 'obj)) (crs-obj sid (cdr x)))
        (else x)))

;;; The LLIP reply to a raising eval carries only the message, so the irritants go into it here.
(define (crs--wrap thunk)
  (guard (e (#t (let ((p (open-output-string)))
                  (if (error-object? e)
                      (begin (display (error-object-message e) p)
                             (for-each (lambda (i) (display " " p) (write i p)) (error-object-irritants e)))
                      (display e p))
                  (error (get-output-string p)))))
    (thunk)))

;;; A batch: one expression, evaluated here, its errors reported like any other request's.
(define (crs-batch expr) (crs--wrap (lambda () (eval expr (interaction-environment)))))

(define (crs-launch sid kind kid shape args) (crs--wrap (lambda () (crs--launch sid kind kid shape args))))
(define (crs--launch sid kind kid shape args)
  (let ((k (crs-obj sid kid))
        (as (map (lambda (x) (crs--arg sid x)) args)))
    (case kind
      ((elementwise) (let ((n (car shape)))          ;;!< shape is (number-of-outputs)
                       (apply cuda-launch! k (if (= n 1) (car as) (let f ((l as) (i n)) (if (= i 0) '() (cons (car l) (f (cdr l) (- i 1)))))) (list-tail as n))))
      ((indexed)     (apply cuda-launch-indexed! k shape as))
      ((block)       (apply cuda-launch-block! k (car shape) (cadr shape) as))
      ((reduce)      (apply cuda-reduce k as))
      (else (error "unknown kernel kind" kind)))))

;;; Results the board downloads must be read after the kernels finish.
(define (crs-sync) (cuda-sync!) #t)

;;; -- GPU arrays ---------------------------------------------------------------------------------
(define (crs-make-array sid type shape) (crs--add! sid (make-cuda-array type shape)))
(define (crs-upload sid id handle)
  (array-copy! (crs-obj sid id) (llip-array handle))
  (llip-array-drop! handle)
  #t)
(define (crs-stage-download sid id handle)
  (llip-array-drop! handle)
  (set! llip--arrays (cons (cons handle (cuda-array->array (crs-obj sid id))) llip--arrays))
  #t)

;;; -- the server loop ----------------------------------------------------------------------------
(define (cuda-remote-serve port token secs . idle)
  (let* ((srv (llip-make-tcp-server port token))
         (idle-ms (* 1000 (if (pair? idle) (car idle) 30)))
         (end (and secs (+ (millis) (* 1000 secs)))))
    (let loop ((last (millis)))
      (if (or (not end) (< (millis) end))
          (let* ((conn (llip-srv-conn srv))
                 (busy (and conn (guard (e (#t #t)) (char-ready? conn))))
                 (now (millis))
                 (last (if (or busy (not conn)) now last)))
            (if (and conn (> (- now last) (or crs--idle-ms idle-ms)))
                (llip-srv-drop! srv)
                (llip-server-poll srv))
            (if (not (llip-srv-conn srv)) (set! crs--idle-ms #f))
            (if (not busy) (delay-ms 1))
            (loop last))))
    (llip-srv-drop! srv)
    #t))
