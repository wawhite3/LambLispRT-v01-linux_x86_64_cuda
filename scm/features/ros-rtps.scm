;;; ros-rtps.scm -- RTPS message framing and the PL_CDR parameter list, in Scheme.  [P331] W2
;;; Copyright 2026 by Frobenius Norm LLC 2026-12-07 23:55:00
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; (rtps-decode DATAGRAM)        -> alist, with a vector of submessages
;;; (rtps-encode MSG)             -> bytevector, byte-identical to what rtps-decode was given
;;; (pl-decode BYTEVECTOR [START])-> ((pid . value-bytevector) ...)
;;; (pl-encode PARAMS)            -> bytevector, encapsulation header and sentinel included
;;;
;;; WHAT THIS IS FOR.  Every RTPS discovery message -- SPDP, which announces a participant, and
;;; SEDP, which announces its writers and readers -- is a DATA submessage whose payload is a
;;; PL_CDR parameter list.  This file is the framing and that list; `ros-cdr.scm` [W1] is the
;;; encoding of the values INSIDE it, and is used here rather than reimplemented.
;;;
;;; IT IS A LAYER ON W1, NOT A CHANGE TO IT.  W1's `cdr-decode` deliberately REFUSES encapsulation
;;; 0x0003 by name ("ParameterList CDR (0x0003), not a plain sample"), because a parameter list is
;;; not a sample of a type and decoding it as one would be nonsense.  This file handles 0x0003 and
;;; hands each parameter's value to W1 where that value is a CDR datum.
;;;
;;; EVERY SUBMESSAGE BODY IS KEPT VERBATIM, and that is what makes `rtps-encode` able to reproduce a
;;; captured datagram byte for byte -- flags, the padding inside octetsToNextHeader, and the
;;; vendor-specific submessages Fast DDS appends to its own SPDP, which nothing here interprets.
;;; The round trip is the strongest check in the suite precisely because it does not depend on
;;; understanding what was kept.
;;;
;;; ENTITY IDS ARE BIG-ENDIAN AND THE SUBMESSAGE FLAG DOES NOT APPLY TO THEM.  An EntityId_t is
;;; octet[3] entityKey plus octet entityKind (RTPS 9.3.1.2), so the four bytes `00 01 00 c7` are the
;;; number 0x000100c7 whichever endianness the submessage declares.  A SequenceNumber_t next to it
;;; IS endianness-sensitive: int32 high then uint32 low, so `00 00 00 00 01 00 00 00` little-endian
;;; is 1.  Getting those two adjacent fields the same way round is the mistake this note exists for.
;;;
;;; octetsToNextHeader == 0 MEANS "TO THE END OF THE MESSAGE", and only for the last submessage
;;; (RTPS 9.4.5.1.3).  A reader that treats it as a zero-length body silently stops early on a
;;; perfectly valid datagram, which is indistinguishable from a datagram that really ended.
;;;
;;; A PARAMETER'S LENGTH INCLUDES ITS OWN PADDING, so there is no separate pad to reproduce: the
;;; value bytes are kept exactly as declared and re-encoding is exact.  That is why this file needs
;;; nothing like W1's two-fills pad derivation.

;;; ---- submessage kinds (RTPS 9.4.5.1.1) --------------------------------------------------------
(define rtps--kinds
  '((1 . pad) (6 . acknack) (7 . heartbeat) (8 . gap) (9 . info-ts) (12 . info-src)
    (13 . info-reply-ip4) (14 . info-dst) (15 . info-reply) (18 . nack-frag)
    (19 . heartbeat-frag) (21 . data) (22 . data-frag)))

(define (rtps-submessage-kind id)
  (let ((hit (assv id rtps--kinds)))
    (cond (hit (cdr hit))
          ((>= id 128) 'vendor)                ;;;!< 0x80-0xff is vendor-specific (RTPS 9.4.5.1.1)
          (else 'unknown))))

;;; The submessages whose body BEGINS with readerId then writerId (RTPS 9.4.5.3-9.4.5.8).  Used to
;;; read those two without pretending to understand the rest of the body.
(define rtps--has-endpoints '(data data-frag heartbeat acknack gap nack-frag heartbeat-frag))

;;; ---- well-known entity ids (RTPS 9.3.1.2 + the DDS builtin set) -------------------------------
(define rtps--entities
  '((#x00000000 . unknown) (#x000001c1 . participant)
    (#x000100c2 . spdp-participant-writer) (#x000100c7 . spdp-participant-reader)
    (#x000002c2 . sedp-topic-writer)       (#x000002c7 . sedp-topic-reader)
    (#x000003c2 . sedp-publications-writer)  (#x000003c7 . sedp-publications-reader)
    (#x000004c2 . sedp-subscriptions-writer) (#x000004c7 . sedp-subscriptions-reader)
    (#x000200c2 . p2p-participant-message-writer) (#x000200c7 . p2p-participant-message-reader)))

(define (rtps-entity-name id)
  (let ((hit (assv id rtps--entities))) (if hit (cdr hit) #f)))

;;; ---- parameter ids (DDSI-RTPS 9.6.4.2 / 8.7.2.2.x) --------------------------------------------
;;; EVERY NAME HERE IS WIRESHARK'S, and the agreement is CHECKED rather than claimed:
;;; `w3_ai_scripts/ros_wire/check_rtps_pids.py` asks that dissector to name each id in this table
;;; and exits non-zero on any disagreement.  Add a row and run it.  [B1264]
(define rtps--pids
  '((#x0001 . sentinel) (#x0002 . participant-lease-duration) (#x0004 . time-based-filter)
    (#x0005 . topic-name) (#x0006 . ownership-strength) (#x0007 . type-name)
    (#x000f . domain-id) (#x0015 . protocol-version) (#x0016 . vendor-id)
    (#x001a . reliability) (#x001b . liveliness) (#x001d . durability)
    (#x001e . durability-service) (#x001f . ownership) (#x0021 . presentation)
    (#x0023 . deadline) (#x0025 . destination-order) (#x0027 . latency-budget)
    (#x0029 . partition) (#x002b . lifespan) (#x002c . user-data)
    (#x002d . group-data) (#x002e . topic-data) (#x002f . unicast-locator)
    (#x0030 . multicast-locator) (#x0031 . default-unicast-locator)
    (#x0032 . metatraffic-unicast-locator) (#x0033 . metatraffic-multicast-locator)
    (#x0034 . participant-manual-liveliness-count) (#x0035 . content-filter-property)
    (#x0040 . history) (#x0041 . resource-limit) (#x0043 . expects-inline-qos)
    (#x0044 . participant-builtin-endpoints) (#x0045 . metatraffic-unicast-ipaddress)
    (#x0046 . metatraffic-multicast-port) (#x0048 . default-multicast-locator)
    (#x0049 . transport-priority) (#x0050 . participant-guid)
    (#x0051 . participant-entity-id) (#x0052 . group-guid) (#x0053 . group-entity-id)
    (#x0058 . builtin-endpoint-set) (#x0059 . property-list) (#x005a . endpoint-guid)
    (#x0060 . type-max-size-serialized) (#x0062 . entity-name) (#x0070 . key-hash)
    (#x0073 . data-representation) (#x0074 . type-consistency)
    (#x0077 . builtin-endpoint-qos)))

(define (rtps-pid-name pid)
  (let ((hit (assv pid rtps--pids))) (if hit (cdr hit) #f)))

(define rtps--pid-sentinel #x0001)

;;; ---- little helpers over a bytevector ---------------------------------------------------------
(define (rtps--bad what . irritants) (apply error (cons (string-append "rtps: " what) irritants)))

(define (rtps--need bv at n what)
  (if (or (< at 0) (> (+ at n) (bytevector-length bv)))
      (rtps--bad "buffer ends inside this field" what at n (bytevector-length bv))))

(define (rtps--u8 bv at) (bytevector-u8-ref bv at))

(define (rtps--u16 bv at le?)
  (if le? (+ (bytevector-u8-ref bv at) (* 256 (bytevector-u8-ref bv (+ at 1))))
      (+ (* 256 (bytevector-u8-ref bv at)) (bytevector-u8-ref bv (+ at 1)))))

(define (rtps--u32 bv at le?)
  (let loop ((i 0) (acc 0) (mul 1))
    (if (= i 4) acc
        (loop (+ i 1) (+ acc (* mul (bytevector-u8-ref bv (+ at (if le? i (- 3 i)))))) (* mul 256)))))

(define (rtps--s32 bv at le?)
  (let ((u (rtps--u32 bv at le?))) (if (>= u 2147483648) (- u 4294967296) u)))

;;; An EntityId_t: four bytes, big-endian, NOT subject to the submessage's endianness flag.
(define (rtps--entity bv at) (rtps--u32 bv at #f))

;;; A SequenceNumber_t: int32 high then uint32 low, in the submessage's endianness.  Folded as
;;; high*2^32 + low so no value in the int64 range needs a bignum.
(define (rtps--seq bv at le?)
  (+ (* (rtps--s32 bv at le?) 4294967296) (rtps--u32 bv (+ at 4) le?)))

(define (rtps--slice bv at n) (bytevector-copy bv at (+ at n)))

;;; ---- decoding a datagram ----------------------------------------------------------------------
;;; The 20-byte message header, then submessages until the datagram ends.
(define (rtps-decode dg)
  (if (not (bytevector? dg)) (rtps--bad "rtps-decode needs a bytevector" dg))
  (rtps--need dg 0 20 "message header")
  (if (not (and (= 82 (rtps--u8 dg 0)) (= 84 (rtps--u8 dg 1))
                (= 80 (rtps--u8 dg 2)) (= 83 (rtps--u8 dg 3))))
      (rtps--bad "not an RTPS datagram: the first four bytes are not the magic"
                 (rtps--u8 dg 0) (rtps--u8 dg 1) (rtps--u8 dg 2) (rtps--u8 dg 3)))
  (list (cons 'version (cons (rtps--u8 dg 4) (rtps--u8 dg 5)))
        (cons 'vendor  (cons (rtps--u8 dg 6) (rtps--u8 dg 7)))
        (cons 'guid-prefix (rtps--slice dg 8 12))
        (cons 'submessages (rtps--submessages dg))))

(define (rtps--submessages dg)
  (let loop ((at 20) (acc '()))
    (if (>= at (bytevector-length dg)) (list->vector (reverse acc))
        (begin
          (rtps--need dg at 4 "submessage header")
          (let* ((id    (rtps--u8 dg at))
                 (flags (rtps--u8 dg (+ at 1)))
                 (le?   (= 1 (modulo flags 2)))          ;;;!< bit 0 is E, the endianness flag
                 (decl  (rtps--u16 dg (+ at 2) le?))
                 ;;; 0 means "to the end of the message", and only a LAST submessage may say it
                 (len   (if (= decl 0) (- (bytevector-length dg) at 4) decl)))
            (rtps--need dg (+ at 4) len "submessage body")
            (loop (+ at 4 len)
                  (cons (rtps--submessage id flags le? decl len (rtps--slice dg (+ at 4) len)) acc)))))))

(define (rtps--submessage id flags le? decl len body)
  (let* ((kind (rtps-submessage-kind id))
         (base (list (cons 'kind kind) (cons 'id id) (cons 'flags flags)
                     (cons 'little-endian? le?) (cons 'declared-length decl)
                     (cons 'body body))))
    (if (memq kind rtps--has-endpoints)
        (append base (rtps--endpoints kind le? body))
        base)))

;;; readerId and writerId, and for a DATA the sequence number and payload.  Everything else stays
;;; in `body`: this file frames RTPS, it does not implement the reliability protocol.
(define (rtps--endpoints kind le? body)
  (if (< (bytevector-length body) 8) (rtps--bad "submessage is too short to hold its endpoints" kind)
      (let ((rows (append (list (cons 'reader-id (rtps--entity body 0))
                                (cons 'writer-id (rtps--entity body 4)))
                          (rtps--reliability kind le? body))))
        (if (not (memq kind '(data data-frag))) rows
            ;;; DATA: extraFlags(2) octetsToInlineQos(2) readerId(4) writerId(4) writerSN(8)
            ;;; The endpoints are at 4 and 8, NOT 0 and 4 -- the two fields before them are why.
            (begin
              (if (< (bytevector-length body) 20) (rtps--bad "DATA submessage is too short" kind))
              (let* ((oti (rtps--u16 body 2 le?))
                     (rid (rtps--entity body 4))
                     (wid (rtps--entity body 8))
                     (seq (rtps--seq body 12 le?))
                     ;;; octetsToInlineQos counts from the byte AFTER itself, so the elements after
                     ;;; it start at 4 + oti.  Reading it rather than assuming 16 is what lets a
                     ;;; vendor insert its own fields there without this becoming wrong.
                     (rest (+ 4 oti)))
                (append
                 (list (cons 'reader-id rid) (cons 'writer-id wid) (cons 'seq seq)
                       (cons 'octets-to-inline-qos oti)
                       (cons 'payload-at rest))
                 ;;; [B1266] A DATA_FRAG carries four more fields between the sequence number and
                 ;;; the payload, and a fragment cannot be placed in a reassembly buffer without
                 ;;; them -- so their absence was not cosmetic.
                 (if (not (eq? kind 'data-frag)) '()
                     (begin
                       (if (< (bytevector-length body) 32)
                           (rtps--bad "DATA_FRAG is too short to hold its fragment header" kind))
                       (list (cons 'fragment-start (rtps--u32 body 20 le?))
                             (cons 'fragments-in-submessage (rtps--u16 body 24 le?))
                             (cons 'fragment-size (rtps--u16 body 26 le?))
                             (cons 'sample-size (rtps--u32 body 28 le?))))))))))))

;;; (rtps-data-payload SM) -> the serializedPayload bytevector, or #f when the submessage carries
;;; none.  The D and K flags say whether there is data; the Q flag says whether inlineQos sits
;;; before it, and inlineQos is itself a parameter list, so its length is not known until it is
;;; walked.  So Q is handled by walking it rather than by guessing an offset.
;;; The sequence numbers and counts the reliability submessages carry, after their shared
;;; readerId/writerId pair.  Fixed layouts (RTPS 9.4.5.5-9.4.5.8), except that an ACKNACK's and a
;;; GAP's SequenceNumberSet is VARIABLE: numBits is followed by ceil(numBits/32) 4-byte words, so
;;; the `count` after it is not at a fixed offset.  Computing that rather than assuming one word is
;;; the difference between reading a 1-sample ACKNACK and reading a 300-sample one.
(define (rtps--reliability kind le? body)
  (cond ((eq? kind 'heartbeat)
         (if (< (bytevector-length body) 28) (rtps--bad "HEARTBEAT is too short" kind)
             (list (cons 'first-seq (rtps--seq body 8 le?))
                   (cons 'last-seq  (rtps--seq body 16 le?))
                   (cons 'count     (rtps--u32 body 24 le?)))))
        ((eq? kind 'acknack)
         (if (< (bytevector-length body) 20) (rtps--bad "ACKNACK is too short" kind)
             (let* ((base (rtps--seq body 8 le?))
                    (bits (rtps--u32 body 16 le?))
                    (words (quotient (+ bits 31) 32))
                    (cat (+ 20 (* 4 words))))
               (if (< (bytevector-length body) (+ cat 4)) (rtps--bad "ACKNACK bitmap runs past its body" kind bits))
               (list (cons 'bitmap-base base) (cons 'num-bits bits)
                     (cons 'count (rtps--u32 body cat le?))))))
        ((eq? kind 'gap)
         (if (< (bytevector-length body) 24) (rtps--bad "GAP is too short" kind)
             (list (cons 'gap-start (rtps--seq body 8 le?))
                   (cons 'bitmap-base (rtps--seq body 16 le?)))))
        (else '())))

;;; THE TWO SUBMESSAGES DO NOT SHARE A FLAG LAYOUT, AND THAT IS WHAT [B1266] WAS.  In a DATA
;;; (9.4.5.3) bit 2 is D (DataFlag) and bit 3 is K (KeyFlag).  In a DATA_FRAG (9.4.5.4) there is
;;; **no D flag** -- bit 2 is K -- because a fragment is always data.  Testing DATA's layout on a
;;; DATA_FRAG therefore answered `#f`, this reader's documented value for "carries no payload", for
;;; every ordinary fragment: a large message that silently never reassembles.
(define (rtps-data-payload sm)
  (let* ((flags (cdr (assq 'flags sm)))
         (le?   (cdr (assq 'little-endian? sm)))
         (body  (cdr (assq 'body sm)))
         (frag? (eq? 'data-frag (cdr (assq 'kind sm))))
         (q?    (= 1 (modulo (quotient flags 2) 2)))
         (d?    (or frag? (= 1 (modulo (quotient flags 4) 2))))
         (k?    (if frag? (= 1 (modulo (quotient flags 4) 2))
                    (= 1 (modulo (quotient flags 8) 2))))
         (at    (cdr (assq 'payload-at sm))))
    (cond ((not (or d? k?)) #f)
          ((not q?) (rtps--slice body at (- (bytevector-length body) at)))
          (else
           ;;; inlineQos is a bare parameter list (no encapsulation header): walk to its sentinel
           (let ((end (pl--walk body at le? "inlineQos")))
             (rtps--slice body end (- (bytevector-length body) end)))))))

;;; ---- re-encoding ------------------------------------------------------------------------------
;;; Byte-for-byte, because every body was kept verbatim and `declared-length` was kept as DECLARED
;;; rather than as resolved -- a submessage that said 0 is written back as 0.
(define (rtps-encode msg)
  (let* ((sms (cdr (assq 'submessages msg)))
         (ver (cdr (assq 'version msg)))
         (ven (cdr (assq 'vendor msg)))
         (gp  (cdr (assq 'guid-prefix msg)))
         (n   (let loop ((i 0) (acc 20))
                (if (= i (vector-length sms)) acc
                    (loop (+ i 1) (+ acc 4 (bytevector-length (cdr (assq 'body (vector-ref sms i)))))))))
         (out (make-bytevector n 0)))
    (bytevector-u8-set! out 0 82) (bytevector-u8-set! out 1 84)
    (bytevector-u8-set! out 2 80) (bytevector-u8-set! out 3 83)
    (bytevector-u8-set! out 4 (car ver)) (bytevector-u8-set! out 5 (cdr ver))
    (bytevector-u8-set! out 6 (car ven)) (bytevector-u8-set! out 7 (cdr ven))
    (bytevector-copy! out 8 gp 0 12)
    (let loop ((i 0) (at 20))
      (if (= i (vector-length sms)) out
          (let* ((sm (vector-ref sms i))
                 (body (cdr (assq 'body sm)))
                 (decl (cdr (assq 'declared-length sm)))
                 (le?  (cdr (assq 'little-endian? sm)))
                 (len  (bytevector-length body)))
            (bytevector-u8-set! out at (cdr (assq 'id sm)))
            (bytevector-u8-set! out (+ at 1) (cdr (assq 'flags sm)))
            (if le?
                (begin (bytevector-u8-set! out (+ at 2) (modulo decl 256))
                       (bytevector-u8-set! out (+ at 3) (quotient decl 256)))
                (begin (bytevector-u8-set! out (+ at 2) (quotient decl 256))
                       (bytevector-u8-set! out (+ at 3) (modulo decl 256))))
            (bytevector-copy! out (+ at 4) body 0 len)
            (loop (+ i 1) (+ at 4 len)))))))

;;; ---- the PL_CDR parameter list ----------------------------------------------------------------
;;; A serializedPayload of kind 0x0003 (PL_CDR_LE) or 0x0002 (PL_CDR_BE): a 4-byte encapsulation
;;; header and then (parameterId, length, value) items ending at PID_SENTINEL.
(define (pl-encapsulation bv . opt)
  (let ((at (if (pair? opt) (car opt) 0)))
    (rtps--need bv at 4 "encapsulation header")
    (let ((k (+ (* 256 (bytevector-u8-ref bv at)) (bytevector-u8-ref bv (+ at 1)))))
      (cond ((= k #x0003) 'pl-cdr-le) ((= k #x0002) 'pl-cdr-be)
            ((= k #x0001) 'cdr-le)    ((= k #x0000) 'cdr-be)
            (else k)))))

;;; -> ((pid . value-bytevector) ...), the SENTINEL EXCLUDED: it terminates the list rather than
;;; being in it.  A list with no sentinel RAISES, so a truncated payload is never read as a short
;;; parameter list.
(define (pl-decode bv . opt)
  (let* ((at0 (if (pair? opt) (car opt) 0))
         (enc (pl-encapsulation bv at0)))
    (if (not (memq enc '(pl-cdr-le pl-cdr-be)))
        (rtps--bad "payload is not a parameter list: encapsulation is not PL_CDR" enc))
    (pl--items bv (+ at0 4) (eq? enc 'pl-cdr-le) "parameter list")))

;;; the same walk, for an inlineQos element, which has no encapsulation header of its own
(define (pl-decode-bare bv at le?) (pl--items bv at le? "inlineQos"))

;;; (rtps-compile-hot-path!) -> how many of `rtps-hot-path`'s procedures are now native code.
;;; Compiles the discovery read path, so a participant does not pay for interpreted discovery at
;;; idle, where that traffic arrives whether or not anything is published.  Two steps: the whole path
;;; to bytecode, which uses no internal memory; then the procedures in `rtps-hot-path` to native
;;; code, in that order, stopping when native code has brought free internal memory down to
;;; `rtps-hot-path-reserve` bytes, because the network stack needs the rest.  IT IS NOT CALLED ON
;;; LOAD: compiling costs startup time, so call it once after loading this file and only if you will
;;; do discovery.  The count may be anything from 0 (no native code generator, or no room) to the
;;; length of the list; the path is bytecode at least in every case.  [B1272]
(define rtps-hot-path
  '(rtps--need rtps--u16 rtps--u32 rtps--slice pl--items pl-ref pl-decode pl-string
    rtps-prefix->string rtps-decode rtps-data-payload pl--first-udpv4 sedp--reliability
    pl-ref-all sedp--endpoint spdp--udpv4))

(define rtps-hot-path-entries '(rtps-serve-builtin spdp-read sedp-read))
(define rtps-hot-path-reserve 49152)             ;;;!< bytes of internal memory left for the network

(define (rtps--free-internal)
  (if (defined? 'Platform.free-internal) (Platform.free-internal) rtps-hot-path-reserve))

(define (rtps-compile-hot-path!)
  (if (defined? 'bytecode-compile-transitive!)
      (for-each (lambda (s) (guard (e (#t #f)) (bytecode-compile-transitive! s)))
                (append rtps-hot-path-entries rtps-hot-path)))
  (if (not (defined? 'ncg-compile-transitive!))
      0
      (let ((start (rtps--free-internal)))
        (let loop ((ss rtps-hot-path) (n 0))
          (if (null? ss)
              n
              (let* ((free (rtps--free-internal))
                     ;;; where native code lives in external memory `free` does not fall, and the
                     ;;; reserve does not apply; 4096 allows for the network stack's own movement
                     (room (or (>= free rtps-hot-path-reserve) (> (+ free 4096) start)))
                     (done (guard (e (#t #f))
                             (begin
                               (if room (ncg-compile-transitive! (car ss)))
                               (let ((v (eval (car ss) (interaction-environment))))
                                 (and (procedure? v) (ncg-compiled? v)))))))
                (loop (cdr ss) (if done (+ n 1) n))))))))

(define (pl--items bv at le? what)
  (let loop ((at at) (acc '()))
    (rtps--need bv at 4 what)
    (let ((pid (rtps--u16 bv at le?))
          (len (rtps--u16 bv (+ at 2) le?)))
      (cond ((= pid rtps--pid-sentinel) (reverse acc))
            (else
             (rtps--need bv (+ at 4) len what)
             (loop (+ at 4 len) (cons (cons pid (rtps--slice bv (+ at 4) len)) acc)))))))

;;; where a parameter list ENDS: the offset just past its sentinel
(define (pl--walk bv at le? what)
  (let loop ((at at))
    (rtps--need bv at 4 what)
    (let ((pid (rtps--u16 bv at le?)) (len (rtps--u16 bv (+ at 2) le?)))
      (if (= pid rtps--pid-sentinel) (+ at 4)
          (begin (rtps--need bv (+ at 4) len what) (loop (+ at 4 len)))))))

;;; -> bytevector: the PL_CDR_LE encapsulation header, the parameters, and the sentinel.  Each
;;; value is written at its own declared length, so a value that already carries its padding is
;;; reproduced exactly; a value whose length is not a multiple of 4 is PADDED and the declared
;;; length grows to match, because the next parameter id must be 4-aligned.
(define (pl-encode params)
  (let* ((n (let loop ((ps params) (acc 8))                  ;;;!< 4 header + 4 sentinel
              (if (null? ps) acc
                  (loop (cdr ps) (+ acc 4 (pl--padded (bytevector-length (cdr (car ps)))))))))
         (out (make-bytevector n 0)))
    (bytevector-u8-set! out 0 0) (bytevector-u8-set! out 1 3)   ;;;!< PL_CDR_LE
    (let loop ((ps params) (at 4))
      (if (null? ps)
          (begin (bytevector-u8-set! out at (modulo rtps--pid-sentinel 256))
                 (bytevector-u8-set! out (+ at 1) (quotient rtps--pid-sentinel 256))
                 out)
          (let* ((pid (car (car ps))) (v (cdr (car ps)))
                 (raw (bytevector-length v)) (len (pl--padded raw)))
            (bytevector-u8-set! out at (modulo pid 256))
            (bytevector-u8-set! out (+ at 1) (quotient pid 256))
            (bytevector-u8-set! out (+ at 2) (modulo len 256))
            (bytevector-u8-set! out (+ at 3) (quotient len 256))
            (if (> raw 0) (bytevector-copy! out (+ at 4) v 0 raw))
            (loop (cdr ps) (+ at 4 len)))))))

(define (pl--padded n) (if (= 0 (modulo n 4)) n (+ n (- 4 (modulo n 4)))))

(define (pl-ref params pid)
  (let loop ((ps params))
    (cond ((null? ps) #f) ((= pid (car (car ps))) (cdr (car ps))) (else (loop (cdr ps))))))

;;; ALL the values for one parameter id, in order.  A LOCATOR PARAMETER IS A LIST, NOT A FIELD: an
;;; endpoint announces every address it can be reached at, so `pl-ref` returns whichever happens to
;;; come first -- and Fast DDS puts its SHARED MEMORY locator first.  Taking that one and asking for
;;; its IPv4 address yields #f, which reads as "this endpoint published no address".
(define (pl-ref-all params pid)
  (let loop ((ps params) (acc '()))
    (cond ((null? ps) (reverse acc))
          ((= pid (car (car ps))) (loop (cdr ps) (cons (cdr (car ps)) acc)))
          (else (loop (cdr ps) acc)))))

;;; OUR OWN ADDRESS as a dotted string, or #f when it is not known.  It exists to CHOOSE among a
;;; peer's locators rather than take the first UDPv4 one: the ORDER of a locator list is the peer's
;;; choice and says nothing about which of its interfaces we can reach.  A bad choice is SILENT on
;;; both sides -- discovery completes, `ros2 topic list` shows the topic, and no reader ever
;;; receives a sample.  [P331] 4k
(define rtps-own-ip #f)

;;; The first three dotted octets, or #f.  Used for a same-/24 preference below.
(define (rtps--dotted-prefix s)
  (if (not (string? s)) #f
      (let loop ((i 0) (dots 0))
        (cond ((>= i (string-length s)) #f)
              ((char=? #\. (string-ref s i))
               (if (= dots 2) (substring s 0 i) (loop (+ i 1) (+ dots 1))))
              (else (loop (+ i 1) dots))))))

(define (rtps--same-24? a b)
  (let ((pa (rtps--dotted-prefix a)) (pb (rtps--dotted-prefix b)))
    (and pa pb (string=? pa pb))))

;;; PREFER A LOCATOR ON OUR OWN /24, FALL BACK TO THE FIRST.  The /24 is a HEURISTIC and deliberately
;;; a weak one -- the job is to prefer an address on the subnet we are on, not to implement routing.
;;; With no match, or with `rtps-own-ip` unset, this is exactly the previous behaviour, so nothing
;;; that worked before can start failing.
(define (pl--first-udpv4 vs)
  (let loop ((vs vs) (fallback #f))
    (if (null? vs)
        fallback
        (let ((l (spdp--udpv4 (car vs))))
          (cond ((not l) (loop (cdr vs) fallback))
                ((and rtps-own-ip (rtps--same-24? (car l) rtps-own-ip)) l)
                (else (loop (cdr vs) (or fallback l))))))))

;;; ---- reading the parameter values that SPDP and SEDP carry ------------------------------------
(define (pl-protocol-version v) (cons (bytevector-u8-ref v 0) (bytevector-u8-ref v 1)))
(define (pl-vendor v)           (cons (bytevector-u8-ref v 0) (bytevector-u8-ref v 1)))
(define (pl-guid v)             (bytevector-copy v 0 16))

;;; A Locator_t: int32 kind, uint32 port, octet[16] address -- all little-endian inside a PL_CDR_LE
;;; payload.  For UDPv4 (kind 1) only the LAST FOUR address bytes are the IPv4 address.
(define (pl-locator v)
  (list (cons 'kind (rtps--s32 v 0 #t))
        (cons 'port (rtps--u32 v 4 #t))
        (cons 'address (bytevector-copy v 8 24))))

(define (pl-locator-ipv4 v)
  (let ((a (bytevector-copy v 20 24)))
    (string-append (number->string (bytevector-u8-ref a 0)) "."
                   (number->string (bytevector-u8-ref a 1)) "."
                   (number->string (bytevector-u8-ref a 2)) "."
                   (number->string (bytevector-u8-ref a 3)))))

;;; A Duration_t: int32 seconds, uint32 fraction (RTPS 9.3.2 -- NOT nanoseconds)
(define (pl-duration v) (cons (rtps--s32 v 0 #t) (rtps--u32 v 4 #t)))
(define (pl-u32 v) (rtps--u32 v 0 #t))

;;; A parameter whose value is a CDR string: a little-endian uint32 length that counts the
;;; terminating NUL, then the bytes.  The same three inputs raise as in `cdr-decode`: no room for a
;;; length, a length of 0, and a length that runs past the value.
(define (pl-string v)
  (rtps--need v 0 4 "string length")
  (let ((n (rtps--u32 v 0 #t)))
    (if (= n 0) (rtps--bad "string length 0: CDR counts the NUL, so the smallest is 1" v))
    (rtps--need v 4 n "string")
    (utf8->string (bytevector-copy v 4 (+ 3 n)))))

;;; ---- the UDP port a datagram belongs on (RTPS 9.6.1.1) ----------------------------------------
;;; PB 7400, DG 250 per domain, PG 2 per participant, and the four offsets d0 0, d1 10, d2 1,
;;; d3 11.  So the ports are a FUNCTION of the domain id and the participant index, which is why a
;;; LambLisp participant needs no configuration to be found: it computes where to listen.
;;;
;;; CHECKED AGAINST THE PORTS A REAL FAST DDS ACTUALLY USED -- the fixtures carry the UDP
;;; destination of every captured datagram, and they are these numbers for domain 43.  A port
;;; mapping is exactly the kind of arithmetic that reads correct and is off by one offset.
(define (rtps-port which domain . opt)
  (let ((pid (if (pair? opt) (car opt) 0)))
    (+ 7400 (* 250 domain)
       (cond ((eq? which 'metatraffic-multicast) 0)
             ((eq? which 'metatraffic-unicast)   (+ 10 (* 2 pid)))
             ((eq? which 'user-multicast)        1)
             ((eq? which 'user-unicast)          (+ 11 (* 2 pid)))
             (else (rtps--bad "unknown port kind: metatraffic/user, multicast/unicast" which))))))

;;; ---- joining the discovery group (P331 W2b) ---------------------------------------------------
;;; Racket's shape (`udp-multicast-join-group!`) over the Berkeley primitive `socket-option!`.
;;; Three lines each, and deliberately NOT a second C++ path: the platform differences live in
;;; `LL_Port::socket_option_set` and nothing here needs to know them.
;;;
;;; THESE ARE GENERIC UDP, NOT RTPS.  They live here because RTPS is their only caller today; the
;;; moment a second one appears they belong somewhere both can load, not copied.
;;;
;;; THE JOIN IS WHAT MAKES DISCOVERY WORK, AND ITS ABSENCE IS SILENT.  A participant that has not
;;; joined receives no SPDP announcement, so it sees an empty ROS graph -- from a socket that is
;;; open, bound, and perfectly healthy.  `socket-option!` raises rather than returning a code for
;;; exactly that reason; do not wrap these in a guard that swallows it.
(define rtps-discovery-group "239.255.0.1")      ;;;!< the DDS default; SPDP metatraffic goes here

(define (udp-join-group! port group . opt)
  (socket-option! port 'ipproto-ip 'ip-add-membership
                  (if (null? opt) group (cons group (car opt)))))

(define (udp-leave-group! port group . opt)
  (socket-option! port 'ipproto-ip 'ip-drop-membership
                  (if (null? opt) group (cons group (car opt)))))

;;; TTL 1 KEEPS DISCOVERY ON THE LOCAL SUBNET, which is what a robot wants and what the default
;;; already is.  It is here to be set DOWN deliberately, not up.
(define (udp-multicast-ttl! port n)
  (socket-option! port 'ipproto-ip 'ip-multicast-ttl n))

;;; ---- ROS 2 naming conventions on top of DDS ---------------------------------------------------
;;; A ROS topic `/foo` is the DDS topic `rt/foo`; a service `/s` is `rq/sRequest` and `rr/sReply`.
;;; A ROS type `sensor_msgs/msg/Range` is the DDS type `sensor_msgs::msg::dds_::Range_`.
;;; These are CHECKED against the topic and type names a real ROS 2's SEDP announcements carry,
;;; which is the only way to know the convention was implemented and not merely described.
(define (ros-topic->dds t)
  (if (and (> (string-length t) 0) (char=? #\/ (string-ref t 0)))
      (string-append "rt" t)
      (string-append "rt/" t)))

(define (ros-dds->topic d)
  (if (and (> (string-length d) 2) (string=? "rt/" (substring d 0 3)))
      (substring d 2 (string-length d))
      (rtps--bad "not a ROS topic name: it does not begin rt/" d)))

(define (ros-service->dds s which)
  (let ((bare (if (and (> (string-length s) 0) (char=? #\/ (string-ref s 0))) s (string-append "/" s))))
    (cond ((eq? which 'request) (string-append "rq" bare "Request"))
          ((eq? which 'reply)   (string-append "rr" bare "Reply"))
          (else (rtps--bad "a service side is 'request or 'reply" which)))))

;;; "pkg/msg/T" -> "pkg::msg::dds_::T_".  The parts are not assumed to be three: a type with a
;;; different middle (`srv`, `action`) mangles the same way, and one with no slash is an error.
(define (ros-type->dds t)
  (let ((parts (rtps--split t #\/)))
    (if (< (length parts) 2) (rtps--bad "not a ROS type name: it has no package part" t)
        (let loop ((p parts) (acc ""))
          (if (null? (cdr p)) (string-append acc "dds_::" (car p) "_")
              (loop (cdr p) (string-append acc (car p) "::")))))))

;;; A SERVICE TYPE MANGLES DIFFERENTLY FROM A MESSAGE TYPE, by ONE underscore.
;;; "std_srvs/srv/Trigger" + 'request -> "std_srvs::srv::dds_::Trigger_Request_"
;;; `ros-type->dds` already appends the trailing underscore, so appending "_Request_" to its result
;;; gives `Trigger__Request_` with TWO -- a type name no peer matches, and one that looks right at a
;;; glance in both a diff and a log.
;;;
;;; CHECKED AGAINST A REAL ROS 2's OWN SEDP: a Jazzy parameter service announces
;;; `rcl_interfaces::srv::dds_::DescribeParameters_Request_`, single underscore.  That is the
;;; referee for this procedure, not the convention as remembered.
(define (ros-service-type->dds t which)
  (let ((base (ros-type->dds t)))
    (if (not (char=? #\_ (string-ref base (- (string-length base) 1))))
        (rtps--bad "a mangled ROS type name ends in an underscore" base))
    (string-append (substring base 0 (- (string-length base) 1))
                   (cond ((eq? which 'request) "_Request_")
                         ((eq? which 'reply)   "_Response_")
                         (else (rtps--bad "a service side is 'request or 'reply" which))))))

(define (ros-dds->type d)
  (let ((parts (rtps--split-str d "::")))
    (if (or (< (length parts) 3) (not (string=? "dds_" (list-ref parts (- (length parts) 2)))))
        (rtps--bad "not a mangled ROS type name: no dds_ component" d)
        (let* ((last (list-ref parts (- (length parts) 1)))
               (bare (if (and (> (string-length last) 0)
                              (char=? #\_ (string-ref last (- (string-length last) 1))))
                         (substring last 0 (- (string-length last) 1))
                         (rtps--bad "a mangled ROS type name ends in an underscore" d))))
          (let loop ((p parts) (i 0) (acc ""))
            (if (= i (- (length parts) 2)) (string-append acc bare)
                (loop (cdr p) (+ i 1) (string-append acc (car p) "/"))))))))

(define (rtps--split s ch)
  (let loop ((i 0) (start 0) (acc '()))
    (cond ((= i (string-length s)) (reverse (cons (substring s start i) acc)))
          ((char=? ch (string-ref s i)) (loop (+ i 1) (+ i 1) (cons (substring s start i) acc)))
          (else (loop (+ i 1) start acc)))))

(define (rtps--split-str s sep)
  (let ((n (string-length sep)))
    (let loop ((i 0) (start 0) (acc '()))
      (cond ((> (+ i n) (string-length s)) (reverse (cons (substring s start (string-length s)) acc)))
            ((string=? sep (substring s i (+ i n))) (loop (+ i n) (+ i n) (cons (substring s start i) acc)))
            (else (loop (+ i 1) start acc))))))

;;; ---- [P331] W2b: WRITING RTPS, not only reading it --------------------------------------------
;;; Everything above turns bytes into meaning.  Everything below turns meaning into bytes a peer is
;;; meant to accept, which is a different claim and needs a different kind of proof: a decoder is
;;; refereed by a capture, an encoder only by a peer that acts on what it receives.
;;;
;;; IT BUILDS THE SAME ALISTS `rtps-decode` PRODUCES AND HANDS THEM TO `rtps-encode`.  There is no
;;; second serialiser here, so the byte-exact round trip that the suite already runs over 11 real
;;; datagrams is testing the same writer these constructors use.  A submessage built here and one
;;; decoded from the wire are the same shape, which is also what lets a test decode our output with
;;; the reader that was refereed against Fast DDS.

(define (rtps--put-u16! bv at n)
  (bytevector-u8-set! bv at (modulo n 256))
  (bytevector-u8-set! bv (+ at 1) (modulo (quotient n 256) 256)))

(define (rtps--put-u32! bv at n)
  (let loop ((i 0) (v n))
    (if (< i 4)
        (begin (bytevector-u8-set! bv (+ at i) (modulo v 256)) (loop (+ i 1) (quotient v 256))))))

;;; An EntityId_t is written BIG-endian whatever the submessage's endianness flag says, for the same
;;; reason `rtps--entity` reads it that way: it is octet[3] plus a kind octet, not a number.
(define (rtps--put-u32-be! bv at n)
  (let loop ((i 0) (v n))
    (if (< i 4)
        (begin (bytevector-u8-set! bv (+ at (- 3 i)) (modulo v 256)) (loop (+ i 1) (quotient v 256))))))

;;; A SequenceNumber_t: int32 high then uint32 low, the mirror of `rtps--seq`.
(define (rtps--put-seq! bv at n)
  (rtps--put-u32! bv at (quotient n 4294967296))
  (rtps--put-u32! bv (+ at 4) (modulo n 4294967296)))

;;; ---- parameter values, written --------------------------------------------------------------
;;; Each is the inverse of the reader of the same name above, and each returns ONLY the value: the
;;; parameter id and length are `pl-encode`'s business, and the padding is too.
(define (pl-u32-encode n) (let ((b (make-bytevector 4 0))) (rtps--put-u32! b 0 n) b))

(define (pl-protocol-version-encode v)
  (let ((b (make-bytevector 4 0)))
    (bytevector-u8-set! b 0 (car v)) (bytevector-u8-set! b 1 (cdr v)) b))

(define (pl-vendor-encode v)
  (let ((b (make-bytevector 4 0)))
    (bytevector-u8-set! b 0 (car v)) (bytevector-u8-set! b 1 (cdr v)) b))

(define (pl-duration-encode d)
  (let ((b (make-bytevector 8 0)))
    (rtps--put-u32! b 0 (car d)) (rtps--put-u32! b 4 (cdr d)) b))

;;; A GUID_t is the 12-byte participant prefix then a 4-byte EntityId_t -- so the participant's own
;;; GUID is its prefix plus ENTITYID_PARTICIPANT, not a separate identifier to keep.
(define (pl-guid-encode prefix entity)
  (let ((b (make-bytevector 16 0)))
    (bytevector-copy! b 0 prefix 0 12)
    (rtps--put-u32-be! b 12 entity) b))

(define (rtps-ipv4->bytevector ip)
  (let ((parts (rtps--split ip #\.)))
    (if (not (= 4 (length parts))) (rtps--bad "not a dotted-quad IPv4 address" ip)
        (let ((b (make-bytevector 4 0)))
          (let loop ((p parts) (i 0))
            (if (null? p) b
                (let ((n (string->number (car p))))
                  (if (not (and n (exact? n) (<= 0 n) (<= n 255)))
                      (rtps--bad "not a dotted-quad IPv4 address" ip (car p)))
                  (bytevector-u8-set! b i n)
                  (loop (cdr p) (+ i 1)))))))))

;;; A Locator_t: int32 kind, uint32 port, octet[16] address.  For UDPv4 the address sits in the LAST
;;; four of the sixteen bytes, which is why the first twelve are left zero rather than skipped.
(define rtps-locator-udpv4 1)                    ;;;!< LOCATOR_KIND_UDPv4 (RTPS 9.3.2)

(define (pl-locator-encode kind port addr4)
  (let ((b (make-bytevector 24 0)))
    (rtps--put-u32! b 0 kind)
    (rtps--put-u32! b 4 port)
    (bytevector-copy! b 20 addr4 0 4)
    b))

(define (pl-locator-udpv4-encode ip port)
  (pl-locator-encode rtps-locator-udpv4 port (rtps-ipv4->bytevector ip)))

;;; A parameter whose value is a CDR string is written by [W1]'s codec, exactly as `pl-string` reads
;;; it with W1's -- the four-byte encapsulation header W1 emits is dropped, because a parameter
;;; value carries no header of its own.
(define (pl-string-encode s)
  (let ((b (cdr-encode (list (list 's 'string 'scalar 0)) (list (cons 's s)))))
    (bytevector-copy b 4 (bytevector-length b))))

;;; ---- submessages, written --------------------------------------------------------------------
;;; `declared-length` is the ACTUAL body length here, never 0: writing 0 means "to the end of the
;;; message" and is legal only for a last submessage, so a constructor that used it would make
;;; appending one more submessage silently change what the previous one meant.
(define (rtps-submessage-out id flags body)
  (list (cons 'kind (rtps-submessage-kind id)) (cons 'id id) (cons 'flags flags)
        (cons 'little-endian? #t) (cons 'declared-length (bytevector-length body))
        (cons 'body body)))

(define rtps-flag-endian #x01)                   ;;;!< E -- set on everything we write
(define rtps-flag-inline-qos #x02)               ;;;!< Q, on a DATA
(define rtps-flag-data #x04)                     ;;;!< D -- the payload is a sample
(define rtps-flag-key #x08)                      ;;;!< K -- the payload is the KEY, for a dispose

(define (rtps-info-ts t)
  (let ((b (make-bytevector 8 0)))
    (rtps--put-u32! b 0 (car t)) (rtps--put-u32! b 4 (cdr t))
    (rtps-submessage-out 9 rtps-flag-endian b)))

;;; INFO_DST names the participant a message is FOR, which is what makes a unicast reply to one peer
;;; different from a broadcast every peer processes.  SEDP and the reliability traffic need it.
(define (rtps-info-dst prefix) (rtps-submessage-out 14 rtps-flag-endian (bytevector-copy prefix 0 12)))

;;; A DATA submessage.  `kind` is 'sample for an ordinary write and 'key for a dispose/unregister,
;;; where the payload is the KEY rather than the datum -- that is the only way to say "this endpoint
;;; is gone" in RTPS, and it is what removes a node from the graph before its lease expires.
;;; INLINE QOS SITS BETWEEN THE SEQUENCE NUMBER AND THE PAYLOAD, as a BARE parameter list with no
;;; encapsulation header of its own, terminated by a sentinel.  `octetsToInlineQos` stays 16 either
;;; way: it counts readerId, writerId and writerSN -- the fields BEFORE the inline QoS -- so it is
;;; not what tells a reader whether any is present.  The Q flag is.
(define (rtps-data-out reader writer seq payload . opt)
  (let* ((kind (if (pair? opt) (car opt) 'sample))
         (qos  (if (and (pair? opt) (pair? (cdr opt))) (car (cdr opt)) '()))
         (qn   (if (null? qos) 0 (pl--bare-size qos)))
         (n (bytevector-length payload))
         (b (make-bytevector (+ 20 qn n) 0)))
    (rtps--put-u16! b 0 0)                       ;;;!< extraFlags, reserved, zero
    (rtps--put-u16! b 2 16)                      ;;;!< octetsToInlineQos: the three fields that follow
    (rtps--put-u32-be! b 4 reader)
    (rtps--put-u32-be! b 8 writer)
    (rtps--put-seq! b 12 seq)
    (if (> qn 0) (pl--put-bare! b 20 qos))
    (if (> n 0) (bytevector-copy! b (+ 20 qn) payload 0 n))
    (rtps-submessage-out
     21 (+ rtps-flag-endian
           (if (null? qos) 0 rtps-flag-inline-qos)
           (cond ((eq? kind 'sample) rtps-flag-data)
                 ((eq? kind 'key)    rtps-flag-key)
                 (else (rtps--bad "a DATA payload is 'sample or 'key" kind))))
     b)))

;;; A bare parameter list: `pl-encode` without the four-byte encapsulation header, because inline
;;; QoS carries none.  Same padding rule -- a value's declared length grows to a multiple of 4, so
;;; the next parameter id stays aligned.
(define (pl--bare-size params)
  (let loop ((ps params) (acc 4))                ;;;!< 4 for the sentinel
    (if (null? ps) acc
        (loop (cdr ps) (+ acc 4 (pl--padded (bytevector-length (cdr (car ps)))))))))

(define (pl--put-bare! bv at params)
  (let loop ((ps params) (at at))
    (if (null? ps)
        (begin (rtps--put-u16! bv at rtps--pid-sentinel) (rtps--put-u16! bv (+ at 2) 0))
        (let* ((pid (car (car ps))) (v (cdr (car ps)))
               (raw (bytevector-length v)) (len (pl--padded raw)))
          (rtps--put-u16! bv at pid)
          (rtps--put-u16! bv (+ at 2) len)
          (if (> raw 0) (bytevector-copy! bv (+ at 4) v 0 raw))
          (loop (cdr ps) (+ at 4 len))))))

;;; -> a datagram.  The message header's guidPrefix is OURS: it says who sent the message, and every
;;; submessage inside it is attributed to that participant unless an INFO_SRC says otherwise.
(define (rtps-message prefix sms)
  (rtps-encode (list (cons 'version rtps-protocol-version)
                     (cons 'vendor rtps-vendor-id)
                     (cons 'guid-prefix prefix)
                     (cons 'submessages (list->vector sms)))))

;;; ---- who we are on the wire ------------------------------------------------------------------
(define rtps-protocol-version '(2 . 3))          ;;;!< RTPS 2.3, the version Fast DDS and Cyclone speak

;;; THE VENDOR ID IS A SETTING, NOT A CONSTANT (owner, 2026-12-12: "it is a config item.  probably
;;; belongs in settings").  ONE 16-BIT VALUE, HIGH OCTET FIRST, so `#x0f0f` is 0x0f.0f and an OMG
;;; assignment is written the way it is published -- eProsima's would be `#x010f`.  A pair would
;;; have matched the internal shape and read as `(rtps_vendor_id #x0f . #x0f)` in a settings file,
;;; which is the kind of line a human edits wrongly.
;;;
;;; THE DEFAULT IS NOT AN OMG ASSIGNMENT AND DELIBERATELY CANNOT BECOME ONE.  OMG assigns vendor ids
;;; with 0x01 as the high octet and is STILL ALLOCATING UPWARD -- 0x01.0f eProsima, 0x01.10 Cyclone,
;;; 0x01.12 RustDDS, 0x01.14 Dust DDS -- so any 0x01.xx we picked would eventually be somebody
;;; else's and would meanwhile claim to BE them.  **There is no community placeholder for an
;;; unregistered implementation** (checked 2026-12-12): the only standard value is VENDORID_UNKNOWN
;;; 0x00.00, and it asserts "the vendor is not known", not "this vendor is unregistered".  It is a
;;; legal thing to set here if that is what you want to say.
;;;
;;; IT IS INFORMATIONAL EITHER WAY.  RTPS 9.3.1.1: a peer reads vendorId only to decide whether to
;;; interpret that vendor's private parameters, and we send none.  Measured against two independent
;;; vendors with the default: Fast DDS and Cyclone DDS each answered our announcement and each
;;; required the same three SPDP parameters, of which this is not one.
(define rtps-vendor-id
  (let ((v (setting 'rtps_vendor_id #x0f0f)))
    (cons (quotient v 256) (modulo v 256))))

(define rtps-entityid-participant #x000001c1)
(define rtps-entityid-spdp-writer #x000100c2)
(define rtps-entityid-spdp-reader #x000100c7)
(define rtps-entityid-sedp-pub-writer #x000003c2)
(define rtps-entityid-sedp-pub-reader #x000003c7)
(define rtps-entityid-sedp-sub-writer #x000004c2)
(define rtps-entityid-sedp-sub-reader #x000004c7)

;;; An EntityId_t we mint for one of our own endpoints: a 3-octet key and a kind octet.  The kind is
;;; what tells a peer whether to match this against a reader or a writer, and whether the type has a
;;; key -- ROS topics are keyless, so 0x03/0x04 rather than 0x02/0x07.
(define rtps-entitykind-writer-no-key #x03)
(define rtps-entitykind-reader-no-key #x04)
(define (rtps-entity-id key kind)
  (if (or (< key 0) (> key #xffffff)) (rtps--bad "an entity key is three octets" key))
  (+ (* 256 key) kind))

;;; The builtin endpoints we actually run: the participant announcer and detector (SPDP both ways)
;;; and the publication and subscription announcers and detectors (SEDP both ways).  A peer uses
;;; this to decide which of its own builtin writers to match against us, so a bit set for an
;;; endpoint we do not serve is an invitation to traffic we will not answer.
(define rtps-builtin-participant-announcer #x0001)
(define rtps-builtin-participant-detector  #x0002)
(define rtps-builtin-publications-announcer #x0004)
(define rtps-builtin-publications-detector  #x0008)
(define rtps-builtin-subscriptions-announcer #x0010)
(define rtps-builtin-subscriptions-detector  #x0020)
(define rtps-builtin-endpoint-set
  (+ rtps-builtin-participant-announcer rtps-builtin-participant-detector
     rtps-builtin-publications-announcer rtps-builtin-publications-detector
     rtps-builtin-subscriptions-announcer rtps-builtin-subscriptions-detector))

;;; ---- the clock RTPS wants --------------------------------------------------------------------
;;; A Time_t is int32 seconds since 1970 and a uint32 fraction of 2^-32 s (RTPS 9.3.2), NOT
;;; nanoseconds.  `current-second` is R7RS and returns a real, so the fraction is derived from it
;;; rather than invented; a host with no clock still gets a monotone enough stamp for INFO_TS, whose
;;; only job in a best-effort participant is to be present and ordered.
(define (rtps-now)
  (let* ((s (current-second))
         (whole (exact (floor s))))
    (cons whole (exact (floor (* 4294967296 (- s whole)))))))

;;; ---- a participant ---------------------------------------------------------------------------
;;; A GUID prefix must be unique among every participant that can hear us, and it is the only
;;; identity a peer has for us: two participants sharing one prefix are ONE participant as far as
;;; discovery is concerned, and the symptom is endpoints appearing and vanishing rather than an
;;; error.  So the parts are chosen to differ along every axis two of ours could differ along --
;;; host, run, domain, participant index -- rather than being random, which cannot be reasoned about
;;; when it does collide.
(define (rtps-guid-prefix ip domain index . opt)
  (let ((nonce (if (pair? opt) (car opt)
                   (modulo (+ (current-jiffy) (* 7919 (car (rtps-now)))) 4294967296)))
        (b (make-bytevector 12 0)))
    (bytevector-u8-set! b 0 (car rtps-vendor-id))
    (bytevector-u8-set! b 1 (cdr rtps-vendor-id))
    (bytevector-copy! b 2 (rtps-ipv4->bytevector ip) 0 4)
    (rtps--put-u32! b 6 nonce)
    (bytevector-u8-set! b 10 (modulo domain 256))
    (bytevector-u8-set! b 11 (modulo index 256))
    b))

;;; The 24 lowercase hex digits a dissector prints, so a prefix can be compared, keyed on and
;;; logged.  It is also how the peer table is keyed: a bytevector is not an `equal?`-friendly key
;;; across implementations and a hex string is.
(define (rtps-prefix->string bv)
  (let ((d "0123456789abcdef"))
    (let loop ((i 0) (acc ""))
      (if (= i (bytevector-length bv)) acc
          (let ((b (bytevector-u8-ref bv i)))
            (loop (+ i 1) (string-append acc
                                         (string (string-ref d (quotient b 16)))
                                         (string (string-ref d (modulo b 16))))))))))

(define (rtps-p-ref p k)
  (let ((hit (assq k p))) (if hit (cdr hit) (rtps--bad "no such participant field" k))))

(define (rtps-p-set! p k v)
  (let ((hit (assq k p))) (if hit (set-cdr! hit v) (rtps--bad "no such participant field" k))))

;;; (rtps-make-participant DOMAIN IP [INDEX [LEASE-SECONDS]])
;;; IP is ours, and it is required rather than discovered: the locators we announce tell a peer
;;; where to send to us, so an announcement carrying the wrong address is discovered and then
;;; unreachable -- which looks like a firewall, not like a configuration mistake.
(define (rtps-make-participant domain ip . opt)
  (let* ((index (if (pair? opt) (car opt) 0))
         (lease (if (and (pair? opt) (pair? (cdr opt))) (car (cdr opt)) 20)))
    (set! rtps-own-ip ip)        ;;;!< so pl--first-udpv4 can prefer a locator on our own subnet
    (list (cons 'domain domain) (cons 'ip ip) (cons 'index index)
          (cons 'guid-prefix (rtps-guid-prefix ip domain index))
          (cons 'lease lease)
          (cons 'entity-name "/")
          (cons 'enclave "/")
          (cons 'spdp-seq 0)
          (cons 'next-entity-key 1)
          (cons 'endpoints '())
          (cons 'builtin '())            ;;;!< reliability state for a peer's builtin writers
          (cons 'builtin-out '())        ;;;!< OUR builtin writers: their sequence space and history
          (cons 'peers '()))))

(define (rtps-participant-guid p)
  (pl-guid-encode (rtps-p-ref p 'guid-prefix) rtps-entityid-participant))

;;; ---- SPDP: announcing ourselves --------------------------------------------------------------
;;; THE PARAMETER SET IS MODELLED ON WHAT A REAL FAST DDS ANNOUNCES, minus its vendor-private ones,
;;; and it is NOT yet known to be the minimum a peer requires -- that is a differential experiment
;;; (announce the full set, remove one at a time, see where discovery stops), not a reading.  Until
;;; it is run, matching the reference implementation is the best available guess and this comment is
;;; the honest statement of its standing.  [P331] W0.2
;;;
;;; THE METATRAFFIC MULTICAST LOCATOR IS SENT AT THE STANDARD PID, 0x0033.  The capture puts it in a
;;; vendor-private parameter instead, which a non-Fast-DDS peer would not read; a standards
;;; conformant peer reads 0x0033, so that is what we write.
(define (spdp-parameters p)
  (let ((prefix (rtps-p-ref p 'guid-prefix))
        (domain (rtps-p-ref p 'domain))
        (index  (rtps-p-ref p 'index))
        (ip     (rtps-p-ref p 'ip)))
    (list (cons #x0015 (pl-protocol-version-encode rtps-protocol-version))
          (cons #x0016 (pl-vendor-encode rtps-vendor-id))
          (cons #x0050 (pl-guid-encode prefix rtps-entityid-participant))
          (cons #x000f (pl-u32-encode domain))
          (cons #x0032 (pl-locator-udpv4-encode ip (rtps-port 'metatraffic-unicast domain index)))
          (cons #x0033 (pl-locator-udpv4-encode rtps-discovery-group
                                                (rtps-port 'metatraffic-multicast domain)))
          (cons #x0031 (pl-locator-udpv4-encode ip (rtps-port 'user-unicast domain index)))
          (cons #x0002 (pl-duration-encode (cons (rtps-p-ref p 'lease) 0)))
          (cons #x0058 (pl-u32-encode rtps-builtin-endpoint-set))
          (cons #x0062 (pl-string-encode (rtps-p-ref p 'entity-name)))
          ;;; ROS 2 carries its security enclave in the participant's USER_DATA, as the literal
          ;;; `enclave=<path>;`.  Written through W1's string codec, which makes the length include
          ;;; the NUL exactly as the captured announcement's does.
          (cons #x002c (pl-string-encode
                        (string-append "enclave=" (rtps-p-ref p 'enclave) ";"))))))

(define (spdp-announce p)
  (let ((seq (+ 1 (rtps-p-ref p 'spdp-seq))))
    (rtps-p-set! p 'spdp-seq seq)
    (rtps-message (rtps-p-ref p 'guid-prefix)
                  (list (rtps-info-ts (rtps-now))
                        (rtps-data-out rtps-entityid-spdp-reader rtps-entityid-spdp-writer seq
                                       (pl-encode (spdp-parameters p)))))))

;;; LEAVING THE GRAPH IS A MESSAGE, NOT A SILENCE.  Without it a peer keeps us until the lease
;;; expires -- up to `lease` seconds of a dead node still listed by `ros2 node list`.  The payload
;;; is the KEY (the participant GUID), which is what the K flag means.
(define (spdp-dispose p)
  (let ((seq (+ 1 (rtps-p-ref p 'spdp-seq))))
    (rtps-p-set! p 'spdp-seq seq)
    (rtps-message (rtps-p-ref p 'guid-prefix)
                  (list (rtps-info-ts (rtps-now))
                        (rtps-data-out rtps-entityid-spdp-reader rtps-entityid-spdp-writer seq
                                       (pl-encode (list (cons #x0050 (rtps-participant-guid p))))
                                       'key)))))

;;; ---- SPDP: reading somebody else's announcement ----------------------------------------------
;;; (spdp-read DATAGRAM) -> a peer alist, or #f when the datagram carries no SPDP participant DATA.
;;; #f is the normal case on a metatraffic port: SEDP, HEARTBEATs and ACKNACKs arrive there too.
(define (spdp-read dg)
  (let* ((msg (rtps-decode dg))
         (sms (cdr (assq 'submessages msg))))
    (let loop ((i 0))
      (if (>= i (vector-length sms)) #f
          (let* ((sm (vector-ref sms i))
                 (w  (assq 'writer-id sm)))
            (if (and (eq? 'data (cdr (assq 'kind sm)))
                     w (= rtps-entityid-spdp-writer (cdr w)))
                (spdp--peer msg sm)
                (loop (+ i 1))))))))

;;; A locator parameter is only an address if its KIND says so: Fast DDS announces shared-memory
;;; locators (kind 16) in the same parameter, and reading one of those as IPv4 yields four bytes of
;;; a handle formatted as a dotted quad -- a plausible-looking address that routes nowhere.
(define (spdp--udpv4 v)
  (if (not v) #f
      (let ((l (pl-locator v)))
        (if (= rtps-locator-udpv4 (cdr (assq 'kind l)))
            (cons (pl-locator-ipv4 v) (cdr (assq 'port l)))
            #f))))

(define (spdp--peer msg sm)
  (let* ((flags (cdr (assq 'flags sm)))
         (gone? (= 1 (modulo (quotient flags 8) 2)))      ;;;!< K: the payload is the key, a dispose
         (pay   (rtps-data-payload sm))
         (ps    (if pay (pl-decode pay) '()))
         (guid  (pl-ref ps #x0050))
         (lease (pl-ref ps #x0002))
         (name  (pl-ref ps #x0062))
         (ud    (pl-ref ps #x002c))
         (bes   (pl-ref ps #x0058)))
    (list (cons 'guid-prefix (cdr (assq 'guid-prefix msg)))
          (cons 'key (rtps-prefix->string (cdr (assq 'guid-prefix msg))))
          (cons 'gone? gone?)
          (cons 'vendor (cdr (assq 'vendor msg)))
          (cons 'guid (if guid (pl-guid guid) #f))
          (cons 'lease (if lease (pl-duration lease) #f))
          (cons 'entity-name (if name (pl-string name) #f))
          (cons 'user-data (if ud (pl-string ud) #f))
          (cons 'builtin-endpoints (if bes (pl-u32 bes) #f))
          (cons 'metatraffic-unicast (spdp--udpv4 (pl-ref ps #x0032)))
          (cons 'metatraffic-multicast (spdp--udpv4 (pl-ref ps #x0033)))
          (cons 'default-unicast (spdp--udpv4 (pl-ref ps #x0031)))
          (cons 'parameters ps))))

;;; ---- the discovered-peer table and the lease -------------------------------------------------
;;; A LEASE IS WHY A CRASHED PEER DISAPPEARS.  Each announcement refreshes a deadline; nothing else
;;; does, so a peer that stops announcing ages out on its own stated duration rather than on a
;;; timeout we chose.  A dispose removes it at once.
;;;
;;; `now` IS PASSED IN RATHER THAN READ HERE, which is what makes the expiry testable: a clock read
;;; inside the function can only be tested by waiting, and a test that waits for a 20 second lease
;;; is a test nobody runs.
(define (rtps-peers p) (rtps-p-ref p 'peers))

(define (rtps-peer-ref p key)
  (let loop ((ps (rtps-p-ref p 'peers)))
    (cond ((null? ps) #f)
          ((string=? key (cdr (assq 'key (car ps)))) (car ps))
          (else (loop (cdr ps))))))

;;; -> 'added, 'refreshed, or 'removed for a dispose.  Our OWN announcement is ignored and reported
;;; as 'self: multicast loops back by default, so a participant hears itself, and a peer table that
;;; contains us would match our own writers against our own readers.
(define (rtps-peer-note! p peer now)
  (let* ((key (cdr (assq 'key peer)))
         (mine (rtps-prefix->string (rtps-p-ref p 'guid-prefix)))
         (have (rtps-peer-ref p key)))
    (cond
     ((string=? key mine) 'self)
     ((cdr (assq 'gone? peer))
      (if have (begin (rtps-p-set! p 'peers
                                   (let loop ((ps (rtps-p-ref p 'peers)) (acc '()))
                                     (cond ((null? ps) (reverse acc))
                                           ((string=? key (cdr (assq 'key (car ps)))) (loop (cdr ps) acc))
                                           (else (loop (cdr ps) (cons (car ps) acc))))))
                      'removed)
          'unknown))
     (have
      (set-cdr! (assq 'seen have) now)
      'refreshed)
     (else
      (rtps-p-set! p 'peers
                   (cons (append peer (list (cons 'seen now)
                                            (cons 'lease-seconds
                                                  (let ((l (cdr (assq 'lease peer))))
                                                    (if l (car l) (rtps-p-ref p 'lease))))))
                         (rtps-p-ref p 'peers)))
      'added))))

;;; -> the list of keys dropped, so a caller can report what left rather than diffing the table.
(define (rtps-peer-expire! p now)
  (let loop ((ps (rtps-p-ref p 'peers)) (keep '()) (gone '()))
    (if (null? ps)
        (begin (rtps-p-set! p 'peers (reverse keep)) (reverse gone))
        (let* ((pr (car ps))
               (dead? (> now (+ (cdr (assq 'seen pr)) (cdr (assq 'lease-seconds pr))))))
          (if dead?
              (loop (cdr ps) keep (cons (cdr (assq 'key pr)) gone))
              (loop (cdr ps) (cons pr keep) gone))))))

;;; ---- our own endpoints, and SEDP -------------------------------------------------------------
;;; THIS IS WHERE THE NAME MANGLING IS JOINED TO THE WIRE.  A caller names a ROS topic and type
;;; (`/scan`, `sensor_msgs/msg/Range`); what goes out is the DDS pair (`rt/scan`,
;;; `sensor_msgs::msg::dds_::Range_`).  Mangling at the boundary rather than at the call site is
;;; what stops half the tree carrying `rt/` by hand.
;;;
;;; THE RELIABILITY WE ANNOUNCE IS THE ENDPOINT'S OWN, because as of W3 both are real: a reliable
;;; writer keeps a bounded history and answers ACKNACKs out of it, and a reliable reader ACKNACKs
;;; what a HEARTBEAT tells it is missing.  DURABILITY stays VOLATILE -- we serve no late joiner.
;;; (Until W3 this announced BEST_EFFORT unconditionally and said so: announcing reliability while
;;; keeping no history is a promise a peer acts on by WAITING for repairs that never come.)
(define rtps-reliability-best-effort 1)          ;;;!< DDS ReliabilityQosPolicyKind, 1-based on the wire
(define rtps-reliability-reliable 2)
(define rtps-durability-volatile 0)

(define (rtps--reliability-value kind)
  (let ((b (make-bytevector 12 0)))
    (rtps--put-u32! b 0 kind)
    ;;; max_blocking_time, 100 ms as a Duration_t -- unused for BEST_EFFORT and still required to
    ;;; be a sane value, because a peer that matches on it compares what we sent, not what we meant.
    (rtps--put-u32! b 4 0)
    (rtps--put-u32! b 8 429496730)
    b))

;;; DataRepresentationQosPolicy is a sequence<short>: a count then the ids.  XCDR1 is id 0, and it
;;; is the only one [W1] encodes, so announcing anything else would advertise a payload we cannot
;;; produce.
(define (rtps--data-representation-value)
  (let ((b (make-bytevector 8 0)))
    (rtps--put-u32! b 0 1)
    (rtps--put-u16! b 4 0)
    b))

;;; (rtps-add-writer! P ROS-TOPIC ROS-TYPE [RELIABILITY [DEPTH]]) -> the endpoint.  Registered in
;;; the participant, because SEDP has to be able to re-announce every endpoint we hold when a new
;;; peer appears.  RELIABILITY is 'best-effort (the default) or 'reliable; DEPTH is how many samples
;;; the writer keeps for repair, which is the KEEP_LAST depth it is entitled to announce.
;;;
;;; THE HISTORY DEPTH IS THE WHOLE DIFFERENCE BETWEEN THE TWO MODES ON THE WRITING SIDE.  A
;;; best-effort writer forgets a sample the moment it is sent; a reliable one cannot, because an
;;; ACKNACK may ask for it.  A reliable writer with depth 0 would announce a promise it is
;;; structurally unable to keep.
(define rtps-default-history-depth 32)

;;; A fragment must fit one datagram: 1500 MTU - 28 (IP+UDP) - 20 (RTPS header) - 12 (INFO_TS)
;;; - 36 (the DATA_FRAG submessage header) leaves 1404, so 1344 is that with margin and is a
;;; multiple of 64.  A fragment size larger than the path MTU does not fail at the writer -- it
;;; fragments at the IP layer, where a single lost IP fragment costs the whole sample and RTPS
;;; cannot repair less than all of it.
(define rtps-default-fragment-size 1344)

(define (rtps--add-endpoint! p role topic type . opt)
  (let* ((key (rtps-p-ref p 'next-entity-key))
         (kind (if (eq? role 'writer) rtps-entitykind-writer-no-key rtps-entitykind-reader-no-key))
         (rel (if (pair? opt) (car opt) 'best-effort))
         (depth (if (and (pair? opt) (pair? (cdr opt))) (car (cdr opt)) rtps-default-history-depth))
         (ep (list (cons 'role role)
                   (cons 'ros-topic topic) (cons 'ros-type type)
                   (cons 'topic (ros-topic->dds topic)) (cons 'type (ros-type->dds type))
                   (cons 'entity-id (rtps-entity-id key kind))
                   (cons 'seq 0)
                   (cons 'reliability rel)
                   (cons 'depth depth)
                   (cons 'fragment-size rtps-default-fragment-size)
                   (cons 'history '())        ;;;!< writer: ((seq . payload) ...), newest first
                   (cons 'hb-count 0)         ;;;!< writer: the HEARTBEAT Count_t
                   (cons 'ack-count 0)        ;;;!< reader: the ACKNACK Count_t
                   (cons 'contiguous 0)       ;;;!< reader: highest seq with nothing missing below
                   (cons 'received '())       ;;;!< reader: seqs above `contiguous` that did arrive
                   (cons 'frags '())          ;;;!< reader: partial samples being reassembled
                   (cons 'matched '()))))     ;;;!< remote counterparts, keyed by their GUID hex
    (if (not (memq rel '(best-effort reliable)))
        (rtps--bad "reliability is 'best-effort or 'reliable" rel))
    (if (and (eq? rel 'reliable) (< depth 1))
        (rtps--bad "a reliable endpoint needs a history depth of at least 1" depth))
    (rtps-p-set! p 'next-entity-key (+ key 1))
    (rtps-p-set! p 'endpoints (append (rtps-p-ref p 'endpoints) (list ep)))
    ep))

(define (rtps-add-writer! p topic type . opt) (apply rtps--add-endpoint! p 'writer topic type opt))
(define (rtps-add-reader! p topic type . opt) (apply rtps--add-endpoint! p 'reader topic type opt))

(define (rtps-ep-set! ep k v)
  (let ((hit (assq k ep))) (if hit (set-cdr! hit v) (rtps--bad "no such endpoint field" k))))
(define (rtps-endpoints p) (rtps-p-ref p 'endpoints))
(define (rtps-ep-ref ep k)
  (let ((hit (assq k ep))) (if hit (cdr hit) (rtps--bad "no such endpoint field" k))))

;;; ---- the QoS a reader needs before it can run requested-vs-offered [P331] 4k ----------------
;;; A reader cannot complete requested-vs-offered against QoS it has not been told, so the whole
;;; block is announced -- liveliness, ownership, presentation, deadline, destination order, latency
;;; budget, lifespan -- at the DDS defaults a reference ROS 2 writer sends: deadline, lifespan and
;;; the liveliness lease all INFINITE, liveliness AUTOMATIC, ownership SHARED, presentation
;;; INSTANCE with neither coherent nor ordered access, destination order by reception timestamp,
;;; latency budget zero.  Announcing a default explicitly is not redundant here: it is the
;;; parameter's ABSENCE that a peer reacts to.
(define rtps-duration-infinite (cons #x7fffffff #xffffffff))
(define rtps-duration-zero     (cons 0 0))

(define (pl-duration-encode d)                 ;;;!< Duration_t: {int32 sec, uint32 nanosec}
  (let ((b (make-bytevector 8 0)))
    (rtps--put-u32! b 0 (car d))
    (rtps--put-u32! b 4 (cdr d))
    b))

(define (pl-liveliness-encode kind d)          ;;;!< {uint32 kind, Duration_t lease}
  (let ((b (make-bytevector 12 0)))
    (rtps--put-u32! b 0 kind)
    (rtps--put-u32! b 4 (car d))
    (rtps--put-u32! b 8 (cdr d))
    b))

(define (pl-presentation-encode scope coherent? ordered?)   ;;;!< {uint32 scope, octet, octet, pad}
  (let ((b (make-bytevector 8 0)))
    (rtps--put-u32! b 0 scope)
    (bytevector-u8-set! b 4 (if coherent? 1 0))
    (bytevector-u8-set! b 5 (if ordered? 1 0))
    b))

;;; The QoS parameters common to a reader and a writer, at their defaults.
(define (sedp--qos-defaults)
  (list (cons #x001b (pl-liveliness-encode 0 rtps-duration-infinite))  ;;;!< AUTOMATIC, infinite lease
        (cons #x001f (pl-u32-encode 0))                                ;;;!< ownership SHARED
        (cons #x0021 (pl-presentation-encode 0 #f #f))                 ;;;!< INSTANCE scope
        (cons #x0023 (pl-duration-encode rtps-duration-infinite))      ;;;!< deadline
        (cons #x0025 (pl-u32-encode 0))                                ;;;!< by reception timestamp
        (cons #x0027 (pl-duration-encode rtps-duration-zero))          ;;;!< latency budget
        (cons #x002b (pl-duration-encode rtps-duration-infinite))))    ;;;!< lifespan

;;; ---- the ROS 2 type hash (REP-2011) [P331] 4k ------------------------------------------------
;;; Every SEDP endpoint a ROS 2 Jazzy node announces carries, in USER_DATA (0x002c), the string
;;; `typehash=RIHS01_<64 hex>;`.  THE HASH IS A CONSTANT PER TYPE VERSION and is not computed here:
;;; REP-2011 defines it as a SHA-256 over a canonical type description, and each value below comes
;;; from a capture of a real announcement of that type.  A type absent from the table announces no
;;; USER_DATA at all, so an unknown type is not made worse by this.
;;;
;;; TO ADD A TYPE: capture one real announcement of it and take the string, or implement REP-2011's
;;; hashing.  Do NOT invent a value -- a WRONG hash asserts a type compatibility that may not hold.
;;; THE MAXIMUM SERIALIZED SIZE PER TYPE comes from a reference announcement the same way.
;;; `Float32_` is 8: a four-byte CDR encapsulation header plus four bytes of datum.
(define rtps-type-max-sizes
  '(("std_msgs::msg::dds_::Float32_" . 8)))

(define rtps-type-hashes
  '(("std_msgs::msg::dds_::Float32_"
     . "RIHS01_7170d3d8f841f7be3172ce5f4f59f3a4d7f63b0447e8b33327601ad64d83d6e2")
    ;;; Twist, for the REVERSE direction.  A reader with no type hash announces `INVALID` to the
    ;;; peer, which is the same condition that stopped our WRITER being matched until Float32 got
    ;;; its hash -- and it is why `ros2 topic pub` reported "Waiting for at least 1 matching
    ;;; subscription" while the forward direction had started working.  Read from a capture of a
    ;;; real `rt/ref_twist` announcement, paired to the type BY FRAME (991) rather than by eye,
    ;;; because this file has already been burned once by reading a value out of the wrong frame.
    ("geometry_msgs::msg::dds_::Twist_"
     . "RIHS01_9c45bf16fe0983d80e3cfe750d6835843d265a9a6c46bd2e609fcddde6fb8d2a")))

;;; A CDR sequence<octet>: a 4-byte count then the bytes, padded to a 4-byte boundary.  NOT a string
;;; -- there is no trailing NUL, and the real announcement's count is 81 for a 81-character payload.
;;; A literal byte sequence, for a policy value copied verbatim from a reference capture.
(define (rtps--bytes lst)
  (let ((b (make-bytevector (length lst) 0)))
    (let loop ((l lst) (i 0))
      (if (pair? l) (begin (bytevector-u8-set! b i (car l)) (loop (cdr l) (+ i 1)))))
    b))

(define (pl-octets-encode bv)
  (let* ((n   (bytevector-length bv))
         (pad (modulo (- 4 (modulo n 4)) 4))
         (b   (make-bytevector (+ 4 n pad) 0)))
    (rtps--put-u32! b 0 n)
    (bytevector-copy! b 4 bv 0 n)
    b))

(define (sedp--type-hash-param ep)
  (let ((h (assoc (rtps-ep-ref ep 'type) rtps-type-hashes)))
    (if (not h) '()
        (list (cons #x002c
                    (pl-octets-encode
                     (string->utf8 (string-append "typehash=" (cdr h) ";"))))))))

(define (sedp-parameters p ep)
  (let ((prefix (rtps-p-ref p 'guid-prefix))
        (domain (rtps-p-ref p 'domain))
        (index  (rtps-p-ref p 'index))
        (ip     (rtps-p-ref p 'ip))
        (reader? (eq? 'reader (rtps-ep-ref ep 'role))))
    (append
     (list (cons #x005a (pl-guid-encode prefix (rtps-ep-ref ep 'entity-id)))
           (cons #x0050 (pl-guid-encode prefix rtps-entityid-participant))
           (cons #x0005 (pl-string-encode (rtps-ep-ref ep 'topic)))
           (cons #x0007 (pl-string-encode (rtps-ep-ref ep 'type)))
           (cons #x002f (pl-locator-udpv4-encode ip (rtps-port 'user-unicast domain index)))
           (cons #x001a (rtps--reliability-value
                         (if (eq? 'reliable (rtps-ep-ref ep 'reliability))
                             rtps-reliability-reliable rtps-reliability-best-effort)))
           (cons #x001d (pl-u32-encode rtps-durability-volatile))
           (cons #x0073 (rtps--data-representation-value)))
     (sedp--qos-defaults)
     (sedp--type-hash-param ep)
     ;;; ---- the rest of what a real announcement carries [P331] 4k -----------------------------
     ;;; Five parameters whose encoding is unambiguous, at the lengths a reference capture gives:
     ;;; PROTOCOL_VERSION 4, VENDOR_ID 4, KEY_HASH 16, GROUP_DATA 4, TOPIC_DATA 4.
     ;;;
     ;;; KEY_HASH ON AN ENDPOINT ANNOUNCEMENT IS THE ENDPOINT'S OWN GUID.  An SEDP sample is KEYED
     ;;; by the endpoint it describes, so the key hash is that 16-byte GUID -- prefix plus entity --
     ;;; and not a hash of anything.  A peer that keys its endpoint table on it cannot table an
     ;;; announcement omitting it.
     ;;;
     ;;; GROUP_DATA and TOPIC_DATA are announced EMPTY, as a reference writer does: a 4-byte
     ;;; sequence<octet> of length zero.  Announcing a parameter as empty is not the same as
     ;;; omitting it.
     (list (cons #x0015 (pl-protocol-version-encode rtps-protocol-version))
           (cons #x0016 (pl-vendor-encode rtps-vendor-id))
           (cons #x0070 (pl-guid-encode prefix (rtps-ep-ref ep 'entity-id)))
           (cons #x002d (pl-octets-encode (make-bytevector 0 0)))
           (cons #x002e (pl-octets-encode (make-bytevector 0 0))))
     ;;; ---- the last four standard parameters a real announcement carries [P331] 4k -----------
     ;;; Emitted BYTE FOR BYTE from a reference announcement, because these are type-independent
     ;;; policy defaults and copying them exactly is safer than re-deriving a struct layout:
     ;;; DURABILITY_SERVICE is 28 bytes, and TYPE_CONSISTENCY's 8 bytes do not parse cleanly as
     ;;; "uint32 kind then five booleans", so a derivation here would be a guess.
     ;;;
     ;;;   0x001e  cleanup delay 0, KEEP_LAST, depth 1, the three limits UNLIMITED
     ;;;   0x0029  empty partition sequence
     ;;;   0x0074  kind 1 (ALLOW_TYPE_COERCION) and its flags, as the reference sends them
     (list (cons #x001e (rtps--bytes '(#x00 #x00 #x00 #x00 #x00 #x00 #x00 #x00 #x00 #x00 #x00 #x00
                                       #x01 #x00 #x00 #x00 #xff #xff #xff #xff #xff #xff #xff #xff
                                       #xff #xff #xff #xff)))
           (cons #x0029 (pl-u32-encode 0))
           (cons #x0004 (pl-duration-encode rtps-duration-zero)))
     ;;; TYPE_MAX_SIZE_SERIALIZED is TYPE-DEPENDENT and is therefore announced only for a type whose
     ;;; size is known: the reference sends 8 for `Float32_`, which is the four-byte encapsulation
     ;;; header plus four bytes of datum -- i.e. exactly the payload `cdr-encode` produces.  An
     ;;; unknown type announces nothing rather than a guess, because a WRONG maximum is a claim about
     ;;; the type that a peer may enforce.
     (let ((ms (assoc (rtps-ep-ref ep 'type) rtps-type-max-sizes)))
       (if ms (list (cons #x0060 (pl-u32-encode (cdr ms)))) '()))
     ;;; eProsima's VENDOR-SPECIFIC `0x8007`, COPIED rather than interpreted.  It is the 27th and
     ;;; last parameter a real Fast DDS publication announcement carries that we did not, and its
     ;;; value in the reference is four bytes, `01000000`.  UNDOCUMENTED IS NOT UNKNOWABLE: an
     ;;; earlier note in this file called the remaining differences "proprietary, so guessing them is
     ;;; not engineering" and then stopped -- but nothing here is being guessed, the bytes are being
     ;;; read off a working writer, exactly as DURABILITY_SERVICE and TYPE_CONSISTENCY were.
     ;;;
     ;;; A vendor id of `0f.0f` sending eProsima's own parameter is a little odd, and if it turns out
     ;;; to be keyed to their vendor id this will be inert rather than harmful -- the announcement is
     ;;; a parameter LIST and an unrecognised pid is skipped by a conforming reader.
     (list (cons #x8007 (rtps--bytes '(#x01 #x00 #x00 #x00))))
     ;;; A READER SAYS WHETHER IT WANTS inlineQos AND A WRITER DOES NOT -- and the suite was RIGHT
     ;;; about this while I was wrong.  I read `0x0043` out of a reference announcement and concluded
     ;;; a writer sends it too; that frame was `0x000004c2`, the SEDP SUBSCRIPTIONS writer, so the
     ;;; parameter I saw belonged to a READER.  The real PUBLICATION announcement (`0x000003c2`,
     ;;; frame 373) carries NO `0x0043` and no `0x0074` either.  Check which SEDP writer a frame came
     ;;; from before reading a writer's behaviour out of it.
     ;;; A READER ANNOUNCES EXPECTS_INLINE_QOS **AND** TYPE_CONSISTENCY, and a WRITER neither.  Both
     ;;; halves are measured, from the two reference frames of the SAME topic:
     ;;;   subscription (0x000004c2, frame 111) : has 0x0043 and 0x0074, no 0x0004/0x0060
     ;;;   publication  (0x000003c2, frame 373) : has 0x0004 and 0x0060, neither 0x0043 nor 0x0074
     ;;;
     ;;; `0x0074` WAS ADDED, REVERTED, AND IS BACK -- deliberately, and the history matters.  It was
     ;;; reverted on an A/B that showed 0,0,0 with it and 73 without; then reverting it ALSO measured
     ;;; 0,0,0, which proved that A/B confounded by the general intermittency rather than by this
     ;;; parameter.  With the reason for removing it refuted and the reference carrying it, it goes
     ;;; back.  The eight bytes are the reference's own.
     (if reader?
         (list (cons #x0043 (pl-u32-encode 0))
               (cons #x0074 (rtps--bytes '(#x01 #x00 #x01 #x01 #x00 #x00 #x00 #x00))))
         '()))))

;;; The builtin writer an announcement comes FROM, and the builtin reader it is addressed TO, differ
;;; between a publication and a subscription -- a peer demultiplexes on exactly these, so getting
;;; the pair the wrong way round announces a reader into the publications topic and is discovered as
;;; nothing at all.
(define (sedp--writer-of ep)
  (if (eq? 'writer (rtps-ep-ref ep 'role)) rtps-entityid-sedp-pub-writer rtps-entityid-sedp-sub-writer))
(define (sedp--reader-of ep)
  (if (eq? 'writer (rtps-ep-ref ep 'role)) rtps-entityid-sedp-pub-reader rtps-entityid-sedp-sub-reader))

;;; THE SEDP WRITER HAS ITS OWN SEQUENCE SPACE, SHARED BY EVERY ENDPOINT IT ANNOUNCES -- it is ONE
;;; writer, not one per endpoint.  This used the ENDPOINT's sequence number, so the first two
;;; endpoints a participant announced both went out as seq 1 from builtin writer 0x...3c2: a peer
;;; accepts the first and DISCARDS THE SECOND AS A DUPLICATE, and the symptom is a participant whose
;;; second topic simply never appears.  One endpoint hides it completely, which is why every test up
;;; to this point passed.
;;;
;;; AND IT IS RELIABLE, so the announcements are kept: a peer's SEDP reader will ACKNACK for one it
;;; missed, and a writer with no history answers nothing -- leaving an endpoint undiscovered for as
;;; long as the participant lives.
(define (rtps--builtin-out p wid)
  (let ((hit (assv wid (rtps-p-ref p 'builtin-out))))
    (if hit (cdr hit)
        (let ((st (list (cons 'seq 0) (cons 'history '()) (cons 'depth 64)
                        (cons 'reliability 'reliable) (cons 'entity-id wid) (cons 'role 'writer)
                        (cons 'hb-count 0) (cons 'matched '()))))
          (rtps-p-set! p 'builtin-out (cons (cons wid st) (rtps-p-ref p 'builtin-out)))
          st))))

(define (sedp--emit p ep dest-prefix payload kind)
  (let* ((wid (sedp--writer-of ep))
         (st  (rtps--builtin-out p wid))
         (seq (rtps--next-seq! st)))
    (rtps-history-add! st seq payload)
    (rtps-message (rtps-p-ref p 'guid-prefix)
                  (list (rtps-info-ts (rtps-now))
                        (rtps-info-dst dest-prefix)
                        (rtps-data-out (sedp--reader-of ep) wid seq payload kind)))))

;;; SEDP IS ADDRESSED, so it carries INFO_DST: it goes unicast to one peer's metatraffic locator in
;;; answer to that peer's announcement, not to the discovery group.  `dest-prefix` is that peer's.
(define (sedp-announce p ep dest-prefix)
  (sedp--emit p ep dest-prefix (pl-encode (sedp-parameters p ep)) 'sample))

(define (sedp-dispose p ep dest-prefix)
  (sedp--emit p ep dest-prefix
              (pl-encode (list (cons #x005a (pl-guid-encode (rtps-p-ref p 'guid-prefix)
                                                            (rtps-ep-ref ep 'entity-id)))))
              'key))

;;; (rtps-builtin-heartbeat P WID DEST-PREFIX) -> a HEARTBEAT for one of OUR builtin writers, so a
;;; peer that missed an announcement learns there is something to ask for.
(define (rtps-builtin-heartbeat p wid dest-prefix)
  (rtps-heartbeat p (rtps--builtin-out p wid) dest-prefix))

;;; ---- a user sample ---------------------------------------------------------------------------
;;; (rtps-sample P EP PAYLOAD) -> a datagram.  PAYLOAD is whatever [W1] produced for the topic's
;;; type -- `(cdr-encode "sensor_msgs/msg/Range" alist)` -- so this is the join between the codec and
;;; the framing, and it adds no encoding of its own.
;;;
;;; THE READER ID IS ENTITYID_UNKNOWN, which is how a writer says "any matched reader".  Naming one
;;; reader instead would deliver to that reader only, which is correct for a reliable repair and
;;; wrong for a best-effort write to a topic several nodes subscribe to.
(define (rtps-sample p ep payload)
  (if (not (eq? 'writer (rtps-ep-ref ep 'role)))
      (rtps--bad "only a writer sends a sample" (rtps-ep-ref ep 'ros-topic)))
  (let ((seq (+ 1 (rtps-ep-ref ep 'seq))))
    (set-cdr! (assq 'seq ep) seq)
    (rtps-message (rtps-p-ref p 'guid-prefix)
                  (list (rtps-info-ts (rtps-now))
                        (rtps-data-out #x00000000 (rtps-ep-ref ep 'entity-id) seq payload)))))

;;; ---- putting it on the wire ------------------------------------------------------------------
;;; THE JOIN HAPPENS AT OPEN, BEFORE ANYTHING IS READ, and that ordering is a requirement rather
;;; than tidiness: on the ESP32 `socket-option!` joins a group by RE-BINDING the port, which
;;; discards whatever is already queued, so a join after the first read silently drops datagrams.
(define (rtps-open-discovery p)
  (let ((sock (open-udp-port (rtps-port 'metatraffic-multicast (rtps-p-ref p 'domain)))))
    (if (not sock) (rtps--bad "could not bind the metatraffic multicast port"
                              (rtps-port 'metatraffic-multicast (rtps-p-ref p 'domain))))
    (udp-join-group! sock rtps-discovery-group)
    sock))

;;; Our own metatraffic UNICAST port: where a peer sends its SEDP and its reliability traffic, named
;;; by the locator our SPDP announces.  A participant that announces the port and does not bind it
;;; is discovered and then unreachable for everything after discovery.
(define (rtps-open-metatraffic-unicast p)
  (let ((sock (open-udp-port (rtps-port 'metatraffic-unicast (rtps-p-ref p 'domain)
                                        (rtps-p-ref p 'index)))))
    (if (not sock) (rtps--bad "could not bind the metatraffic unicast port"
                              (rtps-port 'metatraffic-unicast (rtps-p-ref p 'domain)
                                         (rtps-p-ref p 'index))))
    sock))

(define (rtps-open-user-unicast p)
  (let ((sock (open-udp-port (rtps-port 'user-unicast (rtps-p-ref p 'domain) (rtps-p-ref p 'index)))))
    (if (not sock) (rtps--bad "could not bind the user unicast port"
                              (rtps-port 'user-unicast (rtps-p-ref p 'domain) (rtps-p-ref p 'index))))
    sock))

(define (rtps-send-group p sock dg)
  (udp-send sock rtps-discovery-group (rtps-port 'metatraffic-multicast (rtps-p-ref p 'domain)) dg))

(define (rtps-send-to sock host port dg) (udp-send sock host port dg))

;;; (rtps-poll P SOCK NOW [TIMEOUT-MS]) -> what the one datagram read was, as
;;;   ('nothing) | ('self) | ('added KEY PEER) | ('refreshed KEY PEER) | ('removed KEY PEER)
;;;   | ('other DATAGRAM)
;;; 'other is the honest answer for SEDP, HEARTBEATs and everything else that shares the port: it
;;; hands the bytes back rather than dropping them, so a caller that grows past discovery does not
;;; have to re-open the socket to see them.
;;; THE BUFFER IS A WHOLE DATAGRAM, NOT A GUESS AT ONE.  A UDP read that is shorter than the
;;; datagram TRUNCATES it, and a truncated RTPS datagram is not a short one -- it is a MALFORMED one:
;;; the decoder runs off the end of a submessage and raises "buffer ends inside this field".  So an
;;; undersized buffer presents as a peer sending corrupt datagrams, on exactly the largest and most
;;; interesting ones.  Measured: a captured Fast DDS SEDP announcement reaches 2856 bytes, so 2048
;;; silently destroyed the announcements this participant most needed to read.
(define rtps-datagram-max 65535)

(define (rtps-poll p sock now . opt)
  (let* ((ms (if (pair? opt) (car opt) 0))
         (got (udp-recv-from sock rtps-datagram-max ms)))
    (if (not got) (list 'nothing)
        (let* ((dg (car got))
               (peer (guard (e (#t #f)) (spdp-read dg))))
          (if (not peer) (list 'other dg)
              (let ((what (rtps-peer-note! p peer now)))
                (if (eq? 'self what) (list 'self)
                    (list what (cdr (assq 'key peer)) peer))))))))

;;; ---- [P331] W3: the reliable protocol, large samples, and services ---------------------------
;;; BEST-EFFORT IS A PROMISE YOU CANNOT BREAK AND RELIABLE IS ONE YOU CAN.  Announcing RELIABLE in
;;; SEDP commits this participant to answering every ACKNACK out of a history it actually keeps; a
;;; participant that announces it and does not answer is worse than a best-effort one, because the
;;; peer WAITS for repairs that never come instead of moving on.  Everything below exists so the
;;; announcement can be true.

;;; ---- a SequenceNumberSet (RTPS 9.4.2.6) ------------------------------------------------------
;;; bitmapBase, then numBits, then ceil(numBits/32) 32-bit words.
;;;
;;; THE BIT ORDER IS MSB-FIRST WITHIN EACH WORD, and that is the trap.  Element i of the set is bit
;;; (31 - i mod 32) of word (i / 32), so the natural `1 << (i mod 32)` is reversed inside every
;;; word -- and the result is still a perfectly well-formed set, naming entirely different sequence
;;; numbers.  Nothing complains: a writer resends the wrong samples and a reader asks for them.
;;;
;;; THE SPEC CAPS numBits AT 256, so a set spans at most 256 sequence numbers.  That is a real limit
;;; on how far behind a reader may fall before a single ACKNACK can no longer express it, not a
;;; buffer size to raise.
(define rtps-seqset-max-bits 256)

(define (rtps--seqset-bits nums base)
  (if (null? nums) 0
      (let loop ((ns nums) (hi 0))
        (if (null? ns) (+ hi 1) (loop (cdr ns) (max hi (- (car ns) base)))))))

(define (rtps--seqset-size nums base)
  (+ 12 (* 4 (quotient (+ (rtps--seqset-bits nums base) 31) 32))))

(define (rtps--put-seqset! bv at base nums)
  (let* ((bits (rtps--seqset-bits nums base))
         (words (quotient (+ bits 31) 32)))
    (if (> bits rtps-seqset-max-bits)
        (rtps--bad "a SequenceNumberSet spans at most 256 sequence numbers" base bits))
    (let loop ((ns nums))
      (if (pair? ns)
          (begin (if (< (car ns) base)
                     (rtps--bad "a SequenceNumberSet cannot name a number below its base"
                                base (car ns)))
                 (loop (cdr ns)))))
    (rtps--put-seq! bv at base)
    (rtps--put-u32! bv (+ at 8) bits)
    (for-each (lambda (n)
                (let* ((i (- n base)) (w (quotient i 32)) (b (modulo i 32))
                       (off (+ at 12 (* 4 w))))
                  (rtps--put-u32! bv off (+ (rtps--u32 bv off #t) (expt 2 (- 31 b))))))
              nums)
    (+ 12 (* 4 words))))

;;; -> (BASE . (the sequence numbers whose bit is SET))
;;; In an ACKNACK a SET bit means NOT RECEIVED -- a request, not an acknowledgement.  The
;;; submessage's name says the opposite of what its bits mean, which is why this returns the set
;;; rather than a count.
(define (rtps-seqset-read body at le?)
  (let* ((base (rtps--seq body at le?))
         (bits (rtps--u32 body (+ at 8) le?)))
    (if (> bits rtps-seqset-max-bits)
        (rtps--bad "a SequenceNumberSet claims more than 256 bits" base bits))
    (rtps--need body at (+ 12 (* 4 (quotient (+ bits 31) 32))) "SequenceNumberSet")
    (cons base
          (let loop ((i 0) (acc '()))
            (if (>= i bits) (reverse acc)
                (let ((word (rtps--u32 body (+ at 12 (* 4 (quotient i 32))) le?)))
                  (loop (+ i 1)
                        (if (odd? (quotient word (expt 2 (- 31 (modulo i 32)))))
                            (cons (+ base i) acc) acc))))))))

;;; ---- the reliability submessages, written ----------------------------------------------------
(define rtps-flag-final #x02)        ;;;!< F on a HEARTBEAT or ACKNACK: no response is required
(define rtps-flag-liveliness #x04)   ;;;!< L on a HEARTBEAT

;;; A HEARTBEAT says "I hold firstSN..lastSN".  It is what makes loss DETECTABLE: without it a
;;; reader that never receives sample 5 has no way to learn that 5 existed.
(define (rtps-heartbeat-out reader writer first-seq last-seq count . opt)
  (let ((b (make-bytevector 28 0)))
    (rtps--put-u32-be! b 0 reader)
    (rtps--put-u32-be! b 4 writer)
    (rtps--put-seq! b 8 first-seq)
    (rtps--put-seq! b 16 last-seq)
    (rtps--put-u32! b 24 count)
    (rtps-submessage-out 7 (+ rtps-flag-endian (if (memq 'final opt) rtps-flag-final 0)) b)))

(define (rtps-acknack-out reader writer base missing count . opt)
  (let* ((n (rtps--seqset-size missing base))
         (b (make-bytevector (+ 8 n 4) 0)))
    (rtps--put-u32-be! b 0 reader)
    (rtps--put-u32-be! b 4 writer)
    (rtps--put-seqset! b 8 base missing)
    (rtps--put-u32! b (+ 8 n) count)
    (rtps-submessage-out 6 (+ rtps-flag-endian (if (memq 'final opt) rtps-flag-final 0)) b)))

;;; A GAP says "these sequence numbers will never arrive".  Without it a reader asks for a discarded
;;; sample forever and never advances -- so this is the submessage that makes a BOUNDED history
;;; compatible with a reliable reader, rather than a promise the writer cannot keep.
(define (rtps-gap-out reader writer gap-start gap-end)
  (let* ((base (+ gap-end 1))
         (n (rtps--seqset-size '() base))
         (b (make-bytevector (+ 16 n) 0)))
    (if (< gap-end gap-start) (rtps--bad "a GAP cannot end before it starts" gap-start gap-end))
    (rtps--put-u32-be! b 0 reader)
    (rtps--put-u32-be! b 4 writer)
    (rtps--put-seq! b 8 gap-start)
    (rtps--put-seqset! b 16 base '())
    (rtps-submessage-out 8 rtps-flag-endian b)))

;;; octetsToInlineQos for a DATA_FRAG is 28, not 16: readerId(4) writerId(4) writerSN(8)
;;; fragmentStartingNum(4) fragmentsInSubmessage(2) fragmentSize(2) sampleSize(4).  Writing DATA's
;;; 16 here puts the payload 12 bytes early and every fragment is silently misplaced.  [B1266]
(define (rtps-data-frag-out reader writer seq frag-start frags-in-sm frag-size sample-size payload)
  (let* ((n (bytevector-length payload))
         (b (make-bytevector (+ 32 n) 0)))
    (rtps--put-u16! b 0 0)
    (rtps--put-u16! b 2 28)
    (rtps--put-u32-be! b 4 reader)
    (rtps--put-u32-be! b 8 writer)
    (rtps--put-seq! b 12 seq)
    (rtps--put-u32! b 20 frag-start)
    (rtps--put-u16! b 24 frags-in-sm)
    (rtps--put-u16! b 26 frag-size)
    (rtps--put-u32! b 28 sample-size)
    (if (> n 0) (bytevector-copy! b 32 payload 0 n))
    (rtps-submessage-out 22 rtps-flag-endian b)))

;;; ---- the writer's side of reliability --------------------------------------------------------
(define (rtps--take l n)
  (let loop ((xs l) (i 0) (acc '()))
    (if (or (null? xs) (>= i n)) (reverse acc) (loop (cdr xs) (+ i 1) (cons (car xs) acc)))))

(define (rtps--next-seq! ep)
  (let ((n (+ 1 (rtps-ep-ref ep 'seq)))) (rtps-ep-set! ep 'seq n) n))

;;; The history is bounded by the announced depth, so it DROPS the oldest.  A reader that asks for a
;;; dropped sample gets a GAP, not silence -- see `rtps-on-acknack`.
(define (rtps-history-add! ep seq payload)
  (rtps-ep-set! ep 'history
                (rtps--take (cons (cons seq payload) (rtps-ep-ref ep 'history))
                            (rtps-ep-ref ep 'depth)))
  seq)

(define (rtps-history-ref ep seq)
  (let ((hit (assv seq (rtps-ep-ref ep 'history)))) (if hit (cdr hit) #f)))

(define (rtps-history-count ep) (length (rtps-ep-ref ep 'history)))

;;; The lowest sequence number still repairable.  With an EMPTY history it is last+1, which is how
;;; RTPS 8.3.7.5 says a writer with nothing to offer announces itself -- firstSN > lastSN.  Writing
;;; 1 there instead would claim every sample since the beginning is still available.
(define (rtps-history-first ep)
  (let loop ((h (rtps-ep-ref ep 'history)) (lo #f))
    (cond ((null? h) (if lo lo (+ 1 (rtps-ep-ref ep 'seq))))
          (else (loop (cdr h) (if (or (not lo) (< (car (car h)) lo)) (car (car h)) lo))))))

;;; ---- writing a sample, fragmenting it when it does not fit -----------------------------------
;;; INFO_DST NAMES THE DESTINATION PARTICIPANT, and omitting it from USER data was an internal
;;; inconsistency: our BUILTIN traffic has always sent it (216 of them in one capture, via
;;; `rtps-heartbeat`) and our user samples never did.  A real ROS user datagram is
;;; INFO_DST, INFO_TS, DATA; ours was INFO_TS, DATA.  It matters because a reader's full GUID is
;;; PREFIX + ENTITY and an entity id is unique only WITHIN a participant, so a DATA that names only
;;; the entity leaves the receiver to supply the prefix from context.  Passing #f sends no INFO_DST,
;;; which is the previous behaviour and what `rtps-write` still does.
(define (rtps--data-datagram p ep seq payload . opt)
  (let ((reader (if (pair? opt) (car opt) #x00000000))
        (dest   (if (and (pair? opt) (pair? (cdr opt))) (car (cdr opt)) #f)))
    (rtps-message (rtps-p-ref p 'guid-prefix)
                  (append (if dest (list (rtps-info-dst dest)) '())
                          (list (rtps-info-ts (rtps-now))
                                (rtps-data-out reader (rtps-ep-ref ep 'entity-id) seq payload))))))

;;; (rtps-write P EP PAYLOAD) -> a LIST of datagrams, and the sequence number they all carry.
;;; One DATA when the payload fits a datagram; otherwise N DATA_FRAGs, all under ONE sequence
;;; number, because a fragmented sample is one sample.
;;;
;;; EVERY FRAGMENT BUT THE LAST MUST BE EXACTLY fragmentSize (RTPS 8.3.7.3) -- a receiver computes
;;; each fragment's offset as (num-1)*fragmentSize rather than accumulating what it was sent, so a
;;; short fragment in the middle silently shifts the whole remainder of the sample.
;;; (rtps--datagrams P EP SEQ PAYLOAD READER) -> the datagram list for ONE sample, addressed to
;;; READER.  Split out of `rtps-write` so a sample can be addressed to a PARTICULAR remote reader
;;; rather than to ENTITYID_UNKNOWN.
;;;
;;; WHY IT MATTERS, measured 2026-12-09 against a captured reference exchange.  A real Fast DDS
;;; writer addresses the specific matched reader -- `wrEntityId 0x00000703 -> rdEntityId 0x00000704`
;;; -- while we sent `rdEntityId 0x00000000`.  ENTITYID_UNKNOWN is LEGAL (RTPS 8.3.7.2: the Data then
;;; applies to all Readers of the matched Writer), so this is not a conformance fix; it is the only
;;; field in which our DATA differed from a known-working one.  It also means the datagram must be
;;; built PER REMOTE, which is why `rtps-publish` below allocates the sequence number itself instead
;;; of letting `rtps-write` do it: one sample keeps ONE sequence number across every reader it goes to.
(define (rtps--datagrams p ep seq payload reader . opt)
  (let* ((total (bytevector-length payload))
         (dest  (if (pair? opt) (car opt) #f))
         (fsz   (rtps-ep-ref ep 'fragment-size)))
    (if (<= total fsz)
        (list (rtps--data-datagram p ep seq payload reader dest))
        (let ((n (quotient (+ total fsz -1) fsz)))
          (let loop ((i 1) (acc '()))
            (if (> i n) (reverse acc)
                (let* ((at (* (- i 1) fsz))
                       (len (min fsz (- total at)))
                       (piece (bytevector-copy payload at (+ at len))))
                  (loop (+ i 1)
                        (cons (rtps-message
                               (rtps-p-ref p 'guid-prefix)
                               (append (if dest (list (rtps-info-dst dest)) '())
                                       (list (rtps-info-ts (rtps-now))
                                             (rtps-data-frag-out reader (rtps-ep-ref ep 'entity-id)
                                                                 seq i 1 fsz total piece))))
                              acc)))))))))

(define (rtps-write p ep payload)
  (if (not (eq? 'writer (rtps-ep-ref ep 'role)))
      (rtps--bad "only a writer writes" (rtps-ep-ref ep 'ros-topic)))
  (let ((seq (rtps--next-seq! ep)))
    (if (eq? 'reliable (rtps-ep-ref ep 'reliability)) (rtps-history-add! ep seq payload))
    (cons seq (rtps--datagrams p ep seq payload #x00000000))))

;;; (rtps-heartbeat P EP DEST-PREFIX) -> a datagram.  Addressed, because a HEARTBEAT asks a
;;; PARTICULAR reader to respond; broadcasting one invites every reader to ACKNACK at once.
(define (rtps-heartbeat p ep dest-prefix . opt)
  (let ((cnt (+ 1 (rtps-ep-ref ep 'hb-count))))
    (rtps-ep-set! ep 'hb-count cnt)
    (rtps-message (rtps-p-ref p 'guid-prefix)
                  (list (rtps-info-dst dest-prefix)
                        (apply rtps-heartbeat-out
                               (append (list #x00000000 (rtps-ep-ref ep 'entity-id)
                                             (rtps-history-first ep) (rtps-ep-ref ep 'seq) cnt)
                                       opt))))))

;;; (rtps-on-acknack P EP SM DEST-PREFIX) -> a list of datagrams to send back.
;;; A resend for every requested sample we still hold, and ONE GAP covering the requested samples we
;;; no longer do.  The GAP is the part that is easy to leave out and the part that makes a bounded
;;; history correct: without it a reader asks for a dropped sample forever and never advances, which
;;; presents as a subscriber that stops receiving rather than as an error.
(define (rtps-on-acknack p ep sm dest-prefix)
  (if (not (eq? 'reliable (rtps-ep-ref ep 'reliability))) '()
      (let* ((body (cdr (assq 'body sm)))
             (le?  (cdr (assq 'little-endian? sm)))
             (req  (cdr (rtps-seqset-read body 8 le?)))
             (prefix (rtps-p-ref p 'guid-prefix)))
        (let loop ((ns req) (sends '()) (lost '()))
          (if (pair? ns)
              (let ((pay (rtps-history-ref ep (car ns))))
                (if pay
                    (loop (cdr ns)
                          (cons (rtps-message prefix
                                              (list (rtps-info-ts (rtps-now))
                                                    (rtps-info-dst dest-prefix)
                                                    (rtps-data-out (cdr (assq 'reader-id sm))
                                                                   (rtps-ep-ref ep 'entity-id)
                                                                   (car ns) pay)))
                                sends)
                          lost)
                    (loop (cdr ns) sends (cons (car ns) lost))))
              ;;; the lost ones are contiguous in practice (the history drops the oldest first), so
              ;;; one GAP spanning min..max is both correct and what a peer expects to see
              (reverse (if (null? lost) sends
                           (cons (rtps-message prefix
                                               (list (rtps-info-dst dest-prefix)
                                                     (rtps-gap-out (cdr (assq 'reader-id sm))
                                                                   (rtps-ep-ref ep 'entity-id)
                                                                   (apply min lost) (apply max lost))))
                                 sends))))))))

;;; ---- the reader's side of reliability --------------------------------------------------------
(define (rtps--remove x l)
  (let loop ((xs l) (acc '()))
    (cond ((null? xs) (reverse acc))
          ((eqv? x (car xs)) (loop (cdr xs) acc))
          (else (loop (cdr xs) (cons (car xs) acc))))))

;;; -> 'new, or 'duplicate for a sample we already have (a repair that crossed the original).
;;; `contiguous` advances as far as the out-of-order set allows, which is what lets `received` stay
;;; SHORT: once a hole fills, every number above it folds into the watermark and leaves the list.
(define (rtps-reader-note! ep seq)
  (if (or (<= seq (rtps-ep-ref ep 'contiguous)) (memv seq (rtps-ep-ref ep 'received)))
      'duplicate
      (begin
        (rtps-ep-set! ep 'received (cons seq (rtps-ep-ref ep 'received)))
        (let loop ()
          (let ((nxt (+ 1 (rtps-ep-ref ep 'contiguous))))
            (if (memv nxt (rtps-ep-ref ep 'received))
                (begin (rtps-ep-set! ep 'contiguous nxt)
                       (rtps-ep-set! ep 'received (rtps--remove nxt (rtps-ep-ref ep 'received)))
                       (loop)))))
        'new)))

(define (rtps-reader-missing ep upto)
  (let loop ((n (+ 1 (rtps-ep-ref ep 'contiguous))) (acc '()))
    (if (> n upto) (reverse acc)
        (loop (+ n 1) (if (memv n (rtps-ep-ref ep 'received)) acc (cons n acc))))))

;;; (rtps-on-heartbeat P EP SM DEST-PREFIX) -> an ACKNACK datagram, or #f for a best-effort reader.
;;;
;;; A READER MUST GIVE UP ON WHAT THE WRITER NO LONGER HOLDS.  If the HEARTBEAT's firstSN is above
;;; our watermark, those samples are gone for good; asking again would stall this reader forever,
;;; so the watermark jumps to firstSN-1 and the loss is accepted.  That is the reader-side half of
;;; the bounded history, and skipping it is how "reliable" becomes "stuck".
(define (rtps-on-heartbeat p ep sm dest-prefix)
  (if (not (eq? 'reliable (rtps-ep-ref ep 'reliability))) #f
      (let ((first (cdr (assq 'first-seq sm)))
            (last  (cdr (assq 'last-seq sm))))
        (if (> first (+ 1 (rtps-ep-ref ep 'contiguous)))
            (begin (rtps-ep-set! ep 'contiguous (- first 1))
                   (let loop ((rs (rtps-ep-ref ep 'received)))
                     (if (pair? rs)
                         (begin (if (<= (car rs) (- first 1))
                                    (rtps-ep-set! ep 'received
                                                  (rtps--remove (car rs) (rtps-ep-ref ep 'received))))
                                (loop (cdr rs)))))
                   (let loop ()
                     (let ((nxt (+ 1 (rtps-ep-ref ep 'contiguous))))
                       (if (memv nxt (rtps-ep-ref ep 'received))
                           (begin (rtps-ep-set! ep 'contiguous nxt)
                                  (rtps-ep-set! ep 'received
                                                (rtps--remove nxt (rtps-ep-ref ep 'received)))
                                  (loop)))))))
        (let* ((missing (rtps-reader-missing ep last))
               (base (if (null? missing) (+ 1 (rtps-ep-ref ep 'contiguous)) (car missing)))
               (cnt (+ 1 (rtps-ep-ref ep 'ack-count))))
          (rtps-ep-set! ep 'ack-count cnt)
          (rtps-message (rtps-p-ref p 'guid-prefix)
                        (list (rtps-info-dst dest-prefix)
                              (rtps-acknack-out (rtps-ep-ref ep 'entity-id)
                                                (cdr (assq 'writer-id sm))
                                                base missing cnt 'final)))))))

;;; (rtps-on-gap EP SM) -> the number of sequence numbers written off.  A GAP is the writer saying
;;; these will never arrive, so the watermark advances past them exactly as a received sample would.
(define (rtps-on-gap ep sm)
  (let* ((body (cdr (assq 'body sm)))
         (le?  (cdr (assq 'little-endian? sm)))
         (start (rtps--seq body 8 le?))
         (base  (rtps--seq body 16 le?))
         (n 0))
    (let loop ((s start))
      (if (< s base)
          (begin (if (eq? 'new (rtps-reader-note! ep s)) (set! n (+ n 1)))
                 (loop (+ s 1)))))
    n))

;;; ---- reassembling a fragmented sample --------------------------------------------------------
;;; (rtps-frag-note! EP SM) -> the complete payload once every fragment has arrived, else #f.
;;;
;;; A FRAGMENT'S PLACE IS COMPUTED FROM ITS NUMBER, NEVER FROM ARRIVAL ORDER: offset is
;;; (num-1)*fragmentSize.  Fragments arrive out of order and are repaired individually, so
;;; appending them as they come assembles a sample that is the right LENGTH and wrong throughout --
;;; which a checksum catches and a length check does not.
(define (rtps-frag-note! ep sm)
  (let* ((seq   (cdr (assq 'seq sm)))
         (start (cdr (assq 'fragment-start sm)))
         (insm  (cdr (assq 'fragments-in-submessage sm)))
         (fsz   (cdr (assq 'fragment-size sm)))
         (total (cdr (assq 'sample-size sm)))
         (pay   (rtps-data-payload sm))
         (nfrag (quotient (+ total fsz -1) fsz))
         (slot  (assv seq (rtps-ep-ref ep 'frags))))
    (if (or (< fsz 1) (< total 1)) (rtps--bad "a DATA_FRAG with no fragment size or sample size" seq))
    (if (not slot)
        (begin (set! slot (cons seq (vector total fsz (make-vector nfrag #f))))
               (rtps-ep-set! ep 'frags (cons slot (rtps-ep-ref ep 'frags)))))
    (let ((pieces (vector-ref (cdr slot) 2)))
      (let loop ((j 0))
        (if (< j insm)
            (let* ((num (+ start j))
                   (at  (* j fsz))
                   (want (min fsz (- total (* (- num 1) fsz)))))
              (if (and (>= num 1) (<= num nfrag) (<= (+ at want) (bytevector-length pay)))
                  (vector-set! pieces (- num 1) (bytevector-copy pay at (+ at want))))
              (loop (+ j 1)))))
      (let whole ((i 0))
        (cond ((>= i nfrag)
               (let ((out (make-bytevector total 0)))
                 (let put ((i 0) (at 0))
                   (if (>= i nfrag)
                       (begin (rtps-ep-set! ep 'frags
                                            (let strip ((fs (rtps-ep-ref ep 'frags)) (acc '()))
                                              (cond ((null? fs) (reverse acc))
                                                    ((eqv? seq (car (car fs))) (strip (cdr fs) acc))
                                                    (else (strip (cdr fs) (cons (car fs) acc))))))
                              out)
                       (let ((pc (vector-ref pieces i)))
                         (bytevector-copy! out at pc 0 (bytevector-length pc))
                         (put (+ i 1) (+ at (bytevector-length pc))))))))
              ((not (vector-ref pieces i)) #f)
              (else (whole (+ i 1))))))))

(define (rtps-frag-pending ep) (length (rtps-ep-ref ep 'frags)))

;;; ---- services over rq/ and rr/: the related sample identity [P331] 4k ------------------------
;;; A SERVICE IS TWO TOPICS AND AN IDENTITY.  The topics are `rq/<s>Request` and `rr/<s>Reply`,
;;; which `ros-service->dds` mangles.  A REQUEST needs nothing extra: its identity is implicitly
;;; (its writer's GUID, the DATA's own writerSN).  A REPLY is a DATA on the reply topic carrying
;;; INLINE QOS with the identity of the request it answers -- a 24-byte SampleIdentity, GUID_t (16)
;;; then SequenceNumber_t (8).
;;;
;;; IT IS WRITTEN TWICE, UNDER BOTH IDS BELOW, AND BOTH ARE REQUIRED TO MATCH FAST DDS.  0x800f is
;;; eProsima's vendor id for it and 0x0083 is the one in the reserved range; a peer that does not
;;; honour whichever single id we sent cannot match the reply to its request, and HANGS rather than
;;; failing.
(define rtps-pid-related-sample-identity #x0083)
(define rtps-pid-related-sample-identity-vendor #x800f)

;;; SEQUENCENUMBER_UNKNOWN is high = -1, low = 0 (RTPS 9.3.2), which a request's own related
;;; identity carries because there is nothing related yet.
(define (rtps--put-seq-unknown! bv at)
  (rtps--put-u32! bv at 4294967295) (rtps--put-u32! bv (+ at 4) 0))

;;; -> a 24-byte SampleIdentity: the writer's GUID then the sequence number.
(define (rtps-sample-identity prefix entity seq)
  (let ((b (make-bytevector 24 0)))
    (bytevector-copy! b 0 (pl-guid-encode prefix entity) 0 16)
    (if (eq? 'unknown seq) (rtps--put-seq-unknown! b 16) (rtps--put-seq! b 16 seq))
    b))

(define (rtps-identity-read v)
  (if (or (not v) (< (bytevector-length v) 24))
      #f
      (list (cons 'prefix (bytevector-copy v 0 12))
            (cons 'entity (rtps--entity v 12))
            (cons 'seq (rtps--seq v 16 #t))
            (cons 'key (rtps-prefix->string (bytevector-copy v 0 16))))))

(define (rtps--identity-qos prefix entity seq)
  (let ((id (rtps-sample-identity prefix entity seq)))
    (list (cons rtps-pid-related-sample-identity id)
          (cons rtps-pid-related-sample-identity-vendor id))))

;;; (rtps-add-service-client! P SERVICE TYPE) -> ((request . WRITER) (reply . READER))
;;; TYPE is the ROS service type, e.g. "std_srvs/srv/Trigger"; the two DDS type names are its
;;; Request and Response, which is the convention a peer matches on.
(define (rtps--service-endpoints! p service type role)
  (let* ((rq (ros-service->dds service 'request))
         (rr (ros-service->dds service 'reply))
         ;;; the endpoint constructors mangle a ROS topic; these names are ALREADY DDS names, so
         ;;; they are passed through `ros-dds->topic`'s inverse rather than mangled twice
         (mk (lambda (which nm ty rel)
               (let ((ep (rtps--add-endpoint! p which "/__svc" type rel)))
                 (rtps-ep-set! ep 'topic nm)
                 (rtps-ep-set! ep 'type ty)
                 (rtps-ep-set! ep 'ros-topic service)
                 ep)))
         (rqt (ros-service-type->dds type 'request))
         (rrt (ros-service-type->dds type 'reply)))
    (if (eq? role 'client)
        (list (cons 'request (mk 'writer rq rqt 'reliable))
              (cons 'reply   (mk 'reader rr rrt 'reliable)))
        (list (cons 'request (mk 'reader rq rqt 'reliable))
              (cons 'reply   (mk 'writer rr rrt 'reliable))))))

;;; SERVICES ARE RELIABLE AND NOT OPTIONALLY SO.  A lost request is a call that never returns and a
;;; lost reply is a client that waits forever; best-effort would make a service a coin toss, so the
;;; endpoints above are created 'reliable and take no QoS argument.
(define (rtps-add-service-client! p service type) (rtps--service-endpoints! p service type 'client))
(define (rtps-add-service-server! p service type) (rtps--service-endpoints! p service type 'server))

(define (rtps-service-ref svc which)
  (let ((hit (assq which svc))) (if hit (cdr hit) (rtps--bad "a service has 'request and 'reply" which))))

;;; (rtps-service-request P SVC PAYLOAD) -> (IDENTITY . DATAGRAM).
;;;
;;; THE GUID IN THE IDENTITY IS OUR REPLY READER'S, NOT OUR REQUEST WRITER'S, and that is the one
;;; thing here a reading of the spec will get wrong.  Measured on a real Jazzy exchange: the client
;;; sends its request from writer 0x...1403 and the identity inside names entity 0x...1304 -- kind
;;; octet 0x04, a READER.  The server then echoes that GUID with the request's own sequence number.
;;; So the GUID says WHERE TO SEND THE REPLY and the sequence number says WHICH REQUEST it answers.
;;;
;;; Getting it wrong is the failure mode a test cannot see from one side: our server would reply
;;; naming the request WRITER, a real client would never match it, and the call would HANG rather
;;; than fail.  `w3_ai_scripts/ros_wire/check_service_mapping.py` is the arm that caught it.
;;;
;;; The returned identity is what the caller keeps to match the reply, and it carries the real
;;; sequence number even though the one ON THE WIRE is SEQUENCENUMBER_UNKNOWN -- the wire value is a
;;; placeholder for a request, because there is nothing related yet.
(define (rtps-service-request p svc payload)
  (let* ((ep (rtps-service-ref svc 'request))
         (back (rtps-service-ref svc 'reply))
         (seq (rtps--next-seq! ep))
         (prefix (rtps-p-ref p 'guid-prefix)))
    (rtps-history-add! ep seq payload)
    (cons (rtps-sample-identity prefix (rtps-ep-ref back 'entity-id) seq)
          (rtps-message prefix
                        (list (rtps-info-ts (rtps-now))
                              (rtps-data-out #x00000000 (rtps-ep-ref ep 'entity-id) seq payload
                                             'sample
                                             (rtps--identity-qos prefix (rtps-ep-ref back 'entity-id)
                                                                 'unknown)))))))

;;; (rtps-service-reply P SVC REQUEST-IDENTITY PAYLOAD) -> a datagram.  REQUEST-IDENTITY is what
;;; `rtps-request-identity` read off the request: the client's request-writer GUID and the request's
;;; sequence number.  Sending a reply without it is a reply the client cannot attribute.
(define (rtps-service-reply p svc req-id payload)
  (let* ((ep (rtps-service-ref svc 'reply))
         (seq (rtps--next-seq! ep))
         (prefix (rtps-p-ref p 'guid-prefix)))
    (rtps-history-add! ep seq payload)
    (rtps-message prefix
                  (list (rtps-info-ts (rtps-now))
                        (rtps-data-out #x00000000 (rtps-ep-ref ep 'entity-id) seq payload 'sample
                                       (list (cons rtps-pid-related-sample-identity req-id)
                                             (cons rtps-pid-related-sample-identity-vendor req-id)))))))

;;; (rtps-request-identity SM) -> the 24-byte identity a server must put in its reply, or #f when
;;; the request carried none.  It is the GUID the REQUEST CARRIED -- the client's reply reader --
;;; combined with the request's OWN sequence number, because the request's wire identity carries
;;; SEQUENCENUMBER_UNKNOWN there.  Two halves from two places, which is why this is a procedure and
;;; not a field.
(define (rtps-request-identity sm)
  (let ((carried (rtps-carried-identity sm)))
    (if (not carried) #f
        (rtps-sample-identity (cdr (assq 'prefix carried))
                              (cdr (assq 'entity carried))
                              (cdr (assq 'seq sm))))))

;;; (rtps-carried-identity SM) -> the SampleIdentity in a DATA's inline QoS, or #f when it has none.
;;; Reads 0x0083 and falls back to the vendor id, so a peer that sends only one is still understood.
;;; On a REPLY this is the identity it answers, which is what `rtps-reply-identity` names it.
(define (rtps-carried-identity sm)
  (let ((flags (cdr (assq 'flags sm))))
    (if (not (= 1 (modulo (quotient flags 2) 2))) #f        ;;;!< no Q flag, no inline QoS
        (let* ((body (cdr (assq 'body sm)))
               (le?  (cdr (assq 'little-endian? sm)))
               (ps   (pl-decode-bare body (cdr (assq 'payload-at sm)) le?))
               (v    (or (pl-ref ps rtps-pid-related-sample-identity)
                         (pl-ref ps rtps-pid-related-sample-identity-vendor))))
          (rtps-identity-read v)))))

(define (rtps-reply-identity sm) (rtps-carried-identity sm))

(define (rtps-identity=? a b) (equal? a b))

;;; ---- [P331] W2b/W3: reading a peer's SEDP and matching it to our own endpoints ---------------
;;; DISCOVERY IS NOT MATCHING.  Hearing a peer's SPDP puts it in the peer table; that says a
;;; participant exists and nothing about whether any of its endpoints concern us.  Matching is the
;;; separate decision -- same topic, same type, complementary roles, compatible QoS -- and without
;;; it a participant is discovered, answered, and silent.

;;; (sedp-read DATAGRAM) -> a list of remote endpoint records, possibly empty.  One datagram may
;;; carry several announcements, and a dispose is reported with `gone?` rather than dropped.
(define (sedp-read dg)
  (let* ((msg (rtps-decode dg))
         (sms (cdr (assq 'submessages msg))))
    (let loop ((i 0) (acc '()))
      (if (>= i (vector-length sms)) (reverse acc)
          (let* ((sm (vector-ref sms i))
                 (w  (assq 'writer-id sm))
                 (role (and w (cond ((= rtps-entityid-sedp-pub-writer (cdr w)) 'writer)
                                    ((= rtps-entityid-sedp-sub-writer (cdr w)) 'reader)
                                    (else #f)))))
            (loop (+ i 1)
                  (if (and role (eq? 'data (cdr (assq 'kind sm))))
                      (let ((r (sedp--endpoint sm role))) (if r (cons r acc) acc))
                      acc)))))))

;;; THE RELIABILITY VALUE IS A 1-BASED ENUM AND ITS FIRST FOUR BYTES ARE ALL THAT MATTER HERE; the
;;; max_blocking_time after it is a writer's own business.  A missing parameter means BEST_EFFORT,
;;; which is the DDS default and the safe reading: assuming RELIABLE would make us wait for ACKNACKs
;;; from a reader that will never send one.
(define (sedp--reliability v)
  (if (not v) 'best-effort
      (if (= rtps-reliability-reliable (rtps--u32 v 0 #t)) 'reliable 'best-effort)))

(define (sedp--endpoint sm role)
  (let* ((flags (cdr (assq 'flags sm)))
         (gone? (= 1 (modulo (quotient flags 8) 2)))
         (pay (rtps-data-payload sm)))
    (if (not pay) #f
        (let* ((ps (guard (e (#t #f)) (pl-decode pay))))
          (if (not ps) #f
              (let ((eg (pl-ref ps #x005a)))
                (if (not eg) #f
                    (list (cons 'role role)
                          (cons 'gone? gone?)
                          (cons 'prefix (bytevector-copy eg 0 12))
                          (cons 'entity (rtps--entity eg 12))
                          (cons 'key (rtps-prefix->string eg))
                          (cons 'topic (let ((v (pl-ref ps #x0005))) (if v (pl-string v) #f)))
                          (cons 'type  (let ((v (pl-ref ps #x0007))) (if v (pl-string v) #f)))
                          (cons 'reliability (sedp--reliability (pl-ref ps #x001a)))
                          (cons 'unicast (pl--first-udpv4 (pl-ref-all ps #x002f)))
                          (cons 'multicast (pl--first-udpv4 (pl-ref-all ps #x0030)))))))))))

;;; (rtps-matches? OURS REMOTE) -> #t when a remote endpoint is one of ours' counterparts.
;;;
;;; THE QOS RULE IS NOT SYMMETRIC, and that asymmetry is the whole of DDS's "requested versus
;;; offered": a RELIABLE reader cannot be served by a BEST_EFFORT writer, because the writer has
;;; promised nothing and keeps nothing -- but a BEST_EFFORT reader is perfectly happy with a
;;; reliable writer.  Treating it as "the two must be equal" loses the second pairing, which is the
;;; common one; treating it as "always compatible" produces a reader that waits for repairs nobody
;;; can send.
(define (rtps-matches? ours remote)
  (and (string? (cdr (assq 'topic remote)))
       (string? (cdr (assq 'type remote)))
       (string=? (rtps-ep-ref ours 'topic) (cdr (assq 'topic remote)))
       (string=? (rtps-ep-ref ours 'type)  (cdr (assq 'type remote)))
       ;;; complementary roles: our writer pairs with their reader
       (not (eq? (rtps-ep-ref ours 'role) (cdr (assq 'role remote))))
       (if (eq? 'reader (rtps-ep-ref ours 'role))
           (or (eq? 'best-effort (rtps-ep-ref ours 'reliability))
               (eq? 'reliable (cdr (assq 'reliability remote))))
           (or (eq? 'best-effort (cdr (assq 'reliability remote)))
               (eq? 'reliable (rtps-ep-ref ours 'reliability))))))

;;; (rtps-sedp-note! P REMOTE) -> 'matched, 'refreshed, 'unmatched, or 'removed.
;;; Matches are kept ON OUR ENDPOINT, because the question a send path asks is "who wants this
;;; topic", not "what does the network contain".
(define (rtps-sedp-note! p remote)
  (let ((key (cdr (assq 'key remote))))
    (let loop ((eps (rtps-p-ref p 'endpoints)) (what 'unmatched))
      (if (null? eps) what
          (let* ((ep (car eps))
                 (have (assoc key (rtps-ep-ref ep 'matched))))
            (cond
             ((cdr (assq 'gone? remote))
              (if have
                  (begin (rtps-ep-set! ep 'matched
                                       (let strip ((ms (rtps-ep-ref ep 'matched)) (acc '()))
                                         (cond ((null? ms) (reverse acc))
                                               ((string=? key (car (car ms))) (strip (cdr ms) acc))
                                               (else (strip (cdr ms) (cons (car ms) acc))))))
                         (loop (cdr eps) 'removed))
                  (loop (cdr eps) what)))
             ((not (rtps-matches? ep remote)) (loop (cdr eps) what))
             (have (set-cdr! have remote) (loop (cdr eps) 'refreshed))
             (else (rtps-ep-set! ep 'matched (cons (cons key remote) (rtps-ep-ref ep 'matched)))
                   (loop (cdr eps) 'matched))))))))

(define (rtps-matched ep) (map cdr (rtps-ep-ref ep 'matched)))

;;; (rtps-endpoint-locator P REMOTE) -> where to send to a remote endpoint, or #f.
;;;
;;; AN ENDPOINT THAT ANNOUNCES NO LOCATOR INHERITS ITS PARTICIPANT'S, and that is not a fallback for
;;; tidiness -- it is how most endpoints are announced.  A ROS 2 subscription typically carries no
;;; locator of its own at all: its participant's SPDP already published the default unicast locator
;;; every one of its endpoints listens on, so repeating it per endpoint would be noise.  An
;;; implementation that reads only the endpoint's own locators matches the reader, finds no address,
;;; and sends nothing -- which looks exactly like a reader that does not want the topic.
(define (rtps-endpoint-locator p remote)
  (or (cdr (assq 'unicast remote))
      (let ((pr (rtps-peer-ref p (rtps-prefix->string (cdr (assq 'prefix remote))))))
        (if pr (cdr (assq 'default-unicast pr)) #f))
      (cdr (assq 'multicast remote))))

;;; (rtps-publish P EP SOCK PAYLOAD) -> (SEQ . N), the sequence number written and how many
;;; datagrams reached a socket.  Sends to every MATCHED remote reader; a sample with no matched
;;; reader is written to the history and sent nowhere, which is correct and is why this reports the
;;; count rather than a boolean.
(define (rtps-publish p ep sock payload)
  (if (not (eq? 'writer (rtps-ep-ref ep 'role)))
      (rtps--bad "only a writer writes" (rtps-ep-ref ep 'ros-topic)))
  ;;; THE SEQUENCE NUMBER IS ALLOCATED HERE, ONCE, and the datagrams are built per remote reader so
  ;;; each is ADDRESSED to it.  Allocating per remote would give one sample several sequence numbers,
  ;;; which is the opposite of what a reader expects; building once would force ENTITYID_UNKNOWN.
  ;;; A sample with no matched reader still takes a sequence number and still enters the history,
  ;;; exactly as before -- which is why this reports the datagram count rather than a boolean.
  (let ((seq (rtps--next-seq! ep)) (n 0))
    (if (eq? 'reliable (rtps-ep-ref ep 'reliability)) (rtps-history-add! ep seq payload))
    (for-each
     (lambda (remote)
       (let ((loc (rtps-endpoint-locator p remote))
             (rid (let ((e (assq 'entity remote))) (if e (cdr e) #x00000000)))
             (pfx (let ((e (assq 'prefix remote))) (if e (cdr e) #f))))
         (if loc
             (for-each (lambda (dg)
                         (if (rtps-send-to sock (car loc) (cdr loc) dg) (set! n (+ n 1))))
                       (rtps--datagrams p ep seq payload rid pfx)))))
     (rtps-matched ep))
    (cons seq n)))

;;; ---- the BUILTIN endpoints are reliable too, and that is not optional [P331] 4k --------------
;;; A PEER WILL NOT TELL US ABOUT ITS ENDPOINTS UNTIL WE ACKNACK ITS SEDP WRITER.  The SEDP
;;; publications and subscriptions writers are RELIABLE by definition (RTPS 8.5.3.3): a peer
;;; announces an endpoint, sends a HEARTBEAT, and repeats the DATA only in answer to an ACKNACK.  A
;;; participant that sends none is discovered, is answered, and hears of no endpoint at all -- a
;;; state that presents as `matched readers 0`, i.e. as nothing out there wanting the topic.
;;;
;;; SPDP IS THE EXCEPTION AND MUST NOT BE ACKNACKED.  Its participant writer is BEST_EFFORT
;;; (8.5.3.2): announcements repeat on a period instead of being repaired, so an ACKNACK to it is
;;; answered by nothing and asks a peer for samples it does not keep.
(define (rtps--builtin-partner wid)
  (cond ((= wid rtps-entityid-sedp-pub-writer) rtps-entityid-sedp-pub-reader)
        ((= wid rtps-entityid-sedp-sub-writer) rtps-entityid-sedp-sub-reader)
        (else #f)))                      ;;;!< SPDP and anything we do not serve: no ACKNACK

(define (rtps--builtin-key prefix wid)
  (string-append (rtps-prefix->string prefix) ":" (number->string wid 16)))

;;; The per-(peer, remote writer) reader state.  It carries exactly the fields the ordinary reader
;;; logic reads -- 'reliability, 'entity-id, 'contiguous, 'received, 'ack-count -- so
;;; `rtps-on-heartbeat` and `rtps-reader-note!` work on it unchanged rather than being duplicated
;;; for the builtin case.  A second copy of a reliability state machine is a second chance to get
;;; the watermark wrong.
(define (rtps-builtin-state p prefix wid)
  (let* ((key (rtps--builtin-key prefix wid))
         (hit (assoc key (rtps-p-ref p 'builtin))))
    (if hit (cdr hit)
        (let ((st (list (cons 'role 'reader)
                        (cons 'reliability 'reliable)
                        (cons 'entity-id (or (rtps--builtin-partner wid) #x00000000))
                        (cons 'contiguous 0)
                        (cons 'received '())
                        (cons 'ack-count 0))))
          (rtps-p-set! p 'builtin (cons (cons key st) (rtps-p-ref p 'builtin)))
          st))))

;;; (rtps-on-builtin-heartbeat P SM SRC-PREFIX) -> an ACKNACK datagram, or #f when this HEARTBEAT is
;;; from a writer we do not serve a reader for.
(define (rtps-on-builtin-heartbeat p sm src-prefix)
  (let ((rid (rtps--builtin-partner (cdr (assq 'writer-id sm)))))
    (if (not rid) #f
        (rtps-on-heartbeat p (rtps-builtin-state p src-prefix (cdr (assq 'writer-id sm)))
                           sm src-prefix))))

;;; Note a builtin sample as received, so the next ACKNACK asks for what is still missing rather
;;; than for everything again.
(define (rtps-builtin-note! p src-prefix wid seq)
  (rtps-reader-note! (rtps-builtin-state p src-prefix wid) seq))

;;; (rtps-serve-builtin P DG) -> (ANSWERS . ENDPOINTS), where each ANSWER is
;;; ((ip . port) . datagram) -- the destination RESOLVED HERE, not left to the caller.
;;;
;;; THE DESTINATION IS NOT ONE ADDRESS, AND THAT IS WHY IT IS RESOLVED HERE.  A builtin answer goes
;;; to the peer's METATRAFFIC unicast locator; a repair for one of our USER writers goes to the
;;; locator of the remote READER THAT ASKED, which is a different port entirely.  A caller that sent
;;; every answer to the metatraffic locator delivers the repair to a socket that is not listening
;;; for it -- measured: a real rclpy subscriber received samples 1-4, stopped at the first withheld
;;; one, and never recovered, because the repair went to port 18160 while it was waiting on 18161.
;;; Reliable delivery is IN ORDER, so one unrepaired gap stops every later sample too: 4 of 20
;;; received and 16 "missing" that had in fact been sent.
(define (rtps-serve-builtin p dg)
  (let* ((msg (guard (e (#t #f)) (rtps-decode dg))))
    (if (not msg) (cons '() '())
        (let* ((src (cdr (assq 'guid-prefix msg)))
               (sms (cdr (assq 'submessages msg)))
               (meta (let ((pr (rtps-peer-ref p (rtps-prefix->string src))))
                       (if pr (cdr (assq 'metatraffic-unicast pr)) #f)))
               (out '())
               (eps '()))
          (let loop ((i 0))
            (if (< i (vector-length sms))
                (let* ((sm (vector-ref sms i))
                       (kind (cdr (assq 'kind sm)))
                       (w (assq 'writer-id sm)))
                  (cond
                   ;;; a builtin HEARTBEAT: answer it, or its DATA never comes
                   ((and (eq? 'heartbeat kind) w (rtps--builtin-partner (cdr w)))
                    (let ((a (rtps-on-builtin-heartbeat p sm src)))
                      (if (and a meta) (set! out (cons (cons meta a) out)))))
                   ;;; a builtin DATA: note it so the next ACKNACK is accurate, and read the endpoint
                   ((and (eq? 'data kind) w (rtps--builtin-partner (cdr w)))
                    (rtps-builtin-note! p src (cdr w) (cdr (assq 'seq sm)))
                    (for-each (lambda (r) (set! eps (cons r eps)))
                              (guard (e (#t '())) (sedp-read dg))))
                   ;;; an ACKNACK for one of OUR endpoints: repair out of its history
                   ;;; an ACKNACK for one of OUR BUILTIN writers: repair the announcement itself,
                   ;;; or the endpoint it describes stays undiscovered for the participant's life
                   ((and (eq? 'acknack kind) w (rtps--builtin-partner (cdr w)) meta)
                    (for-each (lambda (d) (set! out (cons (cons meta d) out)))
                              (rtps-on-acknack p (rtps--builtin-out p (cdr w)) sm src)))
                   ((and (eq? 'acknack kind) w)
                    (let loop2 ((es (rtps-p-ref p 'endpoints)))
                      (if (pair? es)
                          (begin
                            (if (= (rtps-ep-ref (car es) 'entity-id) (cdr w))
                                ;;; back to the READER THAT ASKED, found among our matches by the
                                ;;; ACKNACK's own readerId -- its user locator, not the peer's
                                ;;; metatraffic one
                                (let ((to (let find ((ms (rtps-matched (car es))))
                                            (cond ((null? ms) meta)
                                                  ((= (cdr (assq 'entity (car ms)))
                                                      (cdr (assq 'reader-id sm)))
                                                   (rtps-endpoint-locator p (car ms)))
                                                  (else (find (cdr ms)))))))
                                  (for-each (lambda (d)
                                              (if to (set! out (cons (cons to d) out))))
                                            (rtps-on-acknack p (car es) sm src))))
                            (loop2 (cdr es))))))
                   ((eq? 'gap kind) #t)
                   (else #t))
                  (loop (+ i 1)))))
          (cons (reverse out) (reverse eps))))))
