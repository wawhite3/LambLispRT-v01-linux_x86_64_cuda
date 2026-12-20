;;;; node-serve.scm -- make a Linux LambLisp node answer status requests from a status board.
;;; Copyright 2026 by Frobenius Norm LLC 2026-12-13
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; A board runs a loop from boot and answers `(node-status)` over LLIP when `llip_net` is set.  A
;;; Linux node runs no loop of its own -- the REPL waits for input -- so it has no tick to measure
;;; and nothing to answer a status board.  `(node-serve)` gives it both: a loop that serves LLIP
;;; over TCP and measures its own tick time, so the node shows up on a status board like any other.
;;;
;;;   (load "node-serve.scm")
;;;   (node-serve)                          ; port from the llip_port setting, default 8080
;;;   (node-serve 8081 (lambda () (my-work)))  ; and run MY-WORK once per pass
;;;
;;; Each pass polls the LLIP server once, runs WORK if one is given, and sleeps `node_serve_sleep_ms`
;;; (default 2) so an idle node costs almost no CPU.  The tick reported is the whole pass, sleep
;;; included, so a WORK that takes 40 ms shows as a 40 ms tick.  The node is green while every tick
;;; is within `node_serve_target_ms` (default 20) and red once one exceeds `node_serve_deadline_ms`
;;; (default 100).  It runs until `(node-serve-stop!)`
;;; is called from WORK or from a remote `(eval ...)`.
;;;
;;; THE TOKEN.  LLIP's `(eval ...)` runs any expression on this node, so `node-serve` refuses to
;;; open a port without the `llip_token` setting, and that setting belongs in the untracked
;;; Settings-local file, never in a file that is shared.

(if (not (defined? 'llip-make-tcp-server)) (load "llip-server.scm" 0))
(if (not (defined? 'node-status)) (load "loop-status-led.scm" 0))

(define node-serve-run #f)            ;;;!< #t while `node-serve` is looping

(define (node-serve-stop!) (set! node-serve-run #f) #t)

(define (node-serve . opts)
  (let ((port    (if (pair? opts) (car opts) (setting 'llip_port 8080)))
        (work    (if (and (pair? opts) (pair? (cdr opts))) (cadr opts) #f))
        (token   (setting 'llip_token #f))
        (nap     (setting 'node_serve_sleep_ms 2))
        (target  (setting 'node_serve_target_ms 20))
        (dline   (setting 'node_serve_deadline_ms 100)))
    (if (not token)
        (error "node-serve: no llip_token setting -- an LLIP port runs any expression it is sent, so it is not opened without one"))
    (let ((srv (llip-make-tcp-server port token)))
      (if (not srv) (error "node-serve: could not listen on port" port))
      (syslog "node-serve: answering status on port ~a\n" port)
      (set! node-serve-run #t)
      (let pass ((last (millis)))
        (guard (e (#t #f)) (llip-server-poll srv))
        (if work (work))
        (delay-ms nap)
        (let ((now (millis)))
          (ll-led-heartbeat! (- now last) target dline)
          (if node-serve-run (pass now)
              ;;! The listening socket is closed HERE, not left to the process exiting.  A server
              ;;! that has stopped serving but still holds the port accepts connections and then
              ;;! answers nothing -- which a client cannot tell from a healthy node, and which stops
              ;;! anything else, this node included, from taking the port again.  [B1333]
              (begin (llip-srv-drop! srv)
                     (guard (e (#t #f)) (close-port (llip-srv-port srv)))
                     (syslog "node-serve: stopped\n") #t)))))))
