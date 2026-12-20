;;; mqtt-client.scm -- MQTT 3.1.1 client for LambLisp [P318].
;;; Copyright 2026 by Frobenius Norm LLC 2026-12-11 12:00:00
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; A device publishes to a broker and receives from it over the connection it already has, inside
;;; its own main loop: every call here returns at once (one exception, under TLS below), and
;;; `mqtt-tick!` does one bounded slice of protocol work per pass.
;;;
;;;   (define c (mqtt-connect (mqtt-tls-opener "192.168.1.10" 8883 ca-pem) "boiler-7"))
;;;   (mqtt-will!      c "dev/boiler-7/status" (string->utf8 "offline") 1 #t)
;;;   (mqtt-subscribe! c "cmd/boiler-7/+" 1 'never-drop)
;;;   ... once per main-loop pass:  (mqtt-tick! c)  (mqtt-dispatch! c)
;;;
;;; DELIVERY: at most once (0) and at least once (1).  Exactly once (2) is not offered: it needs
;;; both ends to remember handled messages across a power cut, and this runtime has no storage that
;;; survives one for the purpose.  The session is always fresh (clean session); subscriptions are
;;; configuration, kept here and re-sent on every connection.
;;;
;;; RECEIVING: messages go into a bounded queue; handlers run from `mqtt-dispatch!`, in the
;;; application's pass, never inside `mqtt-tick!`.  Each subscription chooses what happens when the
;;; queue is full: 'drop-newest (the default, for readings -- `mqtt-dropped` counts the loss) or
;;; 'never-drop (for commands -- the message is held unacknowledged, so the broker waits).
;;;
;;; TLS CONNECT STALLS THE LOOP ONCE: during a TLS handshake one `mqtt-tick!` call verifies the
;;; broker's certificate signature in a single step that cannot be divided -- about 190 ms with an
;;; RSA 2048 certificate on an ESP32-S3.  This happens once per connect and reconnect, never on an
;;; established connection.  An application with a hard deadline should connect outside its
;;; critical phase, or use plain TCP on a trusted network.
;;;
;;; PAYLOADS ARE BYTEVECTORS both ways; a string given to `mqtt-publish!` is sent as its UTF-8.
;;;
;;; REMOTE EVALUATION: `mqtt-serve-llip!` carries LLIP requests over a request topic and answers on
;;; a reply topic -- see its definition.

;;; ---- settings ----------------------------------------------------------------------
(define (mqtt--setting key default)
  (if (defined? 'setting) (setting key default) default))

(define mqtt-keepalive-s       (mqtt--setting 'mqtt_keepalive_s       60))
(define mqtt-connect-tcp-ms    (mqtt--setting 'mqtt_connect_tcp_ms    2000))
(define mqtt-connect-tls-ms    (mqtt--setting 'mqtt_connect_tls_ms    10000))
(define mqtt-ack-timeout-ms    (mqtt--setting 'mqtt_ack_timeout_ms    5000))
(define mqtt-retransmit-ms     (mqtt--setting 'mqtt_retransmit_ms     5000))
(define mqtt-backoff-min-ms    (mqtt--setting 'mqtt_backoff_min_ms    500))
(define mqtt-backoff-max-ms    (mqtt--setting 'mqtt_backoff_max_ms    30000))
(define mqtt-max-inflight      (mqtt--setting 'mqtt_max_inflight      8))
(define mqtt-queue-depth       (mqtt--setting 'mqtt_queue_depth       16))
(define mqtt-txq-depth         (mqtt--setting 'mqtt_txq_depth         16))
(define mqtt-max-packet        (mqtt--setting 'mqtt_max_packet        1024))
(define mqtt-llip-memory       (mqtt--setting 'mqtt_llip_memory       16))
(define mqtt-write-budget-ms   (mqtt--setting 'mqtt_write_budget_ms   2))

;;; ---- bytes: MQTT is most-significant byte first ------------------------------------
(define (mqtt-u16 bv i)
  (+ (* 256 (bytevector-u8-ref bv i)) (bytevector-u8-ref bv (+ i 1))))
(define (mqtt-u16-bv n)
  (bytevector (quotient n 256) (remainder n 256)))

;;!A string field: a two-byte length, then the UTF-8 bytes.  #f when it will not fit the field.
(define (mqtt-str s)
  (let* ((b (if (bytevector? s) s (string->utf8 s)))
         (n (bytevector-length b)))
    (and (<= n 65535) (bytevector-append (mqtt-u16-bv n) b))))

;;!The remaining-length field: seven bits per byte, low group first, top bit = more follows.
(define (mqtt-varint-bv n)
  (let loop ((n n) (acc (list)))
    (let ((d (remainder n 128)) (r (quotient n 128)))
      (if (> r 0)
          (loop r (cons (+ d 128) acc))
          (apply bytevector (reverse (cons d acc)))))))

;;!Decode the remaining length from BV starting at index 1, using only the first HAVE bytes.
;;!-> (value . bytes-used), 'incomplete, or 'malformed (a fifth continuation byte).
(define (mqtt-varint-decode bv have)
  (let loop ((i 1) (mult 1) (val 0))
    (cond ((> i 4) 'malformed)
          ((>= i have) 'incomplete)
          (else
           (let ((b (bytevector-u8-ref bv i)))
             (if (>= b 128)
                 (loop (+ i 1) (* mult 128) (+ val (* mult (- b 128))))
                 (cons (+ val (* mult b)) i)))))))

;;!A whole packet: the first byte, the remaining length, then the parts of the body in order.
(define (mqtt-packet b0 parts)
  (let ((body (apply bytevector-append (bytevector) parts)))
    (bytevector-append (bytevector b0) (mqtt-varint-bv (bytevector-length body)) body)))

;;; ---- encoders: each returns the packet as a bytevector, or #f if it cannot be built ----------
(define (mqtt-encode-connect client-id keepalive will user pass)
  (let* ((flags (+ 2                                                ;clean session
                   (if will 4 0)
                   (if will (* 8 (vector-ref will 2)) 0)
                   (if (and will (vector-ref will 3)) 32 0)
                   (if pass 64 0)
                   (if user 128 0)))
         (fields (list (mqtt-str client-id)
                       (and will (mqtt-str (vector-ref will 0)))
                       (and will (mqtt-str (vector-ref will 1)))
                       (and user (mqtt-str user))
                       (and pass (mqtt-str pass)))))
    ;; WHICH FIELDS ARE PRESENT IS DECIDED BY THE FLAG BITS AND NOTHING ELSE: a field is included
    ;; exactly when its flag above is set, so the two are computed from the same values.
    (let loop ((fs fields) (keep (list)))
      (cond ((null? fs)
             (mqtt-packet #x10 (append (list (mqtt-str "MQTT") (bytevector 4 flags)
                                             (mqtt-u16-bv keepalive))
                                       (reverse keep))))
            ((car fs) (loop (cdr fs) (cons (car fs) keep)))
            (else (loop (cdr fs) keep))))))

(define (mqtt-encode-publish topic payload qos retain dup pid)
  (let ((t (mqtt-str topic)))
    (and t (mqtt-packet (+ #x30 (if dup 8 0) (* 2 qos) (if retain 1 0))
                        (if (> qos 0) (list t (mqtt-u16-bv pid) payload) (list t payload))))))

(define (mqtt-encode-puback pid)      (bytevector #x40 2 (quotient pid 256) (remainder pid 256)))
(define (mqtt-encode-subscribe pid pattern qos)
  (mqtt-packet #x82 (list (mqtt-u16-bv pid) (mqtt-str pattern) (bytevector qos))))
(define (mqtt-encode-unsubscribe pid pattern)
  (mqtt-packet #xA2 (list (mqtt-u16-bv pid) (mqtt-str pattern))))
(define (mqtt-encode-pingreq)    (bytevector #xC0 0))
(define (mqtt-encode-disconnect) (bytevector #xE0 0))

;;; ---- topics and patterns -------------------------------------------------------------
;;!Split at "/", keeping empty levels: "a//b" -> ("a" "" "b"), "/x" -> ("" "x").
(define (mqtt-split s)
  (let ((n (string-length s)))
    (let loop ((i 0) (start 0) (acc (list)))
      (cond ((= i n) (reverse (cons (substring s start n) acc)))
            ((char=? (string-ref s i) #\/) (loop (+ i 1) (+ i 1) (cons (substring s start i) acc)))
            (else (loop (+ i 1) start acc))))))

(define (mqtt--has-wild? s)
  (let loop ((i 0))
    (and (< i (string-length s))
         (or (memv (string-ref s i) '(#\+ #\#)) (loop (+ i 1))))))

;;!A topic a device may publish to: non-empty, no pattern characters.
(define (mqtt-topic-valid? t)
  (and (string? t) (> (string-length t) 0) (not (mqtt--has-wild? t))))

;;!A pattern a device may subscribe to: non-empty; "+" and "#" occupy a whole level; "#" is last.
(define (mqtt-pattern-valid? p)
  (and (string? p) (> (string-length p) 0)
       (let loop ((ls (mqtt-split p)))
         (cond ((null? ls) #t)
               ((string=? (car ls) "#") (null? (cdr ls)))
               ((string=? (car ls) "+") (loop (cdr ls)))
               ((mqtt--has-wild? (car ls)) #f)
               (else (loop (cdr ls)))))))

;;!Does TOPIC match PATTERN?  Case-sensitive; "+" is one level (an empty one included); "#" is any
;;!number of remaining levels, so "sport/#" matches "sport"; a pattern beginning with a wildcard
;;!does not match a topic beginning with "$".  An empty pattern or topic matches nothing.
(define (mqtt-topic-match? pattern topic)
  (and (mqtt-pattern-valid? pattern) (string? topic) (> (string-length topic) 0)
       (let ((ps (mqtt-split pattern)) (ts (mqtt-split topic)))
         (and (not (and (memv (string-ref pattern 0) '(#\+ #\#))
                        (char=? (string-ref topic 0) #\$)))
              (let loop ((ps ps) (ts ts))
                (cond ((null? ps) (null? ts))
                      ((string=? (car ps) "#") #t)
                      ((null? ts) #f)
                      ((or (string=? (car ps) "+") (string=? (car ps) (car ts)))
                       (loop (cdr ps) (cdr ts)))
                      (else #f)))))))

;;; ---- the connection record ------------------------------------------------------------
(define MQ-STATE 0)    (define MQ-PORT 1)     (define MQ-OPENER 2)   (define MQ-CONNACK 3)
(define MQ-ID 4)       (define MQ-KA 5)       (define MQ-PINGDUE 6)  (define MQ-DEADLINE 7)
(define MQ-BACKOFF 8)  (define MQ-RX 9)       (define MQ-RXLEN 10)   (define MQ-TXQ 11)
(define MQ-TXOFF 12)   (define MQ-SUBS 13)    (define MQ-INFLIGHT 14) (define MQ-NEXTPID 15)
(define MQ-RXQ 16)     (define MQ-DROPPED 17) (define MQ-HANDLERS 18) (define MQ-WILL 19)
(define MQ-USER 20)    (define MQ-PASS 21)    (define MQ-HELD 22)    (define MQ-PINGSENT 23)
(define MQ-CTO 24)     (define MQ-STOPPED 25) (define MQ-MAXPKT 26)  (define MQ-WHY 27)
(define MQ-LLIP 28)
(define MQ-TXQN 29)    (define MQ-RXQN 30)    (define MQ-INFN 31)    ;lengths of TXQ, RXQ, INFLIGHT
(define MQ-RXAT 32)                                          ;when a packet last arrived
(define MQ-SLOTS 33)

(define-syntax mq (syntax-rules () ((_ c i) (vector-ref c i))))
(define-syntax mq! (syntax-rules () ((_ c i v) (vector-set! c i v))))

;;!A connect thunk for a plain TCP broker.  Non-blocking: HOST must be a literal IPv4 address.
(define (mqtt-tcp-opener host port)
  (cons (lambda () (open-tcp-client-port host port 0)) mqtt-connect-tcp-ms))

;;!A connect thunk for a TLS broker: CA is the PEM that signed the broker's certificate (or the
;;!symbol 'insecure-skip-verify); CERT and KEY, when given, are a client certificate.  The
;;!handshake is advanced one step per `mqtt-tick!`, so a slow handshake costs passes, not a stall.
(define (mqtt-tls-opener host port ca . cert-key)
  (cons (lambda ()
          (if (pair? cert-key)
              (open-tls-client-port host port ca (car cert-key) (cadr cert-key) 0)
              (open-tls-client-port host port ca 0)))
        mqtt-connect-tls-ms))

;;!Make a connection.  OPENER is a thunk returning a port -- connected, or still connecting with
;;!`port-connect-status` reporting progress -- or a pair (thunk . connect-timeout-ms) as the two
;;!openers above return.  OPTS is an alist: keep-alive (seconds), user, password, max-packet.
;;!Returns at once; the first `mqtt-tick!` starts connecting.
(define (mqtt-connect opener client-id . opts)
  (let ((o (if (pair? opts) (car opts) (list)))
        (c (make-vector MQ-SLOTS #f)))
    (define (opt k d) (let ((p (assq k o))) (if p (cdr p) d)))
    (mq! c MQ-STATE 'disconnected)
    (mq! c MQ-OPENER (if (pair? opener) (car opener) opener))
    (mq! c MQ-CTO (if (pair? opener) (cdr opener) mqtt-connect-tls-ms))
    (mq! c MQ-ID client-id)
    (mq! c MQ-KA (opt 'keep-alive mqtt-keepalive-s))
    (mq! c MQ-USER (opt 'user #f))
    (mq! c MQ-PASS (opt 'password #f))
    (mq! c MQ-MAXPKT (opt 'max-packet mqtt-max-packet))
    (mq! c MQ-RX (make-bytevector (mq c MQ-MAXPKT) 0))
    (mq! c MQ-RXLEN 0)
    (mq! c MQ-TXQ (list))
    (mq! c MQ-TXQN 0)
    (mq! c MQ-TXOFF 0)
    (mq! c MQ-SUBS (list))
    (mq! c MQ-INFLIGHT (list))
    (mq! c MQ-INFN 0)
    (mq! c MQ-NEXTPID 1)
    (mq! c MQ-RXQ (list))
    (mq! c MQ-RXQN 0)
    (mq! c MQ-DROPPED 0)
    (mq! c MQ-HANDLERS (list))
    (mq! c MQ-HELD (list))
    (mq! c MQ-DEADLINE 0)
    (mq! c MQ-BACKOFF mqtt-backoff-min-ms)
    (mq! c MQ-STOPPED #f)
    c))

(define (mqtt-state c)   (mq c MQ-STATE))
(define (mqtt-dropped c) (mq c MQ-DROPPED))
;;!Why the connection last ended, as a symbol: connect-failed, connect-timeout, connack-timeout,
;;!refused, eof, oversize, malformed, protocol-error, ping-timeout, closed.  #f before any.
(define (mqtt-last-failure c) (mq c MQ-WHY))

;;!The broker's last refusal: unacceptable-protocol-version, identifier-rejected,
;;!server-unavailable, bad-user-name-or-password, not-authorized -- or the number itself for a code
;;!with no name.  #f if it has never refused.
(define (mqtt-connack c) (mq c MQ-CONNACK))
(define (mqtt--connack-name rc)
  (case rc
    ((1) 'unacceptable-protocol-version) ((2) 'identifier-rejected) ((3) 'server-unavailable)
    ((4) 'bad-user-name-or-password)     ((5) 'not-authorized)      (else rc)))

;;!The parting message, published by the broker if the connection drops without a DISCONNECT.
;;!Takes effect at the next connect.  QOS 0 or 1.  #f if the arguments are unusable.
(define (mqtt-will! c topic payload qos retain)
  (let ((pl (if (string? payload) (string->utf8 payload) payload)))
    (and (mqtt-topic-valid? topic) (bytevector? pl) (memv qos '(0 1))
         (begin (mq! c MQ-WILL (vector topic pl qos retain)) #t))))

;;; ---- packet identifiers ----------------------------------------------------------------
(define (mqtt--pid-in-use? c pid)
  (or (let loop ((fs (mq c MQ-INFLIGHT)))
        (and (pair? fs) (or (= (vector-ref (car fs) 0) pid) (loop (cdr fs)))))
      (let loop ((ss (mq c MQ-SUBS)))
        (and (pair? ss) (or (eqv? (vector-ref (car ss) 4) pid) (loop (cdr ss)))))))

;;!The next identifier in turn, 1..65535, skipping any still outstanding.
(define (mqtt--next-pid! c)
  (let loop ((pid (mq c MQ-NEXTPID)) (tries 0))
    (let ((nxt (if (>= pid 65535) 1 (+ pid 1))))
      (cond ((>= tries 65535) #f)
            ((mqtt--pid-in-use? c pid) (loop nxt (+ tries 1)))
            (else (mq! c MQ-NEXTPID nxt) pid)))))

;;; ---- sending --------------------------------------------------------------------------
(define (mqtt--enqueue! c bv)
  (mq! c MQ-TXQ (append! (mq c MQ-TXQ) (list bv)))
  (mq! c MQ-TXQN (+ (mq c MQ-TXQN) 1)))

;;!Write what the socket will take of the queued packets, without waiting.  The keep-alive timer
;;!restarts on every packet completed, since anything sent proves the device is alive.
(define (mqtt--tx-step! c now)
  (let loop ((n 0))
    (let ((q (mq c MQ-TXQ)))
      (when (and (pair? q) (< n 4))
        (let* ((bv (car q)) (off (mq c MQ-TXOFF))
               (w (write-bytevector bv (mq c MQ-PORT) off (bytevector-length bv)))
               (off2 (+ off (if (and (integer? w) (> w 0)) w 0))))
          (if (< off2 (bytevector-length bv))
              (mq! c MQ-TXOFF off2)
              (begin (mq! c MQ-TXQ (cdr q))
                     (mq! c MQ-TXQN (- (mq c MQ-TXQN) 1))
                     (mq! c MQ-TXOFF 0)
                     (mqtt--ping-rearm! c now)
                     (loop (+ n 1)))))))
    (when (pair? (mq c MQ-TXQ)) (flush-output-port (mq c MQ-PORT)))))

(define (mqtt--ping-rearm! c now)
  (let ((ka (mq c MQ-KA)))
    (mq! c MQ-PINGDUE (and (> ka 0) (+ now (* ka 500))))))

;;!A ping is due after half the keep-alive interval with nothing sent, OR with nothing received: a
;;!client that is always sending has only the second to tell it that the broker has gone.
(define (mqtt--ping-due? c now)
  (and (mq c MQ-PINGDUE) (not (mq c MQ-PINGSENT))
       (or (>= now (mq c MQ-PINGDUE))
           (>= (- now (mq c MQ-RXAT)) (* (mq c MQ-KA) 500)))))

;;!Queue a message.  #t when accepted for sending: QOS 0 while connected, QOS 1 whenever fewer than
;;!`mqtt_max_inflight` are unconfirmed (sent, or re-sent, on the next connection if necessary).
;;!#f for a bad topic, a QOS other than 0 or 1, a packet larger than the max packet size, or no room.
(define (mqtt-publish! c topic payload qos retain)
  (let ((pl (if (string? payload) (string->utf8 payload) payload)))
    (and (mqtt-topic-valid? topic) (bytevector? pl) (memv qos '(0 1))
         (if (= qos 0)
             (and (eq? (mq c MQ-STATE) 'connected)
                  (< (mq c MQ-TXQN) mqtt-txq-depth)
                  (let ((pk (mqtt-encode-publish topic pl 0 retain #f 0)))
                    (and pk (<= (bytevector-length pk) (mq c MQ-MAXPKT))
                         (begin (mqtt--enqueue! c pk) #t))))
             (and (< (mq c MQ-INFN) mqtt-max-inflight)
                  (let* ((pid (mqtt--next-pid! c))
                         (pk (and pid (mqtt-encode-publish topic pl 1 retain #f pid))))
                    (and pk (<= (bytevector-length pk) (mq c MQ-MAXPKT))
                         (let ((rec (vector pid pk (+ (millis) mqtt-retransmit-ms))))
                           (mq! c MQ-INFLIGHT (append! (mq c MQ-INFLIGHT) (list rec)))
                           (mq! c MQ-INFN (+ (mq c MQ-INFN) 1))
                           (when (eq? (mq c MQ-STATE) 'connected) (mqtt--enqueue! c pk))
                           #t))))))))

;;!Set the duplicate flag on a stored publish before it is sent again -- what that flag is for.
(define (mqtt--mark-dup! pk)
  (let ((b0 (bytevector-u8-ref pk 0)))
    (when (even? (quotient b0 8)) (bytevector-u8-set! pk 0 (+ b0 8)))))

(define (mqtt--retransmit! c now)
  (for-each (lambda (rec)
              (when (and (>= now (vector-ref rec 2)) (not (memq (vector-ref rec 1) (mq c MQ-TXQ))))
                (mqtt--mark-dup! (vector-ref rec 1))
                (vector-set! rec 2 (+ now mqtt-retransmit-ms))
                (mqtt--enqueue! c (vector-ref rec 1))))
            (mq c MQ-INFLIGHT)))

;;; ---- subscriptions ---------------------------------------------------------------------
;;; A subscription is #(pattern qos policy state pid).  state: requested | granted-0 | granted-1 |
;;; granted-2 | refused | unsubscribing, or a SUBACK code the client has no name for.
(define (mqtt--find-sub c pattern)
  (let loop ((ss (mq c MQ-SUBS)))
    (cond ((null? ss) #f)
          ((string=? (vector-ref (car ss) 0) pattern) (car ss))
          (else (loop (cdr ss))))))

(define (mqtt--send-sub! c s)
  (let ((pid (mqtt--next-pid! c)))
    (when pid
      (vector-set! s 3 'requested)
      (vector-set! s 4 pid)
      (mqtt--enqueue! c (mqtt-encode-subscribe pid (vector-ref s 0) (vector-ref s 1))))))

;;!Subscribe to PATTERN at QOS 0 or 1.  POLICY is 'drop-newest (default) or 'never-drop.  Kept as
;;!configuration: re-sent on every connection.  #f for a bad pattern, QOS or policy.
(define (mqtt-subscribe! c pattern qos . policy)
  (let ((pol (if (pair? policy) (car policy) 'drop-newest)))
    (and (mqtt-pattern-valid? pattern) (memv qos '(0 1)) (memq pol '(drop-newest never-drop))
         (let ((s (or (mqtt--find-sub c pattern)
                      (let ((s (vector pattern qos pol 'requested #f)))
                        (mq! c MQ-SUBS (append! (mq c MQ-SUBS) (list s)))
                        s))))
           (vector-set! s 1 qos)
           (vector-set! s 2 pol)
           (vector-set! s 3 'requested)
           (vector-set! s 4 #f)
           (when (eq? (mq c MQ-STATE) 'connected) (mqtt--send-sub! c s))
           #t))))

;;!Stop receiving PATTERN.  Removed at once when not connected, otherwise on the broker's answer.
(define (mqtt-unsubscribe! c pattern)
  (let ((s (mqtt--find-sub c pattern)))
    (and s
         (if (eq? (mq c MQ-STATE) 'connected)
             (let ((pid (mqtt--next-pid! c)))
               (and pid (begin (vector-set! s 3 'unsubscribing)
                               (vector-set! s 4 pid)
                               (mqtt--enqueue! c (mqtt-encode-unsubscribe pid pattern))
                               #t)))
             (begin (mq! c MQ-SUBS (mqtt--remove (lambda (x) (eq? x s)) (mq c MQ-SUBS))) #t)))))

;;!What the broker made of a subscription: requested, granted-0, granted-1, granted-2, refused,
;;!unsubscribing, or a code with no name; #f if there is no such subscription.  A granted
;;!guarantee may be LOWER than the one requested, and this reports the granted one.
(define (mqtt-sub-state c pattern)
  (let ((s (mqtt--find-sub c pattern))) (and s (vector-ref s 3))))

(define (mqtt--remove pred lst)
  (let loop ((l lst) (acc (list)))
    (cond ((null? l) (reverse acc))
          ((pred (car l)) (loop (cdr l) acc))
          (else (loop (cdr l) (cons (car l) acc))))))

;;; ---- receiving -------------------------------------------------------------------------
;;!Accumulate one packet across as many ticks as it takes, never reading past it.  -> 'packet,
;;!'incomplete, 'eof, 'oversize (refused from the header, before the body is read) or 'malformed.
(define (mqtt--rx-step! c)
  (let ((p (mq c MQ-PORT)) (rx (mq c MQ-RX)) (size (mq c MQ-MAXPKT)))
    (let loop ((reads 0))
      (let* ((have (mq c MQ-RXLEN))
             (h (if (< have 2) 'incomplete (mqtt-varint-decode rx have))))
        (cond
         ((eq? h 'malformed) 'malformed)
         ((pair? h)
          (let ((total (+ 1 (cdr h) (car h))))
            (cond ((> total size) 'oversize)
                  ((>= have total) 'packet)
                  ((> reads 5) 'incomplete)
                  (else
                   ;; ASK `u8-ready?` BEFORE THE READ: ready-and-nothing-read is end of stream,
                   ;; and the inference holds only if the readiness came first.  [B1108]
                   (let* ((was-ready (u8-ready? p))
                          (n (read-bytevector-avail! rx have (- total have) p)))
                     (cond ((and (integer? n) (> n 0))
                            (mq! c MQ-RXLEN (+ have n))
                            (if (>= (+ have n) total) 'packet 'incomplete))
                           (was-ready 'eof)
                           (else 'incomplete)))))))
         ((> reads 5) 'incomplete)
         (else                                          ;header incomplete: one byte at a time
          (let* ((was-ready (u8-ready? p))
                 (n (read-bytevector-avail! rx have 1 p)))
            (cond ((and (integer? n) (> n 0))
                   (mq! c MQ-RXLEN (+ have n))
                   (loop (+ reads 1)))
                  (was-ready 'eof)
                  (else 'incomplete)))))))))

(define (mqtt--rx-done! c) (mq! c MQ-RXLEN 0))

(define (mqtt--policy-for c topic)
  (let loop ((ss (mq c MQ-SUBS)) (pol 'drop-newest))
    (cond ((null? ss) pol)
          ((and (eq? (vector-ref (car ss) 2) 'never-drop)
                (mqtt-topic-match? (vector-ref (car ss) 0) topic))
           'never-drop)
          (else (loop (cdr ss) pol)))))

;;!Place an arriving message.  CONFIRMED ONLY AFTER IT IS IN THE QUEUE: a 'never-drop message that
;;!does not fit is held unconfirmed, and the broker waits.  A 'drop-newest one that does not fit is
;;!discarded, counted, and confirmed -- the count is what makes the loss visible.
(define (mqtt--deliver! c topic payload qos pid)
  (cond ((< (mq c MQ-RXQN) mqtt-queue-depth)
         (mq! c MQ-RXQ (append! (mq c MQ-RXQ) (list (cons topic payload))))
         (mq! c MQ-RXQN (+ (mq c MQ-RXQN) 1))
         (when (= qos 1) (mqtt--enqueue! c (mqtt-encode-puback pid))))
        ((and (= qos 1) (eq? (mqtt--policy-for c topic) 'never-drop))
         (mq! c MQ-HELD (append! (mq c MQ-HELD) (list (vector pid topic payload)))))
        (else
         (mq! c MQ-DROPPED (+ 1 (mq c MQ-DROPPED)))
         (when (= qos 1) (mqtt--enqueue! c (mqtt-encode-puback pid))))))

(define (mqtt--release-held! c)
  (let loop ()
    (let ((h (mq c MQ-HELD)))
      (when (and (pair? h) (< (mq c MQ-RXQN) mqtt-queue-depth))
        (let ((m (car h)))
          (mq! c MQ-HELD (cdr h))
          (mq! c MQ-RXQ (append! (mq c MQ-RXQ) (list (cons (vector-ref m 1) (vector-ref m 2)))))
          (mq! c MQ-RXQN (+ (mq c MQ-RXQN) 1))
          (mqtt--enqueue! c (mqtt-encode-puback (vector-ref m 0)))
          (loop))))))

;;!Act on the packet in the receive buffer.  -> #t, or a failure symbol.
(define (mqtt--handle! c)
  (let* ((rx (mq c MQ-RX))
         (h (mqtt-varint-decode rx (mq c MQ-RXLEN)))
         (b0 (bytevector-u8-ref rx 0))
         (type (quotient b0 16)) (flags (remainder b0 16))
         (start (+ 1 (cdr h))) (end (+ start (car h))))
    (define (pid-at i) (and (<= (+ i 2) end) (mqtt-u16 rx i)))
    (cond
     ((= type 3)                                                ;PUBLISH
      (let* ((qos (remainder (quotient flags 2) 4))
             (tlen (and (<= (+ start 2) end) (mqtt-u16 rx start)))
             (tend (and tlen (+ start 2 tlen)))
             (pend (and tend (if (> qos 0) (+ tend 2) tend))))
        (cond ((or (not pend) (> pend end) (> qos 1)) 'malformed)
              (else
               (mqtt--deliver! c (utf8->string (bytevector-copy rx (+ start 2) tend))
                               (bytevector-copy rx pend end)   ;the payload is what remains
                               qos (if (> qos 0) (mqtt-u16 rx tend) 0))
               #t))))
     ((not (= flags 0)) 'malformed)
     ((= type 4)                                                ;PUBACK
      (let ((pid (pid-at start)))
        (if (not pid) 'malformed
            (begin (mq! c MQ-INFLIGHT (mqtt--remove (lambda (r) (= (vector-ref r 0) pid))
                                                    (mq c MQ-INFLIGHT)))
                   (mq! c MQ-INFN (length (mq c MQ-INFLIGHT)))
                   #t))))
     ((= type 9)                                                ;SUBACK
      (let* ((pid (pid-at start)) (s (and pid (let loop ((ss (mq c MQ-SUBS)))
                                               (cond ((null? ss) #f)
                                                     ((eqv? (vector-ref (car ss) 4) pid) (car ss))
                                                     (else (loop (cdr ss))))))))
        (cond ((not pid) 'malformed)
              ((not s) #t)                                      ;answer to a superseded request
              ((< end (+ start 3)) 'malformed)
              (else
               (let ((rc (bytevector-u8-ref rx (+ start 2))))
                 (vector-set! s 3 (case rc ((0) 'granted-0) ((1) 'granted-1) ((2) 'granted-2)
                                    ((128) 'refused) (else rc)))
                 (vector-set! s 4 #f)
                 #t)))))
     ((= type 11)                                               ;UNSUBACK
      (let ((pid (pid-at start)))
        (if (not pid) 'malformed
            (begin (mq! c MQ-SUBS (mqtt--remove (lambda (s) (and (eqv? (vector-ref s 4) pid)
                                                                 (eq? (vector-ref s 3) 'unsubscribing)))
                                                (mq c MQ-SUBS)))
                   #t))))
     ((= type 13) (mq! c MQ-PINGSENT #f) #t)                     ;PINGRESP
     (else 'protocol-error))))

;;!Messages waiting?  Take one as (topic . payload), or #f.
(define (mqtt-ready? c) (pair? (mq c MQ-RXQ)))
(define (mqtt-take! c)
  (let ((q (mq c MQ-RXQ)))
    (and (pair? q) (begin (mq! c MQ-RXQ (cdr q)) (mq! c MQ-RXQN (- (mq c MQ-RXQN) 1)) (car q)))))

;;!A handler for messages whose topic matches PATTERN: (proc topic payload), called from
;;!`mqtt-dispatch!`.  #f for a bad pattern.
(define (mqtt-on! c pattern proc)
  (and (mqtt-pattern-valid? pattern) (procedure? proc)
       (begin (mq! c MQ-HANDLERS (append! (mq c MQ-HANDLERS) (list (cons pattern proc)))) #t)))

;;!Deliver each waiting message to the first handler whose pattern matches it.  A message no
;;!handler matches stays queued for `mqtt-take!`.  Returns how many were delivered.  Runs only the
;;!messages waiting when it is called, so its cost is bounded by the queue depth.
(define (mqtt-dispatch! c)
  (let loop ((q (mq c MQ-RXQ)) (keep (list)) (k 0) (n 0))
    (if (null? q)
        (begin (mq! c MQ-RXQ (append! (reverse keep) (mq c MQ-RXQ)))
               (mq! c MQ-RXQN (+ (mq c MQ-RXQN) k))
               n)
        (let ((m (car q)))
          (mq! c MQ-RXQ (cdr (mq c MQ-RXQ)))
          (mq! c MQ-RXQN (- (mq c MQ-RXQN) 1))
          (let ((h (let find ((hs (mq c MQ-HANDLERS)))
                     (cond ((null? hs) #f)
                           ((mqtt-topic-match? (caar hs) (car m)) (cdar hs))
                           (else (find (cdr hs)))))))
            (if h
                (begin (h (car m) (cdr m)) (loop (cdr q) keep k (+ n 1)))
                (loop (cdr q) (cons m keep) (+ k 1) n)))))))

;;; ---- the state machine -----------------------------------------------------------------
;;!The one way a connection ends.  Unconfirmed publishes and subscriptions survive (they are re-sent
;;!on the next connection); what was queued to send, and messages held unconfirmed, do not.
(define (mqtt--fail! c why)
  (let ((p (mq c MQ-PORT)))
    (when p (guard (e (#t #f)) (close-port p))))
  (let ((now (millis)))
    (mq! c MQ-PORT #f)
    (mq! c MQ-WHY why)
    (mq! c MQ-STATE 'disconnected)
    (mq! c MQ-TXQ (list))
    (mq! c MQ-TXQN 0)
    (mq! c MQ-TXOFF 0)
    (mq! c MQ-RXLEN 0)
    (mq! c MQ-HELD (list))
    (mq! c MQ-PINGSENT #f)
    (for-each (lambda (s) (when (eq? (vector-ref s 3) 'unsubscribing)
                            (mq! c MQ-SUBS (mqtt--remove (lambda (x) (eq? x s)) (mq c MQ-SUBS))))
                          (vector-set! s 3 'requested) (vector-set! s 4 #f))
              (mq c MQ-SUBS))
    (mq! c MQ-DEADLINE (+ now (mq c MQ-BACKOFF)))
    (mq! c MQ-BACKOFF (min mqtt-backoff-max-ms (* 2 (mq c MQ-BACKOFF))))
    why))

(define (mqtt--start-connect! c now)
  (let ((p (guard (e (#t #f)) ((mq c MQ-OPENER)))))
    (if (not (port? p))
        (mqtt--fail! c 'connect-failed)
        (begin
          (when (defined? 'set-port-write-budget-ms!) (set-port-write-budget-ms! p mqtt-write-budget-ms))
          (mq! c MQ-PORT p)
          (mq! c MQ-RXLEN 0)
          (mq! c MQ-DEADLINE (+ now (mq c MQ-CTO)))
          (mq! c MQ-STATE 'connecting)
          'connecting))))

(define (mqtt--send-connect! c now)
  (let ((pk (mqtt-encode-connect (mq c MQ-ID) (mq c MQ-KA) (mq c MQ-WILL) (mq c MQ-USER) (mq c MQ-PASS))))
    (mq! c MQ-TXQ (list pk))
    (mq! c MQ-TXQN 1)
    (mq! c MQ-TXOFF 0)
    (mq! c MQ-DEADLINE (+ now mqtt-ack-timeout-ms))
    (mq! c MQ-STATE 'connect-sent)
    'connect-sent))

;;!CONNACK accepted: reset the back-off (only here -- a socket that opens and is then refused has
;;!not succeeded), re-send every subscription, and every unconfirmed publish with its duplicate flag.
(define (mqtt--connected! c now)
  (mq! c MQ-STATE 'connected)
  (mq! c MQ-BACKOFF mqtt-backoff-min-ms)
  (mq! c MQ-PINGSENT #f)
  (mq! c MQ-RXAT now)
  (mqtt--ping-rearm! c now)
  (for-each (lambda (s) (mqtt--send-sub! c s)) (mq c MQ-SUBS))
  (for-each (lambda (r) (mqtt--mark-dup! (vector-ref r 1))
                        (vector-set! r 2 (+ now mqtt-retransmit-ms))
                        (mqtt--enqueue! c (vector-ref r 1)))
            (mq c MQ-INFLIGHT))
  'connected)

;;!A refusal for credentials or an identifier is refused identically every time, so it goes
;;!straight to the longest back-off; only server-unavailable is worth retrying briskly.
(define (mqtt--connack! c now)
  (let* ((rx (mq c MQ-RX)) (len (mq c MQ-RXLEN)))
    (cond ((not (and (= len 4) (= (bytevector-u8-ref rx 0) #x20) (= (bytevector-u8-ref rx 1) 2)))
           (mqtt--fail! c 'protocol-error))
          ((= (bytevector-u8-ref rx 3) 0) (mqtt--rx-done! c) (mqtt--connected! c now))
          (else
           (let ((rc (bytevector-u8-ref rx 3)))
             (mq! c MQ-CONNACK (mqtt--connack-name rc))
             (unless (= rc 3) (mq! c MQ-BACKOFF mqtt-backoff-max-ms))
             (mqtt--fail! c 'refused))))))

;;!One slice of work: advance the connection, move what the socket will take, act on at most one
;;!arriving packet, test the timers.  Never waits.  Returns a symbol saying what it did.
(define (mqtt-tick! c)
  (let ((now (millis)) (st (mq c MQ-STATE)))
    (cond
     ((mq c MQ-STOPPED) 'stopped)
     ((eq? st 'disconnected)
      (if (>= now (mq c MQ-DEADLINE)) (mqtt--start-connect! c now) 'waiting))
     ((eq? st 'connecting)
      (let ((cs (port-connect-status (mq c MQ-PORT))))
        (cond ((eq? cs 'connected) (mqtt--send-connect! c now))
              ((eq? cs 'failed) (mqtt--fail! c 'connect-failed))
              ((>= now (mq c MQ-DEADLINE)) (mqtt--fail! c 'connect-timeout))
              (else 'connecting))))
     ((eq? st 'connect-sent)
      (mqtt--tx-step! c now)
      (let ((r (mqtt--rx-step! c)))
        (cond ((eq? r 'packet) (mqtt--connack! c now))
              ((memq r '(eof oversize malformed)) (mqtt--fail! c r))
              ((>= now (mq c MQ-DEADLINE)) (mqtt--fail! c 'connack-timeout))
              (else 'connect-sent))))
     (else                                                      ;connected
      (mqtt--release-held! c)
      (let ((r (mqtt--rx-step! c)))
        (cond
         ((memq r '(eof oversize malformed)) (mqtt--fail! c r))
         (else
          (when (eq? r 'packet) (mq! c MQ-RXAT now))
          (let ((h (if (eq? r 'packet) (let ((v (mqtt--handle! c))) (mqtt--rx-done! c) v) #t)))
            (cond
             ((symbol? h) (mqtt--fail! c h))
             ((and (mq c MQ-PINGSENT) (>= (- now (mq c MQ-PINGSENT)) mqtt-ack-timeout-ms))
              (mqtt--fail! c 'ping-timeout))
             (else
              (mqtt--retransmit! c now)
              (when (mqtt--ping-due? c now)
                (mq! c MQ-PINGSENT now)
                (mqtt--enqueue! c (mqtt-encode-pingreq)))
              (mqtt--tx-step! c now)
              (if (eq? r 'packet) 'received 'connected)))))))))))

;;!A clean goodbye: DISCONNECT, so the broker discards the parting message; the client stays down.
(define (mqtt-disconnect c)
  (let ((p (mq c MQ-PORT)))
    (when (and p (eq? (mq c MQ-STATE) 'connected))
      (guard (e (#t #f))
        (write-bytevector (mqtt-encode-disconnect) p)
        (flush-output-port p))))
  (mqtt--fail! c 'closed)
  (mq! c MQ-STOPPED #t)
  #t)

;;!Drop the connection with no goodbye, so the broker publishes the parting message.  The client
;;!reconnects on its own, as after any lost connection -- which is what a test of failure handling
;;!wants.  `mqtt-disconnect` is the way to stop.
(define (mqtt-close c)
  (mqtt--fail! c 'closed)
  #t)

;;; ---- remote evaluation over a broker -----------------------------------------------------
;;!Serve LLIP requests arriving on REQ-TOPIC, answering on REPLY-TOPIC.  LLIP's own dispatcher
;;!(`llip-dispatch`, scm/tools/llip-server.scm) does the work, so the operation set is LLIP's.
;;!
;;!  request payload:  (ID TOKEN REQUEST)      e.g.  ("a1" "secret" (eval (+ 1 2)))
;;!  reply payload:    (ID REPLY)              e.g.  ("a1" (ok 3))
;;!
;;!The request includes `(eval ...)`, so this IS REMOTE CODE EXECUTION: it refuses to start without
;;!a non-empty TOKEN, and a request with the wrong token is answered (error "bad token") and not run.
;;!
;;!A REPEATED REQUEST IS ANSWERED AGAIN, NOT RUN AGAIN.  Delivery is at least once, so a lost reply
;;!brings the request back; the last `mqtt_llip_memory` IDs and their replies are remembered, by
;;!count, not age.  The memory does not survive a restart.  A reply larger than the max packet size
;;!is refused with (error "reply too large: N bytes"), never truncated.
;;!
;;!Requests are handled by `mqtt-dispatch!`, in the application's pass.
(define (mqtt-serve-llip! c req-topic reply-topic token)
  (and (defined? 'llip-dispatch)
       (string? token) (> (string-length token) 0)
       (mqtt-topic-valid? req-topic) (mqtt-topic-valid? reply-topic)
       (begin
         (mq! c MQ-LLIP (list))
         (mqtt-subscribe! c req-topic 1 'never-drop)
         (mqtt-on! c req-topic
                   (lambda (topic payload)
                     (mqtt--llip-request! c reply-topic token payload))))))

(define (mqtt--write-string x)
  (let ((o (open-output-string))) (write x o) (get-output-string o)))

(define (mqtt--llip-request! c reply-topic token payload)
  (let ((req (guard (e (#t #f)) (read (open-input-string (utf8->string payload))))))
    (when (and (list? req) (= (length req) 3))
      (let* ((id (car req))
             (seen (assoc id (mq c MQ-LLIP))))
        (if seen
            (mqtt-publish! c reply-topic (cdr seen) 1 #f)
            (let* ((out (cond ((not (equal? (cadr req) token)) "(error \"bad token\")")
                              (else
                               (let ((conn (open-output-string)))
                                 (guard (e (#t (write (list 'error (if (error-object? e)
                                                                       (error-object-message e)
                                                                       "request raised"))
                                                      conn)))
                                   (llip-dispatch conn (caddr req)))
                                 (get-output-string conn)))))
                   (body (string->utf8 (string-append "(" (mqtt--write-string id) " "
                                                      (mqtt--trim-newlines out) ")")))
                   (room (- (mq c MQ-MAXPKT) 8 (string-length reply-topic)))
                   (reply (if (<= (bytevector-length body) room)
                              body
                              (string->utf8 (string-append
                                             "(" (mqtt--write-string id)
                                             " (error \"reply too large: "
                                             (number->string (bytevector-length body))
                                             " bytes\"))")))))
              (mq! c MQ-LLIP (cons (cons id reply) (mqtt--take-n (mq c MQ-LLIP) (- mqtt-llip-memory 1))))
              (mqtt-publish! c reply-topic reply 1 #f)))))))

(define (mqtt--trim-newlines s)
  (let loop ((n (string-length s)))
    (if (and (> n 0) (memv (string-ref s (- n 1)) '(#\newline #\return)))
        (loop (- n 1))
        (substring s 0 n))))

(define (mqtt--take-n lst n)
  (if (or (<= n 0) (null? lst)) (list) (cons (car lst) (mqtt--take-n (cdr lst) (- n 1)))))
