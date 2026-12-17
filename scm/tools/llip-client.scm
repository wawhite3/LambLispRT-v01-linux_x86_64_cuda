; Copyright 2026 by Frobenius Norm LLC 2026-04-12 00:00:00
;;; Free for non-commercial use. Commercial use requires a license.
; llip-client.scm -- LambLisp Interaction Protocol client

#|!
@file llip-client.scm
@brief LLIP client -- connect to a remote LambLisp board and manage its filesystem.

## Overview

LLIP (LambLisp Interaction Protocol) is a line-oriented S-expression protocol that runs
over a plain TCP or TLS connection.  This file provides the client half; the server half
lives in `llip-server.scm`.

## Connection object

A connection is an opaque list `(port)`.  All public API functions take a connection as
their first argument.  Create one with `llip-connect` or `llip-connect-tcp`, and
release it with `llip-disconnect`.

## Usage

    (load "llip-client.scm" 1)

    ;; TLS connection (production) -- no CA verification:
    (define c (llip-connect "192.168.1.42" 8443 "secret-token"))

    ;; TLS connection with CA certificate verification:
    (define c (llip-connect "192.168.1.42" 8443 "secret-token" ca-cert-pem))

    ;; Plain TCP (development / LAN only -- no encryption):
    (define c (llip-connect-tcp "192.168.1.42" 8080 "secret-token"))

    (llip-ping c)                              ; -> #t
    (llip-ls c "/")                            ; -> ("file1.scm" "setup.scm" ...)
    (llip-stat c "/setup.scm")                 ; -> <size-in-bytes>
    (llip-read c "/setup.scm")                 ; -> "<full file content>"
    (llip-read-chunk c "/setup.scm" 0 512)     ; -> "<first 512 bytes>"
    (llip-write c "/boot.scm" "(display 1)\n") ; -> #t  (overwrites)
    (llip-append c "/log.txt" "line\n")        ; -> #t
    (llip-delete c "/old.scm")                 ; -> #t
    (llip-rename c "/old.scm" "/new.scm")      ; -> #t
    (llip-load c "/init.scm")                  ; -> <last-eval-result>
    (llip-upload c "/local/src.scm" "/remote/dst.scm")   ; chunked upload
    (llip-download c "/remote/dst.scm" "/local/dst.scm") ; chunked download
    (llip-disconnect c)

## Error handling

Remote errors (`(error "msg")`) are raised as Scheme errors via `error`.
Use `guard` to catch them.

@see llip-server.scm
@see ll_tests/llip-tests.scm
|#

;;; ---------------------------------------------------------------------------
;;; Low-level send/receive
;;; ---------------------------------------------------------------------------

#|!
@defgroup llip_client_io Wire I/O primitives
@brief Internal send/receive helpers.

- llip-send-raw port obj  -- write obj as a `write`-formatted S-expression plus newline,
  then flush the port.  Used for all outgoing messages.
- llip-recv-raw port      -- read one S-expression with `read`.  Blocks until data arrives
  or the connection is closed (returns EOF object on close).
|#

(define (llip-send-raw port obj)
  (write obj port)
  (newline port)
  (flush-output-port port))

(define (llip-recv-raw port)
  (read port))

#|!
@brief Drop the whitespace sitting BETWEEN frames, so `char-ready?` means "a FRAME is waiting".

`llip-send-raw` writes a datum and a NEWLINE, and `read` stops at the datum's closing paren --
so that newline stays in the port.  One byte is therefore always waiting after the first frame,
`char-ready?` answers #t whether or not a frame has arrived, and the `read` behind it blocks until
one does.  Call this before every `char-ready?` that is meant to be a POLL.

Whitespace rather than "one newline": correct for a peer that pads or terminates differently, and
no LLIP frame begins with whitespace.  The peek happens only when a byte is already there, so the
drain itself never waits; `peek-char` at EOF gives the eof-object, which is not a char, so the loop
ends and the caller's `char-ready?` still reports the EOF for the read to turn into a disconnect.
[B1333], and the server's `llip-srv-skip-interframe-ws!` is the same fix at the other end [B854].
|#
(define (llip--skip-interframe-ws! port)
  (let loop ()
    (when (char-ready? port)
      (let ((c (peek-char port)))
        (when (and (char? c) (char-whitespace? c))
          (read-char port)
          (loop))))))

;;; ---------------------------------------------------------------------------
;;; Connection -- internal representation: (port)
;;; ---------------------------------------------------------------------------

#|!
@defgroup llip_client_connect Connection management
@brief Open and close LLIP connections to a remote LambLisp board.

### llip-connect host port-num token [ca-cert-pem]
Open a TLS connection to `host:port-num`, authenticate with `token`, and return a
connection object.  If the optional `ca-cert-pem` string is supplied the server
certificate is verified against it; omit for no verification (insecure).
Raises an error if the connection or authentication fails.
Available only when `LL_WIFI` is defined.

### llip-connect-mtls host port-num cert-path key-path ca-path
Open a TLS connection that authenticates BOTH ends by certificate: this node presents the
certificate and key at `cert-path` / `key-path`, and the server's certificate must be signed by the
CA at `ca-path` and name the address dialled.  The server is one made by `llip-make-mtls-server`.
No token is sent.  `w3_ai_scripts/llip_keygen.py` makes the files.

### llip-connect-tcp host port-num token
Open a plain TCP (unencrypted) connection.  Intended for development on a trusted LAN.
Available when `LL_WIFI` or `LL_POSIX` is defined.

### llip-disconnect conn
Send `(bye)`, drain the server acknowledgement, and close the port.
|#

#|!
[P333] item 5 -- SAY "THE CLOCK IS NOT SET" RATHER THAN LETTING THE CERTIFICATE FAIL.

[B170] checks the peer certificate's validity window in our own code and fails CLOSED below
2020-01-01, because the prebuilt Arduino mbedTLS has CONFIG_MBEDTLS_HAVE_TIME_DATE unset and would
otherwise accept expired certificates.  An ESP32 has no battery-backed clock and boots at the
epoch, so a TLS connect before the clock is set fails as a CERTIFICATE error -- and the first thing
anyone does with a certificate error is go and look at the certificate.

THE TEST IS THE CLOCK, NOT `nettime-synced?`.  A board may have its time from the test harness,
from an RTC, or from anywhere else, and refusing because NTP in particular has not run would be the
wrong answer in every one of those cases.  `nettime-synced?` only sharpens the MESSAGE, and only
when it is bound.

`llip-connect-tcp` is NOT checked: it presents no certificate, so the clock cannot make it fail.
|#
(define llip-clock-floor 1577836800)        ;;; 2020-01-01T00:00:00Z -- B170's floor

(define (llip--clock-is-set?) (> (current-second) llip-clock-floor))

(define (llip--clock-complaint)
  (string-append
   "the clock reads before 2020, so certificate validation cannot pass (B170). "
   (if (and (defined? 'nettime-synced?) (not (nettime-synced?)))
       "NTP has not synced this boot: call (nettime-tick!) with a link up, or (nettime-wait-synced! ms)"
       "set it with set-system-time!, or load features/nettime.scm and sync from NTP")))

(define (llip--require-clock! who host port-num)
  (if (llip--clock-is-set?)
      #t
      (error (string-append who ": " (llip--clock-complaint)) host port-num)))

(define (llip-connect host port-num token . rest)
  ;; rest = optional ca-cert-pem string
  ;; Connection object: (port pending-callback) -- pending-callback is #f when idle.
  (llip--require-clock! "llip-connect" host port-num)
  (let* ((ca-cert (if (pair? rest) (car rest) #f))
         (p (if ca-cert
              (open-tls-client-port host port-num ca-cert)
              (open-tls-client-port host port-num))))
    (llip-do-handshake p token)
    (list p #f)))

(define (llip-connect-tcp host port-num token)
  ;; Plain TCP -- development/LAN use only.
  ;; Connection object: (port pending-callback) -- pending-callback is #f when idle.
  (let ((p (open-tcp-client-port host port-num)))
    (llip-do-handshake p token)
    (list p #f)))

;;; ---------------------------------------------------------------------------
;;; Connecting without waiting -- for a program that talks to many nodes at once
;;; ---------------------------------------------------------------------------

#|!
 Connect over plain TCP WITHOUT BLOCKING, for a loop that watches many nodes.

`llip-connect-tcp` waits for the connect, the server's hello and the auth reply, so one absent or
slow node stops the caller for as long as that takes.  These two split the same work into steps
that each return at once:

    (define pc (llip-connect-tcp-start "192.168.1.40" 8080 token))
    ;; then, once per pass of the caller's loop:
    (llip-connect-tcp-step! pc)   ; -> #f while still connecting, or the connection when ready

`llip-connect-tcp-step!` raises if the connect is refused or the server's answer is wrong; a node
that never answers simply keeps returning #f, so the caller decides how long to wait and closes it
with `(llip-connect-tcp-abandon! pc)`.  HOST must be a literal IPv4 address -- resolving a name
would block.  The connection returned is the same object `llip-connect-tcp` returns.
|#
(define (llip-connect-tcp-start host port-num token)
  (let ((p (open-tcp-client-port host port-num 0)))
    (vector 'connecting p token)))

(define (llip-connect-tcp-step! pc)
  (let ((st (vector-ref pc 0))
        (p  (vector-ref pc 1)))
    (cond ((eq? st 'connecting)
           (let ((cs (port-connect-status p)))
             (cond ((eq? cs 'connected) (vector-set! pc 0 'hello) #f)
                   ((eq? cs 'failed)
                    (vector-set! pc 0 'failed)
                    (error "llip-connect: connect failed"))
                   (else #f))))
          ((eq? st 'hello)
           (llip--skip-interframe-ws! p)
           (if (not (char-ready? p)) #f
               (let ((hello (llip-recv-raw p)))
                 (if (or (not (pair? hello)) (not (eq? (car hello) 'hello)))
                     (begin (vector-set! pc 0 'failed) (error "llip-connect: bad hello" hello)))
                 (llip--note-hello! p hello)
                 (llip-send-raw p (list 'auth (vector-ref pc 2)))
                 (vector-set! pc 2 #f)            ;;; do not keep the token longer than needed
                 (vector-set! pc 0 'auth)
                 #f)))
          ((eq? st 'auth)
           (llip--skip-interframe-ws! p)
           (if (not (char-ready? p)) #f
               (let ((resp (llip-recv-raw p)))
                 (if (or (not (pair? resp)) (not (eq? (car resp) 'ok)))
                     (begin (vector-set! pc 0 'failed) (error "llip-connect: auth failed" resp)))
                 (vector-set! pc 0 'ready)
                 (list p #f))))
          (else (error "llip-connect-tcp-step!: not connecting" st)))))

(define (llip-connect-tcp-abandon! pc)
  (llip--forget-port! (vector-ref pc 1))
  (guard (e (#t #f)) (close-port (vector-ref pc 1))))

#|!
[P236] Connect with TLS, authenticating both ends by certificate.

`(llip-connect-mtls host port-num cert-path key-path ca-path)` presents this node's certificate and
key, and verifies the server's against the CA at `ca-path`, which must name the address dialled.
The server is one made by `llip-make-mtls-server`.  No token and no P69 envelope: TLS has done
both jobs.  Returns the usual connection object; raises if TLS refuses either end.
|#
(define (llip-connect-mtls host port-num cert-path key-path ca-path)
  (llip--require-clock! "llip-connect-mtls" host port-num)
  (let ((p (open-tls-client-port host port-num (llip--read-text ca-path)
                                 (llip--read-text cert-path) (llip--read-text key-path))))
    (if (not (input-port? p)) (error "llip-connect-mtls: TLS refused the connection" host port-num))
    (let ((hello (llip-recv-raw p)))
      (if (not (and (pair? hello) (eq? (car hello) 'hello)))
          (begin (close-port p) (error "llip-connect-mtls: no hello -- refused, or not an mtls server" hello)))
      (llip--note-hello! p hello))
    (list p #f)))

;;; [P236] Servers that announced llip/1.1 take arrays as tails.  An older server would
;;; read a tail's bytes as further requests, so the client sends a tail only to a server that said so.
(define llip--tail-ports '())
(define (llip--note-hello! port hello)
  (if (and (pair? (cdr hello)) (equal? (cadr hello) "llip/1.1"))
      (set! llip--tail-ports (cons port llip--tail-ports))))
(define (llip--tails? conn)
  (and (not (llip-session-key conn)) (memq (llip-port conn) llip--tail-ports) #t))
(define (llip--forget-port! port)
  (set! llip--tail-ports (let loop ((l llip--tail-ports))
                           (cond ((null? l) '()) ((eq? (car l) port) (cdr l)) (else (cons (car l) (loop (cdr l))))))))

;;; [P236] A PEM file's text.  Raises if the file is missing.
(define (llip--read-text path)
  (if (not (file-exists? path)) (error "llip: no such file" path))
  (let ((p (open-input-file path)))
    (let loop ((acc '()))
      (let ((s (read-string 4096 p)))
        (if (eof-object? s)
            (begin (close-input-port p) (apply string-append (reverse acc)))
            (loop (cons s acc)))))))

(define (llip-do-handshake port token)
  ;; Read hello, send auth, check response.
  (let ((hello (llip-recv-raw port)))
    (if (or (not (pair? hello)) (not (eq? (car hello) 'hello)))
      (error "llip-connect: bad hello" hello)
      (begin
        (llip--note-hello! port hello)
        (llip-send-raw port (list 'auth token))
        (let ((resp (llip-recv-raw port)))
          (if (or (not (pair? resp)) (not (eq? (car resp) 'ok)))
            (error "llip-connect: auth failed" resp)
            #t))))))

#|!
[P69] Phase 4 -- the authenticated client.

`llip-connect-auth` performs the P69 handshake instead of sending a shared secret, and returns a
connection object carrying the negotiated session key: `(port pending-callback session-key)`.
The legacy object is two elements, so `llip-port` works on both and code that only reads the port
needs no change -- which is the reason the key went on the END rather than in the middle.

CALL `llip-load-keys` FIRST.  The handshake raises if no key is loaded rather than falling back
to anything: a client that silently downgraded would defeat the whole proposal, and P69 rules out
runtime negotiation for exactly that reason.
|#
(define (llip-connect-auth host port-num)
  (let ((p (open-tcp-client-port host port-num)))
    (let ((session-key (llip-client-handshake p)))      ;;!< raises on any verification failure
      ;;! The server's first encrypted message is its (ok).  Reading it here means a caller that
      ;;! gets a connection object back has a channel that has ALREADY carried one authenticated
      ;;! message in each direction -- so a silent mismatch cannot survive until the first real
      ;;! request, where it would look like an application error.
      (let ((ack (llip-recv-encrypted p session-key)))
        (if (or (not (pair? ack)) (not (eq? (car ack) 'ok)))
            (error "llip-connect-auth: server did not acknowledge" ack)))
      (list p #f session-key))))

;;!The session key of an authenticated connection, or #f for a legacy one.
(define (llip-session-key conn)
  (if (and (pair? conn) (pair? (cdr conn)) (pair? (cddr conn))) (caddr conn) #f))

(define (llip-port conn) (car conn))

;;!One request out, one reply in, on any connection: a P69 connection encrypts both.  [B1209]
(define (llip-conn-send conn obj)
  (let ((key (llip-session-key conn)))
    (if key (llip-send-encrypted (llip-port conn) key obj) (llip-send-raw (llip-port conn) obj))))
(define (llip-conn-recv conn)
  (let ((key (llip-session-key conn)))
    (if key (llip-recv-encrypted (llip-port conn) key) (llip-recv-raw (llip-port conn)))))

;;; ---------------------------------------------------------------------------
;;; Core RPC -- send a request, receive and check response
;;; ---------------------------------------------------------------------------

#|!
@brief Send one LLIP request and return the server response.
@param conn  Connection object returned by llip-connect or llip-connect-tcp.
@param req   A list whose car is the op symbol, e.g. `(list 'read "/foo.scm")`.
@return The full response S-expression, e.g. `(ok "content")`.
Raises a Scheme error if the response is malformed or if the server returns `(error ...)`.
|#

(define (llip-call conn req)
  (llip-conn-send conn req)
  (let ((resp (llip-conn-recv conn)))
    (if (not (pair? resp))
      (error "llip: bad response" resp)
      (if (eq? (car resp) 'error)
        (error "llip remote error" (if (pair? (cdr resp)) (cadr resp) resp))
        resp))))

;;; ---------------------------------------------------------------------------
;;; Public API
;;; ---------------------------------------------------------------------------

#|!
@defgroup llip_client_api Public client API
@brief High-level filesystem and eval operations over an LLIP connection.

All procedures take a connection `conn` as their first argument and raise a Scheme
error on remote failure (the server replied with `(error ...)`).

- llip-ping conn                -- send `(ping)`; returns `#t`.
- llip-ls   conn path           -- list directory `path`; returns a list of filename strings.
- llip-stat conn path           -- return file size in bytes as an integer.
- llip-read conn path           -- return full file content as a string.
- llip-read-chunk conn path off n -- return up to `n` characters starting at byte offset `off`.
- llip-write  conn path content -- overwrite remote file with `content` string; returns `#t`.
- llip-append conn path content -- append `content` to remote file; returns `#t`.
- llip-delete conn path         -- delete remote file; returns `#t`.
- llip-rename conn from to      -- rename remote file from `from` to `to`; returns `#t`.
- llip-load   conn path         -- load and eval remote file; returns the last expression value.

The server `(eval <expr>)` op evaluates an arbitrary S-expression in the server's interaction
environment and returns the result as a Scheme value.  See the `llip_client_eval` group below.
|#

(define (llip-ping conn)
  (llip-call conn '(ping))
  #t)

;;; [P236] RAW PAYLOADS.  The bytes travel after the header line, never as a literal.
;;;   (llip-write-bytes conn "/path" bv)        -> #t; the server writes bv's bytes to the file
;;;   (llip-read-bytes conn "/path" off n)      -> a bytevector of up to n bytes from byte off
(define (llip-raw-payload-check conn who)          ;;!< raw payloads are not carried by the P69 envelope
  (if (llip-session-key conn)
      (error (string-append who ": raw payloads are not carried on a P69 connection; use TLS"))))

(define (llip-write-bytes conn path bv)
  (llip-raw-payload-check conn "llip-write-bytes")
  (let ((p (llip-port conn)))
    (write (list 'wb path (bytevector-length bv)) p)
    (newline p)
    (write-bytevector bv p)
    (flush-output-port p)
    (let ((resp (llip-recv-raw p)))
      (cond ((and (pair? resp) (eq? (car resp) 'error))
             (error "llip remote error" (if (pair? (cdr resp)) (cadr resp) resp)))
            ((not (and (pair? resp) (eq? (car resp) 'ok)))   ;;!< a dropped connection is not success [B1213]
             (error "llip: bad response to wb" resp))
            (else #t)))))

#|!
[P236] Arrays kept on the server, by handle.

- `(llip-array-upload! conn handle array)` stores a typed array (int32, int64, float32 or float64,
  any rank) on the server under `handle`; on the server, `(llip-array handle)` returns it, so later
  `llip-eval` requests can use it without sending it again.
- `(llip-array-download conn handle)` returns a new local array with the server's contents.
The array's data moves as raw bytes in memory order; the server must announce llip/1.1, and the
connection must not be P69 (use TLS).
|#
(define (llip--array-type-name code)
  (cond ((= code 15) 'int32) ((= code 16) 'int64) ((= code 17) 'float32) ((= code 18) 'float64)
        (else (error "llip: array element type not carried" code))))

(define (llip--array-dims a)
  (let loop ((i (- (array-rank a) 1)) (acc '()))
    (if (< i 0) acc (loop (- i 1) (cons (array-dim a i) acc)))))

(define (llip--tail-check conn who)
  (llip-raw-payload-check conn who)
  (if (not (llip--tails? conn)) (error (string-append who ": the server does not take tails (it is older than llip/1.1)"))))

(define (llip-array-upload! conn handle a)
  (llip--tail-check conn "llip-array-upload!")
  (let ((p (llip-port conn)) (bv (cdr a)))      ;;!< an array is (shape . data-bytevector)
    (write (list 'au handle (llip--array-type-name (array-type a)) (llip--array-dims a) (bytevector-length bv)) p)
    (newline p)
    (write-bytevector bv p)
    (flush-output-port p)
    (let ((resp (llip-recv-raw p)))
      (cond ((and (pair? resp) (eq? (car resp) 'error))
             (error "llip remote error" (if (pair? (cdr resp)) (cadr resp) resp)))
            ((not (and (pair? resp) (eq? (car resp) 'ok))) (error "llip: bad response to au" resp))
            (else #t)))))

(define (llip-array-download conn handle)
  (llip--tail-check conn "llip-array-download")
  (let* ((p (llip-port conn))
         (resp (begin (llip-send-raw p (list 'ad handle)) (llip-recv-raw p))))
    (cond ((and (pair? resp) (eq? (car resp) 'error))
           (error "llip remote error" (if (pair? (cdr resp)) (cadr resp) resp)))
          ((not (and (pair? resp) (eq? (car resp) 'ok-array) (= (length resp) 4)))
           (error "llip: bad response to ad" resp))
          (else
           (let* ((type (cadr resp)) (dims (caddr resp)) (len (cadddr resp))
                  (a (case type
                       ((int32) (make-int32-array dims)) ((int64) (make-int64-array dims))
                       ((float32) (make-float32-array dims)) ((float64) (make-float64-array dims))
                       (else (error "llip: unknown array type" type)))))
             (if (not (= len (bytevector-length (cdr a)))) (error "llip: ad length does not match its shape" resp))
             (llip--read-tail-into p (cdr a) len)
             a)))))

;;; The newline after a tail-carrying header, then exactly LEN bytes into BV.
(define (llip--read-tail-into p bv len)
  (let ((b (read-u8 p)))
    (if (not (eqv? b 10)) (error "llip: a payload header must end with a newline" b)))
  (let loop ((got 0))
    (if (< got len)
        (let ((k (read-bytevector-avail! bv got (- len got) p)))
          (if (> k 0)
              (loop (+ got k))
              (let ((b (read-u8 p)))
                (if (eof-object? b) (error "llip: the payload ended early" got len))
                (bytevector-u8-set! bv got b)
                (loop (+ got 1))))))))

(define (llip-read-bytes conn path off n)
  (llip-raw-payload-check conn "llip-read-bytes")
  (let* ((p (llip-port conn))
         (resp (begin (llip-send-raw p (list 'rb path off n)) (llip-recv-raw p))))
    (cond ((and (pair? resp) (eq? (car resp) 'error))
           (error "llip remote error" (if (pair? (cdr resp)) (cadr resp) resp)))
          ((not (and (pair? resp) (eq? (car resp) 'ok-bytes) (pair? (cdr resp))))
           (error "llip: bad response" resp))
          (else
           (let ((b (read-u8 p)))
             (if (not (eqv? b 10)) (error "llip: a payload header must end with a newline" b)))
           (let* ((len (cadr resp)) (bv (make-bytevector len 0)))
             ;; read-bytevector-avail! copies whole blocks out of the port's receive buffer and
             ;; never waits; when nothing is there yet, read-u8 waits for the next byte (and reports
             ;; a peer that closed early as the eof-object).
             (let loop ((got 0))
               (if (< got len)
                   (let ((k (read-bytevector-avail! bv got (- len got) p)))
                     (if (> k 0)
                         (loop (+ got k))
                         (let ((b (read-u8 p)))
                           (if (eof-object? b) (error "llip: the payload ended early" got len))
                           (bytevector-u8-set! bv got b)
                           (loop (+ got 1)))))
                   bv)))))))

(define (llip-ls conn path)
  ;; Returns list of filename strings.
  (let ((resp (llip-call conn (list 'ls path))))
    (if (pair? (cdr resp)) (cadr resp) (list))))

(define (llip-stat conn path)
  ;; Returns file size in bytes.
  (let ((resp (llip-call conn (list 'stat path))))
    (if (pair? (cdr resp)) (cadr resp) 0)))

(define (llip-read conn path)
  ;; Returns full file content as string.
  (let ((resp (llip-call conn (list 'read path))))
    (if (pair? (cdr resp)) (cadr resp) "")))

(define (llip-read-chunk conn path offset n)
  ;; Returns up to n bytes from offset as string.
  (let ((resp (llip-call conn (list 'read path offset n))))
    (if (pair? (cdr resp)) (cadr resp) "")))

(define (llip-write conn path content)
  ;; Overwrite remote file with content string.
  (llip-call conn (list 'write path content))
  #t)

(define (llip-append conn path content)
  ;; Append content string to remote file.
  (llip-call conn (list 'append path content))
  #t)

(define (llip-delete conn path)
  ;; Delete remote file at path.  Raises an error if the file does not exist.
  (llip-call conn (list 'delete path))
  #t)

(define (llip-rename conn from to)
  ;; Rename remote file from `from` to `to`.  Both paths must be absolute.
  (llip-call conn (list 'rename from to))
  #t)

(define (llip-load conn path)
  ;; Load and eval a remote file; returns the last evaluated value.
  (let ((resp (llip-call conn (list 'load path))))
    (if (pair? (cdr resp)) (cadr resp) (list))))

(define (llip-disconnect conn)
  (llip-conn-send conn '(bye))
  (llip-conn-recv conn)  ; drain (ok)
  (llip--forget-port! (llip-port conn))
  (close-port (llip-port conn)))

;;; ---------------------------------------------------------------------------
;;; Remote eval
;;; ---------------------------------------------------------------------------

#|!
@defgroup llip_client_eval Remote eval
@brief Evaluate Scheme expressions on the remote server and retrieve the result.

Two modes are provided: synchronous (blocks until the result arrives) and
async (send now, poll in the main loop).

### Synchronous

#### llip-eval conn expr
Send `(eval expr)` to the server, block until the result arrives, return the
result as a Scheme value.  Raises a Scheme error on remote exception.

    (llip-eval c '(+ 1 2))          => 3
    (llip-eval c '(list 1 2))       => (1 2)
    (llip-eval c '(fib 30))         => 832040

#### llip-eval-read conn expr
Alias for `llip-eval`.  Kept for compatibility.

#### llip-make-remote conn proc-name
Return a local lambda that evaluates `(proc-name arg ...)` on the remote server.

    (define remote-fib (llip-make-remote c 'fib))
    (remote-fib 30)                  => 832040

### Async (non-blocking, for use in a control loop)

#### llip-eval-send conn expr
Send the eval request and return immediately.  Does NOT wait for the response.
Only one request may be in flight at a time.  The connection must be idle
(not in a pending `llip-make-remote-async` call).

    (llip-eval-send cuda-conn '(run-inference sensor-vec))

#### llip-eval-recv conn
Poll for the response without blocking.  Returns `#f` if no data has arrived yet,
or the Scheme result value when complete.  Raises a Scheme error if the remote eval threw.

    (define result (llip-eval-recv cuda-conn))  ; #f until ready

#### llip-eval-recv-read conn
Alias for `llip-eval-recv`.  Kept for compatibility.  Returns `#f` if not yet available.

#### llip-make-remote-async conn proc-name on-result
Return a lambda that sends `(proc-name arg ...)` asynchronously.
`on-result` is a one-argument callback invoked (from the poll loop) when
the response arrives.

    (define fire-inference
      (llip-make-remote-async cuda-conn 'run-inference
        (lambda (v) (apply-actuation v))))
    (fire-inference sensor-vec)     ; returns immediately
    ;; in loop: (llip-poll-async cuda-conn)
|#

;;; Synchronous eval

(define (llip-eval conn expr)
  ;; Evaluate expr on the remote server.  Returns the result as a Scheme value.
  (let ((resp (llip-call conn (list 'eval expr))))
    (if (pair? (cdr resp)) (cadr resp) (if #f #f))))  ; unspecified when no payload

(define (llip-eval-read conn expr)
  ;; Alias for llip-eval -- kept for compatibility.
  (llip-eval conn expr))

(define (llip-make-remote conn proc-name)
  ;; Return a local procedure forwarding calls to proc-name on the remote server.
  (lambda args
    (llip-eval conn (cons proc-name args))))

;;; Async eval -- connection state: (port pending-callback)
;;; pending-callback is #f when idle, a one-arg procedure when a reply is in flight.

(define (llip-async-conn? conn)
  ;; Returns #t if conn has a pending async request in flight.
  (and (pair? (cdr conn)) (procedure? (cadr conn))))

(define (llip-eval-send conn expr)
  ;; Send (eval expr) without waiting for the response.
  ;; conn must be idle (no pending request).  Returns unspecified.
  (when (llip-async-conn? conn)
    (error "llip-eval-send: request already in flight"))
  (llip-conn-send conn (list 'eval expr)))

(define (llip-eval-recv conn)
  ;; Non-blocking poll.  Returns #f if no data yet, or the Scheme result value when ready.
  ;; Raises on remote error.
  ;;! The drain is what makes it a poll -- see llip--skip-interframe-ws!.  Without it the previous
  ;;! reply's trailing newline keeps char-ready? #t for ever, and a peer that stops answering holds
  ;;! this call until its socket closes.  A caller polling several peers then services none. [B1333]
  (llip--skip-interframe-ws! (llip-port conn))
  (if (not (char-ready? (llip-port conn)))
    #f
    (let ((resp (llip-conn-recv conn)))
      (cond ((eof-object? resp) (error "llip: connection closed"))
            ((not (pair? resp)) (error "llip: bad response" resp))
            ((eq? (car resp) 'error)
             (error "llip remote error" (if (pair? (cdr resp)) (cadr resp) resp)))
            (else (if (pair? (cdr resp)) (cadr resp) (if #f #f)))))))

(define (llip-eval-recv-read conn)
  ;; Alias for llip-eval-recv -- kept for compatibility.
  (llip-eval-recv conn))

;;; --- pipelined (full-duplex) eval -------------------------------------------------------------
;;;
;;; WHY THIS EXISTS: `llip-eval` IS HALF-DUPLEX AND THAT IS WHAT MAKES A TRANSFER SLOW.
;;; Each call sends one request and WAITS for its reply, so a file pushed as N chunks pays N round
;;; trips end to end -- the link sits idle for a whole latency per chunk while both ends have work
;;; they could be doing.  `llip-eval-send` cannot help: it refuses a second request while one is in
;;; flight, which is correct for its purpose and is exactly the restriction a stream must lift.
;;;
;;; THE ACK IT WAITS FOR IS REDUNDANT OVER TCP.  `features/llip-serial.scm` says so in its own
;;; header -- the stop-and-wait ARQ is "the reliability LLIP gets free from TCP but must supply over
;;; raw serial".  So on a TCP transport the per-chunk ACK buys nothing that TCP has not already
;;; guaranteed, and the end-to-end total (`cl` returning the device's count and checksum) is what
;;; actually proves the transfer.  Over SERIAL the ARQ stays load-bearing: do not use this there.
;;;
;;; IT IS A STREAM, NOT A LIST, deliberately.  `next-expr` is a THUNK returning the next expression
;;; or `#f` when done, so the caller can read a file section by section and nothing ever holds the
;;; whole of anything.  An embedded target has small buffers and they have to be operated, not filled.
;;;
;;; THE WINDOW IS BOUNDED AND THAT IS NOT A TUNING KNOB -- IT PREVENTS A DEADLOCK.  The server writes
;;; one reply per request; if the client never reads them, the server's socket send buffer fills, the
;;; server blocks writing, and it therefore stops reading requests.  Both ends then wait for each
;;; other forever.  Keeping at most `window` replies outstanding, and draining before exceeding it,
;;; is what makes unbounded sending safe.
;;;
;;; Returns the number of requests completed.  Raises on a remote error, as `llip-eval` does.
(define (llip-eval-stream conn next-expr window)
  (let ((port (llip-port conn)))
    (define (drain-one)
      (let ((resp (llip-conn-recv conn)))
        (if (and (pair? resp) (eq? (car resp) 'error))
            (error "llip remote error" (if (pair? (cdr resp)) (cadr resp) resp))
            #t)))
    (let loop ((inflight 0) (done 0))
      (let ((e (if (< inflight window) (next-expr) #f)))
        (cond
          ;; Room in the window and another expression to send: send it, do not wait.
          (e (llip-conn-send conn (list 'eval e))
             (loop (+ inflight 1) done))
          ;; Window full, or the stream is finished: take one reply off the wire.
          ((> inflight 0) (drain-one) (loop (- inflight 1) (+ done 1)))
          ;; Nothing in flight and nothing left to send.
          (else done))))))

(define (llip-make-remote-async conn proc-name on-result)
  ;; Return a procedure that sends (proc-name arg ...) asynchronously.
  ;; on-result is called with the result value when llip-poll-async delivers it.
  ;; Sets a pending callback on conn; call llip-poll-async from the main loop.
  (lambda args
    (when (llip-async-conn? conn)
      (error "llip-make-remote-async: request already in flight"))
    (set-car! (cdr conn) on-result)
    ;; Send directly -- do NOT call llip-eval-send here, as it would see the
    ;; callback we just set and raise "already in flight".
    (llip-conn-send conn (list 'eval (cons proc-name args)))))

(define (llip-poll-async conn)
  ;; Call once per loop iteration when a llip-make-remote-async request is in flight.
  ;; If the response has arrived, invokes the callback and clears the pending state.
  ;; Returns #t if a result was delivered, #f if still waiting.
  (when (llip-async-conn? conn)
    (let ((v (llip-eval-recv-read conn)))
      (when v
        (let ((cb (cadr conn)))
          (set-car! (cdr conn) #f)  ; clear pending
          (cb v)
          #t)))))

;;; ---------------------------------------------------------------------------
;;; Streaming copy helpers
;;; ---------------------------------------------------------------------------

#|!
@defgroup llip_client_streaming Streaming file transfer helpers
@brief Copy files between local and remote filesystems in fixed-size chunks.

`llip-chunk-size` (default 512) controls the transfer granularity.  Using chunks keeps
peak heap usage bounded on memory-constrained boards.

### llip-upload conn local-path remote-path
Read the local file at `local-path` in chunks of `llip-chunk-size` bytes and write them
to `remote-path` on the server, using `llip-write` for the first chunk and `llip-append`
for subsequent chunks.  The remote file is fully overwritten.

### llip-download conn remote-path local-path
Read the remote file at `remote-path` in chunks and write them to the local file at
`local-path`, overwriting it.  Returns after the remote file is fully transferred.

### llip-read-local-chunk path offset n
Read up to `n` characters from the local file starting at byte offset `offset`.
Returns a (possibly shorter) string.  Used internally by llip-upload.
|#

(define llip-chunk-size 512)

(define (llip-upload conn local-path remote-path)
  ;; Copy a local file to a remote path in chunks.
  (let loop ((off 0) (first? #t))
    (let ((chunk (llip-read-local-chunk local-path off llip-chunk-size)))
      (when (> (string-length chunk) 0)
        (if first?
          (llip-write conn remote-path chunk)
          (llip-append conn remote-path chunk))
        (when (= (string-length chunk) llip-chunk-size)
          (loop (+ off llip-chunk-size) #f))))))

(define (llip-download conn remote-path local-path)
  ;; Copy a remote file to a local path in chunks.
  (let ((out (open-output-file local-path)))
    (let loop ((off 0))
      (let ((chunk (llip-read-chunk conn remote-path off llip-chunk-size)))
        (when (> (string-length chunk) 0)
          (write-string chunk out)
          (when (= (string-length chunk) llip-chunk-size)
            (loop (+ off llip-chunk-size))))))
    (close-port out)))

(define (llip-read-local-chunk path offset n)
  ;; Read up to n bytes of a local file starting at offset.
  (let* ((p   (open-input-file path))
         (out (open-output-string)))
    (let skip ((i 0))
      (when (< i offset)
        (let ((c (read-char p)))
          (unless (eof-object? c) (skip (+ i 1))))))
    (let loop ((i 0))
      (when (< i n)
        (let ((c (read-char p)))
          (unless (eof-object? c)
            (write-char c out)
            (loop (+ i 1))))))
    (close-port p)
    (get-output-string out)))

; end of llip-client.scm
