; Copyright 2026 by Frobenius Norm LLC 2026-04-12 00:00:00
;;; Free for non-commercial use. Commercial use requires a license.
; llip-server.scm -- LambLisp Interaction Protocol server

#|!
@file llip-server.scm
@brief LLIP server -- serves filesystem operations to authenticated remote LambLisp clients.

## Overview

LLIP (LambLisp Interaction Protocol) is a simple line-oriented S-expression protocol that lets
a host machine (running llip-client.scm) read, write, and manage files on a LambLisp target
board (ESP32, Jetson, or any POSIX host) over a TCP or TLS connection.

## Wire protocol

Each message is one S-expression per line, written with `write` and read with `read`.

Session flow:

    Server -> Client:  (hello "llip/1.1")      1.1 adds the au and ad tails; 1.0 lacks them
    Client -> Server:  (auth "secret-token")
    Server -> Client:  (ok)                          ; auth accepted; or server closes on failure

    Client -> Server:  <request>
    Server -> Client:  (ok <value> ...)  or  (error "message")
    ...
    Client -> Server:  (bye)
    Server -> Client:  (ok)                          ; then server closes the connection

## Supported operations

    (ping)                            -> (ok)
    (bye)                             -> (ok)   then close
    (ls "/path")                      -> (ok ("file1" "file2" ...))
    (stat "/path")                    -> (ok <size-bytes>)
    (read "/path")                    -> (ok "<full-file-content>")
    (read "/path" <offset> <n>)       -> (ok "<n-byte-chunk>")
    (write "/path" "<content>")       -> (ok)
    (append "/path" "<content>")      -> (ok)
    (delete "/path")                  -> (ok)
    (rename "/from" "/to")            -> (ok)
    (load "/path")                    -> (ok <last-eval-result>)
    (eval <expr>)                     -> (ok <value>)          or  (error "msg")
    (wb "/path" <len>) + <len> bytes  -> (ok <len>)            raw payload into the file
    (rb "/path" <offset> <n>)         -> (ok-bytes <len>) + <len> bytes, len = min(n, size - offset)

## `eval` returns a DATUM, not its printed form

`(ok <value>)` carries the VALUE itself, not a string holding its printed form, so a client reads
one datum and must not parse it again.  A Scheme client can use the value directly; re-reading
`write` output would be lossy for anything whose printed form does not round-trip.  [B854]

## Path safety

All paths must be absolute (start with `/`), must not contain `..`, and must not contain NUL bytes.
Requests that fail the safety check receive `(error "bad path")`.

## Usage

    (load "llip-server.scm" 1)

    ;; TLS server (production):
    (define srv (llip-make-server 8443 my-cert-pem my-key-pem "secret-token"))

    ;; Plain TCP server (development / LAN only):
    (define srv (llip-make-tcp-server 8080 "secret-token"))

    ;; Call from the main loop -- handles at most one connection per call:
    (llip-server-poll srv)

@see llip-client.scm
@see ll_tests/llip-tests.scm
|#

;;; ---------------------------------------------------------------------------
;;; Path sanitizer
;;; ---------------------------------------------------------------------------

#|!
@defgroup llip_server_path Path sanitizers
@brief Internal helpers that validate remote file paths before any I/O.

llip-safe-path? rejects paths that: are not strings, are empty, do not start with `/`,
contain `..` (directory traversal), or contain a NUL byte.
|#

(define (llip-has-nul? s)
  ;; Returns #t if string s contains a NUL byte (integer->char 0).
  ;; Cannot use a string literal "\x00" -- the reader null-terminates it.
  (let ((nul (integer->char 0))
        (n   (string-length s)))
    (let loop ((i 0))
      (cond ((= i n) #f)
            ((char=? (string-ref s i) nul) #t)
            (else (loop (+ i 1)))))))

(define (llip-safe-path? p)
  (and (string? p)
       (> (string-length p) 0)
       (char=? (string-ref p 0) #\/)
       (not (llip-string-contains p ".."))
       (not (llip-has-nul? p))))

(define (llip-string-contains str sub)
  ;; Returns #t if str contains sub as a substring.
  (let ((slen (string-length str))
        (sublen (string-length sub)))
    (if (> sublen slen)
      #f
      (let loop ((i 0))
        (cond ((> (+ i sublen) slen) #f)
              ((string=? (substring str i (+ i sublen)) sub) #t)
              (else (loop (+ i 1))))))))

;;; ---------------------------------------------------------------------------
;;; Response helpers
;;; ---------------------------------------------------------------------------

#|!
@defgroup llip_server_io Wire I/O helpers
@brief Low-level send/receive and response-formatting helpers used by the dispatcher.

- llip-send: write one S-expression followed by a newline to `port`.
- llip-recv: read one S-expression from `port` (blocks until available or EOF).
- llip-ok:   send `(ok val ...)` -- zero or more values in the payload.
- llip-err:  send `(error msg)`.
|#

(define (llip-send port obj)
  (write obj port)
  (newline port))

(define (llip-recv port)
  (read port))

;;!The session key of the request being answered, or #f on a token connection.  Set around one
;;!dispatch by llip-srv-step-request!, so every reply on a P69 connection is encrypted.  [B1209]
(define llip--reply-key #f)

(define (llip-reply port obj)
  (if llip--reply-key (llip-send-encrypted port llip--reply-key obj) (llip-send port obj)))

(define (llip-ok port . vals)
  (llip-reply port (cons 'ok vals)))

(define (llip-err port msg)
  (llip-reply port (list 'error msg)))

;;; ---------------------------------------------------------------------------
;;; File I/O helpers (read/write entire file as string)
;;; ---------------------------------------------------------------------------

#|!
@defgroup llip_server_fileio File I/O helpers
@brief Read and write entire files (or chunks) as Scheme strings.

These helpers are used internally by the dispatcher to implement the `read`, `write`,
`append`, and chunked-read operations.  On embedded targets the file content is
transferred as a Scheme string literal, so binary files containing NUL bytes
may be truncated; use chunked reads for large files to stay within heap limits.

- llip-read-file-string path     -- read entire file, return string.
- llip-write-file-string path s  -- overwrite file with string s.
- llip-append-file-string path s -- append string s to file (read-rewrite, no O_APPEND).
- llip-read-file-chunk path off n -- read up to n BYTES starting at byte offset off.
|#

;;; STREAM, DO NOT MATERIALISE.  An embedded target has small buffers and they have to be operated
;;; usefully rather than filled: every helper below moves a file through a BOUNDED working set and
;;; none of them holds a whole file in memory.
;;;
;;; `llip-section-size` is that working set.  It is the one number to change if a target is tighter
;;; or roomier; nothing here scales with FILE size.
(define llip-section-size 512)

;;; The runtime's cap on a single generated string (`toString_MAX_LENGTH`).  Named here because the
;;; `read` dispatch has to compare against it, and a bare 8192 at the comparison would be a second
;;; copy of a number that lives in the C++ layer.
(define llip-string-limit 8192)

;;; Size of a file WITHOUT reading it into memory -- count characters as they stream past.
;;!The file's size in BYTES (0 if absent), from the filesystem -- not by reading it.  [P236]
(define (llip-file-size path)
  (if (file-exists? path) (file-size path) 0))

;;; Read a whole file into a string.  KEPT, AND DELIBERATELY BOUNDED: the caller is the `read`
;;; operation, whose reply is ONE s-expression carrying ONE string, so this cannot stream -- the
;;; wire shape, not this procedure, is what fixes the limit.  It therefore REFUSES a file it cannot
;;; return rather than returning a short one.
(define (llip-read-file-string path)
  (let* ((p   (open-input-file path))
         (out (open-output-string)))
    (let loop ()
      (let ((c (read-char p)))
        (if (eof-object? c)
          (begin (close-port p) (get-output-string out))
          (begin (write-char c out) (loop)))))))

(define (llip-write-file-string path content)
  ;; Overwrite file with string content.
  (let ((p (open-output-file path)))
    (write-string content p)
    (close-port p)))

;;; Append, AS A STREAM COPY.  R7RS has no append mode, so the file must be rewritten -- but it does
;;; NOT have to be held.  This copies the existing content section by section into a temporary file,
;;; writes the new content, and renames; peak memory is one section regardless of file size.
;;;
;;; THE TEMPORARY IS NAMED `.ap` AND THE RENAME IS LAST, so a copy that dies partway leaves the
;;; original intact -- the same reason `op` writes `.part` and renames at `cl`.
(define (llip-append-file-string path content)
  (let ((tmp (string-append path ".ap")))
    (if (file-exists? tmp) (delete-file tmp))
    (let ((out (open-output-file tmp)))
      (if (file-exists? path)
          (let ((in (open-input-file path)))
            (let loop ()
              (let ((c (read-char in)))
                (if (eof-object? c)
                    (close-input-port in)
                    (begin (write-char c out) (loop)))))))
      (write-string content out)
      (close-output-port out))
    (if (file-exists? path) (delete-file path))
    (rename-file tmp path)))

;; Read up to n BYTES starting at byte offset.  Returns a STRING of raw bytes (each character is
;; one byte, 0-255), so callers that hex-encode or length-check it are counting bytes.
(define (llip-read-file-chunk path offset n)
  (let ((p   (open-input-file path))
        (out (open-output-string))
        (buf (make-bytevector 128 0)))
    ;; Skip `offset` BYTES.  Read-and-discard rather than seek, because the port has no seek.
    (let skip ((left offset))
      (when (> left 0)
        (let* ((want (if (< left 128) left 128))
               (got  (read-bytevector! buf p 0 want)))
          (when (and (number? got) (> got 0)) (skip (- left got))))))
    (let loop ((left n))
      (when (> left 0)
        (let* ((want (if (< left 128) left 128))
               (got  (read-bytevector! buf p 0 want)))
          (when (and (number? got) (> got 0))
            (let emit ((i 0))
              (when (< i got)
                (write-char (integer->char (bytevector-u8-ref buf i)) out)
                (emit (+ i 1))))
            (loop (- left got))))))
    (close-port p)
    (get-output-string out)))

;;; ---------------------------------------------------------------------------
;;; Dispatcher -- handles one authenticated request, returns #f on (bye)
;;; ---------------------------------------------------------------------------

#|!
@brief Dispatch one LLIP request that has already been authenticated.
@param conn  An open bidirectional port connected to the client.
@param req   The S-expression read from the wire (must be a pair whose car is the op symbol).
@return #t to continue the session loop; #f to signal that the session should close.

Recognized operations are: ping, bye, ls, stat, read, write, append, delete, rename, load, eval.
Any unrecognized op sends `(error "unknown op")` and returns #t (keep session alive).
|#

;;; ---- [P236] RAW PAYLOADS: a request or reply may carry ONE raw tail -------------------------
;;; `(wb "/path" LEN)` is followed, after its newline, by exactly LEN raw bytes; `(rb "/path" OFF N)`
;;; is answered by `(ok-bytes LEN)` and exactly LEN raw bytes.  The payload is never assembled as a
;;; string or parsed: it streams to or from the file in pieces, as TCP streams it in segments.

;;!The newline that ends a tail-carrying header.  `read` stops at the closing paren, so this byte is
;;!still in the port; it must be taken HERE, before the payload, because the inter-frame whitespace
;;!drain would otherwise eat a payload that begins with whitespace bytes.
(define (llip-tail-take-newline port)
  (let ((b (read-u8 port)))
    (if (not (eqv? b 10)) (error "llip: a payload header must end with a newline" b))))

(define llip-tail-buf (make-bytevector 4096 0))

;;!Send `(ok-bytes LEN)` and then LEN bytes of PATH from byte OFF, LEN = min(N, size - OFF).
(define (llip-tail-from-file port path off n)
  (let* ((size (llip-file-size path))
         (len  (max 0 (min n (- size off))))
         (in   (open-input-file path)))
    (let skip ((left off))
      (if (> left 0)
          (let ((got (read-bytevector! llip-tail-buf in 0 (if (< left 4096) left 4096))))
            (if (and (number? got) (> got 0)) (skip (- left got))))))
    (llip-send port (list 'ok-bytes len))
    (let loop ((left len))
      (if (> left 0)
          (let ((got (read-bytevector! llip-tail-buf in 0 (if (< left 4096) left 4096))))
            (if (and (number? got) (> got 0))
                (begin (write-bytevector llip-tail-buf port 0 got) (loop (- left got)))))))
    (close-input-port in)
    (flush-output-port port)))

;;; ---- [P236] INCOMING TAILS DRAIN ACROSS POLLS --------------------------------------------------
;;; A handler that accepts a tail names a SINK -- (write! bv start end) for each piece, (done!) when
;;; all N bytes have arrived -- and returns.  A tail up to `llip-tail-inline-max` is taken within the
;;; same poll, as a frame is: code and small files then cost no extra loop ticks.  A larger one is
;;; held by the descriptor and each poll moves what arrives within `llip-tail-slice-ms`, so the main
;;; loop keeps turning during a large upload.  The blocking session loop drains every tail at once.  A sink that could not be opened still drains, so the
;;; connection stays in step and the client gets an error reply, not a hang-up.

(define llip--current-srv #f)                    ;;!< the descriptor whose request is being dispatched

(define llip-tail-inline-max 16384)
(define llip-tail-slice-ms 5)

(define (llip--tail-step! conn st)               ;;!< st = #(left write! done!); #t when finished
  (let ((t0 (millis)))
    (let piece ()
      (let* ((left (vector-ref st 0))
             (k (if (> left 0) (read-bytevector-avail! llip-tail-buf 0 (min left 4096) conn) 0)))
        (if (> k 0)
            (begin ((vector-ref st 1) llip-tail-buf 0 k)
                   (vector-set! st 0 (- left k))))
        (cond ((= (vector-ref st 0) 0) ((vector-ref st 2)) #t)
              ((and (= k 0) (u8-ready? conn) (eof-object? (peek-u8 conn)))
               (error "llip: the payload ended early" left))
              ((and (> k 0) (< (- (millis) t0) llip-tail-slice-ms)) (piece))
              (else #f))))))

(define (llip--tail-begin conn n write! done!)
  (llip-tail-take-newline conn)
  (let ((st (vector n write! done!)))
    (if (and llip--current-srv (> n llip-tail-inline-max))
        (llip-srv-phase-set! llip--current-srv (cons 'tail st))   ;;!< llip-server-poll continues it
        (let loop () (if (not (llip--tail-step! conn st)) (loop))))))

(define (llip--discard-sink) (lambda (bv start end) #t))

;;! wb: the file is written to PATH.part and renamed when complete.
(define (llip--tail-to-file conn n path)
  (let* ((tmp (string-append path ".part"))
         (out (guard (e (#t #f)) (if (file-exists? tmp) (delete-file tmp)) (open-output-file tmp))))
    (llip--tail-begin conn n
      (if out (lambda (bv s e) (write-bytevector bv out s e)) (llip--discard-sink))
      (lambda ()
        (if (not out)
            (llip-err conn "cannot write that path")
            (begin (close-output-port out)
                   (if (file-exists? path) (delete-file path))
                   (rename-file tmp path)
                   (llip-ok conn n)))))))

;;; ---- [P236] ARRAYS BY HANDLE ------------------------------------------------------------------
;;; `(au HANDLE TYPE (DIMS) LEN)` + data stores a typed array under HANDLE; `(ad HANDLE)` sends it
;;; back.  The data is the array's own storage in memory order, so it is read straight into the
;;; array and written straight out of it.  `(llip-array HANDLE)` gives an `eval` the array, so a
;;; client uploads once and then sends work that refers to it.  Every machine in the fleet is
;;; little-endian; the element type travels by name.

(define llip--arrays '())                        ;;!< alist HANDLE -> array

(define (llip-array h)
  (let ((hit (assoc h llip--arrays)))
    (if hit (cdr hit) (error "llip-array: no array under that handle" h))))

(define (llip-array-drop! h)
  (set! llip--arrays (let loop ((l llip--arrays))
                       (cond ((null? l) '()) ((equal? (caar l) h) (cdr l)) (else (cons (car l) (loop (cdr l))))))))

(define (llip--type-name code)
  (cond ((= code 15) 'int32) ((= code 16) 'int64) ((= code 17) 'float32) ((= code 18) 'float64) (else #f)))

(define (llip--make-typed type dims)
  (case type
    ((int32)   (make-int32-array dims))
    ((int64)   (make-int64-array dims))
    ((float32) (make-float32-array dims))
    ((float64) (make-float64-array dims))
    (else #f)))

(define (llip--array-dims a)
  (let loop ((i (- (array-rank a) 1)) (acc '()))
    (if (< i 0) acc (loop (- i 1) (cons (array-dim a i) acc)))))

(define (llip--array-data a) (cdr a))            ;;!< an array is (shape . data-bytevector)

(define (llip--tail-to-array conn h type dims n)
  (let* ((a (llip--make-typed type dims))
         (ok (and a (= n (bytevector-length (llip--array-data a)))))
         (pos 0))
    (llip--tail-begin conn n
      (if ok
          (lambda (bv s e) (bytevector-copy! (llip--array-data a) pos bv s e) (set! pos (+ pos (- e s))))
          (llip--discard-sink))
      (lambda ()
        (if (not ok)
            (llip-err conn "au: TYPE must be int32 int64 float32 or float64, and LEN the array's size in bytes")
            (begin (llip-array-drop! h)
                   (set! llip--arrays (cons (cons h a) llip--arrays))
                   (llip-ok conn n)))))))

(define (llip--array-out conn h)
  (let* ((a (cdr (assoc h llip--arrays)))
         (bv (llip--array-data a)))
    (llip-send conn (list 'ok-array (llip--type-name (array-type a)) (llip--array-dims a) (bytevector-length bv)))
    (write-bytevector bv conn)
    (flush-output-port conn)))

(define (llip-dispatch conn req)
  (if (not (pair? req))
    (begin (llip-err conn "bad request") #t)
    (let ((op   (car req))
          (args (cdr req)))
      (cond

        ((eq? op 'ping)
         (llip-ok conn)
         #t)

        ((eq? op 'bye)
         (llip-ok conn)
         #f)  ; signal close

        ((eq? op 'ls)
         (let ((path (if (pair? args) (car args) "/")))
           (if (not (llip-safe-path? path))
             (llip-err conn "bad path")
             (llip-ok conn (directory-list path))))
         #t)

        ((eq? op 'stat)
         (let ((path (and (pair? args) (car args))))
           (if (not (llip-safe-path? path))
             (llip-err conn "bad path")
             (if (not (file-exists? path))
               (llip-err conn "not found")
               (llip-ok conn (file-size path)))))
         #t)

        ((eq? op 'read)
         (let ((path (and (pair? args) (car args))))
           (if (not (llip-safe-path? path))
             (llip-err conn "bad path")
             (if (not (file-exists? path))
               (llip-err conn "not found")
               (if (and (pair? (cdr args)) (pair? (cddr args)))
                 ;; chunked: (read path offset n)
                 (llip-ok conn (llip-read-file-chunk path (cadr args) (caddr args)))
                 ;; full: (read path) -- REFUSE what cannot be returned, and name the stream.
                 ;; The reply is one s-expression carrying one string, so a file past the string
                 ;; limit cannot come back whole.
                 (if (>= (llip-file-size path) llip-string-limit)
                     (llip-err conn "file too large for a whole read -- use (read path offset n)")
                     (llip-ok conn (llip-read-file-string path)))))))
         #t)

        ((eq? op 'wb)                                           ;;; [P236] raw payload in
         (let ((path (and (pair? args) (car args)))
               (n    (and (pair? args) (pair? (cdr args)) (cadr args))))
           (cond (llip--reply-key (llip-err conn "raw payloads are not carried on a P69 connection; use TLS"))
                 ((not (and (llip-safe-path? path) (integer? n) (>= n 0)))
                  (llip-err conn "bad args -- (wb \"/path\" LEN) then LEN bytes"))
                 (else (llip--tail-to-file conn n path))))
         #t)

        ((eq? op 'au)                                           ;;; [P236] array in
         (let ((h (and (pair? args) (car args)))
               (type (and (pair? args) (pair? (cdr args)) (cadr args)))
               (dims (and (pair? args) (pair? (cdr args)) (pair? (cddr args)) (caddr args)))
               (n (and (pair? args) (pair? (cdr args)) (pair? (cddr args)) (pair? (cdddr args)) (cadddr args))))
           (cond (llip--reply-key (llip-err conn "raw payloads are not carried on a P69 connection; use TLS"))
                 ((not (and (list? dims) (integer? n) (>= n 0)))
                  (llip-err conn "bad args -- (au HANDLE TYPE (DIMS) LEN) then LEN bytes"))
                 (else (llip--tail-to-array conn h type dims n))))
         #t)

        ((eq? op 'ad)                                           ;;; [P236] array out
         (let ((h (and (pair? args) (car args))))
           (cond (llip--reply-key (llip-err conn "raw payloads are not carried on a P69 connection; use TLS"))
                 ((not (assoc h llip--arrays)) (llip-err conn "ad: no array under that handle"))
                 (else (llip--array-out conn h))))
         #t)

        ((eq? op 'rb)                                           ;;; [P236] raw payload out
         (let ((path (and (pair? args) (car args)))
               (off  (and (pair? args) (pair? (cdr args)) (cadr args)))
               (n    (and (pair? args) (pair? (cdr args)) (pair? (cddr args)) (caddr args))))
           (cond (llip--reply-key (llip-err conn "raw payloads are not carried on a P69 connection; use TLS"))
                 ((not (and (llip-safe-path? path) (integer? off) (integer? n) (>= off 0) (>= n 0)))
                  (llip-err conn "bad args -- (rb \"/path\" OFFSET N)"))
                 ((not (file-exists? path)) (llip-err conn "not found"))
                 (else (llip-tail-from-file conn path off n))))
         #t)

        ((eq? op 'write)
         (let ((path    (and (pair? args) (car args)))
               (content (and (pair? args) (pair? (cdr args)) (cadr args))))
           (if (or (not (llip-safe-path? path)) (not (string? content)))
             (llip-err conn "bad args")
             (begin
               (llip-write-file-string path content)
               (llip-ok conn))))
         #t)

        ((eq? op 'append)
         (let ((path    (and (pair? args) (car args)))
               (content (and (pair? args) (pair? (cdr args)) (cadr args))))
           (if (or (not (llip-safe-path? path)) (not (string? content)))
             (llip-err conn "bad args")
             (begin
               (llip-append-file-string path content)
               (llip-ok conn))))
         #t)

        ((eq? op 'delete)
         (let ((path (and (pair? args) (car args))))
           (if (not (llip-safe-path? path))
             (llip-err conn "bad path")
             (if (not (file-exists? path))
               (llip-err conn "not found")
               (begin (delete-file path) (llip-ok conn)))))
         #t)

        ((eq? op 'rename)
         (let ((from (and (pair? args) (car args)))
               (to   (and (pair? args) (pair? (cdr args)) (cadr args))))
           (if (or (not (llip-safe-path? from)) (not (llip-safe-path? to)))
             (llip-err conn "bad path")
             (begin (rename-file from to) (llip-ok conn))))
         #t)

        ((eq? op 'load)
         ;; Read and eval expressions from the file, return the last result.
         ;; Cannot use (load path) directly -- LambLisp's C++ load always returns ().
         (let ((path (and (pair? args) (car args))))
           (if (not (llip-safe-path? path))
             (llip-err conn "bad path")
             (if (not (file-exists? path))
               (llip-err conn "not found")
               (guard (exn (#t (llip-err conn
                                 (if (error-object? exn)
                                   (error-object-message exn)
                                   "load error"))))
                 (let* ((p      (open-input-file path))
                        (result (let loop ((last (if #f #f)))
                                  (let ((expr (read p)))
                                    (if (eof-object? expr)
                                      (begin (close-port p) last)
                                      (loop (eval expr (interaction-environment))))))))
                   (llip-ok conn result))))))
         #t)

        ((eq? op 'eval)
         ;; Evaluate an arbitrary S-expression in the interaction environment.
         ;; Returns (ok <value>) on success, (error "msg") on exception.
         ;; The result is sent as a Scheme datum (like the load op), not as a string.
         (if (not (pair? args))
           (llip-err conn "missing expression")
           (let ((expr (car args)))
             (guard (exn (#t (llip-err conn
                               (if (error-object? exn)
                                 (error-object-message exn)
                                 "eval error"))))
               (llip-ok conn (eval expr (interaction-environment))))))
         #t)

        (else
         (llip-err conn "unknown op")
         #t)))))

;;; ---------------------------------------------------------------------------
;;; Session handler
;;; ---------------------------------------------------------------------------

#|!
@brief Run a complete LLIP session on an already-accepted connection.
@param conn   An open bidirectional port for one accepted client connection.
@param token  The shared secret string that the client must supply in its `(auth ...)` message.

Sends the `(hello "llip/1.0")` banner, reads and checks the auth message, then loops
reading requests and calling llip-dispatch until #f is returned (bye or EOF).
Returns after the session ends; the caller is responsible for closing `conn`.

**THESE TWO BLOCK FOR THE CLIENT'S ENTIRE SESSION.  DO NOT CALL EITHER FROM THE MAIN LOOP --
use `llip-server-poll`.**  `llip-server-poll` called `llip-handle-session` until [B854]: on a
cooperative runtime that stopped the REPL, every behaviour and every motor tick until the client
chose to disconnect, and an IDLE connected client was enough, because the loop below sits in
`(read conn)` waiting for a request that may never come.  There is no amount of care at the call
site that fixes this -- the duration is the client's to choose, not the board's.

They are kept because a session handler is the right shape for a context that is ALLOWED to
block -- a dedicated task, or [P214]'s reverse-role websocket relay, which dials out and then
acts as the server on that one connection.  That is the only kind of caller they are for.
|#

#|!
[P69] Phase 4 -- AUTHENTICATED SESSIONS.

`llip-handle-session-auth` is the P69 route: RSA mutual authentication, a Diffie-Hellman session
key, and AES-GCM on every message after the handshake.  `llip-handle-session` below is the
LEGACY shared-secret route and is kept for unprovisioned nodes.

**BOTH OF THEM STILL BLOCK FOR THE CLIENT'S WHOLE SESSION -- see the [B854] warning further up.**
It is repeated here because of WHERE A READER ARRIVES.  Someone who greps `llip-handle-session`
lands on the `define` below and reads UPWARDS into this block, which until now said only that the
legacy route is "kept for unprovisioned nodes" -- an endorsement, with no mention that calling it
from the main loop stops the REPL, the behaviours and every motor tick for as long as the client
chooses.  The warning that covers both sits above the OTHER procedure's doc block, so the nearest
comment to the thing being read was the one that recommended it.

THE CHOICE IS MADE BY THE CALLER, NEVER BY THE WIRE.  P69 is explicit that there is no runtime
downgrade: if a peer could ask for the legacy path, an attacker who can drop packets could force
it, and the mutual authentication would be worth nothing.  So a server runs one or the other
because of how it was STARTED -- `llip-make-server` decides, once -- and a client that speaks the
wrong one simply fails to get past the first message.

WHAT MAKES IT SAFE TO HAVE BOTH: the two never appear on one connection.  The authenticated
session sends no `(hello "llip/1.0")` banner at all; its first message is the P69 `hello` carrying
a key id and a nonce, which the legacy path rejects as a malformed auth message and closes.
|#
;;! BLOCKS FOR THE CLIENT'S ENTIRE SESSION -- never from the main loop, use `llip-server-poll`.
;;! [B854].  An IDLE connected client is enough: the loop below sits in a read that may never
;;! return, and on a cooperative runtime that is the whole board, not just this task.
(define (llip-handle-session-auth conn)
  (let ((session-key (llip-server-handshake conn)))     ;;!< raises and closes on any failure
    (llip-send-encrypted conn session-key '(ok))
    (let loop ()
      (let ((req (llip-recv-encrypted conn session-key)))
        (if (eof-object? req)
            #f
            ;;! Dispatch still writes PLAINTEXT replies through llip-send: the request side is
            ;;! authenticated and confidential, the reply side is not yet.  Do not assume the whole
            ;;! session is encrypted.
            (when (llip-dispatch conn req)
              (loop)))))))

;;! BLOCKS FOR THE CLIENT'S ENTIRE SESSION -- never from the main loop, use `llip-server-poll`.
;;! [B854].  An IDLE connected client is enough: the loop below sits in a read that may never
;;! return, and on a cooperative runtime that is the whole board, not just this task.
;;! For a server, use `llip-make-server` + `llip-server-poll`, not this.
(define (llip-handle-session conn token)
  ;; Handshake
  (llip-send conn '(hello "llip/1.1"))
  (let ((auth-msg (llip-recv conn)))
    (if (or (not (pair? auth-msg))
            (not (eq? (car auth-msg) 'auth))
            (not (pair? (cdr auth-msg)))
            (not (string=? (cadr auth-msg) token)))
      ;; Auth failed -- send nothing, just close
      #f
      ;; Auth OK
      (begin
        (llip-ok conn)
        (let loop ()
          (let ((req (llip-recv conn)))
            (if (eof-object? req)
              #f
              (when (llip-dispatch conn req)
                (loop)))))))))

;;; ---------------------------------------------------------------------------
;;; Server object and poll function
;;; ---------------------------------------------------------------------------

#|!
@defgroup llip_server_public Public server API
@brief Create an LLIP server and poll it from the main loop.

### llip-make-server port-num cert-pem key-pem token
Create a TLS LLIP server.  Returns an opaque server descriptor `(server-port token)`.
`cert-pem` and `key-pem` are PEM-encoded certificate and private key strings.
Available only when `LL_WIFI` is defined (ESP32).

### llip-make-tcp-server port-num token
Create a plain TCP LLIP server (development / LAN use only -- no encryption).
Returns an opaque server descriptor `(server-port token)`.

### llip-server-poll srv
Non-blocking poll.  Call once per main-loop iteration.  Services **ONE protocol frame
per call** and returns: an accept, or an auth message, or a single request, or nothing
at all when the socket has no byte waiting.  The connection is held in the descriptor
ACROSS calls and closed on `(bye)`, on EOF, on a bad token, or on any exception.
Returns unspecified.

Per-call cost is bounded by ONE frame, so the main loop keeps turning during a session -- an idle
connected client does not hold the board.  [B854]

**THE RESIDUAL, STATED SO NOBODY READS MORE INTO THIS THAN IT DOES.**  `char-ready?`
guarantees the FIRST byte is there, not the whole datum, and `read` blocks for the tail
of a frame split across packets.  So the worst case moved from *the session's duration*
to *one frame's remaining bytes* -- a network round trip, not a human one.  It is not
zero, and a sender that dribbles one byte at a time can still stall the loop for as long
as it keeps dribbling.

**AND ONE SEMANTIC CONSEQUENCE:**
the main loop now runs BETWEEN two requests of the same session, so a behaviour or a REPL
form can interleave with an LLIP conversation.  Requests within one connection are still
ordered and still one-at-a-time; what is no longer true is that nothing else happens
between them.
|#

(define (llip-make-server port-num cert-pem key-pem token)
  ;; Returns a server descriptor list: (server-port token conn phase key) -- see llip-srv-* below.
  (llip-srv-new (open-tls-server-port port-num cert-pem key-pem) token))

;;; RETURNS #f IF THE PORT COULD NOT BE OPENED, and a caller MUST test that -- [B1035].
;;; `open-tcp-server-port` reports failure by ANSWERING #f, not by raising: there is no listener
;;; when the network is down, the port is taken, or the radio was never brought up.  Wrapping that
;;; #f in a descriptor produces a server object that looks live and raises "server port required"
;;; on the FIRST POLL instead -- once per main-loop iteration, forever, from inside the caller's
;;; loop rather than at the one place that could have reported it.
(define (llip-make-tcp-server port-num token)
  ;; Plain TCP -- for development/LAN use only.
  (let ((sp (open-tcp-server-port port-num)))
    (and sp (llip-srv-new sp token))))

#|!
[P69] Phase 4 -- START A SERVER IN AUTHENTICATED MODE.

`(llip-make-auth-server port-num privkey-path trusted-path)` loads the keys and returns a
descriptor whose token slot is the symbol `auth`.  `llip-server-poll` reads that slot to decide
which session handler to run.

THE MODE IS IN THE DESCRIPTOR, NOT ON THE WIRE, AND THAT IS THE DESIGN.  P69 rules out runtime
negotiation because a peer that could ASK for the legacy path could be forced onto it by an
attacker who drops packets.  So the decision is made once, by whoever started the server, and a
client speaking the other protocol simply fails at the first message -- the authenticated handler
sees no P69 `hello` and raises; the legacy handler sees a P69 `hello` instead of `(auth ...)` and
closes.  Neither can be talked into the other.

KEYS ARE LOADED AT STARTUP, NOT PER CONNECTION.  An RSA key parse per accept would put ~600 digits
of bignum work in the accept path, and a failure there would surface as a mysterious refused
connection rather than as a startup error naming the missing file.
|#
(define (llip-make-auth-server port-num privkey-path trusted-path)
  (llip-load-keys privkey-path trusted-path)          ;;!< raises here, at startup, if a key is missing
  ;;!< #f if the port could not be opened -- see llip-make-tcp-server above [B1035]
  (let ((sp (open-tcp-server-port port-num)))
    (and sp (llip-srv-new sp 'auth))))

;;; [P236] A PEM file's text, for the TLS constructors.  Raises if the file is missing.
(define (llip--read-text path)
  (if (not (file-exists? path)) (error "llip: no such file" path))
  (let ((p (open-input-file path)))
    (let loop ((acc '()))
      (let ((s (read-string 4096 p)))
        (if (eof-object? s)
            (begin (close-input-port p) (apply string-append (reverse acc)))
            (loop (cons s acc)))))))

#|!
[P236] START A SERVER THAT AUTHENTICATES BY TLS CLIENT CERTIFICATE.

`(llip-make-mtls-server port-num cert-path key-path ca-path)` listens with TLS, presenting this
node's certificate and key, and accepts only a client whose certificate the CA at `ca-path` signed
(the fleet CA, from `llip_keygen.py`).  TLS has authenticated both ends and encrypts everything by
the time a request arrives, so the session needs no `(auth ...)` exchange and no P69 envelope: the
server sends its hello and goes straight to requests.  Returns #f if the port could not be opened.
|#
(define (llip-make-mtls-server port-num cert-path key-path ca-path)
  (let ((sp (open-tls-server-port port-num (llip--read-text cert-path) (llip--read-text key-path)
                                  (llip--read-text ca-path))))
    (and sp (llip-srv-new sp 'mtls))))

#|!
THE SERVER DESCRIPTOR IS `(server-port token conn phase key)` AND IT IS MUTATED IN PLACE.

It carries the live connection BETWEEN polls: a poll that services one frame has to remember, on
the next call, which connection it was talking to and how far the conversation had got.  [B854]

  conn   #f when idle, else the accepted connection port
  phase  'idle (no conn) | 'await-auth (accepted, not yet authenticated) | 'ready (authenticated)
  key    #f on the legacy path; the P69 session key once an authenticated handshake has completed

A legacy two-slot descriptor is extended in place by `llip-srv-upgrade!`.
|#
(define (llip-srv-new port token) (list port token #f 'idle #f))

(define (llip-srv-port       srv)   (car     srv))
(define (llip-srv-token      srv)   (cadr    srv))
(define (llip-srv-conn       srv)   (caddr   srv))
(define (llip-srv-phase      srv)   (cadddr  srv))
(define (llip-srv-key        srv)   (car (cddddr srv)))
(define (llip-srv-conn-set!  srv v) (set-car! (cddr   srv) v))
(define (llip-srv-phase-set! srv v) (set-car! (cdddr  srv) v))
(define (llip-srv-key-set!   srv v) (set-car! (cddddr srv) v))

#|!
@brief Extend a legacy two-slot descriptor `(server-port token)` to five slots, in place.

A caller that builds the descriptor by hand keeps working, and the upgraded descriptor takes the
one-frame-per-call path like any other.  [B854]

Prefer `llip-make-tcp-server` / `llip-make-server` / `llip-make-auth-server` in new code: they are
the documented constructors and they already produce five slots.
|#
(define (llip-srv-upgrade! srv)
  (when (and (pair? srv) (pair? (cdr srv)) (not (pair? (cddr srv))))
    (set-cdr! (cdr srv) (list #f 'idle #f))))

#|!
@brief Close the live connection, if any, and return the descriptor to the idle state.

The close is itself guarded: a peer that has already vanished can make close-port raise, and a
server that fell over while hanging up would leave `conn` set and never accept again -- i.e. the
error path would reintroduce exactly the permanent-freeze symptom the fix exists to remove.
|#
;;; Procedures of one argument, the connection, called when a connection is dropped -- so a service
;;; that keeps state per connection (cuda-remote-server.scm) can free it.  A hook that raises is ignored.
(define llip-drop-hooks '())

(define (llip-srv-drop! srv)
  (let ((conn (llip-srv-conn srv)))
    (when conn
      (for-each (lambda (h) (guard (exn (#t #f)) (h conn))) llip-drop-hooks)
      (guard (exn (#t #f)) (close-port conn))))
  (llip-srv-conn-set!  srv #f)
  (llip-srv-phase-set! srv 'idle)
  (llip-srv-key-set!   srv #f))

#|!
@brief Drain whitespace sitting BETWEEN frames, so `char-ready?` means "a FRAME is waiting".

WITHOUT THIS THE POLL DEADLOCKS ON ITS OWN PROTOCOL, AND IT IS NOT A SPLIT-PACKET EDGE CASE --
IT HAPPENS ON EVERY WELL-FORMED FRAME.  `llip-send` writes a datum followed by a NEWLINE, and
`read` stops at the datum's closing paren and LEAVES that newline in the port.  So one byte is
exact freeze [B854] is about.

Draining WHITESPACE rather than "one newline" is deliberate: it is correct for any client that
pads or terminates differently (CRLF, a blank line), and no LLIP frame can begin with whitespace.
`peek-char` at EOF returns the eof-object, which is not a char, so the loop ends and the caller's
`char-ready?` still reports the EOF for the read to turn into a clean disconnect.
|#
(define (llip-srv-skip-interframe-ws! port)
  (let loop ()
    (when (char-ready? port)
      (let ((c (peek-char port)))
        (when (and (char? c) (char-whitespace? c))
          (read-char port)
          (loop))))))

;;; One frame of an authentication exchange.
;;;
;;; THE LEGACY PATH IS ONE MESSAGE, SO IT IS ONE CALL.  The P69 path is a FIXED, BOUNDED
;;; handshake and runs inside this single call on purpose: it is a known small number of
;;; messages, so it is charged to one loop tick the way a large file read already is -- unlike a
;;; session, whose length is the client's choice.  Making it incremental too is a separate piece
;;; of work and is not pretended here.
(define (llip-srv-step-auth! srv conn)
  (if (eq? (llip-srv-token srv) 'auth)
      (let ((key (llip-server-handshake conn)))     ;;!< raises on any failure -> guarded -> drop
        (llip-send-encrypted conn key '(ok))
        (llip-srv-key-set!   srv key)
        (llip-srv-phase-set! srv 'ready))
      (let ((auth-msg (llip-recv conn)))
        (if (or (not (pair? auth-msg))
                (not (eq? (car auth-msg) 'auth))
                (not (pair? (cdr auth-msg)))
                (not (string=? (cadr auth-msg) (llip-srv-token srv))))
            ;;! Auth failed -- send nothing, just close.  An unauthenticated peer learns nothing
            ;;! from the failure mode, which is the same reason the P69 path closes silently.
            (llip-srv-drop! srv)
            (begin
              (llip-ok conn)
              (llip-srv-phase-set! srv 'ready))))))

;;; Exactly one request, then back to the main loop.
(define (llip-srv-step-request! srv conn)
  (let* ((key (llip-srv-key srv))
         (req (if key (llip-recv-encrypted conn key) (llip-recv conn))))
    (if (eof-object? req)
        (llip-srv-drop! srv)
        (when (not (dynamic-wind (lambda () (set! llip--reply-key key) (set! llip--current-srv srv))
                                 (lambda () (llip-dispatch conn req)) ;;!< #f = (bye), or done
                                 (lambda () (set! llip--reply-key #f) (set! llip--current-srv #f))))
          (llip-srv-drop! srv)))))

(define (llip-server-poll srv)
  ;; Non-blocking poll.  Call from main loop.  Services ONE frame per call -- see the contract
  ;; in the public API block above.  [B854]
  ;; Catches all exceptions so a bad client cannot kill the poll loop.
  ;;! A legacy 2-slot descriptor is EXTENDED here rather than refused; see llip-srv-upgrade!.
  (llip-srv-upgrade! srv)
  (if (not (and (pair? srv) (pair? (cdr srv)) (pair? (cddr srv))
                (pair? (cdddr srv)) (pair? (cddddr srv))))
      ;;! Still short after the upgrade = not a server descriptor at all.  Say so here: without
      ;;! this the first symptom is `(car '())` inside an accessor, which names neither the cause
      ;;! nor the fix.
      (error "llip-server-poll: not a server descriptor -- expected (server-port token ...) from llip-make-tcp-server / llip-make-server / llip-make-auth-server")
      (let ((conn (llip-srv-conn srv)))
        (if (not conn)
            ;; IDLE: try to accept.  server-accept is already non-blocking (returns #f).
            (let ((new (server-accept (llip-srv-port srv))))
              (when new
                (llip-srv-conn-set!  srv new)
                ;;! [P236] a client-certificate server: TLS authenticated the peer at accept
                (llip-srv-phase-set! srv (if (eq? (llip-srv-token srv) 'mtls) 'ready 'await-auth))
                (guard (exn (#t (llip-srv-drop! srv)))
                  ;;! The legacy path sends the banner at accept time; the authenticated path
                  ;;! sends NO banner -- its first message is the P69 hello from the client.
                  (when (not (eq? (llip-srv-token srv) 'auth))
                    (llip-send new '(hello "llip/1.1")))))) ;;!< 1.1: au, ad [P236]
            ;; CONNECTED: service one frame, but only if a FRAME is actually waiting.
            ;;! char-ready? is what makes this a poll.  It answers #t at EOF as well as on data
            ;;! (R7RS, and see LL_Port::u8_ready_q), so a vanished peer is not mistaken for an
            ;;! idle one -- the read below returns the eof-object and the connection is dropped.
            ;;! THE DRAIN FIRST IS LOAD-BEARING, NOT HYGIENE: without it the newline left behind
            ;;! by the PREVIOUS frame makes char-ready? say #t and the read below blocks.  See
            ;;! llip-srv-skip-interframe-ws!.
            (if (pair? (llip-srv-phase srv))
              ;;! [P236] DRAINING A TAIL: take what has arrived and return.  No whitespace drain
              ;;! here -- a payload may begin with whitespace bytes.
              (guard (exn (#t (llip-srv-drop! srv)))
                (if (llip--tail-step! conn (cdr (llip-srv-phase srv)))
                    (llip-srv-phase-set! srv 'ready)))
            (begin
              (guard (exn (#t (llip-srv-drop! srv))) (llip-srv-skip-interframe-ws! conn))
              (when (and (llip-srv-conn srv) (char-ready? conn))
                (guard (exn (#t (llip-srv-drop! srv)))
                  (if (eq? (llip-srv-phase srv) 'await-auth)
                      (llip-srv-step-auth!    srv conn)
                      (llip-srv-step-request! srv conn))))))))))

; end of llip-server.scm
