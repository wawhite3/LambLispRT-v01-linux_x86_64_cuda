;;; Copyright 2026 by Frobenius Norm LLC 2026-09-23
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; hud-car.scm -- the VEHICLE half of the mini-HUD: camera frames and telemetry to a panel.
;;;
;;; The panel half is demos/hud-panel.scm.  This side runs on the car, which is the only board
;;; carrying both the camera and the sonar, and pushes two kinds of record over one connection:
;;;
;;;   (hud-telemetry SONAR-MM LEFT RIGHT)   one line, no payload
;;;   (vision-frame SEQ LEN FMT) + LEN raw bytes   -- the codec in features/llip-vision.scm
;;;
;;; Both are line-framed s-expressions, so the receiver dispatches on the first element and a
;;; reader that does not understand one record can still find the start of the next.
;;;
;;; TELEMETRY IS SENT BEFORE THE FRAME IT DESCRIBES.  A distance and a picture taken a frame apart
;;; disagree while the vehicle is moving, and a HUD that shows them together is asserting they
;;; belong to the same instant.  Sending the reading first makes it the reading that was true when
;;; the shutter opened, not one sampled after the image had already been encoded and sent.
;;;
;;; SONAR IS SENT IN MILLIMETRES AS AN INTEGER.  `Sonar.latest` is a float in metres; a float
;;; crossing the wire costs its printed representation and arrives needing parsing on a board that
;;; is busy scanning a display.  Millimetres as an exact integer is the same information, and the
;;; panel can render it without touching the numeric tower.

(syslog "Loading HUD car\n")

;;; Load the frame codec and announce its absence.  The manifest only puts llip-vision.scm on the
;;; filesystem; without this load `llip-vision-capture-send!` is unbound, the first frame raises
;;; after the link is already up, and the panel shows `frames 0 bad 0` -- exactly what it shows
;;; when nobody is sending.
(if (file-exists? "llip-vision.scm") (load "llip-vision.scm" 0) #f)
(if (defined? 'llip-vision-capture-send!)
    #t
    (warn "HUD car: llip-vision.scm absent -- telemetry will work, camera frames CANNOT\n"))

(define (hud-car-port)     (setting 'hud_port 8082))
(define (hud-car-host)     (setting 'hud_host "10.42.0.242"))  ;; fallback only; see below
;;; Fallback only: `Settings-env.hudcar.scm` sets hud_host and governs.  10.42.0.242 is the Jetson
;;; on its wired interface.  [P292]
(define (hud-car-frame-w)  (setting 'hud_frame_w 240))
(define (hud-car-frame-h)  (setting 'hud_frame_h 240))

;;; What this camera calls itself, sent once per connection as `(vision-camera NAME)`, or #f to send
;;; nothing.  A receiver serving several cameras tells them apart by it.
(define hud-car-name (setting 'camera_name #f))
(define (hud-car-send-name! port)
  (when hud-car-name
    (guard (e (#t #f))                    ;;;!< a link that fails here is found by the next write
      (write (list 'vision-camera hud-car-name) port)
      (write-string "\n" port)
      (flush-output-port port))))

;;; Sonar, as an exact integer count of millimetres.  `Sonar.latest` is maintained by `Sonar.loop`;
;;; this reads it rather than pinging, so it never competes with the obstacle reflex for the sensor.
;;; Returns -1 when there is no sonar on this board, which the panel renders as "--" rather than as
;;; a distance -- an absent sensor and a clear path must not look the same.
(define (hud-car-sonar-mm)
  (if (defined? 'Sonar.latest)
      (exact (round (* 1000 Sonar.latest)))
      -1))

;;; Motor state as two small integers, -100..100 percent.  NO DRIVE DATA -> -101 -101, which is
;;; outside the valid range ON PURPOSE so the panel can render "unknown" rather than "stopped".
;;; [B785]
;;;
;;; The source is `Motor.last` (scm/core/PCA9685.scm) -- a 4-vector of the last COMMANDED value
;;; per motor, -1..1, or the symbol `unset` before anything has been commanded.
;;;
;;; Motor numbering is documented at `MotorPins` in scm/core/PCA9685.scm, which is the authority:
;;; clockwise from front left, so 0 fl, 1 fr, 2 rr, 3 rl, and LEFT is {0,3} / RIGHT is {1,2}.  The
;;; defaults below take the FRONT motor of each side; the settings stay overridable for a rewired
;;; chassis.
;;;
;;; Expect L and R to read identically while the only driver, `rover-drive!`, calls
;;; `Motor.setAll` with one value for all four.  That is a fact about the drive code, not a broken
;;; mapping.
(define (hud-car-motor-ix ix)
  (if (or (not ix) (not (defined? 'Motor.last)))
      -101
      (let ((v (guard (e (#t 'bad)) (vector-ref Motor.last ix))))
        (if (number? v) (exact (round (* 100 v))) -101))))

(define (hud-car-motor-l) (hud-car-motor-ix (setting 'hud_motor_left_ix  0)))   ;;;!< front-left
(define (hud-car-motor-r) (hud-car-motor-ix (setting 'hud_motor_right_ix 1)))   ;;;!< front-right

;;; Write one telemetry record.  Cheap enough to send with every frame: one short line.
(define (hud-car-send-telemetry! port)
  (write (list 'hud-telemetry (hud-car-sonar-mm) (hud-car-motor-l) (hud-car-motor-r)) port)
  (write-string "\n" port)
  (flush-output-port port))

;;; ---------------------------------------------------------------------------------------------
;;; THE LINK IS STATE, AND IT IS OWNED BY A TICK.  `hud-car-tick!` is non-blocking and cheap: every
;;; step is behind a time gate, a failed connect backs off, a drop reconnects, and the DOWN edge is
;;; logged, because a link that dropped and a link that never came up look identical from outside.
;;; The same shape as `wifi-tick!`.  [B690]

(define hud-car-conn       #f)   ;;;!< live port, or #f when disconnected
(define hud-car-seq        0)    ;;;!< frames sent across ALL connections this session
(define hud-car-drops      0)    ;;;!< how many times the link went away -- the number worth seeing
(define hud-car-was-up     #f)   ;;;!< for down-edge logging
(define hud-car-last-try   0)    ;;;!< millis of the last connect attempt
(define hud-car-backoff    0)    ;;;!< current retry interval, doubling to hud_retry_max_ms
(define hud-car-last-frame 0)    ;;;!< millis of the last frame sent, for the rate gate
(define hud-car-cam-ready  #f)   ;;;!< camera-init is once per boot, NOT once per connection
(define hud-car-acks       0)    ;;;!< [B690] acks seen on THIS connection
(define hud-car-last-ack   0)    ;;;!< millis of the most recent ack, for the overdue deadline
(define hud-car-rxbuf      "")   ;;;!< [P262] partial return line carried across ticks
(define hud-car-vision     #f)   ;;;!< most recent (vision-id ...) record, or #f
(define hud-car-vision-n   0)    ;;;!< how many have arrived this session
;;; THE LATEST RECORD PER GROUP, BESIDE THE LATEST RECORD OVERALL.  One frame can produce several
;;; records -- the recogniser returns one line per detection -- and a tick drains all of them, so a
;;; single slot keeps only whichever arrived last.  A frame holding an animal AND a whole-frame
;;; artefact therefore presents as the artefact and the animal is lost, silently, in exactly the
;;; case a recogniser exists to catch.  Three slots is the whole fix: the detector emits three
;;; classes and no more, so this cannot grow with traffic.
(define hud-car-vision-animal  #f)
(define hud-car-vision-person  #f)
(define hud-car-vision-vehicle #f)

;;; ELAPSED, WRAP-TOLERANT -- the same reasoning as `wifi-since`, and it is not theoretical here
;;; either: `millis` is a 32-bit millisecond counter that wraps after ~49 days, a bare subtraction
;;; goes NEGATIVE across the wrap, and a retry gated on `>=` would then wait out the whole counter.
;;; A vehicle would stop reconnecting exactly once every seven weeks.  Treat negative as "due now".
(define (hud-car-since then)
  (let ((d (- (millis) then))) (if (negative? d) 999999 d)))

;;; Drop the link and say so ONCE.  Safe to call when already disconnected.
(define (hud-car-disconnect! why)
  (when hud-car-conn
    (guard (e (#t #f)) (close-port hud-car-conn))
    (set! hud-car-conn #f)
    (set! hud-car-drops (+ hud-car-drops 1))
    (set! hud-car-last-try (millis))
    (when hud-car-was-up
      (warn "HUD car: link LOST (~a) after ~a frame(s), drop ~a -- retrying\n"
            why hud-car-seq hud-car-drops))
    (set! hud-car-was-up #f)))

;;; `open-tcp-client-port` RETURNS #f ON FAILURE, and the `(if (not c) ...)` below depends on it.
;;; [B474]
(define (hud-car-connect!)
  (if hud-car-conn
      #t
      (if (< (hud-car-since hud-car-last-try) hud-car-backoff)
          #f                                   ;;;!< still backing off: cheap, no radio work
          (begin
            (set! hud-car-last-try (millis))
            (let ((c (guard (e (#t #f))
                            (open-tcp-client-port (hud-car-host) (hud-car-port)))))
              (if (not c)
                  (begin
                    ;; BACK OFF.  Every attempt is real radio work on a board shared with a
                    ;; camera, so retrying flat out is sustained interference.
                    (set! hud-car-backoff
                          (min (setting 'hud_retry_max_ms 60000)
                               (max (setting 'hud_retry_ms 2000) (* 2 hud-car-backoff))))
                    #f)
                  (begin
                    (set! hud-car-conn c)
                    (set! hud-car-backoff (setting 'hud_retry_ms 2000))  ;;;!< next drop recovers fast
                    (set! hud-car-was-up #t)
                    ;; ONCE PER BOOT, NOT ONCE PER CONNECTION.  Re-initialising the camera on every
                    ;; reconnect would make a flapping link reset the sensor repeatedly, and the
                    ;; mode is a property of the CAMERA, not of the socket.
                    ;; JPEG, NOT RGB565, AND THE LABEL DEPENDS ON IT: `llip-vision-capture-send!`
                    ;; writes 'jpeg into every frame header regardless of what the sensor produces,
                    ;; so a camera left in rgb565 puts 115,200 raw bytes on the wire under a header
                    ;; that says JPEG, and the receiver counts a perfectly delivered frame as bad.
                    ;; JPEG is also ~5 KB instead of ~115 KB.
                    ;; THE CAPTURE SIZE IS THE SETTING `cam_size`, one of qqvga qvga 240 hvga vga
                    ;; svga xga uxga, passed to `camera-init` as its second argument.  [P260]
                    ;; The default stays QVGA here: this file drives a MOVING vehicle, which needs
                    ;; frames faster than it needs them recognisable (the obstacle reflex is local).
                    ;; QVGA is below the recogniser's detection floor; a board that does not have to
                    ;; steer sets `cam_size` high instead -- see demos/watcher.scm.
                    ;; `cam_size` is the same key the board's boot setup reads, so a board that
                    ;; brought the camera up at that size hits `camera-init`'s "already up this way"
                    ;; path and is NOT reinitialised.  A size change must win a contiguous
                    ;; internal-DMA line buffer back from a fragmented heap.  [B608]
                    (unless hud-car-cam-ready
                      (guard (e (#t #f)) (camera-init 'jpeg (setting 'cam_size 'qvga)))
                      (set! hud-car-cam-ready #t))
                    ;; [B690] PER-CONNECTION, NOT PER-SESSION.  `hud-car-seq` deliberately counts
                    ;; across all connections, but the ack state must NOT: carrying a stale
                    ;; `hud-car-last-ack` into a fresh link makes the deadline fire immediately on a
                    ;; connection that has had no chance to say anything, and carrying a stale
                    ;; `hud-car-acks > 0` arms the deadline against a peer that may never ack.
                    (set! hud-car-acks 0)
                    (set! hud-car-last-ack (millis))
                    (hud-car-send-name! c)
                    (syslog "HUD car: streaming to ~a:~a\n" (hud-car-host) (hud-car-port))
                    #t))))))) 

;;; (hud-car-tick!) -- call from an application loop.  Non-blocking and cheap.
;;;
;;; IT MUST NOT BLOCK: a blocking sender holds the REPL, so the board cannot be asked anything or
;;; told to stop, and recovery needs a serial reset that destroys the state being investigated.
;;;
;;; A FAILED CAPTURE IS NOT A FAILED LINK.  `llip-vision-capture-send!` returns #f when the camera
;;; yields no frame, which happens transiently under load; dropping the connection on one missing
;;; frame would turn a hiccup into a dead HUD.  Only a RAISE is treated as the link going away.
;;;
;;; WHAT THIS CANNOT DO: a TCP write to a socket the peer has closed is buffered locally and
;;; succeeds, so the drop surfaces on a LATER write.  Expect to lose a frame or two before the
;;; reconnect starts.
;;;
;;; THE ACK CHANNEL is the POSITIVE liveness signal, the one thing a sender cannot manufacture for
;;; itself: "no error occurred" is not evidence of a live link, only something arriving FROM the
;;; far end is.  [B690]
;;;
;;; NON-BLOCKING BY CONSTRUCTION.  `u8-ready?` gates every read, so the drain never waits, and the
;;; 512-byte cap bounds it so a chatty peer cannot hold the tick either.
;;;
;;; EOF IS THE OTHER HALF.  `read-u8` returning an eof-object means the peer hung up cleanly, so
;;; one drain gets both signals: a receiver that DIED announces itself with EOF, a receiver that
;;; merely STOPPED CONSUMING does not, and only the ack catches the second.
(define hud-car-ack-marker "vision-ack")

;;; One literal scan, used for both markers.
(define (hud-car-contains? s sub)
  (let ((n (string-length s)) (m (string-length sub)))
    (let loop ((i 0))
      (cond ((> (+ i m) n) #f)
            ((string=? (substring s i (+ i m)) sub) #t)
            (else (loop (+ i 1)))))))

(define (hud-car-ack-line? s)
  ;; A literal scan: the core has no string-search, and the only thing the far end sends is
  ;; `(vision-ack SEQ BYTES)`, so the marker is enough.  The length comes from the marker.  [B690]
  (hud-car-contains? s hud-car-ack-marker))

;;; [P262] THE RETURN CHANNEL CARRIES TWO KINDS OF LINE, and the vehicle has to tell them apart:
;;;   (vision-ack SEQ BYTES)                     -- liveness and flow, from [B690]
;;;   (vision-id GROUP "name" CONF X Y W H)      -- what the recogniser SAW
;;; Both arrive on the SAME connection the frames go out on, interleaved with nothing else.
;;;
;;; A RESULT COUNTS AS LIVENESS TOO.  A `vision-id` is the far end speaking just as much as an ack
;;; is, so it refreshes the overdue deadline.  Without that, a receiver busy enough to answer with
;;; detections instead of acks would be torn down for being quiet -- punished for doing the work.
;;;
;;; LINES ARE REASSEMBLED ACROSS TICKS.  A tick reads whatever has arrived, which is NOT a whole
;;; number of lines: TCP splits wherever it likes, and `hud-car-rxbuf` carries the tail into the
;;; next tick.  Parsing what happened to arrive would drop every record that straddled a read.
(define (hud-car-handle-line! line)
  (cond
    ((hud-car-ack-line? line)
     (set! hud-car-acks (+ hud-car-acks 1))
     (set! hud-car-last-ack (millis)))
    ((hud-car-visionid-line? line)
     ;; GUARDED: a truncated or malformed record must not take the vehicle down.  One bad line is
     ;; not a reason to stop recognising, and `read` raises on anything it cannot parse.
     (guard (e (#t #f))
       (let ((rec (read (open-input-string line))))
         (when (pair? rec)
           (set! hud-car-vision rec)
           (set! hud-car-vision-n (+ hud-car-vision-n 1))
           (hud-car-file-by-group! rec)
           (set! hud-car-last-ack (millis))))))
    (else #f)))

(define (hud-car-drain-acks!)
  (when hud-car-conn
    (let loop ((n 0) (buf (list)))
      (if (and (< n 512) (u8-ready? hud-car-conn))
          (let ((b (read-u8 hud-car-conn)))
            (if (eof-object? b)
                (hud-car-disconnect! "peer closed the connection (EOF)")
                (loop (+ n 1) (cons (integer->char b) buf))))
          (when (> n 0)
            (set! hud-car-rxbuf (string-append hud-car-rxbuf (list->string (reverse buf))))
            (hud-car-split-lines!))))))

;;; Pull every COMPLETE line out of the buffer and hand it to the handler; leave the tail behind.
(define (hud-car-split-lines!)
  (let loop ()
    (let ((i (hud-car-index-of hud-car-rxbuf #\newline)))
      (when i
        (let ((line (substring hud-car-rxbuf 0 i)))
          (set! hud-car-rxbuf (substring hud-car-rxbuf (+ i 1) (string-length hud-car-rxbuf)))
          (hud-car-handle-line! line)
          (loop))))))

(define (hud-car-index-of s ch)
  (let ((n (string-length s)))
    (let loop ((i 0))
      (cond ((>= i n) #f)
            ((char=? (string-ref s i) ch) i)
            (else (loop (+ i 1)))))))

(define (hud-car-visionid-line? s) (hud-car-contains? s "vision-id"))

;;; --- the vehicle's view of what the recogniser saw --------------------------------------------
;;; `vision-poll` CONSUMES: it hands back the latest record and clears it, so a caller cannot act
;;; twice on one sighting.  A behaviour that steers on a stale detection is worse than one that
;;; waits, and "is there something new" is the question a control loop actually asks.
(define (vision-pending?) (if hud-car-vision #t #f))
(define (vision-poll)
  (let ((v hud-car-vision))
    (set! hud-car-vision #f)
    v))

;;; THE PER-GROUP CHANNEL.  Same CONSUMING contract as `vision-poll` -- a caller cannot act twice
;;; on one sighting -- but asked one group at a time, so a reading for `animal` is never displaced
;;; by a `vehicle` record that happened to arrive in the same tick.
;;;
;;; A GROUP THIS DOES NOT KNOW IS DROPPED FROM THE PER-GROUP VIEW AND KEPT IN `hud-car-vision`,
;;; which is the conservative half: a reader asking by name sees only names it asked for, and
;;; nothing is lost from the general channel.  The three names are MegaDetector v5a's whole class
;;; list; a different model means a different list here.
;;; FILE BY GROUP -- AND ANYTHING THAT IS NOT A PERSON OR A VEHICLE IS AN ANIMAL.  [P260]
;;;
;;; With species naming, the record carries the PANEL's silhouette group -- `deer`, `canid`,
;;; `raptor`, `rodent`, `mustelid`, `bear`, `wading`, `turtle`, `amphibian` (see hud-species.scm)
;;; -- where the detector alone would have said `animal`.  MegaDetector reports exactly three
;;; things and two of them are `person` and `vehicle`, so everything else IS an animal, and a group
;;; added to the panel needs no change here.
;;;
;;; A RECORD WITH NO GROUP IS DROPPED.  `vision-group` returns #f for a truncated record, and
;;; filing that as an animal would turn a parse failure into a sighting.
(define (hud-car-file-by-group! rec)
  (let ((g (vision-group rec)))
    (cond ((eq? g 'person)  (set! hud-car-vision-person  rec))
          ((eq? g 'vehicle) (set! hud-car-vision-vehicle rec))
          ((symbol? g)      (set! hud-car-vision-animal  rec))
          (else #f))))

(define (vision-poll-group g)
  (cond ((eq? g 'animal)  (let ((v hud-car-vision-animal))  (set! hud-car-vision-animal  #f) v))
        ((eq? g 'person)  (let ((v hud-car-vision-person))  (set! hud-car-vision-person  #f) v))
        ((eq? g 'vehicle) (let ((v hud-car-vision-vehicle)) (set! hud-car-vision-vehicle #f) v))
        (else #f)))

;;; Accessors, so a caller does not hard-code field positions of the wire record
;;; `(vision-id GROUP "name" CONFIDENCE X Y W H)`.
(define (vision-group  v) (if (and (pair? v) (pair? (cdr v))) (cadr v) #f))
(define (vision-name   v) (if (and (pair? v) (>= (length v) 3)) (caddr v) #f))
(define (vision-conf   v) (if (and (pair? v) (>= (length v) 4)) (cadddr v) 0))
(define (vision-box    v) (if (and (pair? v) (>= (length v) 8)) (list-tail v 4) #f))

(define (hud-car-tick!)
  (when (hud-car-connect!)
    (when (>= (hud-car-since hud-car-last-frame) (setting 'hud_frame_ms 200))
      (set! hud-car-last-frame (millis))
      (let* ((t0 (millis))
             (r  (guard (e (#t 'raised))
                        (hud-car-send-telemetry! hud-car-conn)
                        (llip-vision-capture-send! hud-car-conn hud-car-seq)
                        'sent))
             (dt (- (millis) t0)))
        (cond
          ;; A RAISE IS THE EASY CASE AND THE RARE ONE: unambiguous when it fires, but see below.
          ((eq? r 'raised) (hud-car-disconnect! "write raised"))
          ;; THE STALL IS THE REAL DETECTOR.  A write to a peer that has stopped draining is
          ;; buffered and does not raise; it shows up as DURATION.  At `hud_frame_ms` 200 a healthy
          ;; frame costs ~14 ms, so a write past `hud_write_stall_ms` is not slow, it is stuck.
          ;; Still a heuristic: a slow link on a bad radio day trips it and reconnects, which
          ;; costs a gap and is the cheaper error.  [B690]
          ((>= dt (setting 'hud_write_stall_ms 1500))
           (hud-car-disconnect! (string-append "write stalled " (number->string dt) " ms")))
          (else (set! hud-car-seq (+ hud-car-seq 1))))))
    ;; [B690] AFTER the send, so an ack for the frame just written can land on this same tick.
    (hud-car-drain-acks!)
    ;; THE DEADLINE IS ONLY ENFORCED AGAINST A PEER THAT HAS ACKED AT LEAST ONCE, and that guard is
    ;; load-bearing rather than defensive: the panel does not implement acks at all, so an
    ;; unconditional deadline would tear down every healthy board-to-board link once per interval --
    ;; a detector that breaks the working case to catch the broken one.  A peer that never acks is
    ;; simply never judged by acks, and the write-stall heuristic above still covers it.
    (when (and hud-car-conn
               (> hud-car-acks 0)
               (>= (hud-car-since hud-car-last-ack) (setting 'hud_ack_overdue_ms 5000)))
      (hud-car-disconnect!
        (string-append "ack overdue " (number->string (hud-car-since hud-car-last-ack)) " ms")))))

;;; (hud-car-run SECS) -- stream for SECS seconds, reconnecting as needed.  Returns
;;; (frames-sent drops seconds).
;;;
;;; THIS BLOCKS: it is a bounded driver over `hud-car-tick!` for bench use.  A board that must stay
;;; answerable while streaming calls the TICK from its own loop instead, beside `(wifi-tick!)`.
(define (hud-car-run secs)
  (let ((t-end (+ (millis) (* secs 1000)))
        (seq0  hud-car-seq)
        (drop0 hud-car-drops))
    (let loop ()
      (if (>= (millis) t-end)
          (begin
            (hud-car-disconnect! "run complete")
            (syslog "HUD car: done, ~a frame(s), ~a drop(s)\n"
                    (- hud-car-seq seq0) (- hud-car-drops drop0))
            (list (- hud-car-seq seq0) (- hud-car-drops drop0) secs))
          (begin
            (hud-car-tick!)
            (delay-ms 20)                      ;;;!< yield; the rate gate lives in the tick
            (loop))))))

(syslog "HUD car loaded\n")
