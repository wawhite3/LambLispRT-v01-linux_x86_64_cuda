;;; Copyright 2026 by Frobenius Norm LLC 2026-11-20
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; EtherNet/IP explicit-messaging client for Allen-Bradley ControlLogix and CompactLogix.
;;;
;;; WHAT IT IS.  A tag client: it registers a session with a controller over TCP, keeps a list of
;;; named tags refreshed at an interval you choose, and lets a control program read the latest
;;; value or write a new one.  Reads never wait -- the driver holds the most recent value for each
;;; tag and `enip-value` hands back whatever is current, which is how a PLC program itself is
;;; written: scan the image, act on what it says.
;;;
;;; HOW IT RUNS.  `enip-tick!` does at most one KIND of work per call -- service a reply, send one
;;; request, or test the timers -- and is driven once per main-loop iteration:
;;;
;;;   (define plc (enip-connect "192.168.1.10"))
;;;   (enip-poll! plc "Motor_Speed" 500)
;;;   (set! loop (let ((inner loop)) (lambda () (enip-tick! plc) (inner))))
;;;
;;; WHAT A TICK COSTS -- AND IT IS NOT CONSTANT, SO SIZE FOR IT.  Testing the timers walks the
;;; WHOLE poll list, so a tick costs MORE THE MORE TAGS YOU POLL: measured at roughly 0.8 to 1.0 ms
;;; per tag on an ESP32-S3, a classic WROVER and a RISC-V C5, on top of 2.0 to 2.8 ms for a tick
;;; with no tags at all.  Eight polled tags already exceed a 3 ms main-loop target on all three,
;;; and thirty-two exceed a 10 ms ceiling several times over.  The cost is the interpreter's
;;; per-call overhead rather than protocol work -- this driver is not compiled -- so the way out is
;;; to compile it, not to change the protocol.  Until then: poll a handful of tags from a tight
;;; loop, or drive the tick every few passes instead of every pass.  Do NOT read "one kind of work
;;; per call" above as a constant cost.  [P107] has the measurement.
;;;
;;; Drive it from the main loop as above, NOT by pushing it onto a behaviour queue: a queue runs
;;; one task at its head until that task reports itself finished, and a driver that must run for as
;;; long as the session exists never does, so it would hold the head and starve everything behind
;;; it.  Behaviour queues are for what you build ON TOP of this -- write a setpoint, wait, read it
;;; back -- which are tasks that do finish.
;;;
;;; SCOPE.  Explicit (request/response) messaging only: atomic tags, whole arrays of atomic tags,
;;; and the predefined STRING structure.  User-defined types, array slicing and implicit (cyclic
;;; I/O) messaging are not implemented.
;;;
;;; BYTE ORDER.  EtherNet/IP and CIP are little-endian.  Every field goes through one of the
;;; `enip-u16-set!`-family wrappers below rather than touching a bytevector directly, so there is a
;;; single place to change if this is ever built for a big-endian host.

;;; ---- availability ------------------------------------------------------------------
;;; TCP is a build option.  A target without a network stack has no `open-tcp-client-port` binding
;;; at all, so test for it rather than assume it: the failure otherwise is an unbound-symbol error
;;; at load time on a part that simply has no Ethernet.
(define enip-available? (and (defined? 'open-tcp-client-port) (defined? 'bytevector-f32-native-ref)))

;;; ---- little-endian field access ----------------------------------------------------
;;; The u8 and f32/f64 primitives are native-endian and every supported target is little-endian,
;;; which is also EtherNet/IP's byte order -- so these wrappers are a naming layer today and the
;;; one place a port to a big-endian host would change.

(define (enip-u8-ref  bv i)   (bytevector-u8-ref bv i))
(define (enip-u8-set! bv i v) (bytevector-u8-set! bv i (bitwise-and v #xff)))

(define (enip-u16-ref bv i)
  (+ (bytevector-u8-ref bv i)
     (* 256 (bytevector-u8-ref bv (+ i 1)))))

(define (enip-u16-set! bv i v)
  (bytevector-u8-set! bv i       (bitwise-and v #xff))
  (bytevector-u8-set! bv (+ i 1) (bitwise-and (arithmetic-shift v -8) #xff)))

(define (enip-u32-ref bv i)
  (+ (bytevector-u8-ref bv i)
     (* 256 (bytevector-u8-ref bv (+ i 1)))
     (* 65536 (bytevector-u8-ref bv (+ i 2)))
     (* 16777216 (bytevector-u8-ref bv (+ i 3)))))

(define (enip-u32-set! bv i v)
  (bytevector-u8-set! bv i       (bitwise-and v #xff))
  (bytevector-u8-set! bv (+ i 1) (bitwise-and (arithmetic-shift v -8)  #xff))
  (bytevector-u8-set! bv (+ i 2) (bitwise-and (arithmetic-shift v -16) #xff))
  (bytevector-u8-set! bv (+ i 3) (bitwise-and (arithmetic-shift v -24) #xff)))

;;!Signed reads.  `enip-u32-ref` cannot answer these: it is exact and unsigned, so a DINT of -1
;;!arrives as 4294967295 and a program comparing it against a setpoint is quietly wrong.
(define (enip-i16-ref bv i)
  (let ((u (enip-u16-ref bv i))) (if (>= u 32768) (- u 65536) u)))

(define (enip-i32-ref bv i)
  (let ((u (enip-u32-ref bv i))) (if (>= u 2147483648) (- u 4294967296) u)))

(define (enip-i64-ref bv i)
  (let ((lo (enip-u32-ref bv i)) (hi (enip-u32-ref bv (+ i 4))))
    (let ((u (+ lo (* 4294967296 hi))))
      (if (>= u 9223372036854775808) (- u 18446744073709551616) u))))

(define (enip-i64-set! bv i v)
  (let ((u (if (< v 0) (+ v 18446744073709551616) v)))
    (enip-u32-set! bv i       (remainder u 4294967296))
    (enip-u32-set! bv (+ i 4) (quotient  u 4294967296))))

(define (enip-f32-ref  bv i)   (bytevector-f32-native-ref bv i))
(define (enip-f32-set! bv i v) (bytevector-f32-native-set! bv i v))
(define (enip-f64-ref  bv i)   (bytevector-f64-native-ref bv i))
(define (enip-f64-set! bv i v) (bytevector-f64-native-set! bv i v))

;;; ---- protocol constants ------------------------------------------------------------
;;; Taken from public EtherNet/IP and CIP documentation.  Each value is confirmed against an
;;; independent implementation -- a protocol dissector first -- before anything is concluded from
;;; a frame that uses it.

(define ENIP-CMD-REGISTER    #x0065)      ;RegisterSession
(define ENIP-CMD-UNREGISTER  #x0066)      ;UnRegisterSession
(define ENIP-CMD-SENDRRDATA  #x006f)      ;SendRRData -- unconnected request/response

(define ENIP-HDR-LEN         24)          ;encapsulation header, bytes
(define ENIP-ITEM-NULL       #x0000)      ;CPF null address item
(define ENIP-ITEM-UNCONN     #x00b2)      ;CPF unconnected data item

(define CIP-SVC-UNCONN-SEND #x52)        ;Unconnected Send, on the Connection Manager object
(define CIP-SVC-READ        #x4c)        ;Read Tag
(define CIP-SVC-WRITE       #x4d)        ;Write Tag
(define CIP-SVC-READ-FRAG   #x52)        ;Read Tag Fragmented
(define CIP-SEG-SYMBOLIC    #x91)        ;ANSI extended symbolic segment

(define CIP-ST-OK           #x00)
(define CIP-ST-PARTIAL      #x06)        ;Partial Transfer -- more data follows at an offset

;;!The largest CIP payload an unconnected SendRRData is documented to carry.  A frame buffer is
;;!this plus the encapsulation header and the CPF items, rounded up.
(define ENIP-MAX-PAYLOAD     504)
(define ENIP-BUF-LEN         576)

;;; ---- routing to the processor in its rack ------------------------------------------
;;; A ControlLogix is not the endpoint of its own Ethernet connection: a request arrives at the
;;; Ethernet module and has to be ROUTED across the backplane to the processor.  That is what
;;; `path` means -- '(1 0) is port 1, the backplane, slot 0, where the CPU sits in most racks --
;;; and it is carried by wrapping the real request in an UNCONNECTED SEND addressed to the
;;; Connection Manager object.  Without it the request is answered by the Ethernet module, which
;;; has no tags.
;;;
;;; THE SERVICE CODE 0x52 IS TWO UNRELATED THINGS AND THAT IS A GENUINE TRAP: Unconnected Send on
;;; the Connection Manager (class 0x06, instance 1), and Read Tag Fragmented on a symbolic tag.
;;; They are told apart by the REQUEST PATH, never by the service -- a logical class segment
;;; (0x20 0x06 0x24 0x01) against a symbolic segment (0x91 ...).  A receiver that switches on the
;;; service alone decodes one as the other.
;;;
;;; AN EMPTY PATH MEANS DO NOT ROUTE: the device at the far end is the endpoint.  That is right for
;;; a simulator, a MicroLogix or a gateway, and wrong for a Logix rack.

(define ENIP-UCS-PROLOGUE 10)            ;service, path size, 4-byte path, tick, ticks, length

;;!Priority/time-tick and timeout-ticks, as public documentation gives them.  INFERRED, and said
;;!so: the pair sets how long the routing device waits, and nothing here verifies the units.  A
;;!peer that validates the route path exercises them; one that ignores routing does not.
(define ENIP-UCS-TICK     #x0a)
(define ENIP-UCS-TICKS    #xf0)

(define (enip-routed? path) (and (pair? path) (not (null? path))))

;;!Where the real request goes: straight into the unconnected data item, or past the Unconnected
;;!Send prologue when the frame is routed.
(define (enip-req-offset path)
  (if (enip-routed? path) (+ enip-rr-cip-offset ENIP-UCS-PROLOGUE) enip-rr-cip-offset))

;;; CIP atomic type codes, and the type-code to name mapping used by the converters.
(define CIP-TYPE-BOOL   #x00c1)
(define CIP-TYPE-SINT   #x00c2)
(define CIP-TYPE-INT    #x00c3)
(define CIP-TYPE-DINT   #x00c4)
(define CIP-TYPE-LINT   #x00c5)
(define CIP-TYPE-USINT  #x00c6)
(define CIP-TYPE-UINT   #x00c7)
(define CIP-TYPE-UDINT  #x00c8)
(define CIP-TYPE-ULINT  #x00c9)
(define CIP-TYPE-REAL   #x00ca)
(define CIP-TYPE-LREAL  #x00cb)
(define CIP-TYPE-STRUCT #x02a0)          ;structured data; a 2-byte structure handle follows

;;!name, type code, width in bytes.  The width is what decides how many elements a reply holds,
;;!so it is part of the table rather than a second list that could disagree with it.
(define cip-type-table
  (list (list 'BOOL  CIP-TYPE-BOOL  1)
        (list 'SINT  CIP-TYPE-SINT  1)
        (list 'USINT CIP-TYPE-USINT 1)
        (list 'INT   CIP-TYPE-INT   2)
        (list 'UINT  CIP-TYPE-UINT  2)
        (list 'DINT  CIP-TYPE-DINT  4)
        (list 'UDINT CIP-TYPE-UDINT 4)
        (list 'REAL  CIP-TYPE-REAL  4)
        (list 'LINT  CIP-TYPE-LINT  8)
        (list 'ULINT CIP-TYPE-ULINT 8)
        (list 'LREAL CIP-TYPE-LREAL 8)))

(define (cip-type-row-by-code code)
  (let loop ((rs cip-type-table))
    (cond ((null? rs) #f)
          ((= (cadr (car rs)) code) (car rs))
          (else (loop (cdr rs))))))

(define (cip-type-row-by-name name)
  (let loop ((rs cip-type-table))
    (cond ((null? rs) #f)
          ((eq? (car (car rs)) name) (car rs))
          (else (loop (cdr rs))))))

(define (cip-type-name code)
  (let ((r (cip-type-row-by-code code))) (and r (car r))))

(define (cip-type-width code)
  (let ((r (cip-type-row-by-code code))) (and r (caddr r))))

;;!A CIP general status becomes one of the status symbols the API documents.  A code with no
;;!symbol here is returned as the pair `(cip . code)` rather than folded into the nearest symbol:
;;!an unrecognised status is a fact we have, and collapsing it would discard the only number that
;;!could be looked up while reading, to a caller, exactly like a status we understood.
(define (cip-status->symbol st)
  (cond ((= st #x00) 'ok)
        ((= st #x04) 'no-such-tag)        ;path segment error
        ((= st #x05) 'no-such-tag)        ;path destination unknown
        ((= st #x06) 'partial)
        ((= st #x0f) 'privilege)
        ((= st #x11) 'too-big)            ;reply data too large
        ((= st #x13) 'wrong-length)       ;not enough data supplied
        ((= st #x15) 'wrong-length)       ;too much data supplied
        (else (cons 'cip st))))

;;; ---- tag names ---------------------------------------------------------------------
;;!A name is one symbolic segment, 1 to 64 bytes.  Anything else is refused at the call that
;;!takes it and nothing is sent: a truncated name is a DIFFERENT tag, which may well exist and
;;!answer, so the client would then poll the wrong tag successfully and report that it had worked.
;;!A `.` or a `[` means a member or an element, which this client does not address.
(define (cip-name-ok? name)
  (and (string? name)
       (> (string-length name) 0)
       (<= (string-length name) 64)
       (let loop ((i 0))
         (cond ((>= i (string-length name)) #t)
               ((memv (string-ref name i) (list #\. #\[ #\] #\: #\space)) #f)
               (else (loop (+ i 1)))))))

;;!Encode a symbolic segment into `bv` at `off`; returns the number of bytes written.  An
;;!odd-length name takes a pad byte, because a CIP path is counted in 16-bit words -- the one
;;!detail a hand-written encoder gets wrong, and the reason an odd-length name is its own test.
(define (cip-put-symbolic! bv off name)
  (let* ((n (string-length name))
         (pad (if (odd? n) 1 0)))
    (enip-u8-set! bv off CIP-SEG-SYMBOLIC)
    (enip-u8-set! bv (+ off 1) n)
    (let loop ((i 0))
      (when (< i n)
        (enip-u8-set! bv (+ off 2 i) (char->integer (string-ref name i)))
        (loop (+ i 1))))
    (when (= pad 1) (enip-u8-set! bv (+ off 2 n) 0))
    (+ 2 n pad)))

;;; ---- the encapsulation frame -------------------------------------------------------
;;!Write the 24-byte encapsulation header.  `len` is the length of the data that follows it, which
;;!is what a receiver uses to know when a frame is complete -- so a header is never written until
;;!its payload length is known.
(define (enip-put-header! bv cmd len handle ctx)
  (enip-u16-set! bv 0 cmd)
  (enip-u16-set! bv 2 len)
  (enip-u32-set! bv 4 handle)
  (enip-u32-set! bv 8 0)                  ;status: zero in a request
  (enip-u32-set! bv 12 ctx)               ;sender context, 8 bytes; we use the low 4 as a serial
  (enip-u32-set! bv 16 0)
  (enip-u32-set! bv 20 0)                 ;options
  ENIP-HDR-LEN)

(define (enip-hdr-command bv) (enip-u16-ref bv 0))
(define (enip-hdr-length  bv) (enip-u16-ref bv 2))
(define (enip-hdr-handle  bv) (enip-u32-ref bv 4))
(define (enip-hdr-status  bv) (enip-u32-ref bv 8))
(define (enip-hdr-context bv) (enip-u32-ref bv 12))

;;!A RegisterSession request: protocol version 1, no options.
;;!
;;!THE SENDER CONTEXT IS ZERO HERE, DELIBERATELY, AND NOT THE SESSION'S COUNTER.  [B1109]
;;!Some servers (libplctag's `ab_server`) require the session handle, the status, the options AND
;;!the sender context all to be zero, and refuse a non-zero context with encapsulation status 0x01.
;;!WE GAIN NOTHING FROM A COUNTER HERE: the context exists to match a reply to a request, there is
;;!only ever ONE registration in flight, and its reply is identified by being a RegisterSession
;;!reply, which `enip-finish-register!` already checks.  The counter stays load-bearing for
;;!SendRRData, where several requests really can be outstanding across a reconnect.
(define (enip-build-register! bv ctx)
  (enip-put-header! bv ENIP-CMD-REGISTER 4 0 0)
  (enip-u16-set! bv ENIP-HDR-LEN 1)
  (enip-u16-set! bv (+ ENIP-HDR-LEN 2) 0)
  (+ ENIP-HDR-LEN 4))

(define (enip-build-unregister! bv handle ctx)
  (enip-put-header! bv ENIP-CMD-UNREGISTER 0 handle ctx)
  ENIP-HDR-LEN)

;;!Wrap a CIP message in SendRRData.  The CIP message must already be in `bv` starting at the
;;!offset this returns for a build, so the two are written in one place: the caller asks for the
;;!CIP offset, writes its message there, then calls `enip-finish-rr!` with the length it wrote.
(define enip-rr-cip-offset (+ ENIP-HDR-LEN 16))

(define (enip-finish-rr! bv handle ctx ciplen path)
  (let ((datalen (+ 16 ciplen)))
    (enip-put-header! bv ENIP-CMD-SENDRRDATA datalen handle ctx)
    (enip-u32-set! bv ENIP-HDR-LEN 0)                     ;interface handle: 0 = CIP
    (enip-u16-set! bv (+ ENIP-HDR-LEN 4) 0)               ;timeout, seconds; 0 = no encap timeout
    (enip-u16-set! bv (+ ENIP-HDR-LEN 6) 2)               ;CPF item count
    (enip-u16-set! bv (+ ENIP-HDR-LEN 8)  ENIP-ITEM-NULL)  ;item 1: null address
    (enip-u16-set! bv (+ ENIP-HDR-LEN 10) 0)
    (enip-u16-set! bv (+ ENIP-HDR-LEN 12) ENIP-ITEM-UNCONN);item 2: unconnected data
    (enip-u16-set! bv (+ ENIP-HDR-LEN 14) ciplen)
    (+ ENIP-HDR-LEN datalen)))

;;!Find the CIP response inside a SendRRData reply: returns the offset of the service-reply byte
;;!and the number of CIP bytes, or #f if the frame is not one.  It WALKS THE CPF ITEMS rather
;;!than assuming the unconnected item is second, because the item order is the sender's choice.
(define (enip-rr-response bv len)
  (and (>= len (+ ENIP-HDR-LEN 8))
       (= (enip-hdr-command bv) ENIP-CMD-SENDRRDATA)
       (let ((count (enip-u16-ref bv (+ ENIP-HDR-LEN 6))))
         (let loop ((i 0) (off (+ ENIP-HDR-LEN 8)))
           (cond
            ((>= i count) #f)
            ;; [B1113] EVERY READ BELOW MUST BE INSIDE THE FRAME WE WERE HANDED, and `ilen` comes
            ;; off the wire -- so the hop at the bottom of this loop is controlled by whatever sent
            ;; the frame.  One hop with ilen = 65535 puts `off` past the end of a 576-byte buffer,
            ;; the accessor RAISES, and because the driver is attached by wrapping `loop` that
            ;; raise unwinds past the application's loop body: the device stops doing everything
            ;; else it was doing.  A wrong length here does not produce a wrong answer, it produces
            ;; a read somewhere else, which is what separates these two fields from every other
            ;; byte in the frame.
            ((> (+ off 4) len) #f)
            (else
             (let ((type (enip-u16-ref bv off))
                   (ilen (enip-u16-ref bv (+ off 2))))
               (cond
                ;; an item whose stated length does not FIT the frame is not a length
                ((= type ENIP-ITEM-UNCONN)
                 (and (<= (+ off 4 ilen) len) (cons (+ off 4) ilen)))
                (else (loop (+ i 1) (+ off 4 ilen)))))))))))

;;; ---- CIP requests ------------------------------------------------------------------
;;!Wrap a request already written at `(enip-req-offset path)`, of length `n`, and finish the frame.
;;!With no path that is just the unconnected data item; with one, the request becomes the EMBEDDED
;;!MESSAGE of an Unconnected Send and the route path follows it.
;;!THE EMBEDDED MESSAGE IS PADDED TO AN EVEN LENGTH AND THE PAD IS NOT COUNTED IN ITS LENGTH
;;!FIELD -- it exists so the route path that follows starts on a 16-bit boundary.  An encoder that
;;!counts the pad, or omits it for an odd-length request, produces a frame whose route path a
;;!router reads one byte out of step -- and an odd-length request is the common case, because a
;;!symbolic segment for an odd-length tag name is itself padded.
(define (enip-wrap-request! bv handle ctx path n)
  (cond
   ((not (enip-routed? path)) (enip-finish-rr! bv handle ctx n #f))
   (else
    (let* ((o enip-rr-cip-offset)
           (eo (+ o ENIP-UCS-PROLOGUE))
           (pad (if (odd? n) 1 0))
           (rp (+ eo n pad))                      ;the route path starts here
           (pb (length path))
           (ppad (if (odd? pb) 1 0)))
      (enip-u8-set!  bv o CIP-SVC-UNCONN-SEND)
      (enip-u8-set!  bv (+ o 1) 2)                ;request path size, in words
      (enip-u8-set!  bv (+ o 2) #x20)             ;8-bit logical class...
      (enip-u8-set!  bv (+ o 3) #x06)             ;...Connection Manager
      (enip-u8-set!  bv (+ o 4) #x24)             ;8-bit logical instance...
      (enip-u8-set!  bv (+ o 5) #x01)             ;...instance 1
      (enip-u8-set!  bv (+ o 6) ENIP-UCS-TICK)
      (enip-u8-set!  bv (+ o 7) ENIP-UCS-TICKS)
      (enip-u16-set! bv (+ o 8) n)                ;embedded length, WITHOUT the pad
      (when (= pad 1) (enip-u8-set! bv (+ eo n) 0))
      (enip-u8-set! bv rp (quotient (+ pb ppad) 2))  ;route path size, in words
      (enip-u8-set! bv (+ rp 1) 0)                ;reserved
      (let loop ((i 0) (ps path))
        (unless (null? ps)
          (enip-u8-set! bv (+ rp 2 i) (car ps))
          (loop (+ i 1) (cdr ps))))
      (when (= ppad 1) (enip-u8-set! bv (+ rp 2 pb) 0))
      (enip-finish-rr! bv handle ctx (+ ENIP-UCS-PROLOGUE n pad 2 pb ppad) #f)))))

;;!Read Tag, or Read Tag Fragmented when an offset is given.  Returns the bytes written at `off`.
;;!PUT, NOT BUILD: this writes only the CIP request, so it can be either the whole payload or the
;;!embedded message of an Unconnected Send.  That split is why it is `cip-` and its caller `enip-`.
(define (cip-put-read! bv off name count offset)
  (let* ((frag (and offset #t))
         (pathlen (cip-put-symbolic! bv (+ off 2) name)))
    (enip-u8-set! bv off (if frag CIP-SVC-READ-FRAG CIP-SVC-READ))
    (enip-u8-set! bv (+ off 1) (quotient pathlen 2))     ;path size, in 16-bit words
    (let ((d (+ off 2 pathlen)))
      (enip-u16-set! bv d count)
      (when frag (enip-u32-set! bv (+ d 2) offset))
      (+ 2 pathlen 2 (if frag 4 0)))))

(define (enip-build-read! bv handle ctx path name count offset)
  (let ((n (cip-put-read! bv (enip-req-offset path) name count offset)))
    (enip-wrap-request! bv handle ctx path n)))

;;!Write Tag.  `payload` is the already-encoded element data and `code` its CIP type.
(define (cip-put-write! bv off name code count payload plen)
  (let ((pathlen (cip-put-symbolic! bv (+ off 2) name)))
    (enip-u8-set! bv off CIP-SVC-WRITE)
    (enip-u8-set! bv (+ off 1) (quotient pathlen 2))
    (let ((d (+ off 2 pathlen)))
      (enip-u16-set! bv d code)
      (enip-u16-set! bv (+ d 2) count)
      (bytevector-copy! bv (+ d 4) payload 0 plen)
      (+ 2 pathlen 4 plen))))

(define (enip-build-write! bv handle ctx path name code count payload plen)
  (let ((n (cip-put-write! bv (enip-req-offset path) name code count payload plen)))
    (enip-wrap-request! bv handle ctx path n)))

;;; ---- values ------------------------------------------------------------------------
;;!Decode one element.  BOOL becomes a Scheme boolean, not 0 and 1, because in Scheme `0` is TRUE:
;;!a bit returned as an integer makes `(when (enip-read s "Run_Cmd") ...)` fire on a controller that
;;!is telling us it is stopped, and nothing about that expression looks wrong.
(define (cip-decode-element bv off code)
  (cond ((= code CIP-TYPE-BOOL)  (not (= 0 (enip-u8-ref bv off))))
        ((= code CIP-TYPE-SINT)  (let ((u (enip-u8-ref bv off))) (if (>= u 128) (- u 256) u)))
        ((= code CIP-TYPE-USINT) (enip-u8-ref bv off))
        ((= code CIP-TYPE-INT)   (enip-i16-ref bv off))
        ((= code CIP-TYPE-UINT)  (enip-u16-ref bv off))
        ((= code CIP-TYPE-DINT)  (enip-i32-ref bv off))
        ((= code CIP-TYPE-UDINT) (enip-u32-ref bv off))
        ((= code CIP-TYPE-LINT)  (enip-i64-ref bv off))
        ((= code CIP-TYPE-ULINT) (+ (enip-u32-ref bv off) (* 4294967296 (enip-u32-ref bv (+ off 4)))))
        ((= code CIP-TYPE-REAL)  (enip-f32-ref bv off))
        ((= code CIP-TYPE-LREAL) (enip-f64-ref bv off))
        (else #f)))

;;!Encode one element into `bv` at `off`; returns bytes written, or #f if the value does not fit
;;!the type.  A refusal here is how a wrong-typed write fails at the call instead of on the wire.
(define (cip-encode-element! bv off code v)
  (cond ((= code CIP-TYPE-BOOL)  (enip-u8-set! bv off (if v 1 0)) 1)
        ((or (= code CIP-TYPE-SINT) (= code CIP-TYPE-USINT))
         (and (number? v) (begin (enip-u8-set! bv off (if (< v 0) (+ v 256) v)) 1)))
        ((or (= code CIP-TYPE-INT) (= code CIP-TYPE-UINT))
         (and (number? v) (begin (enip-u16-set! bv off (if (< v 0) (+ v 65536) v)) 2)))
        ((or (= code CIP-TYPE-DINT) (= code CIP-TYPE-UDINT))
         (and (number? v) (begin (enip-u32-set! bv off (if (< v 0) (+ v 4294967296) v)) 4)))
        ((or (= code CIP-TYPE-LINT) (= code CIP-TYPE-ULINT))
         (and (number? v) (begin (enip-i64-set! bv off v) 8)))
        ((= code CIP-TYPE-REAL)  (and (number? v) (begin (enip-f32-set! bv off v) 4)))
        ((= code CIP-TYPE-LREAL) (and (number? v) (begin (enip-f64-set! bv off v) 8)))
        (else #f)))

;;; ---- the predefined STRING structure ----------------------------------------------
;;!A ControlLogix STRING is NOT an atomic type: it is a predefined structure of `.LEN`, a DINT,
;;!followed by `.DATA`, 82 single bytes.  A read of one therefore comes back as structured data
;;!with a two-byte structure handle ahead of the contents, which is why it is handled here by name
;;!rather than through the atomic type table.  User-defined structures are not supported; this one
;;!is, because string tags -- recipe names, batch identifiers, status text -- are ordinary things
;;!for a field device to exchange.
(define CIP-STRING-DATA-MAX 82)

;;!`off` is the TYPE CODE of a read reply, which is where every caller already has it.  The layout
;;!from there is: type (2), structure handle (2), `.LEN` (4), then `.DATA`.
;;!A READ REPLY CARRIES NO ELEMENT COUNT and a write request does -- so the two layouts differ by
;;!one field, and conflating them reads `.LEN` from two bytes of the handle.
(define CIP-STRING-DATA-OFF 8)

(define (cip-decode-string bv off avail)
  (and (>= avail CIP-STRING-DATA-OFF)
       (let ((n (enip-i32-ref bv (+ off 4))))
         (and (>= n 0) (<= n CIP-STRING-DATA-MAX) (>= avail (+ CIP-STRING-DATA-OFF n))
              (let ((s (make-string n #\space)))
                (let loop ((i 0))
                  (if (>= i n)
                      s
                      (begin (string-set! s i
                                (integer->char (enip-u8-ref bv (+ off CIP-STRING-DATA-OFF i))))
                             (loop (+ i 1))))))))))

;;!The structure handle a read reported.  It is the CONTROLLER's, not ours, so it is remembered
;;!from a read and never assumed: a write that invented one would be refused by real hardware
;;!while passing against any simulator that invented the same one.
(define (cip-reply-struct-handle bv off) (enip-u16-ref bv (+ off 2)))

;;!Encode a STRING structure: the handle is supplied by the caller, because it is the controller's
;;!own and is learned from a read rather than assumed.  The full `.DATA` array is sent, zero-filled
;;!past `.LEN`, which is what the structure's declared size requires.
(define (cip-encode-string! bv off s)
  (let ((n (string-length s)))
    (and (<= n CIP-STRING-DATA-MAX)
         (begin
           (enip-u32-set! bv off n)
           (let loop ((i 0))
             (if (< i CIP-STRING-DATA-MAX)
                 (begin (enip-u8-set! bv (+ off 4 i)
                                     (if (< i n) (char->integer (string-ref s i)) 0))
                        (loop (+ i 1)))
                 (+ 4 CIP-STRING-DATA-MAX)))))))

;;!A Write Tag whose value is the predefined STRING structure.  The type field is the pair
;;!{0x02A0, structure handle}, then the element count, then `.LEN` and the full 82-byte `.DATA`
;;!zero-filled past it -- the structure's declared size, not the string's length.
(define (enip-build-write-string! bv handle ctx path name shandle s)
  (let* ((off (enip-req-offset path))
         (pathlen (cip-put-symbolic! bv (+ off 2) name)))
    (enip-u8-set! bv off CIP-SVC-WRITE)
    (enip-u8-set! bv (+ off 1) (quotient pathlen 2))
    (let ((d (+ off 2 pathlen)))
      (enip-u16-set! bv d CIP-TYPE-STRUCT)
      (enip-u16-set! bv (+ d 2) shandle)
      (enip-u16-set! bv (+ d 4) 1)
      (let ((n (cip-encode-string! bv (+ d 6) s)))
        (and n (enip-wrap-request! bv handle ctx path (+ 2 pathlen 6 n)))))))

;;; ---- the session -------------------------------------------------------------------
;;; A session is a vector rather than an association list: it is read several times per main-loop
;;; tick, and a vector reference is a constant-time slot read where an `assq` walks a list.

(define ENIP-SESS-SLOTS 19)
(define (enip-sess-state s)        (vector-ref s 0))
(define (enip-sess-state! s v)     (vector-set! s 0 v))
(define (enip-sess-port s)         (vector-ref s 1))
(define (enip-sess-port! s v)      (vector-set! s 1 v))
(define (enip-sess-host s)         (vector-ref s 2))
(define (enip-sess-tcpport s)      (vector-ref s 3))
(define (enip-sess-path s)         (vector-ref s 4))
(define (enip-sess-handle s)       (vector-ref s 5))
(define (enip-sess-handle! s v)    (vector-set! s 5 v))
(define (enip-sess-rx s)           (vector-ref s 6))
(define (enip-sess-rxlen s)        (vector-ref s 7))
(define (enip-sess-rxlen! s v)     (vector-set! s 7 v))
(define (enip-sess-tx s)           (vector-ref s 8))
(define (enip-sess-txlen s)        (vector-ref s 9))
(define (enip-sess-txlen! s v)     (vector-set! s 9 v))
(define (enip-sess-txsent s)       (vector-ref s 10))
(define (enip-sess-txsent! s v)    (vector-set! s 10 v))
(define (enip-sess-tags s)         (vector-ref s 11))
(define (enip-sess-tags! s v)      (vector-set! s 11 v))
(define (enip-sess-deadline s)     (vector-ref s 12))
(define (enip-sess-deadline! s v)  (vector-set! s 12 v))
(define (enip-sess-backoff s)      (vector-ref s 13))
(define (enip-sess-backoff! s v)   (vector-set! s 13 v))
(define (enip-sess-pending s)      (vector-ref s 14))
(define (enip-sess-pending! s v)   (vector-set! s 14 v))
(define (enip-sess-writeq s)       (vector-ref s 15))
(define (enip-sess-writeq! s v)    (vector-set! s 15 v))
(define (enip-sess-ctx s)          (vector-ref s 16))
(define (enip-sess-ctx! s v)       (vector-set! s 16 v))
(define (enip-sess-frag s)         (vector-ref s 17))   ;accumulated fragment bytes, or #f
(define (enip-sess-frag! s v)      (vector-set! s 17 v))
(define (enip-sess-cdl s)          (vector-ref s 18))   ;this session's connect deadline, ms

;;; A tag record.  `stamp` is when the value arrived, which is what `enip-tag-age` reports -- and
;;; the reason a value is KEPT when a session drops: a supervisory program usually wants last
;;; known and how old rather than a hole.
(define (enip-tag-new name interval)
  (let ((t (make-vector 9 #f)))
    (vector-set! t 0 name)
    (vector-set! t 1 interval)
    (vector-set! t 8 1)                  ;elements requested; see enip-poll!
    (vector-set! t 2 0)                  ;next due, ms
    (vector-set! t 5 'no-data)
    t))
(define (enip-tagr-name t)      (vector-ref t 0))
(define (enip-tagr-interval t)  (vector-ref t 1))
(define (enip-tagr-due t)       (vector-ref t 2))
(define (enip-tagr-due! t v)    (vector-set! t 2 v))
(define (enip-tagr-value t)     (vector-ref t 3))
(define (enip-tagr-value! t v)  (vector-set! t 3 v))
(define (enip-tagr-stamp t)     (vector-ref t 4))
(define (enip-tagr-stamp! t v)  (vector-set! t 4 v))
(define (enip-tagr-status t)    (vector-ref t 5))
(define (enip-tagr-status! t v) (vector-set! t 5 v))
(define (enip-tagr-type t)      (vector-ref t 6))
(define (enip-tagr-type! t v)   (vector-set! t 6 v))
(define (enip-tagr-shandle t)   (vector-ref t 7))
(define (enip-tagr-shandle! t v)(vector-set! t 7 v))
(define (enip-tagr-count t)     (vector-ref t 8))
(define (enip-tagr-count! t v)  (vector-set! t 8 v))

(define (enip-find-tag s name)
  (let loop ((ts (enip-sess-tags s)))
    (cond ((null? ts) #f)
          ((string=? (enip-tagr-name (car ts)) name) (car ts))
          (else (loop (cdr ts))))))

;;; ---- timers ------------------------------------------------------------------------
;;; Settings, so a slow link or a busy controller is a configuration change rather than an edit.
(define enip-connect-deadline-ms (setting 'cip_connect_deadline_ms 2000))
(define enip-register-timeout-ms (setting 'cip_register_timeout_ms 1000))
(define enip-request-timeout-ms  (setting 'cip_request_timeout_ms  1000))
(define enip-backoff-min-ms      (setting 'cip_backoff_min_ms      500))
(define enip-backoff-max-ms      (setting 'cip_backoff_max_ms      30000))
(define enip-writeq-depth        (setting 'cip_writeq_depth        8))

;;; ---- construction ------------------------------------------------------------------
;;!Open a session.  Returns the session immediately -- it does NOT wait for the connection, and
;;!`enip-session-state` reports progress -- or #f if the arguments are unusable.  `path` is the CIP
;;!route to the processor in its rack: '(1 0) is port 1, the backplane, slot 0, which is where the
;;!CPU sits in most racks.  A controller in another slot, or behind a bridge, needs its own path.
(define (enip-connect host . opts)
  (and enip-available?
       (string? host)
       (let ((tcpport (if (pair? opts) (car opts) 44818))
             (rest    (if (pair? opts) (cdr opts) (list))))
         ;; THE SECOND ARGUMENT IS THE CONNECT DEADLINE, in ms; absent or non-positive, the default.
         (let ((cdl  (if (and (pair? rest) (number? (car rest)) (> (car rest) 0))
                         (car rest)
                         enip-connect-deadline-ms))
               (path (if (and (pair? rest) (pair? (cdr rest))) (cadr rest) (list 1 0)))
               (s    (make-vector ENIP-SESS-SLOTS #f)))
           (vector-set! s 0 'disconnected)
           (vector-set! s 2 host)
           (vector-set! s 3 tcpport)
           (vector-set! s 4 path)
           (vector-set! s 5 0)
           (vector-set! s 6 (make-bytevector ENIP-BUF-LEN 0))
           (vector-set! s 7 0)
           (vector-set! s 8 (make-bytevector ENIP-BUF-LEN 0))
           (vector-set! s 9 0)
           (vector-set! s 10 0)
           (vector-set! s 11 (list))
           (vector-set! s 12 0)
           (vector-set! s 13 enip-backoff-min-ms)
           (vector-set! s 15 (list))
           (vector-set! s 16 1)
           (vector-set! s 18 cdl)
           s))))

(define (enip-session-state s) (enip-sess-state s))

;;!Drop the connection.  Tells the controller first when there is a session to unregister, because
;;!a controller holds a finite number of them and one abandoned without notice stays held until it
;;!times out -- which on a busy processor is how a device that reconnects often runs it out.
(define (enip-close s)
  (let ((p (enip-sess-port s)))
    (when (and p (> (enip-sess-handle s) 0) (eq? (enip-sess-state s) 'idle))
      (let ((n (enip-build-unregister! (enip-sess-tx s) (enip-sess-handle s) (enip-sess-ctx s))))
        (write-bytevector (enip-sess-tx s) p 0 n)))
    (when p (close-port p)))
  (enip-sess-port! s #f)
  (enip-sess-handle! s 0)
  (enip-sess-pending! s #f)
  (enip-sess-state! s 'disconnected)
  (enip-sess-deadline! s (+ (millis) (enip-sess-backoff s)))
  #t)

;;; ---- receiving ---------------------------------------------------------------------
;;!Accumulate one frame across as many ticks as it takes.  Answers 'frame when a whole
;;!encapsulation frame is in the buffer, 'incomplete when more is still coming, 'eof when the peer
;;!has gone, or 'oversize when the declared length will not fit the buffer.
;;!
;;!A RETURN OF ZERO FROM `read-bytevector-avail!` MEANS "OPEN, NOTHING YET" -- NOT end of stream.
;;!End of stream is distinguished by `u8-ready?`, which answers #t at EOF precisely so a drain loop
;;!cannot spin on a peer that has hung up.
(define (enip-rx-step! s)
  (let* ((p (enip-sess-port s))
         (rx (enip-sess-rx s))
         (have (enip-sess-rxlen s))
         (total (if (< have ENIP-HDR-LEN) ENIP-HDR-LEN (+ ENIP-HDR-LEN (enip-hdr-length rx)))))
    (cond ((> total ENIP-BUF-LEN) 'oversize)
          ((>= have total) 'frame)
          (else
           ;; ASK `u8-ready?` BEFORE THE READ, NEVER AFTER, AND DO NOT REORDER THESE TWO LINES.
           ;; `u8-ready?` answers #t both for a byte waiting and at end of stream, so "the read
           ;; gave nothing AND the port was ready" is what tells a closed peer from a quiet one --
           ;; and that inference holds only if the readiness was true BEFORE the read.  Asked
           ;; after, a reply arriving between the two calls reads as EOF and a healthy session is
           ;; torn down with its own answer unread in the socket buffer.  This way round a ready
           ;; socket cannot become un-ready, so the race can only make the read return more.
           ;; Reading twice is not a fix; the second read has a window of its own.  [B1108]
           (let* ((was-ready (u8-ready? p))
                  (n (read-bytevector-avail! rx have (- total have) p)))
             (cond ((> n 0)
                    (enip-sess-rxlen! s (+ have n))
                    (let* ((h2 (+ have n))
                           (t2 (if (< h2 ENIP-HDR-LEN) ENIP-HDR-LEN
                                   (+ ENIP-HDR-LEN (enip-hdr-length rx)))))
                      (cond ((> t2 ENIP-BUF-LEN) 'oversize)
                            ((>= h2 t2) 'frame)
                            (else 'incomplete))))
                   (was-ready 'eof)
                   (else 'incomplete)))))))

(define (enip-rx-reset! s) (enip-sess-rxlen! s 0))

;;; ---- sending -----------------------------------------------------------------------
;;!Send what is in the transmit buffer, carrying a partial send across ticks.  `write-bytevector`
;;!returns the count ACTUALLY written, so a short write is visible -- and on a stalled socket it is
;;!the normal outcome, not an exotic one.  Answers #t when the whole frame has gone.
(define (enip-tx-step! s)
  (let ((p (enip-sess-port s))
        (sent (enip-sess-txsent s))
        (len (enip-sess-txlen s)))
    (if (>= sent len)
        #t
        (let ((n (write-bytevector (enip-sess-tx s) p sent len)))
          (enip-sess-txsent! s (+ sent (if (> n 0) n 0)))
          (>= (enip-sess-txsent s) len)))))

(define (enip-tx-arm! s len)
  (enip-sess-txlen! s len)
  (enip-sess-txsent! s 0)
  (enip-sess-ctx! s (+ 1 (enip-sess-ctx s))))

;;; ---- failure -----------------------------------------------------------------------
;;!One transition, reached from every state, so there is no per-state error branch to get wrong.
;;!A cached value is KEPT and marked stale rather than discarded: `enip-tag-age` still reports how
;;!old it is, `enip-tag-status` reports 'disconnected, and `enip-value` answers no-data -- so a
;;!caller that has not thought about staleness cannot act on an old number by accident, while one
;;!that has can ask.  The poll list survives too: it is configuration, not session state.
(define (enip-fail! s why)
  (let ((p (enip-sess-port s)))
    (when p (close-port p)))
  (enip-sess-port! s #f)
  (enip-sess-handle! s 0)
  ;; A TAG WHOSE REQUEST WAS IN FLIGHT WHEN THE SESSION DIED MUST NOT BE LEFT AT 'no-data.
  ;; 'no-data means "in the poll list, nothing has arrived yet" -- i.e. KEEP WAITING -- and for a
  ;; request that was answered with a hangup that is the wrong instruction as well as the wrong
  ;; fact.  The loop below converts an 'ok tag to 'disconnected, which covers every tag that has
  ;; ever had a value; this covers the one that never had.  Set before `pending` is cleared, and
  ;; only when nothing more
  ;; specific has been recorded for this failure -- the timeout path writes 'timeout first and
  ;; that is the better answer, so it is preserved.
  (let ((pend (enip-sess-pending s)))
    (when (and pend (eq? (enip-tagr-status pend) 'no-data))
      (enip-tagr-status! pend 'disconnected)))
  (enip-sess-pending! s #f)
  (enip-sess-frag! s #f)
  (enip-rx-reset! s)
  (let loop ((ts (enip-sess-tags s)))
    (unless (null? ts)
      (when (eq? (enip-tagr-status (car ts)) 'ok) (enip-tagr-status! (car ts) 'disconnected))
      (loop (cdr ts))))
  (enip-sess-backoff! s (min enip-backoff-max-ms (* 2 (enip-sess-backoff s))))
  (enip-sess-deadline! s (+ (millis) (enip-sess-backoff s)))
  (enip-sess-state! s 'disconnected)
  why)

;;; ---- replies -----------------------------------------------------------------------
;;!Decode a read reply into a Scheme value.  A single element answers as itself; several answer as
;;!a vector.  AN ARRAY READS AS A VECTOR EVEN WITH ONE ELEMENT when the request asked for several,
;;!so a caller never has to discover the arity before it can write the access.
(define (cip-decode-reply bv off len want-vector)
  (let ((code (enip-u16-ref bv off)))
    (cond
     ((= code CIP-TYPE-STRUCT)
      (let ((str (cip-decode-string bv off len)))
        (and str (cons code str))))
     (else
      (let ((w (cip-type-width code)))
        (and w
             (let ((n (quotient (- len 2) w)))
               (and (> n 0)
                    (cons code
                          (if (and (= n 1) (not want-vector))
                              (cip-decode-element bv (+ off 2) code)
                              (let ((v (make-vector n #f)))
                                (let loop ((i 0))
                                  (if (>= i n)
                                      v
                                      (begin (vector-set! v i
                                                (cip-decode-element bv (+ off 2 (* i w)) code))
                                             (loop (+ i 1))))))))))))))))

;;!Handle a complete frame while awaiting a reply.  Two fields of the frame are checked before its
;;!data is believed.  The sender CONTEXT: a reply whose context is not the one we sent belongs to a
;;!request we have already abandoned, and taking it as the answer to the current one would attribute
;;!a stale value to a fresh read.  And the SESSION HANDLE, once one has been granted: a reply
;;!carrying a different handle was not produced for this session at all.
(define (enip-handle-reply! s)
  (let* ((rx (enip-sess-rx s))
         (tag (enip-sess-pending s))
         ;; CAPTURED BEFORE THE RESET, because the arms below need the frame's length to bound
         ;; their own reads and `enip-rx-reset!` zeroes it.  [B1113]
         (rxl (enip-sess-rxlen s))
         (resp (enip-rr-response rx rxl)))
    (enip-rx-reset! s)
    (cond
     ((not tag) (enip-sess-state! s 'idle) 'ok)
     ((not (= (enip-hdr-context rx) (enip-sess-ctx s))) 'stale)
     ;; THE SESSION HANDLE IS CHECKED TOO.  Every request after registration carries the handle the
     ;; controller gave us, and the controller echoes it; a reply bearing a different one was not
     ;; produced for this session, so its data is not an answer to anything we asked.  No ordinary
     ;; counterpart gets this wrong, which is exactly why it was worth making verifiable rather than
     ;; assumed: a proxy, a reused connection, or a controller that has restarted and re-registered
     ;; can all put a frame with a stale handle in front of this code.  Only enforced once a handle
     ;; has been granted -- before that there is nothing to compare against.
     ((and (> (enip-sess-handle s) 0)
           (not (= (enip-hdr-handle rx) (enip-sess-handle s))))
      (enip-tagr-status! tag 'wrong-session)
      (enip-sess-pending! s #f)
      (enip-sess-state! s 'idle)
      'wrong-session)
     ;; THE ENCAPSULATION HEADER CARRIES ITS OWN STATUS, and a peer can reject a request at that
     ;; level -- before any CIP is involved -- by answering a header with a non-zero status and no
     ;; data at all.  Reported as `(enip . code)` so it is not confused with a CIP status: the two
     ;; mean different things and point at different halves of the stack.
     ;; A third-party tag server answers an unknown tag with exactly this -- a 24-byte
     ;; SendRRData, length 0, encapsulation status 0x08 -- and then closes.
     ((not (= (enip-hdr-status rx) 0))
      (enip-tagr-status! tag (cons 'enip (enip-hdr-status rx)))
      (enip-sess-pending! s #f)
      (enip-sess-state! s 'idle)
      'enip-error)
     ((not resp) (enip-tagr-status! tag 'wrong-type) (enip-sess-pending! s #f)
                 (enip-sess-state! s 'idle) 'malformed)
     ;; [B1113] THE ITEM MUST BE ABLE TO HOLD THE PROLOGUE IT CLAIMS TO CONTAIN.  A CIP reply is
     ;; four bytes of prologue plus two per additional status word; an item shorter than that makes
     ;; the data length below NEGATIVE, and the arithmetic then indexes outside the buffer and
     ;; raises ([B1110] is the same arithmetic).  Refused as a length fault, which is what it is.
     ((let ((o (car resp)) (ilen (cdr resp)))
        (or (< ilen 4)                                  ;cannot hold the prologue
            (> (+ o 4) rxl)                             ;the prologue is outside the frame
            (let ((aw (enip-u8-ref rx (+ o 3))))
              (or (< ilen (+ 4 (* 2 aw)))               ;additional status words do not fit
                  (> (+ o 4 (* 2 aw)) rxl)))))          ;the data would start outside the frame
      (enip-tagr-status! tag 'wrong-length)
      (enip-sess-pending! s #f)
      (enip-sess-state! s 'idle)
      'malformed)
     (else
      (let* ((o (car resp))
             (ilen (cdr resp))
             (addwords (enip-u8-ref rx (+ o 3)))
             (doff (+ o 4 (* 2 addwords)))
             (dlen (- ilen (- doff o)))
             (st (enip-u8-ref rx (+ o 2)))
             (sym (cip-status->symbol st)))
        (enip-sess-pending! s #f)
        (enip-sess-state! s 'idle)
        (cond
         ;; PARTIAL TRANSFER: keep this chunk and ask for the next one.  The session stays in
         ;; `awaiting` -- this is the same state doing the same thing with an offset, which is why
         ;; fragmentation needed no new mechanism.
         ((eq? sym 'partial)
          (let ((code (enip-u16-ref rx doff))
                (chunk (- dlen 2)))     ;past the type code a fragment repeats
            (cond
             ;; [B1110] A PARTIAL TRANSFER WITH NO DATA IS NOT PROGRESS, AND IT IS WHAT A REAL PLC
             ;; SENDS when packed requests leave no room.  `(- dlen 2)` is NEGATIVE for an empty
             ;; reply, and a raise out of `enip-tick!` breaks the main loop it is called from; a
             ;; zero-length chunk also advances the offset by nothing, so re-requesting would be an
             ;; endless round trip that never times out.  So: abandon the read, report it, never
             ;; re-request.
             ((<= chunk 0)
              (enip-sess-frag! s #f)
              (enip-tagr-status! tag 'too-big)
              'no-progress)
             ((not (enip-frag-accum! s code rx (+ doff 2) chunk))
                   (enip-tagr-status! tag 'too-big)
                   (enip-sess-frag! s #f)
                   'too-big)
             (else (enip-send-read-frag! s tag (vector-ref (enip-sess-frag s) 1))
                   'partial))))
         ((not (eq? sym 'ok)) (enip-sess-frag! s #f) (enip-tagr-status! tag sym) sym)
         ;; A WRITE REPLY CARRIES NO DATA, so it must not be decoded as a read reply -- doing that
         ;; records every SUCCESSFUL write as 'wrong-type, which then withholds the tag's value
         ;; from `enip-read` until the next poll happens to refresh it.  The service code is taken
         ;; from the REPLY rather than remembered, so a reply to a request we have abandoned is
         ;; judged by what it actually is.
         ((= (bitwise-and (enip-u8-ref rx o) #x7f) CIP-SVC-WRITE)
          (enip-tagr-status! tag 'ok)
          'written)
         (else
          (let ((dec (cond
                      ;; The last chunk of a fragmented read: add it, then decode the whole thing.
                      ((enip-sess-frag s)
                       (and (enip-frag-accum! s (enip-u16-ref rx doff) rx (+ doff 2) (- dlen 2))
                            (enip-frag-finish! s)))
                      ;; A tag declared with several elements reads as a vector even when the
                      ;; controller sent one, so a caller never has to discover the arity.
                      (else (cip-decode-reply rx doff dlen
                                              (> (or (enip-tagr-count tag) 1) 1))))))
            (cond (dec (enip-tagr-type! tag (car dec))
                       (when (= (car dec) CIP-TYPE-STRUCT)
                         (enip-tagr-shandle! tag (cip-reply-struct-handle rx doff)))
                       (enip-tagr-value! tag (cdr dec))
                       (enip-tagr-stamp! tag (millis))
                       (enip-tagr-status! tag 'ok)
                       'ok)
                  (else (enip-tagr-status! tag 'wrong-type) 'wrong-type))))))))))

;;; ---- requests ----------------------------------------------------------------------
(define (enip-send-read! s tag)
  (enip-sess-frag! s #f)
  (let ((n (enip-build-read! (enip-sess-tx s) (enip-sess-handle s) (+ 1 (enip-sess-ctx s))
                             (enip-sess-path s)
                             (enip-tagr-name tag) (or (enip-tagr-count tag) 1) #f)))
    (enip-tx-arm! s n)
    (enip-sess-pending! s tag)
    (enip-rx-reset! s)
    (enip-sess-deadline! s (+ (millis) enip-request-timeout-ms))
    (enip-sess-state! s 'awaiting)))

;;; ---- fragmented reads ---------------------------------------------------------------
;;; An array too large for one unconnected reply comes back in pieces: the controller answers
;;; Partial Transfer and the client re-requests from a byte offset with Read Tag Fragmented.  It is
;;; request/response like everything else, so it needs no new mechanism -- one more thing the
;;; `awaiting` state can decide to do, carrying an offset.
(define enip-frag-max-bytes (setting 'cip_frag_max_bytes 2048))

;;!Append one chunk.  Answers #f when the accumulation would exceed the cap, which is a REFUSAL
;;!rather than a truncation: half an array decoded as a whole one is a plausible-looking answer.
(define (enip-frag-accum! s code bv off n)
  (let ((f (or (enip-sess-frag s)
               (let ((nf (vector code 0 (make-bytevector enip-frag-max-bytes 0))))
                 (enip-sess-frag! s nf)
                 nf))))
    (let ((used (vector-ref f 1)))
      (and (<= (+ used n) enip-frag-max-bytes)
           (begin (bytevector-copy! (vector-ref f 2) used bv off (+ off n))
                  (vector-set! f 1 (+ used n))
                  #t)))))

;;!Decode everything accumulated.  ALWAYS A VECTOR: a value that had to be fragmented is an array
;;!by definition, so there is no scalar case to get wrong here.
(define (enip-frag-finish! s)
  (let* ((f (enip-sess-frag s))
         (code (vector-ref f 0))
         (used (vector-ref f 1))
         (buf (vector-ref f 2))
         (w (cip-type-width code)))
    (enip-sess-frag! s #f)
    (and w (> w 0)
         (let* ((n (quotient used w))
                (v (make-vector n #f)))
           (let loop ((i 0))
             (if (>= i n)
                 (cons code v)
                 (begin (vector-set! v i (cip-decode-element buf (* i w) code))
                        (loop (+ i 1)))))))))

(define (enip-send-read-frag! s tag offset)
  (let ((n (enip-build-read! (enip-sess-tx s) (enip-sess-handle s) (+ 1 (enip-sess-ctx s))
                             (enip-sess-path s)
                             (enip-tagr-name tag) (or (enip-tagr-count tag) 1) offset)))
    (enip-tx-arm! s n)
    (enip-sess-pending! s tag)
    (enip-rx-reset! s)
    (enip-sess-deadline! s (+ (millis) enip-request-timeout-ms))
    (enip-sess-state! s 'awaiting)))

;;!Infer a CIP type for a write.  The tag's own type is used when a read has already learned it,
;;!which is the normal case for anything being polled.  Otherwise it is inferred from the Scheme
;;!value -- an exact integer is written as a DINT and an inexact as a REAL, which is what a
;;!ControlLogix setpoint almost always is.  A STRING cannot be inferred: its structure handle is
;;!the controller's and is only known from a read, so a string write to a never-read tag is
;;!refused rather than guessed.
(define (enip-write-type tag v)
  (cond ((and tag (enip-tagr-type tag)) (enip-tagr-type tag))
        ((string? v) #f)                 ;a structure handle cannot be inferred -- see below
        ((boolean? v) CIP-TYPE-BOOL)
        ((and (number? v) (exact? v)) CIP-TYPE-DINT)
        ((number? v) CIP-TYPE-REAL)
        (else #f)))

(define (enip-send-write! s name v)
  (let* ((tag (enip-find-tag s name))
         (code (enip-write-type tag v))
         (scratch (make-bytevector 96 0)))
    (cond
     ((not code) (when tag (enip-tagr-status! tag 'wrong-type)) #f)
     ((and (= code CIP-TYPE-STRUCT) (string? v))
      ;; A STRING write needs the structure handle the controller reported on a read, so a write
      ;; to a string tag that has never been read is REFUSED rather than sent with a guess.
      (cond
       ((not (and tag (enip-tagr-shandle tag)))
        (when tag (enip-tagr-status! tag 'no-data))
        #f)
       (else
        (let ((n (enip-build-write-string! (enip-sess-tx s) (enip-sess-handle s)
                                           (+ 1 (enip-sess-ctx s)) (enip-sess-path s) name
                                           (enip-tagr-shandle tag) v)))
          (cond ((not n) (enip-tagr-status! tag 'wrong-length) #f)
                (else (enip-tx-arm! s n)
                      (enip-sess-pending! s tag)
                      (enip-rx-reset! s)
                      (enip-sess-deadline! s (+ (millis) enip-request-timeout-ms))
                      (enip-sess-state! s 'awaiting)
                      #t))))))
     ;; An ARRAY write: the vector must be exactly as long as the tag was declared, because a
     ;; shorter one is a partial write -- a different operation, needing the fragmented service --
     ;; and silently doing a different operation than the one asked for is the failure this whole
     ;; design is arranged to avoid.
     ((vector? v)
      (let ((w (cip-type-width code))
            (want (or (and tag (enip-tagr-count tag)) (vector-length v))))
        (cond
         ((not (= (vector-length v) want))
          (when tag (enip-tagr-status! tag 'wrong-length)) #f)
         ((or (not w) (> (* w (vector-length v)) 400))
          (when tag (enip-tagr-status! tag 'too-big)) #f)
         (else
          (let ((big (make-bytevector (* w (vector-length v)) 0)))
            (let loop ((i 0))
              (cond
               ((< i (vector-length v))
                (if (cip-encode-element! big (* i w) code (vector-ref v i))
                    (loop (+ i 1))
                    (begin (when tag (enip-tagr-status! tag 'wrong-type)) #f)))
               (else
                (let ((n (enip-build-write! (enip-sess-tx s) (enip-sess-handle s)
                                            (+ 1 (enip-sess-ctx s)) (enip-sess-path s) name code
                                            (vector-length v) big (* w (vector-length v)))))
                  (enip-tx-arm! s n)
                  (enip-sess-pending! s tag)
                  (enip-rx-reset! s)
                  (enip-sess-deadline! s (+ (millis) enip-request-timeout-ms))
                  (enip-sess-state! s 'awaiting)
                  #t))))))))) 
     (else
      (let ((plen (cip-encode-element! scratch 0 code v)))
        (cond
         ((not plen) (when tag (enip-tagr-status! tag 'wrong-type)) #f)
         (else
          (let ((n (enip-build-write! (enip-sess-tx s) (enip-sess-handle s) (+ 1 (enip-sess-ctx s))
                                      (enip-sess-path s) name code 1 scratch plen)))
            (enip-tx-arm! s n)
            ;; A write to a tag that is not in the list REGISTERS it with an interval of 0, so
            ;; its status is reachable through `enip-tag-status` afterwards.  A transient record
            ;; would carry the outcome of the write and then be unreachable, which reads to the
            ;; caller exactly like a write that was never attempted.
            (enip-sess-pending! s (or tag
                                     (let ((t (enip-tag-new name 0)))
                                       (enip-sess-tags! s (cons t (enip-sess-tags s)))
                                       t)))
            (enip-rx-reset! s)
            (enip-sess-deadline! s (+ (millis) enip-request-timeout-ms))
            (enip-sess-state! s 'awaiting)
            #t))))))))

;;!The next tag due for a poll, or #f.  Writes are serviced before polls by the caller: a setpoint
;;!is a command and a poll is housekeeping.
(define (enip-next-due s now)
  (let loop ((ts (enip-sess-tags s)) (best #f))
    (cond ((null? ts) best)
          ((and (> (enip-tagr-interval (car ts)) 0)
                (>= now (enip-tagr-due (car ts)))
                (or (not best) (< (enip-tagr-due (car ts)) (enip-tagr-due best))))
           (loop (cdr ts) (car ts)))
          (else (loop (cdr ts) best)))))

(define (enip-tagr-interval! t v) (vector-set! t 1 v))

;;; ---- the state machine -------------------------------------------------------------
;;; Five states, ONE request in flight.  A controller will accept several, and pipelining them is
;;; an optimisation for later; one keeps the driver a plain state variable and matches the tick
;;; model exactly.  Every state reaches `enip-fail!` on socket end-of-file or error.

(define enip-write-budget-ms (setting 'cip_write_budget_ms 2))

(define (enip-start-connect! s)
  ;; A timeout of 0 asks for a NON-BLOCKING connect: the port comes back at once and
  ;; `port-connect-status` reports progress, so no tick ever waits on a peer that may be absent.
  (let ((p (open-tcp-client-port (enip-sess-host s) (enip-sess-tcpport s) 0)))
    (cond ((not p) (enip-fail! s 'open-failed))
          (else
           ;; Bound how long a send may block, so a stalled socket cannot overrun the loop budget.
           (when (defined? 'set-port-write-budget-ms!)
             (set-port-write-budget-ms! p enip-write-budget-ms))
           (enip-sess-port! s p)
           (enip-rx-reset! s)
           (enip-sess-deadline! s (+ (millis) (enip-sess-cdl s)))
           (enip-sess-state! s 'connecting)
           'connecting))))

(define (enip-start-register! s)
  (let ((n (enip-build-register! (enip-sess-tx s) (+ 1 (enip-sess-ctx s)))))
    (enip-tx-arm! s n)
    (enip-rx-reset! s)
    (enip-sess-deadline! s (+ (millis) enip-register-timeout-ms))
    (enip-sess-state! s 'registering)
    'registering))

;;!A session handle of zero is a rejection however the status reads: it is the one field the rest
;;!of the conversation depends on, and proceeding without it would send every later request to a
;;!controller that has no record of us.
(define (enip-finish-register! s)
  (let ((rx (enip-sess-rx s)))
    (let ((cmd (enip-hdr-command rx)) (st (enip-hdr-status rx)) (h (enip-hdr-handle rx)))
      (enip-rx-reset! s)
      (cond ((and (= cmd ENIP-CMD-REGISTER) (= st 0) (> h 0))
             (enip-sess-handle! s h)
             (enip-sess-backoff! s enip-backoff-min-ms)   ;reset by a SUCCESSFUL registration
             (enip-sess-state! s 'idle)
             'registered)
            (else (enip-fail! s 'register-rejected))))))

;;!One slice of work: service a reply, send one request, or test a timer -- never more.  Testing
;;!the timers walks the whole poll list, so see the file header for what a tick costs.
(define (enip-tick! s)
  (let ((now (millis)))
    (cond
     ((eq? (enip-sess-state s) 'disconnected)
      (if (>= now (enip-sess-deadline s)) (enip-start-connect! s) 'waiting))

     ((eq? (enip-sess-state s) 'connecting)
      (let ((st (port-connect-status (enip-sess-port s))))
        (cond ((eq? st 'connected) (enip-start-register! s))
              ((eq? st 'failed) (enip-fail! s 'connect-failed))
              ((>= now (enip-sess-deadline s)) (enip-fail! s 'connect-timeout))
              (else 'connecting))))

     ((eq? (enip-sess-state s) 'registering)
      (if (not (enip-tx-step! s))
          'sending
          (let ((r (enip-rx-step! s)))
            (cond ((eq? r 'frame) (enip-finish-register! s))
                  ((eq? r 'eof) (enip-fail! s 'eof))
                  ((eq? r 'oversize) (enip-fail! s 'oversize))
                  ((>= now (enip-sess-deadline s)) (enip-fail! s 'register-timeout))
                  (else 'registering)))))

     ((eq? (enip-sess-state s) 'idle)
      ;; WRITES BEFORE POLLS: a setpoint is a command, a poll is housekeeping.
      (cond ((pair? (enip-sess-writeq s))
             (let ((w (car (enip-sess-writeq s))))
               (enip-sess-writeq! s (cdr (enip-sess-writeq s)))
               (if (enip-send-write! s (car w) (cdr w)) 'writing 'write-refused)))
            (else
             (let ((tag (enip-next-due s now)))
               (cond (tag (enip-tagr-due! tag (+ now (enip-tagr-interval tag)))
                          (enip-send-read! s tag)
                          'reading)
                     (else 'idle))))))

     ((eq? (enip-sess-state s) 'awaiting)
      (if (not (enip-tx-step! s))
          'sending
          (let ((r (enip-rx-step! s)))
            (cond ((eq? r 'frame) (enip-handle-reply! s))
                  ((eq? r 'eof) (enip-fail! s 'eof))
                  ((eq? r 'oversize) (enip-fail! s 'oversize))
                  ((>= now (enip-sess-deadline s))
                   (let ((tag (enip-sess-pending s)))
                     (when tag (enip-tagr-status! tag 'timeout)))
                   (enip-fail! s 'timeout))
                  (else 'awaiting)))))
     (else 'idle))))

;;; ---- the application surface -------------------------------------------------------
;;!Keep a tag refreshed every `interval` milliseconds.  Calling it again changes the interval.
;;!An interval of 0 keeps the tag in the list without polling it, which is how a tag that is only
;;!ever written gets a place to report its status.
;;!
;;!THE ELEMENT COUNT MUST BE DECLARED FOR AN ARRAY, and there is no way around it: a Read Tag
;;!request names how many elements it wants, and nothing in the reply to a one-element request
;;!says the tag is longer.  Discovering an array's length needs a separate attribute read, which
;;!is not in this phase.  So the caller says how many, defaulting to 1 -- the scalar case -- and a
;;!tag declared with a count reads as a vector of that many.
(define (enip-poll! s name interval . opts)
  (and (cip-name-ok? name)
       (let ((count (if (pair? opts) (car opts) 1))
             (t (enip-find-tag s name)))
         (and (number? count) (> count 0)
              (cond (t (enip-tagr-interval! t interval) (enip-tagr-count! t count) #t)
                    (else (let ((n (enip-tag-new name interval)))
                            (enip-tagr-count! n count)
                            (enip-sess-tags! s (cons n (enip-sess-tags s)))
                            #t)))))))

;;; ---- the readers ------------------------------------------------------------------
;;; ONE PLACE DECIDES AVAILABILITY; THE READERS ONLY FORMAT.  Three readers exist because `#f` is
;;; both a legitimate BOOL value and the obvious way to say "nothing to give".  A reader built on
;;; one that answers `#f` for both cannot recover the distinction, so the base answers
;;; AVAILABILITY, which is the question that has one answer; the readers then format a value they
;;; already know exists, each so that its own `#f` has exactly one meaning.  The availability rule
;;; -- including what `stale-ok` accepts -- is written once.
;;;
;;; THE BASE HANDS BACK THE TAG RECORD, which is never `#f`, so it carries "yes, and here it is"
;;; in one object without wrapping anything -- and without allocating, since a read happens every
;;; poll interval on a part with an incremental collector.

;;!The tag record IF this tag has a value to give, otherwise #f.  Internal: the public form of the
;;!same question is `enip-read-ready?`.
(define (enip-ready-tag s name stale-ok)
  (let ((t (enip-find-tag s name)))
    (and t
         (or (eq? (enip-tagr-status t) 'ok)
             (and stale-ok (enip-tagr-stamp t) #t))
         t)))

(define (enip-stale-ok opts) (and (pair? opts) (car opts)))

;;!Is there a value to give for this tag?  This is the call that lets application code stop
;;!reasoning about `#f` altogether: ask first, then read, and the reader's answer is unambiguous
;;!whatever the tag's type -- including a BOOL, where `#f` is a perfectly good value.
;;!  (when (enip-read-ready? plc "Run_Cmd") (act-on (enip-read plc "Run_Cmd")))
;;!A second argument of #t counts a STALE value as ready: one cached before the session dropped.
;;!Without it a stale value is withheld, so a caller who has not thought about staleness cannot
;;!act on an old number by accident; `enip-tag-age` says how old, and `enip-tag-status` says why.
(define (enip-read-ready? s name . opts)
  (and (enip-ready-tag s name (enip-stale-ok opts)) #t))

;;!The natural Scheme value of a tag, or #f if there is nothing to give.  For a BOOL, #f is
;;!AMBIGUOUS -- it is both "off" and "nothing yet" -- so either ask `enip-read-ready?` first, or
;;!use one of the two readers below, which cannot be misread.
(define (enip-read s name . opts)
  (let ((t (enip-ready-tag s name (enip-stale-ok opts))))
    (and t (enip-tagr-value t))))

;;!The numeric value, with a BOOL as 0 or 1, so #f means "nothing to give" and nothing else.  In
;;!Scheme `0` is TRUE, so a bit must never be handed to a caller that is going to test it -- but a
;;!caller that needs to tell a false bit from an absent one needs exactly this.
(define (enip-read-num s name . opts)
  (let ((t (enip-ready-tag s name (enip-stale-ok opts))))
    (and t (let ((v (enip-tagr-value t)))
             (cond ((eq? v #t) 1)
                   ((eq? v #f) 0)
                   (else v))))))

;;!What application code should call when it does not want to think about any of this: it picks the
;;!formatting that cannot be misread for this tag's type.  Before any reply has arrived the type is
;;!unknown, so it answers "no data" rather than guessing -- which means a program never sees a
;;!value it cannot interpret.
(define (enip-value s name . opts)
  (let ((t (enip-ready-tag s name (enip-stale-ok opts))))
    (and t (enip-tagr-type t)
         (let ((v (enip-tagr-value t)))
           (if (= (enip-tagr-type t) CIP-TYPE-BOOL)
               (cond ((eq? v #t) 1) ((eq? v #f) 0) (else v))
               v)))))

;;!Queue a write.  #t means it entered the queue; #f means the queue is full or the name was
;;!refused.  The OUTCOME of the exchange arrives later, in `enip-tag-status`, which is where every
;;!other per-tag outcome is.  A second write to the same tag before the first has been sent
;;!REPLACES it: the newer value is the one the operator meant, and sending the stale one first
;;!would put the controller briefly at a value nobody asked for.
(define (enip-write s name v)
  (and (cip-name-ok? name)
       (let ((q (enip-sess-writeq s)))
         (let loop ((rest q) (acc (list)) (found #f))
           (cond ((null? rest)
                  (cond (found (enip-sess-writeq! s (reverse (cons (cons name v) acc))) #t)
                        ((>= (length q) enip-writeq-depth) #f)
                        (else (enip-sess-writeq! s (append q (list (cons name v)))) #t)))
                 ((string=? (car (car rest)) name) (loop (cdr rest) acc #t))
                 (else (loop (cdr rest) (cons (car rest) acc) found)))))))

;;!Which KIND of nothing: 'ok, 'no-data, 'not-polled, 'no-such-tag, 'wrong-type, 'wrong-length,
;;!'privilege, 'too-big, 'timeout, 'disconnected, or the pair (cip . code) for a controller status
;;!this client has no symbol for.
(define (enip-tag-status s name)
  (let ((t (enip-find-tag s name)))
    (cond ((not (cip-name-ok? name)) 'bad-name)
          ((not t) 'not-polled)
          (else (enip-tagr-status t)))))

;;!Milliseconds since this tag's value arrived, or #f if none ever has.  This is the half of
;;!"last known, and how old" that tells a supervisory program whether the number is worth acting
;;!on -- and it keeps answering after a session drops, which is the moment it matters.
(define (enip-tag-age s name)
  (let ((t (enip-find-tag s name)))
    (and t (enip-tagr-stamp t) (- (millis) (enip-tagr-stamp t)))))

(info "enip-client loaded; EtherNet/IP available: ~a\n" enip-available?)
