;;; ros-zenoh.scm -- the Zenoh wire protocol in Scheme.  [P331] W5
;;; Copyright 2026 by Frobenius Norm LLC 2026-12-10 12:10:00
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; (zn-varint-encode N)          -> bytevector, LEB128
;;; (zn-varint-decode BV AT)      -> (value . next-index)
;;; (zn-init-syn ZID WHATAMI ...) -> bytevector, an InitSyn body
;;; (zn-session-read BV [AT])     -> alist describing one transport message
;;; (zn-batch BODIES)             -> bytevector, a stream batch with its u16 length prefix
;;;
;;; WHAT THIS IS, AND WHY IT EXISTS BESIDE `ros-rtps.scm` RATHER THAN INSTEAD OF IT.  ROS 2 runs
;;; over two different wire protocols.  `ros-rtps.scm` is DDS: every participant discovers every
;;; other by multicast and there is no broker.  This file is Zenoh, which ROS 2 reaches through
;;; `rmw_zenoh`: a node is a CLIENT that opens ONE TCP session to a router and declares what it
;;; publishes.  Both carry the same CDR payloads, so `ros-cdr.scm` [W1] serves both and is used
;;; here rather than reimplemented.
;;;
;;; THE TRADE IS DISCOVERY COST FOR A BROKER.  DDS needs no infrastructure and pays for it in
;;; parse: a peer's endpoint announcement is a ~28-parameter list, and reading one costs an
;;; ESP32-S3 of the order of a second [B1272].  A Zenoh client pays a four-message handshake once
;;; and then sees only what it subscribed to -- but it cannot talk to anything if the router is
;;; down, which DDS peers do not care about.  Neither is the right answer everywhere, which is why
;;; both are here.
;;;
;;; EVERY INTEGER ON THIS WIRE IS LEB128 AND EVERY FIXED-WIDTH ONE IS LITTLE-ENDIAN.  That is the
;;; opposite habit from RTPS, where the width is declared in the type and an endianness FLAG on the
;;; submessage decides the order.  Here the width is a property of the VALUE: 127 is one byte and
;;; 128 is two, so no field can be skipped without decoding it.  A parser that seeks by a constant
;;; offset works until a counter crosses 128, which is the bug this paragraph exists to prevent.
;;;
;;; A HEADER BYTE IS FIVE BITS OF MESSAGE ID AND THREE FLAGS, and the flags' MEANINGS differ per
;;; message: bit 5 is `A` (Syn vs Ack) on INIT, `R` (reliable) on FRAME, `S` (whole session) on
;;; CLOSE.  So bit 5 cannot be named once and reused; each message names its own.  Bit 7 is `Z`
;;; everywhere and means "extensions follow".

;;; ---- wire primitives (spec 1.0.0, wire/primitives.html) ---------------------------------------

(define zn-protocol-version #x09)          ;;;!< the version byte in SCOUT, HELLO, INIT and JOIN

;;; WhatAmI is TWO BITS, and 0b11 is reserved and MUST NOT be sent.
(define zn-whatami-router 0)
(define zn-whatami-peer   1)
(define zn-whatami-client 2)

;;; Transport message ids (the low five bits of a header byte).
(define zn-mid-oam        #x00)
(define zn-mid-init       #x01)
(define zn-mid-open       #x02)
(define zn-mid-close      #x03)
(define zn-mid-keep-alive #x04)
(define zn-mid-frame      #x05)
(define zn-mid-fragment   #x06)
(define zn-mid-join       #x07)

;;; Network message ids, which travel INSIDE a frame.
(define zn-mid-interest       #x19)
(define zn-mid-response-final #x1a)
(define zn-mid-response       #x1b)
(define zn-mid-request        #x1c)
(define zn-mid-push           #x1d)
(define zn-mid-declare        #x1e)
(define zn-mid-net-oam        #x1f)   ;;;!< the NETWORK oam, NOT zn-mid-oam (transport) [P331]

;;; Scouting message ids.  They share the 0x01/0x02 numbering with INIT and OPEN and are NOT the
;;; same messages: scouting is its own UDP protocol, so an id is only meaningful with its context.
(define zn-mid-scout #x01)
(define zn-mid-hello #x02)

;;; (zn--hdr id z fl2 fl1) -- bits 4:0 id, bit 5 FL1, bit 6 FL2, bit 7 Z.
(define (zn--hdr id z fl2 fl1)
  (+ id (if fl1 32 0) (if fl2 64 0) (if z 128 0)))

(define (zn-hdr-id b)  (modulo b 32))
(define (zn-hdr-fl1? b) (= 1 (modulo (quotient b 32) 2)))
(define (zn-hdr-fl2? b) (= 1 (modulo (quotient b 64) 2)))
(define (zn-hdr-z? b)   (>= b 128))

;;; LEB128: SEVEN value bits per byte, bit 7 set while more bytes follow, lowest group FIRST.
;;; Spec's own examples, which the suite asserts: 0 -> 00, 127 -> 7F, 128 -> 80 01, 300 -> AC 02,
;;; 16383 -> FF 7F, 16384 -> 80 80 01.
(define (zn-varint-encode n)
  (if (or (not (integer? n)) (negative? n))
      (error "zn-varint-encode: a varint is a non-negative integer" n)
      (let ((p (open-output-bytevector)))
        (let loop ((v n))
          (let ((b (modulo v 128)) (rest (quotient v 128)))
            (if (> rest 0)
                (begin (write-u8 (+ b 128) p) (loop rest))
                (write-u8 b p))))
        (get-output-bytevector p))))

;;; A TRUNCATED VARINT RAISES RATHER THAN RETURNING A SHORT VALUE.  A continuation bit at the last
;;; byte of a buffer means the number is incomplete; treating it as finished yields a plausible
;;; smaller number, which is the failure that cannot be detected downstream.
(define (zn-varint-decode bv at)
  (let ((n (bytevector-length bv)))
    (let loop ((i at) (acc 0) (mul 1) (steps 0))
      (if (>= i n)
          (error "zn-varint-decode: truncated varint" at)
          (let ((b (bytevector-u8-ref bv i)))
            (if (> steps 9)
                (error "zn-varint-decode: varint longer than 9 bytes" at)
                (if (< b 128)
                    (cons (+ acc (* mul b)) (+ i 1))
                    (loop (+ i 1) (+ acc (* mul (- b 128))) (* mul 128) (+ steps 1)))))))))

;;; A byte array is <u8;zN>: a varint length then the bytes.  A string is the same with UTF-8
;;; content and NO terminator -- unlike CDR, where a string's declared length INCLUDES its NUL.
(define (zn-bytes-encode bv)
  (bytevector-append (zn-varint-encode (bytevector-length bv)) bv))

(define (zn-string-encode s) (zn-bytes-encode (string->utf8 s)))

(define (zn-bytes-decode bv at)
  (let* ((lp (zn-varint-decode bv at))
         (len (car lp))
         (st (cdr lp)))
    (if (> (+ st len) (bytevector-length bv))
        (error "zn-bytes-decode: declared length runs past the buffer" at len)
        (cons (bytevector-copy bv st (+ st len)) (+ st len)))))

(define (zn-string-decode bv at)
  (let ((r (zn-bytes-decode bv at))) (cons (utf8->string (car r)) (cdr r))))

;;; ---- extensions ------------------------------------------------------------------------------
;;; AN EXTENSION HEADER IS ONE BYTE: bit 7 Z ("another extension follows"), bits 6:5 the ENCODING of
;;; its body, bit 4 M ("mandatory"), bits 3:0 the id.  THE ENCODING IS WHAT MAKES THE BODY SKIPPABLE,
;;; and that is the whole design: an implementation can walk past an extension it has never heard of
;;; without knowing its shape, which is why the id space can be reused across message types.
;;;
;;; M DECIDES WHAT AN UNKNOWN ONE MEANS.  M=0 -- skip it, and forward it on if relaying.  M=1 -- the
;;; containing message MUST be rejected, and the session may be closed as UNSUPPORTED.  So ignoring M
;;; is not a conservative simplification: it accepts messages a conforming peer refuses.
(define zn-enc-unit 0)                     ;;;!< no body at all
(define zn-enc-z64  1)                     ;;;!< body is ONE varint
(define zn-enc-zbuf 2)                     ;;;!< body is a varint length then that many bytes

(define (zn-ext-encode id enc mandatory? body more?)
  (let ((h (+ (modulo id 16) (if mandatory? 16 0) (* 32 enc) (if more? 128 0))))
    (bytevector-append
     (let ((p (open-output-bytevector))) (write-u8 h p) (get-output-bytevector p))
     (cond ((= enc zn-enc-unit) (make-bytevector 0 0))
           ((= enc zn-enc-z64)  (zn-varint-encode body))
           ((= enc zn-enc-zbuf) (zn-bytes-encode body))
           (else (error "zn-ext-encode: encoding 3 is reserved" enc))))))

;;; (zn-ext-read BV AT) -> an alist for one extension, with `next` and `more`.
(define (zn-ext-read bv at)
  (let* ((h (bytevector-u8-ref bv at))
         (id (modulo h 16))
         (mand (= 1 (modulo (quotient h 16) 2)))
         (enc (modulo (quotient h 32) 4))
         (more (>= h 128)))
    (let* ((r (cond ((= enc zn-enc-unit) (cons #f (+ at 1)))
                    ((= enc zn-enc-z64)  (zn-varint-decode bv (+ at 1)))
                    ((= enc zn-enc-zbuf) (zn-bytes-decode bv (+ at 1)))
                    (else (error "zn-ext-read: encoding 3 is reserved" at)))))
      (list (cons 'id id) (cons 'enc enc) (cons 'mandatory mand)
            (cons 'body (car r)) (cons 'more more) (cons 'next (cdr r))))))

;;; (zn-exts-read BV AT MORE?) -> (list-of-extensions . next).  MORE? is the Z bit of whatever
;;; header preceded them; with Z clear there are none and AT is returned unchanged.
(define (zn-exts-read bv at more?)
  (if (not more?) (cons '() at)
      (let loop ((i at) (acc '()))
        (if (>= i (bytevector-length bv))
            (cons (reverse acc) i)
            (let* ((e (zn-ext-read bv i))
                   (nx (cdr (assq 'next e))))
              (if (cdr (assq 'more e))
                  (loop nx (cons e acc))
                  (cons (reverse (cons e acc)) nx)))))))

;;; (zn-exts-encode SPECS) -> bytevector.  SPECS is ((id enc mandatory? body) ...) and the Z bit of
;;; each is derived from its POSITION, so a caller cannot set the chain's last link wrongly -- which
;;; would make a receiver read the next field as another extension header.
(define (zn-exts-encode specs)
  (let loop ((ss specs) (acc (make-bytevector 0 0)))
    (if (null? ss) acc
        (let ((s (car ss)))
          (loop (cdr ss)
                (bytevector-append
                 acc (zn-ext-encode (car s) (cadr s) (caddr s) (cadddr s) (pair? (cdr ss)))))))))

;;; THE EXTENSIONS A REAL rmw_zenoh CLIENT SENDS ON INIT, measured from a capture of
;;; ros-jazzy-rmw-zenoh-cpp 0.2.13 against its own router: QoS as a Unit (id 1), then Patch as a
;;; Z64 of 1 (id 7), which is what enables the FRAGMENT First/Drop markers.  Both are M=0, so a
;;; peer that does not know them may skip them -- but sending them is what the reference does.
(define zn-init-exts-ros2 (list (list 1 zn-enc-unit #f #f)
                                (list 7 zn-enc-z64  #f 1)))

;;; ---- the packed ZID byte ---------------------------------------------------------------------
;;; A ZID IS 1 TO 16 BYTES AND ITS LENGTH IS CARRIED AS LENGTH-MINUS-ONE in the high nibble of a
;;; byte whose low nibble is message-specific.  So a 16-byte ZID stores 15, and a parser that reads
;;; the nibble as the count is off by one on every message and reads a 1-byte ZID as empty.
(define (zn--packed-zid-byte zid low)
  (let ((len (bytevector-length zid)))
    (if (or (< len 1) (> len 16))
        (error "zn: a ZID is 1 to 16 bytes" len)
        (+ (* 16 (- len 1)) low))))

(define (zn-packed-zid-len b) (+ 1 (quotient b 16)))

;;; ---- resolution and batch --------------------------------------------------------------------
;;; The resolution byte is bits 1:0 frame-SN width and bits 3:2 request-id width, 0=8 1=16 2=32
;;; 3=64 bits, the high nibble reserved and zero.  0x0A is both 32-bit, which is the default.
(define zn-resolution-default #x0a)
(define zn-batch-default 65535)

;;; ---- INIT ------------------------------------------------------------------------------------
;;; FIELD ORDER: header, version, packed(zid_len,whatami), ZID, then -- only when S is set --
;;; the resolution byte and a TWO-BYTE LITTLE-ENDIAN batch size.  The batch size is one of the few
;;; fixed-width fields on this wire; encoding it as a varint produces a message that decodes as a
;;; different one rather than failing.
(define (zn-init-syn zid whatami . opt)
  (let* ((s? (if (pair? opt) (car opt) #t))
         (res (if (and (pair? opt) (pair? (cdr opt))) (cadr opt) zn-resolution-default))
         (batch (if (and (pair? opt) (pair? (cdr opt)) (pair? (cddr opt))) (caddr opt) zn-batch-default))
         (exts (if (and (pair? opt) (pair? (cdr opt)) (pair? (cddr opt)) (pair? (cdddr opt)))
                   (cadddr opt) '()))
         (p (open-output-bytevector)))
    ;;; Z IS DERIVED FROM THE EXTENSION LIST, never passed separately: a header claiming extensions
    ;;; that are not there makes the receiver read the next field as an extension header.
    (write-u8 (zn--hdr zn-mid-init (pair? exts) s? #f) p)   ;;;!< A=0 is Syn
    (write-u8 zn-protocol-version p)
    (write-u8 (zn--packed-zid-byte zid whatami) p)
    (let loop ((i 0))
      (if (< i (bytevector-length zid))
          (begin (write-u8 (bytevector-u8-ref zid i) p) (loop (+ i 1)))))
    (if s?
        (begin (write-u8 res p)
               (write-u8 (modulo batch 256) p)
               (write-u8 (quotient batch 256) p)))
    (bytevector-append (get-output-bytevector p)
                       (if (pair? exts) (zn-exts-encode exts) (make-bytevector 0 0)))))

;;; ---- OPEN ------------------------------------------------------------------------------------
;;; OpenSyn ECHOES THE COOKIE FROM InitAck, and a session whose cookie does not match is closed
;;; rather than corrected.  `T` on the header says the lease is in SECONDS; without it, milliseconds.
(define (zn-open-syn lease initial-sn cookie . opt)
  (let ((secs? (if (pair? opt) (car opt) #f)))
    (bytevector-append
     (let ((p (open-output-bytevector)))
       ;;; T SETS THE LEASE'S UNIT, so the same number means two different durations.  A real
       ;;; rmw_zenoh client sends T=1 with 60; `60` read as milliseconds is a session that expires
       ;;; before it is used, and nothing in the exchange says which was meant.
       (write-u8 (zn--hdr zn-mid-open #f secs? #f) p)   ;;;!< A=0 Syn
       (get-output-bytevector p))
     (zn-varint-encode lease)
     (zn-varint-encode initial-sn)
     (zn-bytes-encode cookie))))

;;; ---- CLOSE and KEEP_ALIVE --------------------------------------------------------------------
(define (zn-close reason session?)
  (let ((p (open-output-bytevector)))
    (write-u8 (zn--hdr zn-mid-close #f #f session?) p)
    (write-u8 reason p)
    (get-output-bytevector p)))

(define (zn-keep-alive)
  (let ((p (open-output-bytevector)))
    (write-u8 (zn--hdr zn-mid-keep-alive #f #f #f) p)
    (get-output-bytevector p)))

;;; ---- FRAME -----------------------------------------------------------------------------------
;;; A FRAME carries a sequence number and then one or more NETWORK messages back to back, decoded
;;; until the batch runs out.  RELIABLE AND BEST-EFFORT HAVE SEPARATE SEQUENCE SPACES, so one
;;; counter for both makes a receiver see gaps in whichever it is not expecting.
;;;
;;; THE QoS EXTENSION IS MANDATORY WHERE IT APPEARS (M=1, id 1), so a peer that does not know it must
;;; reject the whole FRAME rather than skip it.  The extensions come AFTER the sequence number and
;;; BEFORE the first network message, and Z is derived from the list so a frame cannot claim
;;; extensions it does not carry.
;;;
;;; ---- the QoS extension VALUE, and the one field in it that can lose a session --------------
;;; The value is one byte: bits 0-2 a PRIORITY, bit 3 "do not drop" (congestion control Block),
;;; bit 4 EXPRESS (do not batch), bit 5 "do not drop the first", bits 6-7 reserved.
;;;
;;; PRIORITY IS NEGOTIATED, NOT CHOSEN.  A receiver keeps one RX conduit PER PRIORITY only when the
;;; session negotiated QoS at INIT; without it there is exactly ONE conduit and it serves `Data`
;;; alone, so a frame carrying any other priority is REFUSED AND THE LINK IS DROPPED -- not
;;; downgraded, not ignored.  Measured 2026-12-10 against rmw_zenohd: a FRAME with priority
;;; `Control` was answered with *"Unknown priority: Control."* and the session closed 70 ms after
;;; the handshake, while the SAME frame with `Data` was accepted.
;;;
;;; SO DO NOT COPY A CAPTURED FRAME'S QoS BYTE WITHOUT ITS SESSION.  `zn-frame-exts-ros2` is the
;;; captured value from a real rmw_zenoh publisher and it is `Control` + Drop -- correct FOR THAT
;;; SESSION, which had QoS, and fatal on one that does not.  `zn-frame-exts-data` is the value that
;;; is accepted either way, and it is what to send unless QoS is known to be negotiated.
(define zn-prio-control 0)
(define zn-prio-realtime 1)
(define zn-prio-interactive-high 2)
(define zn-prio-interactive-low 3)
(define zn-prio-data-high 4)
(define zn-prio-data 5)                    ;;;!< the DEFAULT, and the only one a non-QoS session takes
(define zn-prio-data-low 6)
(define zn-prio-background 7)

;;; (zn-qos-value PRIORITY BLOCK? EXPRESS?) -> the extension's one-byte value.
(define (zn-qos-value priority block? express?)
  (if (or (not (integer? priority)) (< priority 0) (> priority 7))
      (error "zn-qos-value: a priority is 0 (Control) to 7 (Background)" priority)
      (+ priority (if block? 8 0) (if express? 16 0))))

(define zn-frame-exts-ros2
  (list (list 1 zn-enc-z64 #t (zn-qos-value zn-prio-control #f #f))))
(define zn-frame-exts-data
  (list (list 1 zn-enc-z64 #t (zn-qos-value zn-prio-data #f #f))))

;;; A DECLARE's QoS is `Control` + Block in a real client, and that is accepted on a session whose
;;; FRAME priority was refused -- the two are read at different layers, so one is no guide to the
;;; other.  This is zenoh's own `QoSType::DECLARE` constant.
(define zn-declare-exts-ros2
  (list (list 1 zn-enc-z64 #f (zn-qos-value zn-prio-control #t #f))))

(define (zn-frame reliable? sn bodies . opt)
  (if (not (list? bodies))
      (error "zn-frame: takes a LIST of network-message bytevectors" bodies))
  (let ((exts (if (pair? opt) (car opt) '())))
    (let loop ((bs bodies)
               (acc (bytevector-append
                     (let ((p (open-output-bytevector)))
                       (write-u8 (zn--hdr zn-mid-frame (pair? exts) #f reliable?) p)
                       (get-output-bytevector p))
                     (zn-varint-encode sn)
                     (if (pair? exts) (zn-exts-encode exts) (make-bytevector 0 0)))))
      (if (null? bs) acc (loop (cdr bs) (bytevector-append acc (car bs)))))))

;;; ---- the stream link ------------------------------------------------------------------------
;;; A TCP LINK PREFIXES EACH BATCH WITH A TWO-BYTE LITTLE-ENDIAN LENGTH; a datagram link prefixes
;;; nothing and is bounded by the MTU.  THE SPEC CONTRADICTS ITSELF HERE -- `wire/primitives.html`
;;; and `wire/message-format.html` say the prefix is per transport MESSAGE, `wire/frame-format.html`
;;; says per BATCH (`StreamFrame = BatchLength Batch`) -- and the two differ as soon as a batch holds
;;; more than one message.  `zenoh_capture.sh` settles it against a real router; the suite asserts
;;; whichever the capture shows, so this comment must not be trusted ahead of that test.
(define (zn-batch bodies)
  (if (not (list? bodies))
      (error "zn-batch: takes a LIST of message bytevectors, not one bytevector" bodies)
  (let ((body (let loop ((bs bodies) (acc (make-bytevector 0 0)))
                (if (null? bs) acc (loop (cdr bs) (bytevector-append acc (car bs)))))))
    (let ((n (bytevector-length body)))
      (if (> n 65535)
          (error "zn-batch: a stream batch cannot exceed 65535 bytes" n)
          (bytevector-append
           (let ((p (open-output-bytevector)))
             (write-u8 (modulo n 256) p) (write-u8 (quotient n 256) p)
             (get-output-bytevector p))
           body))))))

;;; (zn-stream-split BV) -> (bytevector ...), the batches in a received stream, newest last.  A
;;; PARTIAL TRAILING BATCH IS DROPPED rather than returned short: TCP delivers no message boundaries,
;;; so a reader that acts on a half-arrived batch acts on bytes the sender has not finished.
(define (zn--stream-scan bv)
  (let ((n (bytevector-length bv)))
    (let loop ((at 0) (acc '()))
      (if (> (+ at 2) n) (cons (reverse acc) at)
          (let ((len (+ (bytevector-u8-ref bv at) (* 256 (bytevector-u8-ref bv (+ at 1))))))
            (if (> (+ at 2 len) n) (cons (reverse acc) at)
                (loop (+ at 2 len) (cons (bytevector-copy bv (+ at 2) (+ at 2 len)) acc))))))))

(define (zn-stream-split bv) (car (zn--stream-scan bv)))

;;; (zn-stream-tail BV) -> the bytes `zn-stream-split` could NOT consume, as a bytevector.
;;; A READ FROM A SOCKET ENDS WHEREVER THE SOCKET HAD NOTHING MORE, which is not a batch boundary.
;;; Discarding the remainder loses that batch AND desynchronises the next read, whose first two
;;; bytes are then taken as a length prefix out of the middle of a payload -- the parse fabricates
;;; a boundary and never recovers, so the symptom is transport messages of impossible kinds
;;; (an `init-syn` inside an established session) and a near-total loss of samples.  A reader over
;;; a stream must carry this across reads.  [B1306]
(define (zn-stream-tail bv)
  (let ((at (cdr (zn--stream-scan bv))))
    (bytevector-copy bv at (bytevector-length bv))))

;;; ---- network messages, and the declarations inside them --------------------------------------
;;; A NETWORK MESSAGE TRAVELS INSIDE A FRAME, never on its own, and several share one frame.  Their
;;; ids live in a DIFFERENT NUMBER SPACE from the transport ones, so 0x01 is INIT as a transport
;;; message and PUT as a push body; an id is only meaningful with its context.
(define zn-decl-keyexpr      #x00)
(define zn-decl-un-keyexpr   #x01)
(define zn-decl-subscriber   #x02)
(define zn-decl-un-subscriber #x03)
(define zn-decl-queryable    #x04)
(define zn-decl-un-queryable #x05)
(define zn-decl-token        #x06)
(define zn-decl-un-token     #x07)
(define zn-decl-final        #x1a)         ;;;!< shares its number with RESPONSE_FINAL, other space
(define zn-push-put          #x01)
(define zn-push-del          #x02)

;;; A WIRE EXPRESSION IS A SCOPE PLUS AN OPTIONAL SUFFIX, and the scope is either 0 (global, so the
;;; suffix is the whole key) or an EXPR_ID a D_KEYEXPR bound earlier in this session.  The suffix's
;;; presence is carried by the N FLAG OF THE ENCLOSING HEADER, not by a length of its own, so a
;;; wire expression cannot be encoded without also setting its container's flag -- which is why
;;; every builder below takes the suffix and derives N from it rather than accepting N separately.
;;;
;;; EXPR_IDS ARE LOCAL TO ONE SESSION.  An id another session declared means nothing here, and the
;;; spec does not say what a receiver does with one it never saw -- so never reuse an id across
;;; sessions, and declare before referencing.
(define (zn--wire-expr scope suffix)
  (bytevector-append (zn-varint-encode scope)
                     (if suffix (zn-bytes-encode (string->utf8 suffix)) (make-bytevector 0 0))))

;;; (zn-decl-keyexpr! EXPR-ID SCOPE SUFFIX) -> "let EXPR-ID mean SCOPE plus SUFFIX from now on".
(define (zn-declare-keyexpr expr-id scope suffix)
  (bytevector-append
   (let ((p (open-output-bytevector)))
     (write-u8 (+ zn-decl-keyexpr (if suffix 32 0)) p)
     (get-output-bytevector p))
   (zn-varint-encode expr-id)
   (zn--wire-expr scope suffix)))

;;; D_SUBSCRIBER, D_QUERYABLE and D_TOKEN share a shape: an id, then a wire expression.  A TOKEN is
;;; how rmw_zenoh publishes graph information -- its liveliness keys are tokens, not subscriptions.
;;;
;;; THE M (MAPPING) FLAG, BIT 6, SAYS WHOSE KEY-EXPRESSION IDS THE SCOPE IS DRAWN FROM: M=1 the
;;; SENDER's, M=0 the RECEIVER's.  So a declaration whose scope is an alias THIS session declared
;;; needs M=1, and with M=0 the same bytes name whatever the peer happens to have under that number
;;; -- a valid message about the wrong key, not an error.  D_KEYEXPR has no M: bit 6 is reserved
;;; there, which is why `zn-declare-keyexpr` takes no such argument.
(define (zn--declare-ided id-byte ent-id scope suffix mapping-sender?)
  (bytevector-append
   (let ((p (open-output-bytevector)))
     (write-u8 (+ id-byte (if suffix 32 0) (if mapping-sender? 64 0)) p)
     (get-output-bytevector p))
   (zn-varint-encode ent-id)
   (zn--wire-expr scope suffix)))

;;; Each takes the mapping as an OPTIONAL trailing argument, defaulting to the sender's -- which is
;;; what a real rmw_zenoh publisher sends and the only mapping that can be right for an alias we
;;; declared ourselves.  Pass #f for the receiver's.
(define (zn--decl-mapping opt) (if (pair? opt) (car opt) #t))
(define (zn-declare-subscriber subs-id scope suffix . opt)
  (zn--declare-ided zn-decl-subscriber subs-id scope suffix (zn--decl-mapping opt)))
(define (zn-declare-queryable qbl-id scope suffix . opt)
  (zn--declare-ided zn-decl-queryable qbl-id scope suffix (zn--decl-mapping opt)))
(define (zn-declare-token token-id scope suffix . opt)
  (zn--declare-ided zn-decl-token token-id scope suffix (zn--decl-mapping opt)))

;;; ─────────────────────────────────────────────────────────────────────────
;;; THE EXPR_ID ALIAS TABLE -- the receive side of the three builders above, and what makes a
;;; received graph USABLE rather than merely decoded.
;;;
;;; A `D_KEYEXPR` carries the key STRING and binds an id to it.  Every declaration AFTER it --
;;; `D_TOKEN` especially, which is how rmw_zenoh publishes graph information -- carries that id and
;;; a scope, and NO string.  So a reader that looks only at tokens sees no keys at all: resolving
;;; one means holding what the router already sent.
;;;
;;; THE TABLE IS PER SESSION AND THERE IS DELIBERATELY NO GLOBAL ONE.  EXPR_IDS are local to one
;;; session, so an id from another session is not a stale entry to be refreshed -- it is a
;;; different namespace that happens to use the same small integers.  One table per session, dying
;;; with it, is the only arrangement that cannot silently resolve an id against the wrong peer.
;;;
;;; AN ID WE NEVER SAW RESOLVES TO #f, NEVER A RAISE.  The spec does not say what a receiver does
;;; with an undeclared id, and a router may legitimately reference one bound before we attached.
;;; #f is a value a caller can report; a raise would abandon the walk over a message whose
;;; remaining fields are perfectly readable -- the failure this decoder is built to avoid.
;;; ─────────────────────────────────────────────────────────────────────────
(define (zn-keyexpr-table) (vector (list)))

(define (zn-keyexpr-ref tbl id)
  (let ((p (and id (assv id (vector-ref tbl 0)))))
    (if p (cdr p) #f)))

;;; A later binding of the same id SHADOWS the earlier one rather than being refused: the id space
;;; is the router's to reuse, and `zn-keyexpr-ref` reads the newest because it is consed on the
;;; front.  A `U_KEYEXPR` (undeclare) is not modelled here -- nothing we decode sends one yet.
(define (zn-keyexpr-bind! tbl id key)
  (if (and id key)
      (begin (vector-set! tbl 0 (cons (cons id key) (vector-ref tbl 0))) key)
      #f))

;;; A wire expression is a scope plus an optional suffix.  Scope 0 is GLOBAL -- the suffix is the
;;; whole key -- and any other scope is an id this table must already hold, to which the suffix is
;;; appended.  A scope with no suffix is the bound key itself.
(define (zn-keyexpr-resolve tbl scope suffix)
  (cond ((not scope)      #f)
        ((= scope 0)      suffix)                      ;;;!< #f when a global scope carried none
        (else (let ((base (zn-keyexpr-ref tbl scope)))
                (cond ((not base) #f)
                      (suffix     (string-append base suffix))
                      (else       base))))))

;;; Learn from ONE decoded declaration and return the key it refers to, or #f.  A `D_KEYEXPR` is
;;; recorded as well as resolved -- that is the whole point -- and every other declaration is only
;;; resolved, because it REFERENCES a binding instead of making one.  Safe on a `D_FINAL`, which
;;; carries no fields: its scope is #f, so it resolves to #f and records nothing.
(define (zn-declare-learn! tbl d)
  (let ((key (zn-keyexpr-resolve tbl (cdr (assq 'scope d)) (cdr (assq 'suffix d)))))
    (if (= (cdr (assq 'decl d)) zn-decl-keyexpr)
        (zn-keyexpr-bind! tbl (cdr (assq 'entity-id d)) key)
        key)))

;;; (zn-declare BODY) -> a DECLARE network message carrying one declaration.
;;; THE NodeId EXTENSION IS MANDATORY (M=1, id 3) WHERE IT APPEARS, which means a peer that does not
;;; understand it must REJECT the whole message rather than skip it.  We send none, so we must not
;;; be relying on one being ignored.
(define (zn-declare body . opt)
  (let ((interest-id (if (pair? opt) (car opt) #f))
        (exts (if (and (pair? opt) (pair? (cdr opt))) (cadr opt) '())))
    (bytevector-append
     (let ((p (open-output-bytevector)))
       (write-u8 (zn--hdr zn-mid-declare (pair? exts) #f (and interest-id #t)) p)
       (get-output-bytevector p))
     (if interest-id (zn-varint-encode interest-id) (make-bytevector 0 0))
     (if (pair? exts) (zn-exts-encode exts) (make-bytevector 0 0))
     body)))

;;; (zn-push SCOPE SUFFIX PAYLOAD) -> a PUSH carrying a PUT.
;;; THE PAYLOAD IS LENGTH-PREFIXED AND COMES LAST, after the PUT's own extensions -- so an extension
;;; appended in the wrong place is read as the start of the payload length and the sample arrives
;;; the right size and full of the wrong bytes.
;;;
;;; AND ITS WIRE EXPRESSION NEEDS THE M (MAPPING) BIT, bit 6, FOR THE SAME REASON A DECLARATION
;;; DOES -- a scope WE declared lives in OUR id space, and with M=0 the receiver looks the number up
;;; in its OWN.  That is not a decode error: it is a well-formed PUSH about a key we never named, so
;;; the peer answers `Route data with unknown scope 1!` and DROPS THE SAMPLE while the session stays
;;; up and every byte we wrote reports as sent.  Measured against a real rmw_zenohd, 2026-12-10.
;;; Mapping is an OPTIONAL trailing argument defaulting to the sender's, as in the declarations.
;;; (zn-push SCOPE SUFFIX PAYLOAD [MAPPING-SENDER? [ATTACHMENT]]) -- ATTACHMENT is a bytevector or
;;; #f.  A ROS 2 subscriber REQUIRES one (`zn-ros-attachment` builds it); plain Zenoh does not.
(define (zn-push scope suffix payload . opt)
  (let ((att (if (and (pair? opt) (pair? (cdr opt))) (cadr opt) #f)))
    (bytevector-append
     (let ((p (open-output-bytevector)))
       (write-u8 (+ (zn--hdr zn-mid-push #f #f (and suffix #t))
                    (if (zn--decl-mapping opt) 64 0)) p)
       (get-output-bytevector p))
     (zn--wire-expr scope suffix)
     (let ((p (open-output-bytevector)))
       ;;; PUT: no T (timestamp), no E (encoding); Z only when an extension follows.  THE PAYLOAD IS
       ;;; LAST, AFTER the extensions -- an extension appended after it is read as the start of the
       ;;; payload length and the sample arrives the right size and full of the wrong bytes.
       (write-u8 (+ zn-push-put (if att 128 0)) p)
       (get-output-bytevector p))
     (if att
         (zn-ext-encode zn-put-ext-attachment zn-enc-zbuf #f att #f)
         (make-bytevector 0 0))
     (zn-bytes-encode payload))))

;;; ---- INTEREST: the message a CLIENT sends to ask a router for declarations --------------------
;;; Zenoh routing is interest-driven, so a declaration is not enough on its own: a subscriber that
;;; declares and never asks is told about whatever arrives next and about nothing that already
;;; exists.  C (bit 5) asks for the declarations CURRENT at the router, F (bit 6) for the ones made
;;; LATER, and with C clear the body is the interest id alone.  A DECLARE answering an interest
;;; carries the id back in its own header, so an id naming two live interests cannot be told apart.
;;;
;;; THE OPTIONS BYTE IS PASSED THROUGH RATHER THAN BUILT FROM NAMED FLAGS.  Every captured instance
;;; carries 0x79, so the capture cannot separate its bits, and a builder that named them would be
;;; publishing a layout nothing establishes.  `zn-interest-opts-ros2` is the one observed value and
;;; `zn-interest-opt-named` the one bit this file must act on.  [P331] 4i
(define zn-interest-opts-ros2 #x79)        ;;;!< the options byte every captured interest carries
(define zn-interest-opt-named 32)          ;;;!< bit 5: a key suffix follows the scope

;;; (zn-interest ID CURRENT? FUTURE? [OPTIONS SCOPE SUFFIX [EXTS]]) -> an INTEREST network message.
;;; OPTIONS is required when CURRENT?, because the body it introduces exists only then.
(define (zn-interest id current? future? . opt)
  (let ((opts   (if (pair? opt) (car opt) #f))
        (scope  (if (and (pair? opt) (pair? (cdr opt))) (cadr opt) 0))
        (suffix (if (and (pair? opt) (pair? (cddr opt))) (caddr opt) #f))
        (exts   (if (and (pair? opt) (pair? (cdddr opt))) (cadddr opt) '())))
    (if (and current? (not opts))
        (error "zn-interest: C=1 carries an options byte, scope and suffix -- pass them" id))
    (bytevector-append
     (let ((p (open-output-bytevector)))
       (write-u8 (zn--hdr zn-mid-interest (pair? exts) future? current?) p)
       (get-output-bytevector p))
     (zn-varint-encode id)
     (if current?
         (bytevector-append
          (let ((p (open-output-bytevector))) (write-u8 opts p) (get-output-bytevector p))
          (zn--wire-expr scope suffix))
         (make-bytevector 0 0))
     (if (pair? exts) (zn-exts-encode exts) (make-bytevector 0 0)))))

;;; ---- a PUT's timestamp, and the shape it is NOT ---------------------------------------------
;;; A TIMESTAMP IS A VARINT NTP64 FOLLOWED BY A LENGTH-PREFIXED ZID -- it is NOT a length-prefixed
;;; blob, which is what the spec's `ts: <u8;z16>` notation reads like.  Reading it as a blob takes
;;; the first byte of the NTP64 as a length, and since that byte has its continuation bit set the
;;; "length" runs off the end of the message: the PUT raises, the frame decodes to NO network
;;; messages, and a capture full of samples reports zero.  Measured against a real rmw_zenoh.
(define (zn-timestamp-read bv at)
  (let* ((t (zn-varint-decode bv at))
         (n (bytevector-u8-ref bv (cdr t)))
         (id (make-bytevector n 0)))
    (let loop ((i 0))
      (if (< i n)
          (begin (bytevector-u8-set! id i (bytevector-u8-ref bv (+ 1 (cdr t) i)))
                 (loop (+ i 1)))))
    (cons (list (car t) id) (+ 1 (cdr t) n))))

;;; ---- the ROS 2 sample attachment, which a ROS 2 subscriber REQUIRES ---------------------------
;;; rmw_zenoh will not deliver a sample that carries no attachment: it logs *"Unable to obtain
;;; attachment for topic ..."* and drops it, so a publisher that gets everything else right still
;;; delivers nothing.  The attachment is PUT extension id 3 (ZBuf) and holds three values written
;;; by zenoh-cpp's serializer:
;;;
;;;     int64 LE   sequence number, counted per publisher from 1
;;;     int64 LE   source timestamp, nanoseconds
;;;     varint 16  then 16 bytes of source GID
;;;
;;; THE WIDTHS AND THE ORDER ARE READ OFF A REAL SAMPLE, not derived: the serializer's layout is
;;; stated in none of the sources read for this work, and a layout guessed from the field names is
;;; indistinguishable at the sender from a correct one -- the only signal is the subscriber refusing
;;; the sample, which it does identically for a wrong layout, a wrong extension id and no
;;; extension at all.  `w3_ai_scripts/ros_wire/zenoh_attachment.sh` is how it was read.
(define (zn--i64-le n)
  (let ((p (open-output-bytevector)))
    (let loop ((i 0) (v (if (negative? n) (+ n 18446744073709551616) n)))
      (if (< i 8)
          (begin (write-u8 (modulo v 256) p) (loop (+ i 1) (quotient v 256)))))
    (get-output-bytevector p)))

(define (zn--i64-le-read bv at)
  (let loop ((i 7) (v 0))
    (if (< i 0) v (loop (- i 1) (+ (* v 256) (bytevector-u8-ref bv (+ at i)))))))

(define zn-ros-gid-bytes 16)                ;;;!< RMW_GID_STORAGE_SIZE

;;; (zn-ros-attachment SEQ TIMESTAMP-NS GID) -> the attachment's bytes.
(define (zn-ros-attachment seq ts gid)
  (if (not (= zn-ros-gid-bytes (bytevector-length gid)))
      (error "zn-ros-attachment: a source GID is exactly 16 bytes" (bytevector-length gid))
      (bytevector-append (zn--i64-le seq) (zn--i64-le ts)
                         (zn-varint-encode zn-ros-gid-bytes) gid)))

;;; (zn-ros-attachment-read BV) -> ((seq . N) (timestamp . N) (gid . BYTES)), or raises.
(define (zn-ros-attachment-read bv)
  (if (< (bytevector-length bv) 17)
      (error "zn-ros-attachment-read: too short to hold two int64s and a GID length"
             (bytevector-length bv))
      (let* ((seq (zn--i64-le-read bv 0))
             (ts (zn--i64-le-read bv 8))
             (n (zn-varint-decode bv 16))
             (at (cdr n))
             (gid (make-bytevector (car n) 0)))
        (if (> (+ at (car n)) (bytevector-length bv))
            (error "zn-ros-attachment-read: the GID length runs past the attachment" (car n))
            (begin
              (let loop ((i 0))
                (if (< i (car n))
                    (begin (bytevector-u8-set! gid i (bytevector-u8-ref bv (+ at i)))
                           (loop (+ i 1)))))
              (list (cons 'seq seq) (cons 'timestamp ts) (cons 'gid gid)))))))

(define zn-put-ext-attachment 3)            ;;;!< ZBuf; SourceInfo is 1 and is not required

;;; ─────────────────────────────────────────────────────────────────────────
;;; READING A ROS SAMPLE OUT OF A DECODED PUT -- ONE COPY, DELIBERATELY.
;;;
;;; A subscriber exists on the host AND on a board, and a decode path copied into both drifts: the
;;; second copy is the one that stops getting fixed.  These two are the whole of what a listener
;;; needs, so a listener is a read loop plus a print and has no codec knowledge of its own.
;;;
;;; AN UNREADABLE SAMPLE IS A RESULT, NOT AN ERROR.  `#f` is returned for a PUT with no payload and
;;; for one the codec refuses, and the codec's raise is caught HERE -- a raise reaching the caller
;;; would end a listener's walk over a stream whose remaining samples are fine, and "the publisher
;;; stopped" is then the wrong reading of what happened.  A caller that wants to distinguish the
;;; two cases reads `payload` itself; what it must not do is confuse either with silence.
;;; ─────────────────────────────────────────────────────────────────────────

;;; The ROS attachment carried in a PUT's extensions, or #f.  A sample without one is still a
;;; sample: the attachment carries the sequence number and the writer gid, never the data.
(define (zn-ros-put-attachment n)
  (let loop ((xs (cdr (assq 'put-exts n))))
    (cond ((null? xs) #f)
          ((= zn-put-ext-attachment (cdr (assq 'id (car xs))))
           (guard (e (#t #f)) (zn-ros-attachment-read (cdr (assq 'body (car xs))))))
          (else (loop (cdr xs))))))

;;; (zn-ros-sample-read TYPE PUT) -> ((message . M) (attachment . A-or-#f)), or #f.
;;; TYPE is a `ros-cdr.scm` type descriptor -- that codec serves RTPS and Zenoh alike, which is why
;;; the type is a parameter here rather than a constant.
(define (zn-ros-sample-read type n)
  (let ((pl (cdr (assq 'payload n))))
    (if (not pl)
        #f
        (let ((m (guard (e (#t #f)) (cdr-decode type pl))))
          (if m
              (list (cons 'message m) (cons 'attachment (zn-ros-put-attachment n)))
              #f)))))

;;; (zn-net-read BV AT) -> an alist for ONE network message, with `next`.
;;; AN UNKNOWN ID CANNOT BE WALKED PAST, and this says so instead of guessing: network messages are
;;; not length-prefixed, so a decoder that does not understand one cannot find the next.  It reports
;;; `next` at the end of the buffer, which stops the walk rather than resyncing onto rubbish.
(define (zn-net-read bv at)
  (let* ((h (bytevector-u8-ref bv at))
         (id (modulo h 32))
         (z (>= h 128))
         (fl1 (= 1 (modulo (quotient h 32) 2)))
         (fl2 (= 1 (modulo (quotient h 64) 2))))
    (cond
     ((= id zn-mid-declare)
      (let* ((ii (if fl1 (zn-varint-decode bv (+ at 1)) (cons #f (+ at 1))))
             (ex (zn-exts-read bv (cdr ii) z))
             (dat (cdr ex))
             (dh (bytevector-u8-ref bv dat))
             (did (modulo dh 32))
             (dn (= 1 (modulo (quotient dh 32) 2)))
             (dm (= 1 (modulo (quotient dh 64) 2)))   ;;;!< bit 6: M on D_SUB/D_QBL/D_TKN, reserved on D_KEYEXPR
             (dz (>= dh 128))
             ;;; THE THREE DECLARATION SHAPES, and getting this wrong reads past the end of a short
             ;;; message rather than misreading a field:
             ;;;   D_* (0,2,4,6)  an id, then a wire expression (scope, and a suffix if N)
             ;;;   U_* (1,3,5,7)  an id and nothing else -- the key comes from a WireExpr extension
             ;;;   D_FINAL (0x1a) NO body fields at all
             ;;; A real router ends every declaration burst with D_FINAL, so a decoder that assumes
             ;;; every declaration has an id fails on ordinary traffic, not on an edge case.
             (has-id (not (= did zn-decl-final)))
             (has-ke (and has-id (even? did)))
             (eid (if has-id (zn-varint-decode bv (+ dat 1)) (cons #f (+ dat 1))))
             (sc (if has-ke (zn-varint-decode bv (cdr eid)) (cons #f (cdr eid))))
             (sf (if (and has-ke dn) (zn-string-decode bv (cdr sc)) (cons #f (cdr sc))))
             (dex (zn-exts-read bv (cdr sf) dz)))
        (list (cons 'kind 'declare) (cons 'interest-id (car ii))
              (cons 'decl did) (cons 'entity-id (car eid))
              (cons 'scope (car sc)) (cons 'suffix (car sf)) (cons 'mapping dm)
              (cons 'exts (car ex)) (cons 'decl-exts (car dex))
              (cons 'next (cdr dex)))))
     ((= id zn-mid-push)
      (let* ((sc (zn-varint-decode bv (+ at 1)))
             (sf (if fl1 (zn-string-decode bv (cdr sc)) (cons #f (cdr sc))))
             (ex (zn-exts-read bv (cdr sf) z))
             (bat (cdr ex))
             (bh (bytevector-u8-ref bv bat))
             (bid (modulo bh 32))
             (pm (= 1 (modulo (quotient h 64) 2))))   ;;;!< bit 6 of the PUSH header: M (mapping)
        (if (not (= bid zn-push-put))
            (list (cons 'kind 'push) (cons 'scope (car sc)) (cons 'suffix (car sf))
                  (cons 'mapping pm)
                  (cons 'body bid) (cons 'payload #f) (cons 'next (bytevector-length bv)))
            ;;; PUT: T (bit 5) a timestamp, E (bit 6) an encoding, Z its own extensions, then the
            ;;; length-prefixed payload LAST.
            (let* ((t? (= 1 (modulo (quotient bh 32) 2)))
                   (e? (= 1 (modulo (quotient bh 64) 2)))
                   (bz (>= bh 128))
                   (p0 (+ bat 1))
                   (ts (if t? (zn-timestamp-read bv p0) (cons #f p0)))
                   (en (if e? (zn-varint-decode bv (cdr ts)) (cons #f (cdr ts))))
                   (bex (zn-exts-read bv (cdr en) bz))
                   (pl (zn-bytes-decode bv (cdr bex))))
              (list (cons 'kind 'push) (cons 'scope (car sc)) (cons 'suffix (car sf))
                    (cons 'mapping pm)
                    (cons 'body zn-push-put) (cons 'encoding (car en))
                    (cons 'timestamp (car ts))   ;;;!< (NTP64 ZID) or #f -- PARSED, so REPORTED
                    (cons 'payload (car pl)) (cons 'exts (car ex)) (cons 'put-exts (car bex))
                    (cons 'next (cdr pl)))))))
     ((= id zn-mid-interest)
      ;;; C (bit 5) decides the whole body: with it clear the message is the interest id alone.
      ;;; THE SUFFIX IS READ OFF BIT 5 OF THE OPTIONS BYTE, by analogy with bit 5 of every other
      ;;; header here, and that analogy is the part the capture cannot check: every captured
      ;;; instance has 0x79 and carries a suffix, so the bit is consistent and not isolated.
      ;;; [P331] 4i
      (let* ((ii (zn-varint-decode bv (+ at 1)))
             (op (if fl1 (cons (bytevector-u8-ref bv (cdr ii)) (+ 1 (cdr ii)))
                     (cons #f (cdr ii))))
             (sc (if fl1 (zn-varint-decode bv (cdr op)) (cons #f (cdr op))))
             (sf (if (and fl1 (= 1 (modulo (quotient (car op) zn-interest-opt-named) 2)))
                     (zn-string-decode bv (cdr sc))
                     (cons #f (cdr sc))))
             (ex (zn-exts-read bv (cdr sf) z)))
        (list (cons 'kind 'interest) (cons 'interest-id (car ii))
              (cons 'current fl1) (cons 'future fl2) (cons 'options (car op))
              (cons 'scope (car sc)) (cons 'suffix (car sf))
              (cons 'exts (car ex)) (cons 'next (cdr ex)))))
     ((= id zn-mid-net-oam)
      ;;; header, three bytes constant in every captured instance, a varint length, then the body.
      ;;; The walk needs only the LENGTH, so the split inside those three is left unasserted [P331].
      (let ((ln (zn-varint-decode bv (+ at 4))))
        (list (cons 'kind 'oam) (cons 'header h) (cons 'body-len (car ln))
              (cons 'next (+ (cdr ln) (car ln))))))
     (else (list (cons 'kind 'net-unknown) (cons 'id id) (cons 'header h)
                 (cons 'next (bytevector-length bv)))))))

;;; (zn-frame-messages FRAME) -> the network messages in a decoded FRAME, in order.
;;; It STOPS at the first message it cannot measure, because guessing a length here would read the
;;; next message from the middle of this one.
(define (zn-frame-messages fr)
  (let ((body (cdr (assq 'body fr))))
    (let loop ((at 0) (acc '()))
      (if (>= at (bytevector-length body)) (reverse acc)
          (let* ((m (guard (e (#t #f)) (zn-net-read body at)))
                 (nx (and m (cdr (assq 'next m)))))
            (cond ((not m) (reverse acc))
                  ((eq? 'net-unknown (cdr (assq 'kind m))) (reverse (cons m acc)))
                  ((<= nx at) (reverse (cons m acc)))
                  (else (loop nx (cons m acc)))))))))

;;; (zn-frame-account FR) -> what the walk READ, not only what it decoded:
;;;   ((messages . LIST) (count . N) (pushes . N) (unknown . N)
;;;    (consumed . BYTES) (bytes . BYTES) (short . BYTES))
;;; `zn-frame-messages` above STOPS at the first message it cannot measure and at a `net-unknown`,
;;; and returns what it had -- so a frame carrying two PUTs can yield ONE with no error raised, and
;;; a subscriber that tallies only what it decoded reports a clean run.  `short` is the bytes the
;;; walk never looked at, 0 for a frame read to its end.
;;; A `net-unknown` DOES NOT COUNT AS BYTES READ, although it carries a `next`: that `next` is the
;;; whole body length, fabricated so the caller stops, so believing it makes `short` report 0 for
;;; the one case where the walk gave up.  `unknown` is how that case says so.
(define (zn-frame-account fr)
  (let* ((body (cdr (assq 'body fr)))
         (n    (bytevector-length body))
         (ms   (zn-frame-messages fr)))
    (let loop ((xs ms) (c 0) (p 0) (u 0) (at 0))
      (if (null? xs)
          (list (cons 'messages ms) (cons 'count c) (cons 'pushes p) (cons 'unknown u)
                (cons 'consumed at) (cons 'bytes n) (cons 'short (- n at)))
          (let* ((m (car xs))
                 (k (cdr (assq 'kind m)))
                 (q (eq? 'net-unknown k)))
            (loop (cdr xs) (+ c 1) (+ p (if (eq? 'push k) 1 0)) (+ u (if q 1 0))
                  (if q at (let ((nx (cdr (assq 'next m)))) (if (> nx at) nx at)))))))))

;;; ---- the ROS 2 naming, measured from a real rmw_zenoh ----------------------------------------
;;; THERE IS NO SPECIFICATION FOR THIS -- it is rmw_zenoh's convention, read off a capture:
;;;   a topic        <domain>/<topic>/<type in DDS form>/<RIHS01 type hash>
;;;   a liveliness   @ros2_lv/<domain>/<zid hex>/<node id>/<entity id>/<kind>/...
;;; and the kinds seen were NN (a node), MP (a message publisher) and SS (a service server).
;;; THE TYPE HASH IS THE SAME STRING RTPS CARRIES in an SEDP USER_DATA parameter, so
;;; `rtps-type-hashes` is the one table for both transports -- do not start a second one.
(define (zn-ros-topic-key domain topic type hash)
  (string-append (number->string domain) "/" topic "/" type "/" hash))

;;; (zn-zid-display BV) -> the zid spelled as ZENOH spells it: bytes REVERSED, lower-case hex,
;;; leading zeros stripped.  THIS IS THE SPELLING A LIVELINESS KEY NEEDS, because rmw_zenoh builds
;;; its keys from zenoh's own `zid().to_string()` rather than from the wire bytes.  Spell it forward
;;; and the key on the wire matches no ROS 2 tool: `ros2 topic info` answers `Publisher count: 0`
;;; while the data itself is delivered and echoed -- delivery does not depend on this, the graph
;;; does.  The strip applies to the RENDERED NUMBER, so an interior zero byte keeps both digits.
;;; [P331] 4k
(define (zn-zid-display bv)
  (let ((p (open-output-string))
        (n (bytevector-length bv)))
    ;;; SKIP LEADING ZERO BYTES FIRST, then emit the rest full-width -- the strip applies to the
    ;;; rendered number, so an INTERIOR zero byte keeps both its digits (`...0908...`, not `...98...`).
    (let skip ((i (- n 1)))
      (cond ((< i 0) (display "0" p))            ;;;!< an all-zero zid is "0", not the empty string
            ((= 0 (bytevector-u8-ref bv i)) (skip (- i 1)))
            (else
             (let ((b (bytevector-u8-ref bv i)))
               (display (number->string b 16) p))   ;;;!< first byte: no pad, that is the strip
             (let loop ((j (- i 1)))
               (if (>= j 0)
                   (let ((b (bytevector-u8-ref bv j)))
                     (if (< b 16) (display "0" p))
                     (display (number->string b 16) p)
                     (loop (- j 1))))))))
    (get-output-string p)))

(define (zn-ros-liveliness-key domain zid-hex node-id entity-id kind)
  (string-append "@ros2_lv/" (number->string domain) "/" zid-hex "/"
                 (number->string node-id) "/" (number->string entity-id) "/" kind "/"))

;;; (zn-hex BV) -> the bytes as lower-case hex, two characters each.
;;; THIS IS THE PLAIN BYTE ORDER, AND IT IS THE WRONG SPELLING FOR A LIVELINESS KEY -- use
;;; `zn-zid-display` there.  Zenoh renders a ZID as its bytes REVERSED with leading zeros stripped,
;;; so a zid rendered here does not match the same zid in a router log: ours reads `4c4c5a4e...0c`
;;; and the router calls the same session `c0b0a09`.  This comment used to end "which is what a key
;;; expression needs", and that sentence was the bug: see `zn-zid-display` for the measurement.
(define (zn-hex bv)
  (let ((p (open-output-string)))
    (let loop ((i 0))
      (if (< i (bytevector-length bv))
          (let ((b (bytevector-u8-ref bv i)))
            (if (< b 16) (display "0" p))
            (display (number->string b 16) p)
            (loop (+ i 1)))))
    (get-output-string p)))

;;; (zn-ros-liveliness-key-mp DOMAIN ZID-HEX NODE-ID ENTITY-ID NODE TOPIC TYPE HASH) -> the full
;;; message-publisher liveliness key.  Declaring a TOKEN by this key is what puts a publisher in
;;; the ROS 2 graph; it is independent of the topic key that carries data, so a node can publish
;;; successfully and still be absent from `ros2 topic info`.
;;;
;;; THE QoS SUFFIX IS COPIED, NOT DERIVED.  A real MP key ends `/::,10:,:,:,,` -- a comma-separated
;;; QoS encoding whose grammar is rmw_zenoh's own and is documented in nothing read for [P331].
;;; Reproducing a captured string is honest; inventing one that happens to parse would not be, and
;;; the two are indistinguishable from this side because a malformed key is simply never matched.
(define zn-ros-qos-suffix-mp "::,10:,:,:,,")

(define (zn-ros-liveliness-key-mp domain zid-hex node-id entity-id node topic type hash)
  (string-append (zn-ros-liveliness-key domain zid-hex node-id entity-id "MP")
                 "%/%/" node "/%" topic "/" type "/" hash "/" zn-ros-qos-suffix-mp))

;;; (zn-ros-liveliness-key-ms ...) -> the message-SUBSCRIBER liveliness key.  Same shape as MP with
;;; the kind changed; declaring a token by it is what puts a subscriber in the ROS 2 graph, so
;;; without one a subscriber receives data correctly and `ros2 topic info` still reports the topic
;;; unknown -- data and graph are independent, in both directions.
;;;
;;; THE QoS SUFFIX IS OBSERVED, NOT DERIVED, AND IT IS NOT THE MP ONE.  Read off a real
;;; `ros2 topic echo` against a real `rmw_zenohd` (2026-12-11):
;;;   @ros2_lv/0/<zid>/0/4/MS/%/%/_ros2cli_36/%w5_to_board/geometry_msgs::msg::dds_::Twist_/
;;;   RIHS01_9c45.../2::,5:,:,:,,
;;; The leading `2` and the `5` are absent from the MP form, so reusing `zn-ros-qos-suffix-mp` here
;;; would be wrong in a way nothing reports: a malformed or mismatched key is simply never matched,
;;; and the symptom is an absence rather than an error.
;;;
;;; AND IT ENCODES THE SUBSCRIBER'S OWN QoS, SO IT IS ONE REAL EXAMPLE AND NOT A CANONICAL VALUE.
;;; `ros2 topic echo` asks for history depth 5; a subscriber wanting different QoS belongs under a
;;; different suffix.  We declare this one because it is a QoS we can honestly claim to offer --
;;; not because it is the only legal string.  The grammar is rmw_zenoh's own and is documented in
;;; nothing read for [P331], which is why a captured string is the honest source: reproducing one
;;; is checkable, inventing one that happens to parse is not, and from this side the two look alike.
(define zn-ros-qos-suffix-ms "2::,5:,:,:,,")

;;; THE FIRST TWO FIELDS ARE RELIABILITY AND HISTORY DEPTH, measured by capturing three real
;;; subscribers that differ in ONE flag each ([P331] 4q):
;;;   echo --qos-reliability reliable   --qos-depth 5    ->  ::,5:,:,:,,
;;;   echo --qos-reliability best_effort --qos-depth 5   -> 2::,5:,:,:,,
;;;   echo --qos-reliability reliable   --qos-depth 17   ->  ::,17:,:,:,,
;;; so a LEADING `2` is best-effort and an empty first field is reliable, which is also ROS 2's
;;; default -- and the suffix `ros2 topic echo` declares with no flags is the BEST-EFFORT one.
;;; A subscriber declaring best-effort has no claim on a sample the network drops, so which of
;;; these a leg declares decides whether a missing sample is a fault at all.
(define zn-ros-qos-suffix-ms-reliable "::,5:,:,:,,")

;;; The QoS suffix is the OPTIONAL last argument, defaulting to the best-effort form above so that
;;; every existing caller keeps the key it had.
(define (zn-ros-liveliness-key-ms domain zid-hex node-id entity-id node topic type hash . opt)
  (string-append (zn-ros-liveliness-key domain zid-hex node-id entity-id "MS")
                 "%/%/" node "/%" topic "/" type "/" hash "/"
                 (if (pair? opt) (car opt) zn-ros-qos-suffix-ms)))

;;; ---- reading a transport message -------------------------------------------------------------
;;; Returns an alist naming the message and the fields it carried, plus `next` so a caller can walk
;;; a batch.  AN UNKNOWN ID IS REPORTED, NOT RAISED: a router may send a message this file does not
;;; implement, and a session that dies on one is worse than one that ignores it.
(define (zn-session-read bv . opt)
  (let* ((at (if (pair? opt) (car opt) 0))
         (h (bytevector-u8-ref bv at))
         (id (zn-hdr-id h)))
    (cond
     ((= id zn-mid-init)
      (let* ((ack? (zn-hdr-fl1? h))
             (s? (zn-hdr-fl2? h))
             (ver (bytevector-u8-ref bv (+ at 1)))
             (pk (bytevector-u8-ref bv (+ at 2)))
             (zl (zn-packed-zid-len pk))
             (zid (bytevector-copy bv (+ at 3) (+ at 3 zl)))
             (p0 (+ at 3 zl)))
        (let* ((res (if s? (bytevector-u8-ref bv p0) zn-resolution-default))
               (p1 (if s? (+ p0 1) p0))
               (batch (if s? (+ (bytevector-u8-ref bv p1) (* 256 (bytevector-u8-ref bv (+ p1 1))))
                          zn-batch-default))
               (p2 (if s? (+ p1 2) p1))
               (ck (if ack? (zn-bytes-decode bv p2) (cons (make-bytevector 0 0) p2)))
               (ex (zn-exts-read bv (cdr ck) (zn-hdr-z? h))))
          (list (cons 'kind (if ack? 'init-ack 'init-syn))
                (cons 'version ver)
                (cons 'whatami (modulo pk 4))
                (cons 'zid zid)
                (cons 'resolution res)
                (cons 'batch batch)
                (cons 'cookie (car ck))
                (cons 'exts (car ex))
                (cons 'next (cdr ex))))))
     ((= id zn-mid-open)
      (let* ((ack? (zn-hdr-fl1? h))
             (secs? (zn-hdr-fl2? h))
             (l (zn-varint-decode bv (+ at 1)))
             (s (zn-varint-decode bv (cdr l)))
             (ck (if ack? (cons (make-bytevector 0 0) (cdr s)) (zn-bytes-decode bv (cdr s))))
             (ex (zn-exts-read bv (cdr ck) (zn-hdr-z? h))))
        (list (cons 'kind (if ack? 'open-ack 'open-syn))
              (cons 'lease (car l))
              (cons 'lease-seconds secs?)
              (cons 'initial-sn (car s))
              (cons 'cookie (car ck))
              (cons 'exts (car ex))
              (cons 'next (cdr ex)))))
     ((= id zn-mid-close)
      (list (cons 'kind 'close) (cons 'reason (bytevector-u8-ref bv (+ at 1)))
            (cons 'session (zn-hdr-fl1? h)) (cons 'next (+ at 2))))
     ((= id zn-mid-keep-alive)
      (list (cons 'kind 'keep-alive) (cons 'next (+ at 1))))
     ((= id zn-mid-frame)
      ;;; A FRAME'S EXTENSIONS SIT BETWEEN ITS SEQUENCE NUMBER AND ITS PAYLOAD, so skipping them
      ;;; puts the first network message's header one or more bytes early -- which decodes as some
      ;;; other message rather than failing.  A real router sends a MANDATORY QoS extension here.
      (let* ((s (zn-varint-decode bv (+ at 1)))
             (ex (zn-exts-read bv (cdr s) (zn-hdr-z? h))))
        (list (cons 'kind 'frame) (cons 'reliable (zn-hdr-fl1? h))
              (cons 'sn (car s)) (cons 'exts (car ex)) (cons 'body-at (cdr ex))
              (cons 'body (bytevector-copy bv (cdr ex) (bytevector-length bv)))
              (cons 'next (bytevector-length bv)))))
     (else (list (cons 'kind 'unknown) (cons 'id id) (cons 'header h)
                 (cons 'next (bytevector-length bv)))))))
