;;; ros-zenoh-session.scm -- OPEN A ZENOH SESSION: the transport beside the codec.  [P331] W5
;;; Copyright 2026 by Frobenius Norm LLC 2026-12-10 17:45:00
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; `ros-zenoh.scm` ENCODES AND DECODES; THIS FILE OPENS THE SESSION THOSE BYTES TRAVEL ON.  They
;;; are separate files because the codec is testable with no network at all -- the 128-check
;;; `ros-zenoh` tier runs entirely on captured bytes -- while nothing here can be tested without a
;;; peer.  A customer wanting Zenoh needs both.
;;;
;;; NOT AUTO-LOADED.  setup.scm loads a fixed list and this is not in it, so until something calls
;;; `(load "ros-zenoh-session.scm")` it costs filesystem space and nothing else.
;;;
;;; ENTRY: `open-tcp-client-port`, and either `(zp-open! HOST PORT)` or `p331-zenoh-host` /
;;;        `p331-zenoh-port` defined before the call.
;;; EXIT:  `(zp-open!)` answers #t with `zp-conn` live and the session established, or #f having
;;;        PRINTED which step failed.  `zp-send-net!` then carries network messages; a loop that
;;;        only listens must call `zp-keepalive-tick!` or the peer drops it at the lease.
;;;
;;; THE HANDSHAKE IS WRITTEN ONCE, AND THAT IS THE POINT OF THE FILE.  It was a dev script loaded by
;;; three host probes; a board cannot load a file outside `scm/`, so the choice was to ship it or to
;;; copy it -- and two copies of a four-step handshake drift, after which a board result and a host
;;; result are not comparable and nothing says so.

(if (not (defined? 'zn-batch)) (load "ros-zenoh.scm" 0))   ;;;!< the codec; harmless if already in

;;; DEFINED SO `zp-open!` WITH NO ARGUMENTS HAS SOMETHING TO READ.  A caller that passes its
;;; endpoint explicitly never sees these; they exist because the host probes set them before
;;; loading, and an unbound reference would raise rather than answer "no endpoint given".
(if (not (defined? 'p331-zenoh-host)) (define p331-zenoh-host "127.0.0.1"))
(if (not (defined? 'p331-zenoh-port)) (define p331-zenoh-port 7447))


;;; (zp . XS) -- the transport's one output channel, REBINDABLE.  It prints a `ZEN ` prefix so a
;;; caller driving this over a REPL can grep its own lines out of a board's syslog; rebind it with
;;; `set!` to route the same text somewhere else.  Every diagnostic below goes through it, so a
;;; silent session is a session that was never opened rather than one whose reason was discarded.
(define (zp . xs) (display "ZEN ") (for-each (lambda (x) (display x) (display " ")) xs) (newline))

;;; (zn-node-identity) -> a string that differs between any two of our nodes.  The MAC first,
;;; because two boards flashed with the SAME env still differ there; the board name next, for a host
;;; that has no radio.
(define (zn-node-identity)
  (cond ((and (defined? 'WiFi.macAddress) (string? (WiFi.macAddress))) (WiFi.macAddress))
        ((defined? 'lamb-board) lamb-board)
        (else "node")))

;;; (zn-identity-fill! BV FROM STR) -> BV, with BV[FROM..] holding the TAIL of STR, right-aligned
;;; and zero-padded.  THE TAIL, NOT THE HEAD: our identities share their leading characters -- MACs
;;; share an OUI, board names share `esp32s3-n8r2-`-- so a head-aligned copy makes two nodes
;;; identical in exactly the fleet we own.  Takes STR rather than reading the node, so a test can
;;; hand it two identities and compare.  [B1363]
(define (zn-identity-fill! b from s)
  (let ((n (string-length s))
        (room (- (bytevector-length b) from)))
    (let loop ((i 0))
      (if (< i room)
          (let ((j (+ (- n room) i)))
            (bytevector-u8-set! b (+ from i)
                                (if (>= j 0) (char->integer (string-ref s j)) 0))
            (loop (+ i 1)))))
    b))

;;; OUR ZID CARRIES A RECOGNISABLE PREFIX AND A PER-NODE TAIL.  `4c4c5a4e` still reads as "LLZN" in
;;; a router log, which is what the prefix is for; the remaining 12 bytes identify WHICH node, which
;;; is what a router needs to accept more than one of us.  [B1363]
(define zp-zid (let ((b (make-bytevector 16 0)))
                 (let loop ((i 0) (xs '(#x4c #x4c #x5a #x4e)))
                   (if (pair? xs) (begin (bytevector-u8-set! b i (car xs)) (loop (+ i 1) (cdr xs)))))
                 (zn-identity-fill! b 4 (zn-node-identity))))

;;; (zp-read-some PORT MS) -> bytevector of whatever arrived inside MS, possibly empty.
;;; POLLED WITH `u8-ready?` AND BOUNDED, never a bare blocking read: a router that does not answer
;;; must produce an empty result that gets REPORTED, not a probe that hangs and is killed by a
;;; timeout outside, which loses the reason.
;;; IT ALSO RECORDS WHETHER THE READ ENDED AT EOF, in `zp-eof?`, and that is not bookkeeping: a
;;; peer that CLOSED the link and a peer that merely said nothing both return an empty bytevector,
;;; so without this flag a torn-down session reads as a quiet one.  Measured 2026-12-10: the router
;;; closed us 70 ms after the first DECLARE and this function reported "0 bytes", so the publisher
;;; went on writing five samples into a dead socket and called the session ESTABLISHED.
(define zp-eof? #f)

(define (zp-read-some port ms)
  (set! zp-eof? #f)
  (let ((out (open-output-bytevector))
        (t0 (millis)))
    (let loop ((n 0) (idle 0))
      (cond ((> (- (millis) t0) ms)
             (get-output-bytevector out))
            ((u8-ready? port)
             (let ((b (read-u8 port)))
               (if (eof-object? b)
                   (begin (set! zp-eof? #t) (get-output-bytevector out))
                   (begin (write-u8 b out) (loop (+ n 1) 0)))))
            ;;; STOP ON A QUIET GAP ONCE SOMETHING HAS ARRIVED: a message is complete when the
            ;;; sender stops, and waiting the full MS on every exchange makes a four-message
            ;;; handshake take four times longer than it needs to.
            ((and (> n 0) (> idle 60)) (get-output-bytevector out))
            (else (delay-ms 5) (loop n (+ idle 5)))))))

(define zp-write-budget-ms (setting 'ros_write_budget_ms 2))   ;;;!< per write, not per frame  [B1378]
(define zp-short-writes 0)    ;;;!< frames the budget truncated; a session with any is not sound
(define zp-short-said #f)     ;;;!< ONE line per session: the sink writes on every report period

;;; (zp-send! PORT BV) -> #t when every byte was accepted, #f when the frame went out SHORT.
;;; A SHORT WRITE IS A TRUNCATED FRAME, NOT A SLOW ONE: the peer resynchronises on nothing, so the
;;; rest of the session is garbage.  `write-bytevector` answers the count the transport accepted,
;;; and this is where that count is read.  It does not raise -- a caller in a loop gets a status.
(define (zp-send! port bv)
  (let* ((n (bytevector-length bv))
         (w (write-bytevector bv port)))
    (if (= w n)
        #t
        (begin (set! zp-short-writes (+ zp-short-writes 1))
               ;;; SAY IT ONCE.  A dead peer makes every report period short, and a line per
               ;;; failure buries the console it is reporting to; the COUNT is the running record.
               (if (not zp-short-said)
                   (begin (set! zp-short-said #t)
                          (zp "SHORT WRITE" w "of" n "bytes -- truncated; count in zp-short-writes")))
               #f))))

;;; (zp-messages BV) -> the transport messages in a received stream, as alists.
;;; A BATCH MAY HOLD MORE THAN ONE, so each batch is walked to its end rather than read once --
;;; which is the whole point of the apparatus: if the router packs InitAck and something else into
;;; one batch, reading only the first silently discards it.
(define (zp-messages bv)
  (let loop ((bs (zn-stream-split bv)) (acc '()))
    (if (null? bs) (reverse acc)
        (let ((b (car bs)))
          (let walk ((at 0) (got acc))
            (if (>= at (bytevector-length b))
                (loop (cdr bs) got)
                (let* ((m (zn-session-read b at))
                       (nx (cdr (assq 'next m))))
                  (if (<= nx at)              ;;;!< a message that consumed nothing would spin
                      (loop (cdr bs) (cons m got))
                      (walk nx (cons m got))))))))))

(define (zp-kinds ms) (map (lambda (m) (cdr (assq 'kind m))) ms))

;;; (zp-messages-stream! RAW) -> the transport messages, with the unconsumed tail CARRIED.
;;; `zp-messages` above is correct for a bytevector that happens to end on a batch boundary and
;;; wrong for a socket read, which ends wherever the socket ran dry.  Anything reading a LIVE
;;; session in a loop calls this instead: it prepends what the last read could not finish and keeps
;;; the new remainder.  [B1306]
(define zp-residue (make-bytevector 0 0))
(define (zp-residue-reset!) (set! zp-residue (make-bytevector 0 0)))
(define (zp-messages-stream! raw)
  (let ((all (if (> (bytevector-length zp-residue) 0)
                 (bytevector-append zp-residue raw)
                 raw)))
    (set! zp-residue (zn-stream-tail all))
    (zp-messages all)))

;;; ---- the handshake ---------------------------------------------------------------------------
(define zp-conn #f)
(define zp-cookie #f)
(define zp-batch-max 0)
(define zp-router-zid #f)

;;; (zp-open! [HOST PORT]) -- the four-step handshake, answering #t with `zp-conn` live.
;;; WITH NO ARGUMENTS it uses `p331-zenoh-host` / `p331-zenoh-port`, which is how the host probes
;;; call it; a board passes its router's address directly.  It PRINTS which of the four steps
;;; failed and the router's reason byte when it closed us -- a handshake that answers only #f
;;; cannot be told from one that was never attempted.
(define zp-host #f)   ;;;!< the endpoint actually dialled, for the diagnostics below
(define zp-port #f)

(define (zp-open! . opt)
  ;;; THE DEFAULTS ARE READ ONLY WHEN NO ARGUMENT IS GIVEN, and `if` does not evaluate the branch
  ;;; it does not take -- so a caller that passes HOST and PORT never touches `p331-zenoh-host` and
  ;;; does not depend on it being bound.  That matters on a BOARD, which passes its router address
  ;;; and never defines those two.
  (set! zp-host (if (pair? opt) (car opt) p331-zenoh-host))
  (set! zp-port (if (and (pair? opt) (pair? (cdr opt))) (cadr opt) p331-zenoh-port))
  (zp-residue-reset!)                 ;;;!< a new session starts with no half-read batch [B1306]
  (set! zp-conn (open-tcp-client-port zp-host zp-port))
  (if (not zp-conn)
      (begin (zp "RESULT connect refused to" zp-host zp-port) #f)
      (begin
        (zp "connected to" zp-host zp-port)
        ;;; THE WRITE BUDGET IS SET HERE, as `mqtt-client.scm` and `enip-client.scm` do at their own
        ;;; connect: the compiled default is 2000 ms, which a sink called from the idle loop spends
        ;;; on one 53-byte frame and blows a 10 ms deadline by 200x.  [B1378]
        (set! zp-short-said #f)                       ;;;!< a new session reports its own first one
        (if (defined? 'set-port-write-budget-ms!)
            (set-port-write-budget-ms! zp-conn zp-write-budget-ms))
        ;;; InitSyn: we are a CLIENT, which is what rmw_zenoh's own nodes are.
        (zp-send! zp-conn (zn-batch (list (zn-init-syn zp-zid zn-whatami-client))))
        (let* ((raw (zp-read-some zp-conn 2000))
               (ms (zp-messages raw)))
          (zp "init reply bytes" (bytevector-length raw) "messages" (zp-kinds ms))
          (if (null? ms)
              (begin (zp "RESULT the router sent nothing -- our InitSyn was not a message to it") #f)
              (let ((m (car ms)))
                (cond
                 ((eq? 'close (cdr (assq 'kind m)))
                  (zp "RESULT router CLOSED us, reason" (cdr (assq 'reason m)))
                  #f)
                 ((not (eq? 'init-ack (cdr (assq 'kind m))))
                  (zp "RESULT expected init-ack, got" (cdr (assq 'kind m)))
                  #f)
                 (else
                  (set! zp-cookie (cdr (assq 'cookie m)))
                  (set! zp-batch-max (cdr (assq 'batch m)))
                  (set! zp-router-zid (cdr (assq 'zid m)))
                  (zp "INIT-ACK version" (cdr (assq 'version m))
                      "whatami" (cdr (assq 'whatami m))
                      "batch" zp-batch-max
                      "cookie-bytes" (bytevector-length zp-cookie))
                  ;;; OpenSyn echoes the cookie verbatim.  A cookie we altered would come back as a
                  ;;; CLOSE, which is why the probe prints the length rather than trusting it.
                  (zp-send! zp-conn (zn-batch (list (zn-open-syn 10000 0 zp-cookie))))
                  (let* ((raw2 (zp-read-some zp-conn 2000))
                         (ms2 (zp-messages raw2)))
                    (zp "open reply bytes" (bytevector-length raw2) "messages" (zp-kinds ms2))
                    (cond
                     ((null? ms2) (zp "RESULT no answer to OpenSyn") #f)
                     ((eq? 'close (cdr (assq 'kind (car ms2))))
                      (zp "RESULT router CLOSED us after OpenSyn, reason"
                          (cdr (assq 'reason (car ms2))))
                      #f)
                     ((eq? 'open-ack (cdr (assq 'kind (car ms2))))
                      (zp "OPEN-ACK lease" (cdr (assq 'lease (car ms2)))
                          "initial-sn" (cdr (assq 'initial-sn (car ms2))))
                      #t)
                     (else (zp "RESULT expected open-ack, got" (cdr (assq 'kind (car ms2)))) #f))))))))))) 


;;; ---- sending network messages ----------------------------------------------------------------
;;; OUR RELIABLE SEQUENCE SPACE STARTS WHERE OUR OWN OpenSyn SAID IT WOULD (0), not where the
;;; router's initial_sn is: the two directions have INDEPENDENT spaces, and reusing the router's
;;; number makes the receiver see a gap on the first frame.  Reliable and best-effort are also
;;; separate spaces, so this counter is for reliable frames only.
(define zp-sn 0)
(define (zp-next-sn!) (let ((n zp-sn)) (set! zp-sn (+ zp-sn 1)) n))

;;; (zp-send-net! BODIES) -> one reliable FRAME, in one batch, carrying BODIES in order.
;;; It sends the MANDATORY QoS extension a real rmw_zenoh sends on every frame -- mandatory means a
;;; peer that does not know it must reject the whole frame, so a frame without it is not a lenient
;;; variant of a real one.  `zn-frame-exts-ros2` is asserted byte-exact against a captured frame.
;;; THE FRAME QoS IS A VARIABLE BECAUSE IT IS THE ONE FIELD THAT COSTS THE SESSION.  Priority is
;;; negotiated: without QoS a receiver has ONE rx conduit and it serves `Data` only, so any other
;;; priority is refused and the link dropped.  `zn-frame-exts-data` is accepted either way; the
;;; captured `zn-frame-exts-ros2` carries `Control` and is correct only on a QoS session.  Set this
;;; to run the other arm -- which is how the refusal was measured rather than assumed.
(define zp-frame-exts zn-frame-exts-data)
(define zp-last-send 0)   ;;;!< when we last put bytes on the link, for the lease

(define (zp-send-net! bodies)
  (set! zp-last-send (millis))
  (zp-send! zp-conn (zn-batch (list (zn-frame #t (zp-next-sn!) bodies zp-frame-exts)))))

;;; ---- the lease, which a session that only LISTENS will otherwise lose ------------------------
;;; A SESSION IS DROPPED AT ITS LEASE UNLESS IT KEEPS SENDING.  We announce the lease in our own
;;; OpenSyn, so this is self-inflicted and easy to miss: a publisher sends constantly and never
;;; notices, while a SUBSCRIBER sends nothing after its declarations and is cut off mid-stream.
;;; Measured 2026-12-10: a subscriber with a 10 s lease decoded eight real samples and then
;;; reported the peer had closed the link -- which reads as the publisher stopping, not as our own
;;; lease expiring.  Call `zp-keepalive-tick!` from any loop that waits; it sends at a third of the
;;; lease, which is the margin zenoh's own default keep-alive uses.
(define zp-lease-ms 10000)

(define (zp-keepalive-tick!)
  (if (> (- (millis) zp-last-send) (quotient zp-lease-ms 3))
      (begin (zp-send! zp-conn (zn-batch (list (zn-keep-alive))))
             (set! zp-last-send (millis)))))

;;; A DECLARE carries its OWN QoS, and it is a real client's `Control` + Block -- accepted on the
;;; very session whose Control-priority FRAME was refused, because the two are read at different
;;; layers.  `zn-declare-exts-ros2` is asserted byte-exact against a captured token declaration.
(define (zp-declare body) (zn-declare body #f zn-declare-exts-ros2))
