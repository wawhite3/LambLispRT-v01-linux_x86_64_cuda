;;; ros-cdr.scm -- CDR codec for ROS 2 messages: the wire encoding, in Scheme.  [P331] W1
;;; Copyright 2026 by Frobenius Norm LLC 2026-12-07 22:40:00
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; (cdr-encode TYPE ALIST [FILL]) -> bytevector     (cdr-decode TYPE BYTEVECTOR [START]) -> alist
;;;
;;; The bytevector is a complete RTPS serializedPayload: a 4-byte encapsulation header and then the
;;; CDR body.  That is exactly what a DATA submessage carries, and exactly what a real ROS 2's
;;; `rclpy.serialization.serialize_message` returns, which is how the fixtures are made.  Nothing
;;; here touches a socket: this is the layer an RTPS participant puts under its DATA path.
;;;
;;; THE SCHEMA IS [P330]'s, NOT A SECOND ONE.  A type is a list of rows
;;;
;;;     (name type kind bound)      kind = scalar | fixed | bounded | sequence
;;;
;;; which is the shape `(ros-type-fields "pkg/msg/T")` returns from the run-time ROS binding.  So
;;; one schema serves both routes, and a program that moves between them does not change.  `type`
;;; is a symbol for a primitive and a "pkg/msg/T" STRING for a nested message; `bound` is the array
;;; size, the sequence bound, or a string's upper bound, and 0 where there is none.
;;; ros-cdr-types.scm holds the generated table; `ros-cdr-type!` registers one by hand.
;;;
;;; THE VALUE MAPPING IS [P330] 3.3's, exactly -- the point being that a program sees the same
;;; values whichever route carries them:
;;;
;;;     bool                       #t / #f                  (nothing else, either way)
;;;     byte char uint8 int8 ...   exact integer, range-checked; out of range RAISES
;;;     float32 float64            inexact real
;;;     string                     string
;;;     pkg/msg/T                  alist ((field . value) ...), in declaration order
;;;     array/sequence of uint8, byte, char      BYTEVECTOR
;;;     ... of float32 / float64 / int32 / int64 that array type
;;;     ... of int8 / int16 / uint16             an int32 array  (widened)
;;;     ... of uint32 / uint64                   an int64 array  (widened)
;;;     ... of bool, string or a message         a Scheme vector
;;;
;;; On encode an array may also be given as a list or a vector of values; a typed array of the
;;; WRONG element type raises rather than converting, because a silent conversion is a silent copy.
;;;
;;; uint64 IS READ AND WRITTEN ONLY UP TO 2^63-1, which is what the P330 binding does too: a value
;;; above it raises naming the field.  Matching it is deliberate -- two routes that disagree about
;;; the top bit of a uint64 would be worse than one documented limit.
;;;
;;; ALIGNMENT IS COUNTED FROM THE BODY, NOT FROM THE BUFFER.  Measured: std_msgs/msg/Float64 puts
;;; its double at buffer offset 4, so the 4-byte encapsulation header is NOT part of the stream the
;;; alignment rules apply to.
;;;
;;; A SEQUENCE'S LENGTH IS NOT FOLLOWED BY PADDING WHEN THE COUNT IS 0, and the stream has no
;;; minimum length.  Both are worth stating because the obvious measurement says otherwise:
;;; `serialize_message` hands back Fast CDR's ESTIMATED buffer, which is longer than the stream
;;; wherever the estimate allowed for alignment the stream does not contain.  std_msgs/msg/Bool comes
;;; back as 8 bytes and the same installation accepts 5; Int64MultiArray with no data comes back as
;;; 20 and 16 is accepted; rcl_interfaces/msg/ParameterValue with every sequence empty comes back as
;;; 64 and 56 is accepted.  Those shorter lengths are what this codec writes, and each is exactly
;;; what the plain rules give -- so the real reader, not a reading of the specification, is what
;;; says the estimate's slack is not stream content.  The fixtures hold the minimal accepted prefix
;;; for that reason; `make_fixtures.py` derives it and refuses to write a case where one byte less
;;; is still accepted.
;;;
;;; A MESSAGE WITH NO MEMBERS IS ONE BYTE, not zero, and the reason is visible from the other route:
;;; std_msgs/msg/Empty's smallest accepted payload is 5 bytes, and asking [P330]'s live binding for
;;; its schema gives `((structure_needs_at_least_one_member uint8 scalar 0))` -- rosidl inserts a
;;; filler member, and that byte IS the member.  Python's get_fields_and_field_types(), which the
;;; generator reads, does not show it, so the table this codec loads says the type has no fields and
;;; the byte is written here instead.  THE TWO ROUTES THEREFORE DISAGREE ABOUT THE VALUE SHAPE OF
;;; THIS ONE TYPE, deliberately: the wire bytes are identical, but `cdr-decode` hands back an empty
;;; alist where the run-time binding hands back the filler as a field.  A program should not see an
;;; IDL artefact as a field.  It is the ONLY disagreement -- the other 39 types in the generated
;;; table are row for row identical to what the live binding reports.
;;;
;;; TRAILING BYTES ARE IGNORED ON DECODE, AND THE MISSING-MEMBER CASE IS NOT -- THE ASYMMETRY IS
;;; DELIBERATE.  A peer that sends the estimate's slack is read correctly, and so is the [P330] Ph0
;;; case of a newer distro appending a member an older reader does not know (Jazzy's Range has a
;;; seventh, `variance`, that Humble's lacks).  THE REVERSE RAISES, naming the member: a 40-byte
;;; Humble Range read with Jazzy's 7-field schema gives
;;;     cdr: buffer ends inside this field (sensor_msgs/msg/Range.variance 4 0)
;;; rather than defaulting it, because `variance` reading 0.0 would be indistinguishable from a peer
;;; that sent zero.  Both directions are checks in ros-cdr-tests.scm.  Which of the two a
;;; PARTICIPANT should want is a per-endpoint decision and belongs to W2, not here.
;;;
;;; PAD BYTES ARE NOT PART OF THE PROTOCOL, AND TWO REAL INSTALLATIONS DISAGREE ABOUT THEM.  Fast
;;; CDR leaves a pad byte at whatever its buffer held.  sensor_msgs/msg/Range has exactly one, at
;;; payload offset 23, between the uint8 `radiation_type` and the 4-aligned `field_of_view`: it is
;;; 0x74 from Jazzy and 0x3a from Humble, for the identical message.  So `cdr-encode` writes FILL
;;; (default 0) into every pad byte, and passing two different FILLs is how a caller DERIVES which
;;; positions are padding -- the bytes that differ between the two results are exactly the pads.
;;; ros-cdr-tests.scm compares a re-encode against the golden bytes that way, because a byte-exact
;;; comparison is not achievable against a real peer.
;;;
;;; LITTLE-ENDIAN HOSTS ONLY, and it is checked at load rather than assumed: the float accessors
;;; this uses are native-endian, so a big-endian host would write a big-endian float into a
;;; little-endian stream.  `cdr-host-endianness` derives the answer; a big-endian host raises at
;;; the first encode with a message naming the limit, rather than shipping a byte-swap path that no
;;; target here can exercise.  Every ESP32, every host and the Jetson are little-endian.
;;;
;;; A MALFORMED BUFFER RAISES; IT NEVER RETURNS A WRONG ANSWER QUIETLY.  A short buffer, a string
;;; or sequence length that runs past the end, a zero string length (CDR counts the NUL, so 0 is
;;; impossible), a big-endian or ParameterList encapsulation, an unknown type, an unknown field
;;; name, a wrong-length fixed array and a bounded sequence over its bound all raise.

;;; ---- the host's byte order -----------------------------------------------------------------
;;; Separated from the probe so the decision can be fed the OTHER answer: given the four bytes a
;;; big-endian host writes for 1.0f, it must say 'big.
(define (cdr-endianness-of probe)
  (cond ((and (= 0 (bytevector-u8-ref probe 0)) (= 63 (bytevector-u8-ref probe 3))) 'little)
        ((and (= 63 (bytevector-u8-ref probe 0)) (= 0 (bytevector-u8-ref probe 3))) 'big)
        (else 'unknown)))

(define (cdr-host-endianness)
  (let ((b (make-bytevector 4 0)))
    (bytevector-f32-native-set! b 0 1.0)
    (cdr-endianness-of b)))

(define cdr--little? (eq? 'little (cdr-host-endianness)))

;;; ---- the type registry ---------------------------------------------------------------------
(define cdr--types '())                                  ;;;!< ("pkg/msg/T" . rows), newest first

(define (cdr--bad what . irritants) (apply error (cons (string-append "cdr: " what) irritants)))

;;; A row must be (name type kind bound).  Checked HERE rather than at every field access, so a
;;; mistyped table is one error at registration and not a puzzling decode.
(define (ros-cdr-type! name rows)
  (if (not (string? name)) (cdr--bad "a type name must be a string" name))
  (for-each
   (lambda (row)
     (if (or (not (pair? row)) (not (= 4 (length row))))
         (cdr--bad "a field row must be (name type kind bound)" name row))
     (let ((fn (car row)) (ft (cadr row)) (fk (caddr row)) (fb (cadddr row)))
       (if (not (symbol? fn)) (cdr--bad "a field name must be a symbol" name row))
       (if (not (or (symbol? ft) (string? ft))) (cdr--bad "a field type must be a symbol or a message name" name row))
       (if (and (symbol? ft) (not (cdr--prim-size ft))) (cdr--bad "unknown primitive type" name row))
       (if (not (memq fk '(scalar fixed bounded sequence))) (cdr--bad "unknown field kind" name row))
       (if (not (and (integer? fb) (exact? fb) (>= fb 0))) (cdr--bad "a bound must be an exact non-negative integer" name row))
       (if (and (eq? fk 'fixed) (= fb 0)) (cdr--bad "a fixed array needs a size" name row))))
   rows)
  (set! cdr--types (cons (cons name rows) (cdr--types-without name)))
  name)

(define (cdr--types-without name)
  (let loop ((ts cdr--types) (acc '()))
    (cond ((null? ts) (reverse acc))
          ((string=? name (car (car ts))) (loop (cdr ts) acc))
          (else (loop (cdr ts) (cons (car ts) acc))))))

(define (ros-cdr-type? name)
  (let loop ((ts cdr--types))
    (cond ((null? ts) #f)
          ((string=? name (car (car ts))) (cdr (car ts)))
          (else (loop (cdr ts))))))

(define (ros-cdr-type name)
  (or (ros-cdr-type? name) (cdr--bad "no such type -- register it with ros-cdr-type!" name)))

(define (ros-cdr-types) (map car cdr--types))

;;; ---- the primitives ------------------------------------------------------------------------
;;; size in bytes; a primitive's CDR alignment is its size, and a string's is 4 (its length is a
;;; 4-byte unsigned).  #f = not a primitive.
(define (cdr--prim-size t)
  (cond ((memq t '(bool byte char uint8 int8)) 1)
        ((memq t '(uint16 int16)) 2)
        ((memq t '(uint32 int32 float32)) 4)
        ((memq t '(uint64 int64 float64)) 8)
        ((eq? t 'string) 'string)
        (else #f)))

;;; The fewest bytes one element of a sequence can occupy.  A sequence's length is a 4-byte
;;; unsigned, so a corrupted one reads as up to 4 billion: this is what lets a decode refuse it
;;; BEFORE allocating for it or looping over it.  Never below 1, so a message with no members
;;; cannot make the guard vacuous.
(define (cdr--floor ft)
  (let ((n (if (string? ft) (cdr--msg-floor (ros-cdr-type ft)) (cdr--prim-align ft))))
    (if (< n 1) 1 n)))

;;; A primitive's CDR alignment is its size; a string's is 4, the width of its length prefix.  It
;;; doubles as the per-element floor used by the sequence-length guard, the two being equal for
;;; every primitive.
(define (cdr--prim-align t) (if (eq? t 'string) 4 (cdr--prim-size t)))

(define (cdr--msg-floor rows)
  (let loop ((rs rows) (n 0))
    (if (null? rs) n
        (let ((ft (cadr (car rs))) (fk (caddr (car rs))) (fb (cadddr (car rs))))
          (loop (cdr rs)
                (+ n (cond ((eq? fk 'scalar) (cdr--floor ft))
                           ((eq? fk 'fixed)  (* fb (cdr--floor ft)))
                           (else 4))))))))              ;;;!< a sequence contributes its count

;;; [P330] ll_ros_int_range(), value for value
(define (cdr--int-lo t)
  (cond ((memq t '(byte char uint8 uint16 uint32 uint64)) 0)
        ((eq? t 'int8) -128) ((eq? t 'int16) -32768)
        ((eq? t 'int32) -2147483648) (else -9223372036854775808)))
(define (cdr--int-hi t)
  (cond ((memq t '(byte char uint8)) 255) ((eq? t 'int8) 127)
        ((eq? t 'uint16) 65535) ((eq? t 'int16) 32767)
        ((eq? t 'uint32) 4294967295) ((eq? t 'int32) 2147483647)
        (else 9223372036854775807)))

(define cdr--2^32 4294967296)

;;; ---- the writer ----------------------------------------------------------------------------
;;; (bv used fill), with the body origin fixed at 4.  Grown by doubling; `used` is the length that
;;; will be handed back, never the capacity.
(define (cdr--w-new fill) (vector (make-bytevector 64 fill) 0 fill))
(define (cdr--w-bv w)   (vector-ref w 0))
(define (cdr--w-used w) (vector-ref w 1))

(define (cdr--w-room! w n)
  (let* ((bv (cdr--w-bv w)) (cap (bytevector-length bv)) (want (+ (cdr--w-used w) n)))
    (if (> want cap)
        (let loop ((new cap))
          (if (< new want) (loop (* 2 new))
              (let ((nb (make-bytevector new (vector-ref w 2))))
                (bytevector-copy! nb 0 bv 0 (cdr--w-used w))
                (vector-set! w 0 nb)))))))

(define (cdr--w-u8! w b)
  (cdr--w-room! w 1)
  (bytevector-u8-set! (cdr--w-bv w) (cdr--w-used w) b)
  (vector-set! w 1 (+ 1 (cdr--w-used w))))

;;; pad to a multiple of `n` measured from the body, i.e. from buffer offset 4
(define (cdr--w-align! w n)
  (let loop ()
    (if (not (= 0 (modulo (- (cdr--w-used w) 4) n)))
        (begin (cdr--w-u8! w (vector-ref w 2)) (loop)))))

;;; an unsigned integer of `sz` bytes, little-endian.  A negative value is taken modulo 2^(8*sz),
;;; which is two's complement, so one path writes both signed and unsigned.
(define (cdr--w-int! w sz v)
  (cdr--w-room! w sz)
  (let loop ((i 0) (x (if (< v 0) (cdr--w-twos sz v) v)))
    (if (< i sz)
        (begin (cdr--w-u8! w (modulo x 256)) (loop (+ i 1) (quotient x 256))))))

;;; two's complement for 1, 2 or 4 bytes.  8 never reaches here: cdr--w-i64! splits the value into
;;; halves first, because the 64-bit two's complement of a negative does not fit an int64.
(define (cdr--w-twos sz v) (+ v (expt 256 sz)))

;;; An 8-byte integer is written as two 4-byte halves, because the 64-bit two's complement of a
;;; negative value does not fit an int64 and boxing a bignum per field is not worth it.
(define (cdr--w-i64! w v)
  (let* ((lo (modulo v cdr--2^32)) (hi (modulo (quotient (- v lo) cdr--2^32) cdr--2^32)))
    (cdr--w-int! w 4 lo) (cdr--w-int! w 4 hi)))

(define (cdr--w-f32! w v)
  (cdr--w-room! w 4)
  (bytevector-f32-native-set! (cdr--w-bv w) (cdr--w-used w) v)
  (vector-set! w 1 (+ 4 (cdr--w-used w))))

(define (cdr--w-f64! w v)
  (cdr--w-room! w 8)
  (bytevector-f64-native-set! (cdr--w-bv w) (cdr--w-used w) v)
  (vector-set! w 1 (+ 8 (cdr--w-used w))))

(define (cdr--w-bytes! w bv n)
  (cdr--w-room! w n)
  (bytevector-copy! (cdr--w-bv w) (cdr--w-used w) bv 0 n)
  (vector-set! w 1 (+ n (cdr--w-used w))))

;;; ---- encoding ------------------------------------------------------------------------------
(define (cdr--check-int t v what)
  (if (not (and (integer? v) (exact? v)))
      (cdr--bad "field is an exact integer type: give an exact integer in its range" what t v))
  (if (or (< v (cdr--int-lo t)) (> v (cdr--int-hi t)))
      (cdr--bad (if (eq? t 'uint64)
                    "uint64 field is above 2^63-1, which this codec does not carry"
                    "field value is out of range for its type")
                what t v))
  v)

(define (cdr--check-real v what)
  (if (not (and (number? v) (real? v))) (cdr--bad "field is a float type: give a number" what v))
  v)

(define (cdr--put-prim! w t v what bound)
  (cond ((eq? t 'bool)
         (if (not (boolean? v)) (cdr--bad "field is a bool: give #t or #f" what v))
         (cdr--w-u8! w (if v 1 0)))
        ((eq? t 'string)
         (if (not (string? v)) (cdr--bad "field is a string" what v))
         (let* ((u (string->utf8 v)) (n (bytevector-length u)))
           (if (and (> bound 0) (> (string-length v) bound))
               (cdr--bad "string field is over its upper bound" what bound (string-length v)))
           (cdr--w-align! w 4)
           (cdr--w-int! w 4 (+ n 1))
           (cdr--w-bytes! w u n)
           (cdr--w-u8! w 0)))                            ;;;!< CDR counts the NUL in the length
        ((eq? t 'float32) (cdr--w-align! w 4) (cdr--w-f32! w (cdr--check-real v what)))
        ((eq? t 'float64) (cdr--w-align! w 8) (cdr--w-f64! w (cdr--check-real v what)))
        (else
         (let ((sz (cdr--prim-size t)) (x (cdr--check-int t v what)))
           (cdr--w-align! w sz)
           (if (= sz 8) (cdr--w-i64! w x) (cdr--w-int! w sz x))))))

;;; An array value in any accepted form, as (count . getter).  P330 takes a bytevector, a typed
;;; array of the matching element type, or a list/vector of values; so does this.
(define (cdr--elems t v what)
  (cond ((bytevector? v)
         (if (not (memq t '(uint8 byte char)))
             (cdr--bad "a bytevector only fills uint8, byte or char arrays" what t))
         (cons (bytevector-length v) (lambda (i) (bytevector-u8-ref v i))))
        ((cdr--typed-array? v)
         (let ((want (cdr--array-tag t)))
           (if (not (and want (= want (array-type v))))
               (cdr--bad "this typed array has the wrong element type for the field" what t)))
         (cons (array-length v) (lambda (i) (array-ref v i))))
        ((vector? v) (cons (vector-length v) (lambda (i) (vector-ref v i))))
        ((list? v) (let ((n (length v)))
                     (cons n (let ((x (list->vector v))) (lambda (i) (vector-ref x i))))))
        (else (cdr--bad "field is an array: give a list, a vector, a typed array or a bytevector" what v))))

;;; the four element tags derived from the runtime, never a hard-coded enum value.  array.scm says
;;; the same thing and loads AFTER the drivers, so this derives them rather than importing them.
(define cdr--tag-int32   (array-type (make-int32-vector 1)))
(define cdr--tag-int64   (array-type (make-int64-vector 1)))
(define cdr--tag-float32 (array-type (make-float32-vector 1)))
(define cdr--tag-float64 (array-type (make-float64-vector 1)))

;;; `array-type` answers 0 for a pair that is not an array rather than raising, so a list of
;;; numbers and a message alist both fall through to the forms below them in cdr--elems.
(define (cdr--typed-array? v)
  (and (pair? v) (guard (e (#t #f))
                        (let ((tg (array-type v)))
                          (and (or (= tg cdr--tag-int32) (= tg cdr--tag-int64)
                                   (= tg cdr--tag-float32) (= tg cdr--tag-float64))
                               (= 1 (array-rank v)))))))

;;; [P330] ll_ros_array_to_scm(): the element type an array of `t` is carried in
(define (cdr--array-tag t)
  (cond ((eq? t 'float32) cdr--tag-float32)
        ((eq? t 'float64) cdr--tag-float64)
        ((memq t '(int32 int8 int16 uint16)) cdr--tag-int32)
        ((memq t '(int64 uint32 uint64)) cdr--tag-int64)
        (else #f)))

(define (cdr--put-field! w ft fk fb v what)
  (cond ((eq? fk 'scalar)
         (if (string? ft) (cdr--put-msg! w (ros-cdr-type ft) v what)
             (cdr--put-prim! w ft v what fb)))
        (else
         (let* ((eg (cdr--elems ft v what)) (n (car eg)) (get (cdr eg)))
           (cond ((eq? fk 'fixed)
                  (if (not (= n fb)) (cdr--bad "fixed array holds exactly this many elements" what fb n)))
                 (else
                  (if (and (eq? fk 'bounded) (> n fb))
                      (cdr--bad "bounded sequence is over its bound" what fb n))
                  (cdr--w-align! w 4) (cdr--w-int! w 4 n)))
           ;;; A uint8/byte/char array handed over AS A BYTEVECTOR is one copy rather than n
           ;;; writes.  Element alignment is 1, so there is nothing to interleave, and a
           ;;; bytevector's elements are 0..255 by construction -- exactly these three types'
           ;;; range -- so the per-element range check it skips had nothing left to reject.
           ;;; This is the case an Image's `data` takes.  Nothing equivalent exists for an f32 or
           ;;; f64 array: a typed array's backing store is not reachable from Scheme, so those
           ;;; still cost one write per element.  See the note at cdr--get-n.
           (if (and (bytevector? v) (memq ft '(uint8 byte char)))
               (cdr--w-bytes! w v n)
               (let loop ((i 0))
                 (if (< i n)
                     (begin (if (string? ft) (cdr--put-msg! w (ros-cdr-type ft) (get i) what)
                                (cdr--put-prim! w ft (get i) what 0))
                            (loop (+ i 1))))))))))

(define (cdr--row rows name)
  (let loop ((rs rows))
    (cond ((null? rs) #f) ((eq? name (car (car rs))) (car rs)) (else (loop (cdr rs))))))

(define (cdr--put-msg! w rows alist what)
  (if (not (list? alist)) (cdr--bad "a message value must be an alist" what alist))
  ;;; a struct with no members is one byte, not none -- measured, see the header
  (if (null? rows) (cdr--w-u8! w 0))
  ;;; an unknown field name RAISES: a dropped field is the defect this is designed against [P330]
  (for-each (lambda (kv)
              (if (not (and (pair? kv) (symbol? (car kv))))
                  (cdr--bad "a message alist holds (field . value) pairs" what kv))
              (if (not (cdr--row rows (car kv))) (cdr--bad "no such field in this type" what (car kv))))
            alist)
  (for-each
   (lambda (row)
     (let* ((fn (car row)) (hit (assq fn alist)))
       (if (not hit) (cdr--bad "field is missing from the message" what fn))
       (cdr--put-field! w (cadr row) (caddr row) (cadddr row) (cdr hit)
                        (string-append what "." (symbol->string fn)))))
   rows))

(define (cdr-encode type alist . opt)
  (if (not cdr--little?)
      (cdr--bad "this codec writes little-endian CDR with native float accessors, so it needs a little-endian host" (cdr-host-endianness)))
  (let* ((fill (if (pair? opt) (car opt) 0))
         (rows (if (string? type) (ros-cdr-type type) type))
         (w (cdr--w-new fill)))
    (cdr--w-u8! w 0) (cdr--w-u8! w 1)                    ;;;!< encapsulation 0x0001 = CDR, LE
    (cdr--w-u8! w 0) (cdr--w-u8! w 0)                    ;;;!< options, always 0 here
    (cdr--put-msg! w rows alist (if (string? type) type "message"))
    (let ((out (make-bytevector (cdr--w-used w) 0)))
      (bytevector-copy! out 0 (cdr--w-bv w) 0 (cdr--w-used w))
      out)))

;;; ---- the reader ----------------------------------------------------------------------------
;;; (bv pos limit origin)
(define (cdr--r-new bv start)
  (vector bv (+ start 4) (bytevector-length bv) (+ start 4)))
(define (cdr--r-pos r) (vector-ref r 1))

(define (cdr--r-need r n what)
  (if (> (+ (cdr--r-pos r) n) (vector-ref r 2))
      (cdr--bad "buffer ends inside this field" what n (- (vector-ref r 2) (cdr--r-pos r)))))

;;; Skip padding, but STOP AT THE END OF THE BUFFER rather than raising: padding exists only to
;;; position what comes next, so a peer that omits the trailing pad of an empty 8-byte sequence is
;;; readable.  Nothing can be mis-positioned by stopping -- if a field does follow, its own
;;; cdr--r-need raises on the bytes that are not there.
(define (cdr--r-align! r n)
  (let loop ()
    (if (and (not (= 0 (modulo (- (cdr--r-pos r) (vector-ref r 3)) n)))
             (< (cdr--r-pos r) (vector-ref r 2)))
        (begin (vector-set! r 1 (+ 1 (cdr--r-pos r))) (loop)))))

(define (cdr--r-u8! r what)
  (cdr--r-need r 1 what)
  (let ((b (bytevector-u8-ref (vector-ref r 0) (cdr--r-pos r))))
    (vector-set! r 1 (+ 1 (cdr--r-pos r))) b))

(define (cdr--r-uint! r sz what)
  (cdr--r-need r sz what)
  (let loop ((i 0) (acc 0) (mul 1))
    (if (= i sz) acc
        (loop (+ i 1) (+ acc (* mul (cdr--r-u8! r what))) (* mul 256)))))

(define (cdr--r-f32! r what)
  (cdr--r-need r 4 what)
  (let ((v (bytevector-f32-native-ref (vector-ref r 0) (cdr--r-pos r))))
    (vector-set! r 1 (+ 4 (cdr--r-pos r))) v))

(define (cdr--r-f64! r what)
  (cdr--r-need r 8 what)
  (let ((v (bytevector-f64-native-ref (vector-ref r 0) (cdr--r-pos r))))
    (vector-set! r 1 (+ 8 (cdr--r-pos r))) v))

(define (cdr--get-prim r t what)
  (cond ((eq? t 'bool) (let ((b (cdr--r-u8! r what))) (not (= 0 b))))
        ((eq? t 'string)
         (cdr--r-align! r 4)
         (let ((n (cdr--r-uint! r 4 what)))
           ;;; CDR counts the terminating NUL, so a length of 0 cannot occur in a valid stream
           (if (= n 0) (cdr--bad "string length 0: CDR counts the NUL, so the smallest is 1" what))
           (cdr--r-need r n what)
           (let* ((bv (vector-ref r 0)) (p (cdr--r-pos r))
                  (s (utf8->string (bytevector-copy bv p (+ p (- n 1))))))
             (vector-set! r 1 (+ p n))
             s)))
        ((eq? t 'float32) (cdr--r-align! r 4) (cdr--r-f32! r what))
        ((eq? t 'float64) (cdr--r-align! r 8) (cdr--r-f64! r what))
        (else
         (let ((sz (cdr--prim-size t)))
           (cdr--r-align! r sz)
           (if (= sz 8) (cdr--r-i64! r t what)
               (let* ((u (cdr--r-uint! r sz what)) (half (quotient (expt 256 sz) 2)))
                 (if (and (memq t '(int8 int16 int32)) (>= u half)) (- u (* 2 half)) u)))))))

;;; An 8-byte integer, as two 4-byte halves so NO value needs a bignum: the signed form folds the
;;; high half first, and -2147483648 * 2^32 is exactly the smallest int64.  A uint64 with its top
;;; bit set is REFUSED, which is what [P330]'s binding does -- two routes that disagreed about the
;;; top bit of a uint64 would be worse than one documented limit.
(define (cdr--r-i64! r t what)
  (let* ((lo (cdr--r-uint! r 4 what)) (hi (cdr--r-uint! r 4 what)))
    (if (eq? t 'int64)
        (+ (* (if (>= hi 2147483648) (- hi cdr--2^32) hi) cdr--2^32) lo)
        (begin
          (if (>= hi 2147483648)
              (cdr--bad "uint64 field is above 2^63-1, which this codec does not carry" what hi lo))
          (+ (* hi cdr--2^32) lo)))))

(define (cdr--get-field r ft fk fb what)
  (if (eq? fk 'scalar)
      (if (string? ft) (cdr--get-msg r (ros-cdr-type ft) what) (cdr--get-prim r ft what))
      (let ((n (if (eq? fk 'fixed)
                   fb
                   (begin (cdr--r-align! r 4)
                          (let ((c (cdr--r-uint! r 4 what)))
                            (if (and (eq? fk 'bounded) (> c fb))
                                (cdr--bad "bounded sequence is over its bound" what fb c))
                            ;;; refuse an impossible element count BEFORE allocating for it
                            (if (> (* c (cdr--floor ft)) (- (vector-ref r 2) (cdr--r-pos r)))
                                (cdr--bad "sequence length cannot fit in what is left of the buffer" what c))
                            c)))))
        (cdr--get-n r ft n what))))

;;; THE PER-ELEMENT COST IS WHAT [P331] SECTION 3 WANTS A C++ HELPER FOR, and only the uint8 case
;;; avoids it here.  A uint8/byte/char array is a LambLisp BYTEVECTOR, so it is one
;;; `bytevector-copy!` in each direction -- which is the case an Image's `data` takes.  An f32,
;;; f64, int32 or int64 array is NOT: a typed array's backing store is not reachable from Scheme,
;;; so each element costs an accessor call, and so does every element of a sequence of strings or
;;; messages.  So section 3's `cdr-pack!`/`cdr-unpack` is still the right helper for those, and
;;; whether it is NEEDED is a W3 measurement on a board, not something to conclude from here.
(define (cdr--get-n r ft n what)
  (cond ((memq ft '(uint8 byte char))
         (cdr--r-need r n what)
         (let ((out (make-bytevector n 0)))
           (bytevector-copy! out 0 (vector-ref r 0) (cdr--r-pos r) (+ (cdr--r-pos r) n))
           (vector-set! r 1 (+ n (cdr--r-pos r)))
           out))
        ((cdr--array-tag ft)
         (let ((out (let ((tg (cdr--array-tag ft)))
                      (cond ((= tg cdr--tag-float32) (make-float32-vector n))
                            ((= tg cdr--tag-float64) (make-float64-vector n))
                            ((= tg cdr--tag-int32)   (make-int32-vector n))
                            (else (make-int64-vector n))))))
           (let loop ((i 0)) (if (< i n) (begin (array-set! out i (cdr--get-prim r ft what)) (loop (+ i 1)))))
           out))
        (else
         (let ((out (make-vector n #f)))
           (let loop ((i 0))
             (if (< i n)
                 (begin (vector-set! out i (if (string? ft) (cdr--get-msg r (ros-cdr-type ft) what)
                                               (cdr--get-prim r ft what)))
                        (loop (+ i 1)))))
           out))))

(define (cdr--get-msg r rows what)
  ;;; no members: cdr--put-msg! wrote one byte, so one byte is consumed.  Tolerant of its absence
  ;;; for the same reason cdr--r-align! is: nothing is positioned by it when nothing follows.
  (if (and (null? rows) (< (cdr--r-pos r) (vector-ref r 2)))
      (vector-set! r 1 (+ 1 (cdr--r-pos r))))
  (let loop ((rs rows) (acc '()))
    (if (null? rs) (reverse acc)
        (let* ((row (car rs)) (fn (car row))
               (v (cdr--get-field r (cadr row) (caddr row) (cadddr row)
                                  (string-append what "." (symbol->string fn)))))
          (loop (cdr rs) (cons (cons fn v) acc))))))

(define (cdr-decode type bv . opt)
  (if (not cdr--little?)
      (cdr--bad "this codec reads little-endian CDR with native float accessors, so it needs a little-endian host" (cdr-host-endianness)))
  (if (not (bytevector? bv)) (cdr--bad "cdr-decode needs a bytevector" bv))
  (let* ((start (if (pair? opt) (car opt) 0))
         (rows (if (string? type) (ros-cdr-type type) type)))
    (if (< (bytevector-length bv) (+ start 4))
        (cdr--bad "buffer is too short to hold an encapsulation header" (bytevector-length bv)))
    (let ((e0 (bytevector-u8-ref bv start)) (e1 (bytevector-u8-ref bv (+ start 1))))
      ;;; 0x0000 CDR_BE, 0x0001 CDR_LE, 0x0002/3 PL_CDR.  Only CDR_LE is carried; the others are
      ;;; named in the error, because "it did not decode" would send the reader to the wrong layer.
      (if (not (and (= e0 0) (= e1 1)))
          (cdr--bad (cond ((and (= e0 0) (= e1 0)) "big-endian CDR (0x0000): this codec reads CDR_LE only")
                          ((and (= e0 0) (= e1 2)) "big-endian ParameterList CDR (0x0002), not a plain sample")
                          ((and (= e0 0) (= e1 3)) "ParameterList CDR (0x0003), not a plain sample")
                          (else "unknown encapsulation identifier"))
                    e0 e1)))
    (cdr--get-msg (cdr--r-new bv start) rows (if (string? type) type "message"))))

;;; (cdr-ref msg 'header 'stamp 'sec) -- the path accessor, raising on a missing step rather than
;;; answering #f, so a typo is an error.  Same contract as [P330]'s `ros-ref`.
(define (cdr-ref msg . path)
  (let loop ((m msg) (p path))
    (if (null? p) m
        (let ((hit (and (list? m) (assq (car p) m))))
          (if hit (loop (cdr hit) (cdr p))
              (cdr--bad "no such field on this path" (car p)))))))
