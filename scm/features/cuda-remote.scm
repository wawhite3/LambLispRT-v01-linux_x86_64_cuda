;;; Copyright 2026 by Frobenius Norm LLC 2026-12-05 14:30:00
;;; cuda-remote.scm -- the CUDA procedures on a board with no GPU, run on a LambLisp server that has
;;; one [P90 section 12].  Needs llip-client.scm.  The server runs cuda-remote-server.scm.
;;;
;;;   (cuda-remote-connect host port token [idle-s])   open the session; have-Cuda is then #t.  The
;;;                                           server drops it after idle-s seconds of silence (default
;;;                                           30); cuda-remote-poll pings at a third of that
;;;   (cuda-remote-disconnect)                end it; the server frees everything it held
;;;   (cuda-remote?)                          #t while connected -- the one procedure that says where
;;;   (define-cuda (name arg ...) body ...)   define, and record the source a kernel is compiled from
;;;
;;; Then, as on the GPU host: cuda-compile, cuda-compile-indexed, cuda-compile-block,
;;; cuda-compile-reduce; cuda-launch!, cuda-launch-indexed!, cuda-launch-block!, cuda-reduce;
;;; cuda-kernel?, cuda-release!; make-cuda-array, cuda-array?, cuda-free!, cuda-array->array.
;;;
;;; WHAT MOVES.  A kernel is compiled on the server from the define-cuda source of its procedure and of
;;; every define-cuda procedure that one calls.  Each launch sends the board's current value of every
;;; numeric global the source names, and reships any definition redefined since.  An ordinary array
;;; argument goes up before the launch and comes back after it -- for cuda-launch! only the output,
;;; for an indexed or block kernel every array, since the kernel may write any of them.  A GPU array
;;; made here with make-cuda-array lives on the server: only its handle travels, and
;;;   (cuda-array-upload! gpu-array array)    (cuda-array-download! array gpu-array)
;;; move its contents.  array-ref on one raises: it is not an array on this board.
;;;
;;;   (cuda-remote-batch expr)    evaluate expr on the server as ONE message; (cuda-remote-ref x)
;;;                               is the server-side expression for a kernel or GPU array x
;;;   (cuda-remote-ship! proc ...) send define-cuda procedures so a batch can call them by name
;;;   (cuda-launch-async! k on-done arg ...)   an indexed launch on GPU arrays and scalars that returns
;;;                               at once; (cuda-remote-poll) in the loop calls (on-done #t) when done
;;;   (cuda-remote-poll)          frees what the collector found unreachable, pings an idle link,
;;;                               delivers an async result.  Call it from the main loop.
;;;   (cuda-remote-messages)      requests sent so far, and (cuda-remote-release-messages) how many of
;;;                               them released collected proxies -- for tests
;;;
;;; GC.  Each kernel and GPU array proxy holds a reap token; when the collector finds the proxy
;;; unreachable its id is queued, and the next cuda-* call or cuda-remote-poll releases the lot in one
;;; message.  After a reconnect, a proxy from the old session raises rather than naming another object.
;;; ERRORS from the server are raised here prefixed "cuda (remote): ".  A broken link raises
;;; "cuda: remote connection lost" and closes the session; reconnecting is explicit.

(define have-Cuda #f)
(define cuda-remote--conn #f)
(define cuda-remote--sid #f)
(define cuda-remote--messages 0)
(define cuda-remote--releases 0)         ;;!< of those, the ones that released collected proxies
(define cuda-remote--last-ms 0)
(define cuda-remote--pending #f)          ;;!< the on-done of an async launch in flight
(define cuda-remote-ping-ms 10000)        ;;!< a third of the session's idle limit
(define cuda-remote--sources '())         ;;!< alist NAME -> (FORM . SERIAL)
(define cuda-remote--serial 0)
(define cuda-remote--shipped '())         ;;!< alist NAME -> SERIAL, this session

(define (cuda-remote?) (and cuda-remote--conn #t))
(define (cuda-remote-messages) cuda-remote--messages)
(define (cuda-remote-release-messages) cuda-remote--releases)

;;; -- the link -----------------------------------------------------------------------------------
(define (cuda-remote--msg e) (guard (x (#t #f)) (error-object-message e)))
(define (cuda-remote--irritants e) (guard (x (#t '())) (error-object-irritants e)))

(define (cuda-remote--lost! e)
  (guard (x (#t #f)) (close-port (llip-port cuda-remote--conn)))
  (set! cuda-remote--conn #f) (set! cuda-remote--sid #f) (set! have-Cuda #f) (set! cuda-remote--pending #f)
  (error "cuda: remote connection lost" (or (cuda-remote--msg e) e)))

;;; Run thunk against the link: a server error is re-raised with the server's message, anything
;;; else -- a read that failed, a closed socket -- ends the session.
(define (cuda-remote--io thunk)
  (if (not cuda-remote--conn) (error "cuda: no device"))
  (set! cuda-remote--messages (+ cuda-remote--messages 1))
  (set! cuda-remote--last-ms (millis))
  (let ((r (guard (e (#t (if (equal? (cuda-remote--msg e) "llip remote error") (cons 'remote-error e) (cons 'lost e))))
             (cons 'ok (thunk)))))
    (case (car r)
      ((ok) (cdr r))
      ((remote-error) (let ((m (cuda-remote--irritants (cdr r))))
                        (error (string-append "cuda (remote): " (if (and (pair? m) (string? (car m))) (car m) "error")))))
      (else (cuda-remote--lost! (cdr r))))))

(define (cuda-remote--eval expr)
  (cuda-remote--io (lambda () (llip-eval cuda-remote--conn expr))))

(define (cuda-remote-connect host port token . idle-s)
  (if cuda-remote--conn (cuda-remote-disconnect))
  (set! cuda-remote-ping-ms (if (pair? idle-s) (* 300 (car idle-s)) 10000))
  (set! cuda-remote--conn (llip-connect-tcp host port token))
  (set! cuda-remote--shipped '())
  (set! cuda-remote--pending #f)
  (reap-tokens-collected)                 ;;!< ids from an earlier session mean nothing to this one
  (set! cuda-remote--sid (cuda-remote--eval (cons 'crs-open idle-s)))
  (set! have-Cuda #t)
  cuda-remote--sid)

(define (cuda-remote-disconnect)
  (when cuda-remote--conn
    (guard (e (#t #f))
      (llip-conn-send cuda-remote--conn '(bye))
      (llip-conn-recv cuda-remote--conn)
      (close-port (llip-port cuda-remote--conn))))
  (set! cuda-remote--conn #f) (set! cuda-remote--sid #f) (set! have-Cuda #f) (set! cuda-remote--pending #f)
  #t)

(define (cuda-remote--drain!)
  (if (and cuda-remote--conn (not cuda-remote--pending))
      (let ((ids (reap-tokens-collected)))
        (when (pair? ids)
          (set! cuda-remote--releases (+ cuda-remote--releases 1))
          (cuda-remote--eval (list 'crs-release cuda-remote--sid (list 'quote ids)))))))

(define (cuda-remote-poll)
  (when cuda-remote--conn
    (if cuda-remote--pending
        (let ((v (cuda-remote--io (lambda () (llip-eval-recv cuda-remote--conn)))))
          (set! cuda-remote--messages (- cuda-remote--messages 1))     ;;!< a poll sends nothing
          (when (eq? v 'crs-done)
            (let ((cb cuda-remote--pending)) (set! cuda-remote--pending #f) (cb #t))))
        (begin
          (cuda-remote--drain!)
          (if (> (- (millis) cuda-remote--last-ms) cuda-remote-ping-ms)
              (cuda-remote--io (lambda () (llip-ping cuda-remote--conn))))))))

;;; -- recorded source ----------------------------------------------------------------------------
;;; The form is rebuilt here, not written in the template: syntax-rules renames a template's own
;;; symbols, so a quoted `define` there would arrive on the server as a fresh, unbound name.
(define-syntax define-cuda
  (syntax-rules ()
    ((_ (name arg ...) body ...)
     (begin (define (name arg ...) body ...)
            (cuda-remote--record! 'name '(name arg ...) '(body ...))))))

(define (cuda-remote--record! name head body)
  (cuda-remote--record-form! name (cons 'define (cons head body))))

(define (cuda-remote--record-form! name form)
  (set! cuda-remote--serial (+ cuda-remote--serial 1))
  (set! cuda-remote--sources
        (cons (cons name (cons form cuda-remote--serial))
              (let loop ((l cuda-remote--sources))
                (cond ((null? l) '()) ((eq? (caar l) name) (cdr l)) (else (cons (car l) (loop (cdr l))))))))
  name)

(define (cuda-remote--name-of proc who)
  (let loop ((l cuda-remote--sources))
    (cond ((null? l) (error (string-append who ": the procedure has no recorded source (use define-cuda)") proc))
          ((eq? (guard (e (#t #f)) (eval (caar l) (interaction-environment))) proc) (caar l))
          (else (loop (cdr l))))))

(define (cuda-remote--symbols x acc)
  (cond ((symbol? x) (if (memq x acc) acc (cons x acc)))
        ((pair? x) (cuda-remote--symbols (cdr x) (cuda-remote--symbols (car x) acc)))
        ((vector? x) (cuda-remote--symbols (vector->list x) acc))
        (else acc)))

;;; The recorded names a set of names reaches through their sources, and the other symbols those
;;; sources name.  Returns (names . others).
(define (cuda-remote--closure names)
  (let walk ((todo names) (seen '()) (others '()))
    (cond ((null? todo) (cons seen others))
          ((memq (car todo) seen) (walk (cdr todo) seen others))
          (else
           (let* ((src (assq (car todo) cuda-remote--sources))
                  (syms (if src (cuda-remote--symbols (cadr src) '()) '()))
                  (rec (let f ((s syms)) (cond ((null? s) '()) ((assq (car s) cuda-remote--sources) (cons (car s) (f (cdr s)))) (else (f (cdr s))))))
                  (oth (let f ((s syms)) (cond ((null? s) '()) ((assq (car s) cuda-remote--sources) (f (cdr s))) (else (cons (car s) (f (cdr s))))))))
             (walk (append rec (cdr todo)) (cons (car todo) seen) (append oth others)))))))

;;; The numeric globals among syms, as (define g v) with the board's value now.
(define (cuda-remote--globals syms)
  (let loop ((s syms) (acc '()))
    (if (null? s) acc
        (let ((v (guard (e (#t #f)) (eval (car s) (interaction-environment)))))
          (loop (cdr s) (if (and (number? v) (not (assq (car s) acc)))
                            (cons (list 'define (car s) v) acc) acc))))))

;;; The (define ...) forms of names not shipped in this session at their current serial; marks them.
(define (cuda-remote--unshipped! names)
  (let loop ((ns names) (acc '()))
    (if (null? ns) acc
        (let* ((src (assq (car ns) cuda-remote--sources))
               (sh (assq (car ns) cuda-remote--shipped)))
          (if (and sh (= (cdr sh) (cddr src)))
              (loop (cdr ns) acc)
              (begin
                (set! cuda-remote--shipped (cons (cons (car ns) (cddr src))
                                                 (let f ((l cuda-remote--shipped)) (cond ((null? l) '()) ((eq? (caar l) (car ns)) (cdr l)) (else (cons (car l) (f (cdr l))))))))
                (loop (cdr ns) (cons (cadr src) acc))))))))

;;; -- proxies ----------------------------------------------------------------------------------------
;;; kernel: #(cuda-remote-kernel SID ID KIND SPEC ROOTS NAMES GLOBALS SERIALS TOKEN)
;;; array:  #(cuda-remote-array SID ID TYPE SHAPE TOKEN)
(define (cuda-kernel? x) (and (vector? x) (= (vector-length x) 10) (eq? (vector-ref x 0) 'cuda-remote-kernel)))
(define (cuda-array? x)  (and (vector? x) (= (vector-length x) 6)  (eq? (vector-ref x 0) 'cuda-remote-array)))

(define (cuda-remote--live! p who)
  (if (not (eqv? (vector-ref p 1) cuda-remote--sid))
      (error (string-append who ": cuda: remote handle from a closed session") (vector-ref p 2))))

(define (cuda-remote--serials names)
  (map (lambda (n) (cons n (cddr (assq n cuda-remote--sources)))) names))

;;; roots: the procedure names the spec names; spec: the kind's arguments with procedures as names.
(define (cuda-remote--compile kind spec roots)
  (cuda-remote--drain!)
  (let* ((cl (cuda-remote--closure roots))
         (names (car cl))
         (gsyms (cdr cl))
         (forms (append (cuda-remote--unshipped! names) (cuda-remote--globals gsyms)))
         (id (cuda-remote--eval (list 'begin (list 'crs-define (list 'quote forms))
                                      (list 'crs-compile cuda-remote--sid (list 'quote kind) (list 'quote spec))))))
    (vector 'cuda-remote-kernel cuda-remote--sid id kind spec roots names gsyms (cuda-remote--serials names)
            (make-reap-token id))))

(define (cuda-compile proc in-types out-type)
  (let ((n (cuda-remote--name-of proc "cuda-compile")))
    (cuda-remote--compile 'elementwise (list n in-types out-type) (list n))))
(define (cuda-compile-indexed proc arg-kinds)
  (let ((n (cuda-remote--name-of proc "cuda-compile-indexed")))
    (cuda-remote--compile 'indexed (list n arg-kinds) (list n))))
(define (cuda-compile-block proc arg-kinds)
  (let ((n (cuda-remote--name-of proc "cuda-compile-block")))
    (cuda-remote--compile 'block (list n arg-kinds) (list n))))
(define (cuda-compile-reduce op type identity . opt)
  (let ((n (cuda-remote--name-of op "cuda-compile-reduce")))
    (if (pair? opt)
        (let ((m (cuda-remote--name-of (car opt) "cuda-compile-reduce")))
          (cuda-remote--compile 'reduce (list n type identity m (cadr opt)) (list n m)))
        (cuda-remote--compile 'reduce (list n type identity) (list n)))))

;;; A kernel whose sources changed since it was compiled is compiled again; the old one is released.
(define (cuda-remote--current! k who)
  (if (not (cuda-kernel? k)) (error (string-append who ": not a CUDA kernel") k))
  (cuda-remote--live! k who)
  (let ((now (cuda-remote--closure (vector-ref k 5))))
    (if (not (equal? (cuda-remote--serials (car now)) (vector-ref k 8)))
        (let ((nk (cuda-remote--compile (vector-ref k 3) (vector-ref k 4) (vector-ref k 5))))
          (cuda-remote--eval (list 'crs-release cuda-remote--sid (list 'quote (list (vector-ref k 2)))))
          (let loop ((i 2)) (if (< i 10) (begin (vector-set! k i (vector-ref nk i)) (loop (+ i 1)))))))))

(define (cuda-release! k)
  (cuda-remote--live! k "cuda-release!")
  (cuda-remote--eval (list 'crs-release cuda-remote--sid (list 'quote (list (vector-ref k 2))))))

;;; -- arrays ------------------------------------------------------------------------------------------
(define (cuda-remote--array-shape a)
  (let loop ((i (- (array-rank a) 1)) (acc '()))
    (if (< i 0) acc (loop (- i 1) (cons (array-dim a i) acc)))))

(define (make-cuda-array type shape)
  (cuda-remote--drain!)
  (let* ((sh (if (pair? shape) shape (list shape)))
         (id (cuda-remote--eval (list 'crs-make-array cuda-remote--sid (list 'quote type) (list 'quote sh)))))
    (vector 'cuda-remote-array cuda-remote--sid id type sh (make-reap-token id))))

(define (cuda-free! a)
  (cuda-remote--live! a "cuda-free!")
  (cuda-remote--eval (list 'crs-release cuda-remote--sid (list 'quote (list (vector-ref a 2))))))

(define (cuda-remote--handle k) (cons cuda-remote--sid k))

(define (cuda-array-upload! g a)
  (cuda-remote--live! g "cuda-array-upload!")
  (let ((h (cuda-remote--handle 'up)))
    (cuda-remote--io (lambda () (llip-array-upload! cuda-remote--conn h a)))
    (cuda-remote--eval (list 'crs-upload cuda-remote--sid (vector-ref g 2) (list 'quote h)))))

(define (cuda-array-download! a g)
  (cuda-remote--live! g "cuda-array-download!")
  (let ((h (cuda-remote--handle 'down)))
    (cuda-remote--eval (list 'crs-stage-download cuda-remote--sid (vector-ref g 2) (list 'quote h)))
    (array-copy! a (cuda-remote--io (lambda () (llip-array-download cuda-remote--conn h))))
    a))

(define (cuda-array->array g)
  (cuda-remote--live! g "cuda-array->array")
  (let ((h (cuda-remote--handle 'down)))
    (cuda-remote--eval (list 'crs-stage-download cuda-remote--sid (vector-ref g 2) (list 'quote h)))
    (cuda-remote--io (lambda () (llip-array-download cuda-remote--conn h)))))

(define (cuda-remote-ref x)
  (cuda-remote--live! x "cuda-remote-ref")
  (list 'crs-obj cuda-remote--sid (vector-ref x 2)))

;;; Ship define-cuda procedures, and those they call, for a batch to call by name on the server.
(define (cuda-remote-ship! . procs)
  (let* ((cl (cuda-remote--closure (map (lambda (p) (if (symbol? p) p (cuda-remote--name-of p "cuda-remote-ship!"))) procs)))
         (forms (append (cuda-remote--unshipped! (car cl)) (cuda-remote--globals (cdr cl)))))
    (if (pair? forms) (cuda-remote--eval (list 'crs-define (list 'quote forms))))
    (length forms)))

(define (cuda-remote-batch expr) (cuda-remote--drain!) (cuda-remote--eval (list 'crs-batch (list 'quote expr))))

;;; -- launches ----------------------------------------------------------------------------------------
;;; Each argument becomes a reference the server decodes: a GPU array (obj . ID), an ordinary array
;;; uploaded now as (arr . HANDLE), a scalar as itself.  Returns (refs . ((array . handle) ...)).
(define (cuda-remote--args args who)
  (let loop ((as args) (k 0) (refs '()) (ups '()))
    (if (null? as) (cons (reverse refs) ups)
        (let ((a (car as)))
          (cond ((cuda-array? a) (cuda-remote--live! a who)
                                 (loop (cdr as) (+ k 1) (cons (cons 'obj (vector-ref a 2)) refs) ups))
                ((array? a) (let ((h (cuda-remote--handle k)))
                              (cuda-remote--io (lambda () (llip-array-upload! cuda-remote--conn h a)))
                              (loop (cdr as) (+ k 1) (cons (cons 'arr h) refs) (cons (cons a h) ups))))
                (else (loop (cdr as) (+ k 1) (cons a refs) ups)))))))

(define (cuda-remote--launch k kind shape args back who)
  (cuda-remote--drain!)
  (cuda-remote--current! k who)
  (let* ((pa (cuda-remote--args args who))
         (gl (cuda-remote--globals (vector-ref k 7)))
         (call (list 'crs-launch cuda-remote--sid (list 'quote kind) (vector-ref k 2) (list 'quote shape) (list 'quote (car pa))))
         (r (cuda-remote--eval (list 'begin (list 'crs-define (list 'quote gl))
                                     (if (null? (cdr pa)) call (list 'let (list (list 'r call)) '(crs-sync) 'r))))))
    (for-each (lambda (u) (if (back (car u)) (array-copy! (car u) (cuda-remote--io (lambda () (llip-array-download cuda-remote--conn (cdr u)))))))
              (cdr pa))
    r))

(define (cuda-launch! k out . ins)
  (let ((outs (if (or (array? out) (cuda-array? out)) (list out) out)))
    (cuda-remote--launch k 'elementwise (list (length outs)) (append outs ins) (lambda (a) (memq a outs)) "cuda-launch!")
    #t))

(define (cuda-launch-indexed! k dims . args)
  (cuda-remote--launch k 'indexed (if (pair? dims) dims (list dims)) args (lambda (a) #t) "cuda-launch-indexed!")
  #t)

(define (cuda-launch-block! k blocks threads . args)
  (cuda-remote--launch k 'block (list blocks threads) args (lambda (a) #t) "cuda-launch-block!")
  #t)

(define (cuda-reduce r . ins)
  (cuda-remote--launch r 'reduce '() ins (lambda (a) #f) "cuda-reduce"))

(define (cuda-launch-async! k on-done dims . args)
  (if cuda-remote--pending (error "cuda-launch-async!: a launch is already in flight"))
  (cuda-remote--drain!)
  (cuda-remote--current! k "cuda-launch-async!")
  (for-each (lambda (a) (if (array? a) (error "cuda-launch-async!: arrays must be GPU arrays (make-cuda-array)" a))) args)
  (let ((pa (cuda-remote--args args "cuda-launch-async!"))
        (gl (cuda-remote--globals (vector-ref k 7))))
    (cuda-remote--io
     (lambda ()
       (llip-conn-send cuda-remote--conn
                       (list 'eval (list 'begin (list 'crs-define (list 'quote gl))
                                         (list 'crs-launch cuda-remote--sid ''indexed (vector-ref k 2)
                                               (list 'quote (if (pair? dims) dims (list dims))) (list 'quote (car pa)))
                                         '(crs-sync) ''crs-done)))))
    (set! cuda-remote--pending on-done)
    #t))
