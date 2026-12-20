;;; Copyright 2026 by Frobenius Norm LLC 2026-09-14
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; nettime.scm -- SNTP client (RFC 4330) over UDP.  B402, [P333].
;;;
;;; WHY THIS EXISTS.  B170 made TLS check the peer certificate's validity window in our own code,
;;; because the prebuilt Arduino mbedTLS has CONFIG_MBEDTLS_HAVE_TIME_DATE unset and therefore
;;; accepts EXPIRED certificates.  That check fails closed below 2020-01-01, and an ESP32 has no
;;; battery-backed RTC -- so without a time source `net/tls-connect` can never pass.  This is the
;;; time source.
;;;
;;; THIS IS SNTP, NOT NTP, AND THE DIFFERENCE IS NOT PEDANTRY.  RFC 4330 is the single-shot
;;; subset: one request, one reply, use the answer.  It does NOT discipline the clock, keep a
;;; frequency estimate, filter across polls, or reject a falseticker by voting.  For "get the
;;; clock above 2020 so certificates can be checked" that is exactly right.  For anything where
;;; the time itself is the measurement, it is not.
;;;
;;; UDP IS A SCHEME PORT.  `open-udp-client-port` ([P333] Part 1) gives a CONNECTED datagram port
;;; that the ordinary byte procedures work on -- `write-bytevector` buffers, `flush-output-port`
;;; sends exactly one datagram, `u8-ready?` means "a datagram is here" and never waits, and
;;; `read-bytevector-avail!` hands back the bytes of ONE datagram and never crosses a boundary.
;;; The peer filter is the KERNEL's on POSIX and a sender comparison on the ESP32, so a datagram
;;; from anywhere else never reaches this file at all.  The `udp-*` procedures ([B404]) remain for
;;; a protocol that must answer several peers from one socket, such as BACnet.
;;;
;;; THE EXCHANGE IS A STATE MACHINE, NOT A BLOCKING CALL ([P333] item 2).  `nettime-poll!` does at
;;; most one send or one 1 ms receive attempt and returns, so the main loop keeps running; the
;;; blocking entry points below are that machine driven to completion.

(syslog "nettime loading\n")

;;; THE NAVY SERVERS.  tick and tock are the US Naval Observatory's public NTP service; USNO is
;;; the DoD time standard and one of the two realisations of UTC in the US (UTC(USNO), alongside
;;; UTC(NIST)).  Addresses are literals because this build has no resolver primitive exposed to
;;; Scheme -- `udp-send` takes whatever string it is handed, and on the ESP32 that string goes to
;;; the lwIP resolver, but a literal removes DNS as a failure mode on a bench with no DNS.
;;;
;;; NIST is listed third ON PURPOSE: it is a different operator, a different clock ensemble and a
;;; different network path, so a fault that takes out both USNO addresses at once -- a route, a
;;; firewall rule, a decommissioning -- does not take the capability with it.
(define nettime-servers
  (list (cons "tick.usno.navy.mil" "192.5.41.40")     ;; USNO master clock 1
        (cons "tock.usno.navy.mil" "192.5.41.41")     ;; USNO master clock 2
        (cons "time.nist.gov"      "132.163.96.1")))  ;; fallback: different operator

(define nettime-ntp-port 123)
(define nettime-timeout-ms 3000)

;;; ONE POLL IS A 1 ms RECEIVE, AND 1 IS NOT A ROUNDING OF 0.  `(udp-recv-from p n 0)` means two
;;; opposite things: on the ESP32 it polls `parsePacket()` once and returns, on POSIX it installs
;;; an `SO_RCVTIMEO` of {0,0}, which DISABLES the timeout and blocks forever.  Measured on
;;; linux_x86_64: timeout 1 returns #f in 4 ms, timeout 0 never returns.  That is [B1255], filed,
;;; not worked around -- 1 ms is what a poll wants on its own merits and is correct on both.
(define nettime-poll-recv-ms 1)

;;; Seconds between 1900-01-01 and 1970-01-01: 70 years with 17 leap days, (70*365 + 17) * 86400.
(define nettime-epoch-offset 2208988800)

;;; B170's floor as a Unix timestamp (2020-01-01T00:00:00Z).  A reply below this is not "an early
;;; clock", it is a BAD READ -- a truncated datagram, a server answering something that is not
;;; NTP, or a spoof.  Refusing it here keeps a wrong time from being installed as though it were
;;; deliberate, which is worse than having no time at all.
(define nettime-floor 1577836800)

;;; An NTP packet is exactly 48 bytes.  A reply of any other length is not NTP.
(define nettime-packet-len 48)

;;; Read up to this many bytes per datagram.  BIGGER THAN 48 ON PURPOSE: reading exactly 48 would
;;; truncate an oversized datagram into a well-formed-looking packet, so anything longer must be
;;; SEEN as longer and refused by the length check.  64 rather than an MTU because the buffer is a
;;; real allocation -- one per exchange now that the port is a byte port (it was one per POLL when
;;; this called `udp-recv-from`, which allocates its max on every call: 1.5 kB per millisecond,
;;; 4.5 MB across one 3 s timeout, on a part whose pool is sized in advance).
(define nettime-recv-max 64)

;;; Round trip beyond which the timestamps are not worth believing (RFC 5905 sec.8 delay).
(define nettime-max-delay 2.0)

(define nettime-2^32 4294967296)
(define nettime-2^31 2147483648)

;;; ------------------------------------------------------------------------------------------
;;; Monotonic time.  ALL deadlines and intervals are jiffies (`millis()`), never `current-second`:
;;; the whole point of this file is to step the wall clock by ~56 years, and a deadline measured
;;; on the clock being stepped is not a deadline.
;;; ------------------------------------------------------------------------------------------
(define (nettime-jiffy) (if (defined? 'current-jiffy) (current-jiffy) 0))
(define (nettime-now)   (if (defined? 'current-second) (current-second) 0.0))

;;; Has `ms` elapsed since jiffy `then`?  #f for `then` means "it never happened", so yes.
;;; THE DIFFERENCE IS TAKEN MODULO 2^32 because `millis()` wraps after 49.7 days on the ESP32;
;;; a bare subtraction goes negative there and every deadline stops expiring.
(define (nettime-elapsed? then ms)
  (if (not then)
      #t
      (>= (modulo (- (nettime-jiffy) then) nettime-2^32) ms)))

;;; ------------------------------------------------------------------------------------------
;;; Server entries.  Three shapes, because a test server is not on port 123 and a bench server is
;;; not the built-in list:
;;;    "192.5.41.40"                  -> name = address, port 123
;;;    ("tick" . "192.5.41.40")       -> port 123
;;;    ("fake" "127.0.0.1" 15123)     -> explicit port
;;; A LITERAL IPv4 ADDRESS IS REQUIRED.  Nothing here resolves a name: the sender filter below
;;; compares the address `udp-recv-from` reports against this one, and a name can never match it.
;;; An entry that is not a literal is refused with a reason, not silently tried ([P333] item 4 is
;;; where resolution and the `gateway` entry belong).
;;; ------------------------------------------------------------------------------------------
(define (nettime-entry-name e)
  (cond ((string? e)      e)
        ((eq? e 'gateway) "gateway")
        ((pair? e)        (car e))
        (else             "?")))

;;; The address AS WRITTEN: a literal, a name, or the symbol `gateway`.  What to DIAL is a
;;; different question -- see nettime-entry-dial-address, which resolves it.
(define (nettime-entry-addr e)
  (cond ((string? e)      e)
        ((eq? e 'gateway) 'gateway)
        ((and (pair? e) (or (string? (cdr e)) (symbol? (cdr e)))) (cdr e))     ;; (name . addr)
        ((and (pair? e) (pair? (cdr e))
              (or (string? (cadr e)) (symbol? (cadr e))))         (cadr e))    ;; (name addr . _)
        (else #f)))

(define (nettime-entry-port e)
  (if (and (pair? e) (pair? (cdr e)) (pair? (cddr e)) (number? (caddr e)))
      (caddr e)
      nettime-ntp-port))

;;; ------------------------------------------------------------------------------------------
;;; [P333] item 4 -- NAMES AND THE GATEWAY.
;;;
;;; RESOLUTION HAPPENS AT A CHOSEN MOMENT, NEVER PER TICK, because there is no non-blocking
;;; resolver to be had: `WiFi.hostByName` blocks in the lwIP resolver and POSIX exposes none to
;;; Scheme at all.  So a name is resolved ONCE, at the link-up edge, cached for the session, and a
;;; failure is SKIPPED rather than fatal.  That is what keeps the exchange itself free of any
;;; blocking call -- which is the property the whole state machine exists to have.
;;;
;;; THE RESOLVER IS A VARIABLE, AND THAT IS NOT A TEST BACKDOOR.  It is the one part of this file a
;;; host cannot exercise, so binding a stub makes the CACHING AND SKIPPING POLICY testable while
;;; the resolver stays whatever the platform provides.  A stub proves the policy and NOTHING about
;;; the resolver; the resolver is board-only.
(define nettime-resolver
  (if (defined? 'WiFi.hostByName) (lambda (name) (WiFi.hostByName name)) #f))

(define nettime-resolved '())          ;; ((name . addr) ...) for this session

(define (nettime-resolved-ref name)
  (let ((hit (assoc name nettime-resolved)))
    (if (pair? hit) (cdr hit) #f)))

(define (nettime-resolved-set! name addr)
  (set! nettime-resolved (cons (cons name addr) nettime-resolved)))

;;; Forget one name so the next link-up edge asks again.  What a server that stopped answering
;;; earns: an address that has MOVED is indistinguishable from a server that is DOWN, and asking
;;; the resolver again is the only thing that tells them apart.
(define (nettime-forget! name)
  (set! nettime-resolved
        (let loop ((l nettime-resolved) (acc '()))
          (cond ((null? l)                (reverse acc))
                ((equal? (caar l) name)   (loop (cdr l) acc))
                (else                     (loop (cdr l) (cons (car l) acc)))))))

;;; THE GATEWAY IS ASKED FRESH AND NEVER CACHED: DHCP can hand out a different one on
;;; reassociation, so a cached gateway is a server that silently stopped existing.  0.0.0.0 means
;;; the radio has no address yet, which is not an NTP server.
;;;
;;; MANY HOME ROUTERS DO NOT ANSWER NTP, which is why `gateway` is only tried where someone
;;; configured it: a timeout simply moves to the next entry, at the cost of one server's wait.
(define (nettime-gateway-address)
  (if (defined? 'WiFi.gatewayIP)
      (let ((g (WiFi.gatewayIP)))
        (if (and (string? g) (not (equal? g "0.0.0.0")) (nettime-literal-ipv4? g)) g #f))
      #f))

;;; Dotted-quad test: four fields, each one to three digits.  Cheap and sufficient -- the address
;;; is handed straight to the stack, which rejects anything malformed.
(define (nettime-literal-ipv4? s)
  (and (string? s)
       (let loop ((i 0) (digits 0) (fields 0))
         (if (>= i (string-length s))
             (and (> digits 0) (= fields 3))
             (let ((c (string-ref s i)))
               (cond ((char=? c #\.)
                      (if (= digits 0) #f (loop (+ i 1) 0 (+ fields 1))))
                     ((and (char>=? c #\0) (char<=? c #\9))
                      (if (>= digits 3) #f (loop (+ i 1) (+ digits 1) fields)))
                     (else #f)))))))

;;; THE ADDRESS TO DIAL for an entry: a literal as it stands, `gateway` from the radio, a name from
;;; the cache.  #f means SKIP THIS ENTRY -- the state machine records `unresolved-address` and
;;; moves to the next one, which is what makes an unresolvable name cost a server rather than the
;;; whole sync.
(define (nettime-entry-dial-address e)
  (let ((a (nettime-entry-addr e)))
    (cond ((eq? a 'gateway)          (nettime-gateway-address))
          ((not (string? a))         #f)
          ((nettime-literal-ipv4? a) a)
          (else                      (nettime-resolved-ref a)))))

;;; Resolve every NAME entry that has no address yet, and return how many were added.  THIS IS THE
;;; BLOCKING CALL, and it is here so that it is nowhere else: call it at the link-up edge, once.
(define (nettime-resolve-all! servers)
  (let loop ((l servers) (n 0))
    (if (null? l)
        n
        (let ((a (nettime-entry-addr (car l))))
          (if (not (and (string? a)
                        (not (nettime-literal-ipv4? a))
                        (not (nettime-resolved-ref a))
                        nettime-resolver))
              (loop (cdr l) n)
              (let ((r (nettime-resolver a)))
                (if (and (string? r) (nettime-literal-ipv4? r))
                    (begin (nettime-resolved-set! a r)
                           (syslog "nettime: resolved ") (syslog a)
                           (syslog " -> ") (syslog r) (syslog "\n")
                           (loop (cdr l) (+ n 1)))
                    (begin (syslog "nettime: could not resolve ") (syslog a)
                           (syslog " -- skipped this session\n")
                           (loop (cdr l) n)))))))))

;;; ------------------------------------------------------------------------------------------
;;; NTP timestamp codec.  A timestamp is 32 bits of seconds since 1900-01-01 plus 32 bits of
;;; fraction, big-endian.
;;; ------------------------------------------------------------------------------------------

;;; Big-endian 32-bit read at offset k.
(define (nettime-be32 bv k)
  (+ (* (bytevector-u8-ref bv k)       16777216)
     (* (bytevector-u8-ref bv (+ k 1))    65536)
     (* (bytevector-u8-ref bv (+ k 2))      256)
     (bytevector-u8-ref bv (+ k 3))))

;;; Big-endian 32-bit write at offset k.  `v` is reduced modulo 2^32: an NTP seconds field is 32
;;; bits and a date past 2036 genuinely wraps into era 1, which the reader below undoes.
(define (nettime-set-be32! bv k v)
  (let ((w (modulo (exact (floor v)) nettime-2^32)))
    (bytevector-u8-set! bv k       (quotient w 16777216))
    (bytevector-u8-set! bv (+ k 1) (modulo (quotient w 65536) 256))
    (bytevector-u8-set! bv (+ k 2) (modulo (quotient w 256) 256))
    (bytevector-u8-set! bv (+ k 3) (modulo w 256))))

;;; A 32-bit fraction as a float in [0,1).  THE NUMERATOR IS MADE INEXACT FIRST: it reaches
;;; 2^32-1, which float32 cannot hold, so `exact->inexact` yields a float64 and the quotient stays
;;; float64 rather than being narrowed ([B1175]).
(define (nettime-frac->seconds frac)
  (/ (exact->inexact frac) 4294967296.0))

;;; Is the 64-bit timestamp at k all zeros?  Asked BEFORE the era correction below, which would
;;; turn a zero seconds field into 2^32 and hide "the server never set its clock".
(define (nettime-ts-zero? bv k)
  (and (= (nettime-be32 bv k) 0) (= (nettime-be32 bv (+ k 4)) 0)))

;;; The timestamp at k as Unix epoch seconds, float64.
;;; ERA: a seconds field with the TOP BIT CLEAR is era 1 -- 2036-02-07 onward -- and gets 2^32
;;; added, as RFC 4330 sec.3 recommends.  Until 2036 no genuine reply has the top bit clear, so
;;; this costs nothing now and is the difference between working and not working in 2036.
(define (nettime-ts->unix bv k)
  (let* ((sec  (nettime-be32 bv k))
         (frac (nettime-be32 bv (+ k 4)))
         (era  (if (< sec nettime-2^31) (+ sec nettime-2^32) sec)))
    (+ (exact->inexact (- era nettime-epoch-offset))
       (nettime-frac->seconds frac))))

;;; Write Unix epoch seconds `t` as the 64-bit timestamp at k.
(define (nettime-unix->ts! bv k t)
  (let* ((ntp  (+ t (exact->inexact nettime-epoch-offset)))
         (sec  (exact (floor ntp)))
         (frac (exact (floor (* (- ntp (exact->inexact sec)) 4294967296.0)))))
    (nettime-set-be32! bv k sec)
    (nettime-set-be32! bv (+ k 4) (modulo frac nettime-2^32))))

;;; n bytes of bv from start, as a new bytevector.
(define (nettime-slice bv start n)
  (let ((out (make-bytevector n 0)))
    (let loop ((i 0))
      (if (>= i n)
          out
          (begin (bytevector-u8-set! out i (bytevector-u8-ref bv (+ start i)))
                 (loop (+ i 1)))))))

;;; ------------------------------------------------------------------------------------------
;;; The request.  48 bytes; byte 0 = 0x23 (LI 0, VN 4, mode 3 client), the rest zero EXCEPT the
;;; transmit timestamp at 40-47, which carries T1 -- our own clock at send.
;;;
;;; THE LOW 16 BITS OF THE FRACTION ARE RANDOM, and that is what makes the origin check worth
;;; having: a server copies T1 verbatim into the reply's originate field, so a reply that carries
;;; it is a reply to THIS request.  A clock reading 1970 is guessable; two random bytes are not.
;;; ------------------------------------------------------------------------------------------
(define (nettime-request-at now)
  (let ((b (make-bytevector nettime-packet-len 0)))
    (bytevector-u8-set! b 0 #x23)
    (nettime-unix->ts! b 40 now)
    (if (defined? 'll-random-bytes)
        (let ((r (ll-random-bytes 2)))
          (bytevector-u8-set! b 46 (bytevector-u8-ref r 0))
          (bytevector-u8-set! b 47 (bytevector-u8-ref r 1)))
        #f)
    b))

(define (nettime-request) (nettime-request-at (nettime-now)))

;;; ------------------------------------------------------------------------------------------
;;; Reply classification.  Returns (KIND REASON . extra); KIND is one of
;;;
;;;   accept        extra = (result-unix offset delay)
;;;   keep-waiting  this datagram is not an answer to our request.  THE EXCHANGE MUST NOT END:
;;;                 anything on the network can send us 48 bytes, and a forgery that cancelled the
;;;                 real reply would be a denial of service with no error anywhere.
;;;   next-server   this server answered and its answer is unusable
;;;   drop-server   this server told us to go away (kiss-o'-death DENY/RSTR) -- until reboot
;;;   rate-server   this server told us we are too frequent (RATE) -- back off for it
;;; [P333]
;;; ------------------------------------------------------------------------------------------

;;; Reference ID as four ASCII characters, or #f if it is not printable -- a stratum-0 kiss code.
(define (nettime-refid bv)
  (let loop ((i 0) (acc '()))
    (if (>= i 4)
        (list->string (reverse acc))
        (let ((c (bytevector-u8-ref bv (+ 12 i))))
          (if (or (< c 32) (> c 126))
              #f
              (loop (+ i 1) (cons (integer->char c) acc)))))))

;;; Do the reply's originate bytes (24-31) equal the eight bytes we sent as T1?
(define (nettime-origin-ok? reply t1bytes)
  (let loop ((i 0))
    (cond ((>= i 8) #t)
          ((= (bytevector-u8-ref reply (+ 24 i)) (bytevector-u8-ref t1bytes i)) (loop (+ i 1)))
          (else #f))))

(define (nettime-classify reply t1bytes t1 t4)
  (cond
   ((not (bytevector? reply))                               (list 'keep-waiting 'not-bytevector))
   ((not (= (bytevector-length reply) nettime-packet-len))  (list 'keep-waiting 'bad-length))
   ((not (nettime-origin-ok? reply t1bytes))                (list 'keep-waiting 'bad-origin))
   (else
    (let* ((b0      (bytevector-u8-ref reply 0))
           (li      (quotient b0 64))
           (vn      (modulo (quotient b0 8) 8))
           (mode    (modulo b0 8))
           (stratum (bytevector-u8-ref reply 1)))
      (cond
       ((not (= mode 4))                   (list 'keep-waiting 'bad-mode))
       ((not (or (= vn 3) (= vn 4)))       (list 'keep-waiting 'bad-version))
       ((= li 3)                           (list 'next-server 'leap-unsynchronised))
       ((= stratum 0)
        (let ((code (nettime-refid reply)))
          (cond ((or (equal? code "DENY") (equal? code "RSTR")) (list 'drop-server 'kod-deny))
                ((equal? code "RATE")                           (list 'rate-server 'kod-rate))
                (else                                           (list 'next-server 'kod-other)))))
       ((> stratum 15)                     (list 'next-server 'stratum-unsynchronised))
       ((nettime-ts-zero? reply 40)        (list 'next-server 'zero-transmit))
       (else
        ;;; RFC 5905 sec.8.  offset is what to ADD to our clock; delay is the round trip with the
        ;;; server's own processing taken out.
        (let* ((t2     (nettime-ts->unix reply 32))
               (t3     (nettime-ts->unix reply 40))
               (offset (/ (+ (- t2 t1) (- t3 t4)) 2.0))
               (dly    (- (- t4 t1) (- t3 t2)))
               (result (+ t4 offset)))
          (cond ((< dly 0.0)               (list 'next-server 'negative-delay))
                ((> dly nettime-max-delay) (list 'next-server 'delay-too-large))
                ((< result nettime-floor)  (list 'next-server 'before-2020))
                (else (list 'accept 'ok result offset dly))))))))))

;;; ------------------------------------------------------------------------------------------
;;; Servers we have been told to stop asking.  A kiss-o'-death is a request, and asking again on
;;; the next tick is what makes a client abusive -- which is how a public server comes to block a
;;; whole netblock.  DENY/RSTR lasts until reboot; RATE only doubles that server's own interval.
;;; ------------------------------------------------------------------------------------------
(define nettime-dropped-servers '())
(define (nettime-dropped? addr) (if (member addr nettime-dropped-servers) #t #f))
(define (nettime-drop! addr)
  (if (not (nettime-dropped? addr))
      (begin (set! nettime-dropped-servers (cons addr nettime-dropped-servers))
             (syslog "nettime: dropping ") (syslog addr)
             (syslog " until reboot (kiss-o'-death)\n"))
      #f))

;;; RATE servers: the addresses that asked us to slow down this boot.  Recorded so the policy
;;; layer can lengthen the interval rather than merely moving on and coming straight back.
(define nettime-rate-servers '())
(define (nettime-rate! addr)
  (if (not (member addr nettime-rate-servers))
      (set! nettime-rate-servers (cons addr nettime-rate-servers))
      #f))

;;; ------------------------------------------------------------------------------------------
;;; The exchange state machine.  One vector per attempt; `nettime-poll!` advances it by at most
;;; one send or one 1 ms receive and returns the phase.
;;; ------------------------------------------------------------------------------------------
(define nettime-st-phase   0)   ;; send | waiting | done | failed
(define nettime-st-servers 1)   ;; remaining entries, current one at the head
(define nettime-st-entry   2)
(define nettime-st-sock    3)
(define nettime-st-t1bytes 4)   ;; the 8 bytes we sent, for the origin check
(define nettime-st-t1      5)   ;; those bytes as Unix seconds, float64
(define nettime-st-start   6)   ;; jiffy at send
(define nettime-st-result  7)   ;; (result-unix offset delay name addr)
(define nettime-st-log     8)   ;; (reason . server-name) per event, newest first
(define nettime-st-notes   9)   ;; how many events have been logged, for the cap below
(define nettime-st-rxbuf  10)   ;; ONE receive buffer per exchange, not one per poll
(define nettime-st-size   11)

(define (nettime-start! servers)
  (let ((st (make-vector nettime-st-size #f)))
    (vector-set! st nettime-st-phase   (if (null? servers) 'failed 'send))
    (vector-set! st nettime-st-servers servers)
    (vector-set! st nettime-st-log     '())
    (vector-set! st nettime-st-notes   0)
    st))

(define (nettime-phase st)  (vector-ref st nettime-st-phase))
(define (nettime-log st)    (vector-ref st nettime-st-log))
(define (nettime-result st) (vector-ref st nettime-st-result))

(define (nettime-set-phase! st ph) (vector-set! st nettime-st-phase ph) ph)

;;; THE EVENT LOG IS CAPPED, AND THE REASON IS NOT TIDINESS: without a cap the ALLOCATION RATE
;;; of an exchange is set by whoever is sending us datagrams.  A refused reply logs an event and
;;; keeps waiting -- correctly, since a forgery must not cancel the real answer -- so an off-path
;;; flood conses one entry per packet for the whole timeout, on a runtime whose cell pool is sized
;;; in advance.  Dropping the tail in ONE step keeps this O(1) per event; the newest is always
;;; first, which is all any diagnosis reads.
(define nettime-log-max 32)
(define (nettime-note! st reason)
  (let* ((n    (+ 1 (or (vector-ref st nettime-st-notes) 0)))
         (over (> n nettime-log-max)))
    (vector-set! st nettime-st-log
                 (cons (cons reason (nettime-entry-name (vector-ref st nettime-st-entry)))
                       (if over '() (vector-ref st nettime-st-log))))
    (vector-set! st nettime-st-notes (if over 1 n)))
  reason)

(define (nettime-close! st)
  (let ((s (vector-ref st nettime-st-sock)))
    (if (port? s) (close-port s) #f)
    (vector-set! st nettime-st-sock #f)))

;;; Give up on the current server and move to the next one, or fail.
(define (nettime-next-server! st reason)
  (nettime-note! st reason)
  (nettime-close! st)
  (let ((rest (vector-ref st nettime-st-servers)))
    (vector-set! st nettime-st-servers (if (pair? rest) (cdr rest) '())))
  (nettime-set-phase! st (if (null? (vector-ref st nettime-st-servers)) 'failed 'send)))

(define (nettime-do-send! st)
  (let ((rest (vector-ref st nettime-st-servers)))
    (if (null? rest)
        (nettime-set-phase! st 'failed)
        (let* ((e    (car rest))
               ;;; THE DIAL ADDRESS, not the address as written: `gateway` and a name become a
               ;;; literal here or they become #f, and #f costs this entry and nothing more.
               (addr (nettime-entry-dial-address e)))
          (vector-set! st nettime-st-entry e)
          (cond
           ((not (nettime-literal-ipv4? addr)) (nettime-next-server! st 'unresolved-address))
           ((nettime-dropped? addr)            (nettime-next-server! st 'server-dropped))
           (else
            ;;; A CONNECTED PORT, SO THE PEER FILTER IS NOT THIS FILE'S JOB.  `open-udp-client-port`
            ;;; refuses a name and hands back #f on any failure to open, which is why there is no
            ;;; `(port? ...)`-but-dead case to worry about here.
            (let ((sock (open-udp-client-port addr (nettime-entry-port e))))
              (if (not (port? sock))
                  (nettime-next-server! st 'open-failed)
                  (let* ((now (nettime-now))
                         (req (nettime-request-at now)))
                    (write-bytevector req sock)
                    ;;; THE FLUSH IS THE SEND.  One flush, one datagram -- and nothing has left
                    ;;; before it, which is why T1 is recorded on this side of it.
                    (flush-output-port sock)
                    (vector-set! st nettime-st-sock    sock)
                    (vector-set! st nettime-st-rxbuf   (make-bytevector nettime-recv-max 0))
                    (vector-set! st nettime-st-t1bytes (nettime-slice req 40 8))
                    (vector-set! st nettime-st-t1      (nettime-ts->unix req 40))
                    (vector-set! st nettime-st-start   (nettime-jiffy))
                    (nettime-set-phase! st 'waiting))))))))))

(define (nettime-accept! st v)
  (let ((e (vector-ref st nettime-st-entry)))
    (nettime-note! st 'accepted)
    (vector-set! st nettime-st-result
                 (list (caddr v) (cadddr v) (car (cddddr v))
                       (nettime-entry-name e) (nettime-entry-addr e)))
    (nettime-close! st)
    (nettime-set-phase! st 'done)))

(define (nettime-judge! st bv)
  (let* ((t4 (nettime-now))
         (v  (nettime-classify bv
                               (vector-ref st nettime-st-t1bytes)
                               (vector-ref st nettime-st-t1)
                               t4))
         (kind   (car v))
         (reason (cadr v))
         (addr   (nettime-entry-addr (vector-ref st nettime-st-entry))))
    (cond ((eq? kind 'accept)       (nettime-accept! st v))
          ((eq? kind 'keep-waiting) (nettime-note! st reason) 'waiting)
          ((eq? kind 'drop-server)  (nettime-drop! addr) (nettime-next-server! st reason))
          ((eq? kind 'rate-server)  (nettime-rate! addr) (nettime-next-server! st reason))
          (else                     (nettime-next-server! st reason)))))

;;; ONE POLL: ask whether a datagram is here, and if so take exactly that one.
;;;
;;; `u8-ready?` NEVER WAITS AND HAS NO EOF CASE on a datagram port, so there is no third outcome to
;;; handle -- which is the whole reason the exchange can live in an idle hook.  A datagram from
;;; anyone but the peer never gets this far: the port is CONNECTED, so the kernel (POSIX) or a
;;; sender comparison (ESP32) has already dropped it, and this file sees silence instead.
(define (nettime-do-wait! st)
  (let ((sock (vector-ref st nettime-st-sock)))
    (if (not (u8-ready? sock))
        (if (nettime-elapsed? (vector-ref st nettime-st-start) nettime-timeout-ms)
            (nettime-next-server! st 'timeout)
            'waiting)
        (let* ((buf (vector-ref st nettime-st-rxbuf))
               (n   (read-bytevector-avail! buf 0 nettime-recv-max sock)))
          ;;; A READ NEVER CROSSES A DATAGRAM BOUNDARY, so `n` is the length of ONE datagram and
          ;;; the length check below is a check on the reply rather than on our buffer size.
          ;;; 0 cannot normally happen after u8-ready? said #t; treat it as nothing arrived.
          (if (<= n 0)
              'waiting
              (nettime-judge! st (nettime-slice buf 0 n)))))))

;;; ONE STEP.  Returns the phase: send/waiting while the exchange is live, done or failed when it
;;; is over.  Safe to call from an idle hook; it never waits longer than one 1 ms receive.
(define (nettime-poll! st)
  (let ((ph (nettime-phase st)))
    (cond ((eq? ph 'send)    (nettime-do-send! st))
          ((eq? ph 'waiting) (nettime-do-wait! st))
          (else ph))))

;;; ------------------------------------------------------------------------------------------
;;; Blocking entry points: the same machine driven to completion, for the REPL and for a setup
;;; script.  BOUNDED, and it says so on fallthrough: a poll count derived from the timeout and the
;;; server count, because an unbounded wait on a condition that may never occur cannot be told
;;; from a hang.
;;; ------------------------------------------------------------------------------------------
(define (nettime-poll-bound servers)
  (+ 100 (* 4 (+ 1 (length servers)) nettime-timeout-ms)))

;;; Run one exchange over `servers`.  Returns (result-unix offset delay name addr) or #f.
;;; A BLOCKING WRAPPER MUST PACE ITSELF, AND THIS IS WHERE [P333] PART 1 CHANGED THE ARITHMETIC.
;;; While the exchange polled with a 1 ms socket timeout, the timeout WAS the pacing and a bare
;;; loop reached the 3 s deadline by itself.  `u8-ready?` on a connected datagram port costs
;;; nothing and returns at once, so the same loop ran 200,000 times in a few milliseconds, blew
;;; through the poll bound and came back #f having waited for nothing -- which reads exactly like a
;;; server that did not answer.  Measured: the suite's three silence arms went red together, with
;;; `ntp-poll-until hit its count bound` beside them.  So yield 1 ms per poll: the deadline is
;;; reached by TIME again, and the count bound goes back to being the backstop it was meant to be.
;;; `nettime-poll!` itself is untouched -- an idle hook supplies its own pacing.
(define (nettime-exchange servers)
  (nettime-exchange-bounded servers #f #f))

;;; As `nettime-exchange`, but ABANDONS the exchange once the CALLER's budget has gone.  `t0`/`ms`
;;; are the caller's start jiffy and millisecond budget, or #f for no deadline.
;;; Returns a result, #f on a genuine failure, or the symbol `abandoned` -- which is NOT a failure
;;; and must not be charged to the servers: it says only that the caller ran out of time.  Callers
;;; test for it BEFORE testing truth, because a symbol is truthy.  [B1294]
(define (nettime-exchange-bounded servers t0 ms)
  (let ((st    (nettime-start! servers))
        (bound (nettime-poll-bound servers)))
    (let loop ((n 0))
      (let ((ph (nettime-poll! st)))
        (cond ((eq? ph 'done)   (nettime-result st))
              ((eq? ph 'failed) #f)
              ;;; the caller's deadline, checked per POLL rather than per exchange: one entry's
              ;;; `nettime-timeout-ms` is 3 s, so a walk over three entries is ~9 s and no budget
              ;;; tested outside this loop can be honoured.
              ((and t0 ms (nettime-elapsed? t0 ms))
               (nettime-close! st)
               (syslog "nettime: exchange abandoned, caller's budget expired\n")
               'abandoned)
              ((>= n bound)
               (nettime-close! st)
               (syslog "nettime: exchange poll bound reached; giving up\n")
               #f)
              (else (if (defined? 'delay-ms) (delay-ms 1) #f)
                    (loop (+ n 1))))))))

;;; Log what was obtained.  PROVENANCE CANNOT BE RECONSTRUCTED FROM A TIMESTAMP afterwards, and
;;; "which clock did this board believe" is the first question asked when a cert check argues with
;;; a log line.  The offset and delay are logged because they are the only numbers that would let
;;; someone measure drift and change `ntp_period_s` on evidence rather than by taste.
(define (nettime-log-result r)
  (syslog "nettime: ") (syslog (list-ref r 3))
  (syslog " -> ")      (syslog (number->string (exact (round (car r)))))
  (syslog " (offset ") (syslog (number->string (cadr r)))
  (syslog " s, delay ")(syslog (number->string (caddr r)))
  (syslog " s)\n"))

;;; Query ONE server.  Returns Unix seconds (exact), or #f.  The address may carry a port as
;;; ("name" addr port); a bare string is port 123.
(define (nettime-fetch-from addr)
  (let ((r (nettime-exchange (list (if (string? addr) (cons addr addr) addr)))))
    (if r (exact (round (car r))) #f)))

;;; Try each entry in turn; first acceptable answer wins.  Returns Unix seconds or #f.
(define (nettime-fetch-list servers)
  (let ((r (nettime-exchange servers)))
    (if (not r)
        (begin (syslog "nettime: no server answered\n") #f)
        (begin (nettime-log-result r) (exact (round (car r)))))))

(define (nettime-fetch) (nettime-fetch-list nettime-servers))

;;; ------------------------------------------------------------------------------------------
;;; Installing.  `set-system-time!` takes whole Unix seconds (tv_usec = 0), so the installed clock
;;; is within about half a second plus half the delay -- ample for a certificate validity window
;;; measured in months.
;;;
;;; THE CAPABILITY TEST IS `(defined? 'set-system-time!)`, the C++ primitive -- NOT `net-bound?`,
;;; which looks like the natural choice but is defined in network-tests.scm and exists only while
;;; that suite is loaded.  A feature file calling it would work under test and fail at boot.
;;; ------------------------------------------------------------------------------------------
(define nettime-last-sync 0)      ;; wall-clock epoch installed by the last successful sync
(define nettime-last-sync-j #f)   ;; jiffy at that sync; #f = never synced this boot

(define (nettime-install! r)
  (let ((t (exact (round (car r)))))
    (cond ((not (defined? 'set-system-time!))
           (syslog "nettime: got ") (syslog (number->string t))
           (syslog " but set-system-time! is unbound -- see B402; clock unchanged\n")
           #f)
          (else
           (let ((before (nettime-now)))
             (if (not (set-system-time! t))
                 (begin (syslog "nettime: set-system-time! refused (no privilege?); clock unchanged\n")
                        #f)
                 (begin
                   (set! nettime-last-sync t)
                   (set! nettime-last-sync-j (nettime-jiffy))
                   (syslog "nettime: clock ") (syslog (number->string (exact (round before))))
                   (syslog " -> ") (syslog (number->string t))
                   (syslog " (delta ") (syslog (number->string (- t (exact (round before)))))
                   (syslog " s)\n")
                   t)))))))

(define (nettime-sync!)
  (let ((r (nettime-exchange nettime-servers)))
    (cond ((not r)
           (syslog "nettime-sync!: no time obtained; clock unchanged\n")
           #f)
          (else (nettime-log-result r) (nettime-install! r)))))

(syslog "nettime loaded\n")

;;; ============================================================================================
;;; POLICY LAYER -- [P227]: sync every X = 3600 s, default-on gated by wifi, server list from
;;; settings.  Everything below is policy over the primitives above; it adds no capability and
;;; changes none of them.
;;; ============================================================================================

;;; THE SERVER LIST COMES FROM SETTINGS, FISHER FIRST.  A board on the bench LAN should not leave
;;; the building for time it can get in one hop, and putting the local server first makes the
;;; AIR-GAPPED case the default-correct one instead of a special case someone has to remember.
;;; The public servers stay as the off-bench fallback, so a customer device with no local server
;;; still works.  Absent setting -> the built-in list above, so no existing board changes
;;; behaviour silently on upgrade.
;;;
;;; KEEP IT A LIST.  A single configurable host would quietly delete the different-operator
;;; redundancy the built-in list has on purpose (see THE NAVY SERVERS above) -- one firewall rule
;;; would then take the capability out entirely.
(define nettime-policy-servers
  (let ((s (setting 'ntp_servers #f)))
    (cond ((and (pair? s) (pair? (car s))) s)          ;; ((name . addr) ...) or ((name addr port) ...)
          ((pair? s) (map (lambda (a) (cons a a)) s))  ;; ("addr" ...)
          (else nettime-servers))))

;;; X = 3600 s.  A setting, not a constant: an ESP32 crystal drifts tens of ppm, so an
;;; hour costs well under a second -- but that is an ESTIMATE, and the offset logged on each sync
;;; is what would let someone MEASURE it and change this on evidence.
(define nettime-period-s (setting 'ntp_period_s 3600))

;;; ------------------------------------------------------------------------------------------
;;; OBSERVE, NEVER ESTABLISH.  This predicate must not associate, DHCP, or retry -- it asks
;;; whether a link ALREADY exists and returns.
;;;
;;; THIS IS THE SAFETY PROPERTY OF THE WHOLE FEATURE, NOT A PREFERENCE.  Radio activity, not the
;;; collector, sets the worst-case pause ([B434]), and association consumes internal DRAM
;;; ([B396] [B60]).  A clock that silently brought WiFi up would
;;; therefore change the latency profile of a hard-real-time runtime and the memory picture every
;;; bench number rests on -- and do it INVISIBLY, because the only outward sign is a correct
;;; clock.  If you ever need a device that dials for time, that is a separate decision with a
;;; latency cost attached; do not let it arrive as a side effect of this.
(define (nettime-link-up?)
  ;; `WiFi.status` RETURNS A PAIR -- (3 WL_CONNECTED) -- NOT A BARE INTEGER, and `=` on it raises.
  ;; Prefer the boolean accessor, and tolerate both shapes of `WiFi.status`.
  (cond ((defined? 'net-up?) (net-up?))          ;; a board with Ethernet: either network will do
        ((defined? 'WiFi.isConnected) (WiFi.isConnected))
        ((defined? 'WiFi.status)
         (let ((s (WiFi.status)))
           (if (pair? s) (equal? (car s) 3) (equal? s 3))))
        (else #f)))

;;; State.  `had-link` drives the transition edge; the two jiffy marks carry the period and the
;;; backoff.  BOTH ARE JIFFIES: the old code scheduled on `current-second` and stored the FETCHED
;;; epoch as "last sync", so the first successful sync moved the schedule ~56 years ([P333] 2.6).
(define nettime-had-link #f)
(define nettime-fails 0)
(define nettime-fail-at-j #f)      ;; jiffy of the last failure
(define nettime-backoff-ms 0)      ;; how long to wait from it

;;; A successful sync has installed the clock this boot.  What a caller asks before expecting a
;;; verified TLS connect to be possible at all ([B170] fails closed below 2020).
(define (nettime-synced?) (if nettime-last-sync-j #t #f))

;;; THE TWO OUTCOMES OF AN ATTEMPT, factored out because TWO schedulers now share them -- the
;;; blocking `nettime-tick-bounded!` and the per-poll service below.  A second copy of the backoff
;;; arithmetic would drift, and the copy that drifts is the one that stops being read.
(define (nettime-sync-won!)
  (set! nettime-fails 0)
  (set! nettime-fail-at-j #f)
  (set! nettime-backoff-ms 0)
  #t)

;;; BACK OFF, DO NOT HAMMER.  These are other people's servers when off-bench, and a board with no
;;; route would otherwise send three datagrams every tick forever.  Returns #f: a failed attempt is
;;; not a sync.
(define (nettime-sync-lost!)
  (set! nettime-fails (+ nettime-fails 1))
  (set! nettime-fail-at-j (nettime-jiffy))
  (set! nettime-backoff-ms (min (* 1000 nettime-period-s)
                                (* 60000 (expt 2 (min nettime-fails 6)))))
  (syslog "nettime: sync failed (") (syslog (number->string nettime-fails))
  (syslog " consecutive); next try in ")
  (syslog (number->string (quotient nettime-backoff-ms 1000))) (syslog " s\n")
  #f)

;;; IS AN ATTEMPT DUE?  The schedule, with no side effect, so both schedulers ask the same question.
;;; A link that has just come up is due immediately: a board can sit for hours without one, and
;;; waiting out a full period after it arrives leaves a known-wrong clock in place for no reason.
(define (nettime-due?)
  (or (not nettime-had-link)
      (and (nettime-elapsed? nettime-fail-at-j nettime-backoff-ms)
           (nettime-elapsed? nettime-last-sync-j (* 1000 nettime-period-s)))))

;;; ------------------------------------------------------------------------------------------
;;; One tick.  Cheap and side-effect-free unless it actually syncs, so it is safe to call often.
;;;
;;; RUN IT FROM THE IDLE HOOK, NOT THE MUTATOR.  A sync is a network round trip; performed inside
;;; a timed `cons` it would be recorded as a GC pause exactly as [B215] records heap expansion
;;; being, and misattributed the same way.
;;;
;;; SYNCS ON THE TRANSITION AS WELL AS ON THE PERIOD.  A board can sit for hours with no link and
;;; then acquire one; waiting out a full X after that would leave a known-wrong clock in place for
;;; no reason.
(define (nettime-tick!)
  (nettime-tick-bounded! #f #f))

;;; THE AUTOMATIC SERVICE -- what a board's main loop calls, and the one switch that turns it off.
;;; `nettime-service-enabled` is #t by default; set it #f to take the schedule over, or while
;;; manipulating this module's state.  The switch is at the LOOP's call and not inside
;;; `nettime-tick!`, because the REPL and the blocking wrappers call the tick deliberately and must
;;; keep working when the automatic service is off.
;;; Guarded here rather than at each call site: a time server must never stop the loop that feeds
;;; the collector.  Returns #t only when this call set the clock.
(define nettime-service-enabled #t)
(define (nettime-service!)
  (if nettime-service-enabled (nettime-tick!) #f))

;;; ------------------------------------------------------------------------------------------
;;; THE SAME SERVICE FOR A LOOP THAT CANNOT BLOCK -- one poll per call, state carried between
;;; calls.  [P333] item 6, the 4WD half.
;;;
;;; `nettime-service!` ABOVE IS WRONG FOR A MISSION LOOP, and not by a little: its slow branch is a
;;; synchronous exchange of up to `nettime-timeout-ms` x servers -- seconds -- during which a
;;; moving robot services no safety veto and reads no command.  A camera-preview loop can afford
;;; that pause; a vehicle cannot.
;;;
;;; SO THE EXCHANGE IS SPREAD OVER CALLS.  `nettime-poll!` already does one non-blocking step off a
;;; state record; all that was missing was something to own that record across loop iterations and
;;; to apply the same schedule and the same backoff.  Returns #f when nothing is in flight,
;;; `polling` while an exchange is live, and #t on the call that set the clock.
;;;
;;; THE ONE RESIDUE, STATED RATHER THAN HIDDEN: `nettime-resolve-all!` is a blocking resolver and it
;;; runs on the call that STARTS an exchange.  A name that is already an address costs nothing --
;;; the default entries carry literal addresses -- so a mission loop should configure its servers
;;; by address.  Everything after that call is per-poll.
;;;
;;; A RAISE MUST NOT WEDGE THE SERVICE.  An abandoned state record would never be closed and the
;;; schedule would never come due again, so the guard clears it and counts the attempt as lost;
;;; the backoff then applies exactly as a timeout would.
;;; ------------------------------------------------------------------------------------------
(define nettime-poll-st #f)              ;;;!< the exchange in flight, or #f

(define (nettime-service-abort!)
  (let ((st nettime-poll-st))
    (set! nettime-poll-st #f)
    (if st (guard (e (#t #f)) (nettime-close! st)) #f)
    (nettime-sync-lost!)))

;;; THE RESULT OF THE LAST COMPLETED EXCHANGE, HELD FOR THE CALLER TO PRINT.  `nettime-log-result`
;;; is thirteen UART writes, two of them `number->string` on a float, and on a board it costs
;;; 11.9 ms against 0.47 ms for `set-system-time!` -- so printing, not the platform call, was HALF
;;; of the terminating call's 24 ms.  A mission loop pays that at the one moment it is finishing an
;;; exchange, which is why the per-poll service hands the line over instead of writing it.  #f when
;;; there is nothing owed.  [B1309]
(define nettime-service-result #f)

;;; Print what the service last completed, and forget it.  Call it where a pause is free -- never
;;; between a sensor read and an actuator write.  #f when nothing was owed.
(define (nettime-service-log!)
  (let ((r nettime-service-result))
    (set! nettime-service-result #f)
    (if r (begin (nettime-log-result r) #t) #f)))

(define (nettime-service-advance!)
  (let* ((st nettime-poll-st)
         (ph (nettime-poll! st)))
    (cond ((eq? ph 'done)
           (let ((r (nettime-result st)))
             (nettime-close! st)
             (set! nettime-poll-st #f)
             ;;; THE LOG IS DEFERRED, NOT DROPPED -- `nettime-service-log!` owes it.  The blocking
             ;;; wrappers still print inline: a caller that can afford to block on the exchange can
             ;;; afford the line, and moving it there would change what three working paths do.
             (set! nettime-service-result r)
             (if (and r (nettime-install! r))
                 (nettime-sync-won!)
                 (nettime-sync-lost!))))
          ((eq? ph 'failed)
           (nettime-close! st)
           (set! nettime-poll-st #f)
           (nettime-sync-lost!))
          (else 'polling))))

(define (nettime-service-poll-1!)
  (cond (nettime-poll-st (nettime-service-advance!))
        ((not (nettime-link-up?)) (set! nettime-had-link #f) #f)
        ((nettime-due?)
         (set! nettime-had-link #t)
         (nettime-resolve-all! nettime-policy-servers)
         (set! nettime-poll-st (nettime-start! nettime-policy-servers))
         ;;; SEND IN THIS CALL.  `nettime-start!` only sets the phase to `send`, so returning here
         ;;; would spend a whole loop iteration doing nothing and delay the request by one tick --
         ;;; and the send itself is a single non-blocking datagram write, which is what this
         ;;; service is for.  A send that cannot be made ends the attempt here, with the backoff.
         (nettime-service-advance!))
        (else (set! nettime-had-link #t) #f)))

(define (nettime-service-poll!)
  (if nettime-service-enabled
      (guard (e (#t (nettime-service-abort!))) (nettime-service-poll-1!))
      #f))

;;; As `nettime-tick!`, but carries the CALLER's deadline (`t0`/`ms`, or #f/#f for none) into the
;;; exchange, which is the only place it can be honoured -- see `nettime-exchange-bounded`.  An
;;; abandoned exchange costs no backoff: the servers did nothing wrong.  [B1294]
(define (nettime-tick-bounded! t0 ms)
  (let ((link (nettime-link-up?)))
    (cond
     ((not link)
      (set! nettime-had-link #f)
      #f)
     ((nettime-due?)                                          ;; the edge, or the period
      (set! nettime-had-link #t)
      ;;; THE GUARD IS ON THIS BRANCH ONLY: a time server must not stop the loop that feeds the
      ;;; collector, and this is the only branch that talks to one.  [B1356]
      (guard (e (#t #f))
      ;;; RESOLVE HERE, ON THE EDGE, AND NOWHERE ELSE ([P333] item 4).  This is the one blocking
      ;;; call in the feature; putting it at the edge is what keeps it out of the exchange, and
      ;;; cheap because an already-resolved name is skipped.
      (nettime-resolve-all! nettime-policy-servers)
      (let* ((r (nettime-exchange-bounded nettime-policy-servers t0 ms))
             ;;; `abandoned` is a SYMBOL and therefore truthy, so it is taken out before anything
             ;;; tests `r` for truth -- installing it would install a non-result.  [B1294]
             (t (if (and r (not (eq? r 'abandoned)))
                    (begin (nettime-log-result r) (nettime-install! r))
                    #f)))
        (cond
         ;;; THE CALLER RAN OUT OF TIME, WHICH IS NOT A SYNC FAILURE.  Counting it would back off
         ;;; for up to an hour over a deadline the servers never saw, and the next real attempt
         ;;; would be refused by a gate this call created.  [B1294]
         ((eq? r 'abandoned) #f)
         (t (nettime-sync-won!) t)
         (else (nettime-sync-lost!))))))
     (else (set! nettime-had-link #t) #f))))

;;; ------------------------------------------------------------------------------------------
;;; THE ONE BLOCKING FORM, for a setup script that must not start its main loop with a 1970 clock.
;;; BOUNDED TWICE -- by the millisecond budget and by an iteration count -- and it reports
;;; fallthrough: "no link yet" and "waiting" produce identical silence otherwise.
;;; THE BUDGET IS CARRIED INTO THE EXCHANGE, not merely tested between ticks.  `ms` bounds the
;;; CALL; the one residue is `nettime-resolve-all!`, a blocking resolver that cannot be interrupted,
;;; so a budget smaller than a DNS lookup is not honoured when an entry is still a NAME.  The
;;; default entries carry literal addresses and are skipped.  [B1294]
(define nettime-wait-poll-cap 100000)
(define (nettime-wait-synced! ms)
  (let ((t0 (nettime-jiffy)))
    (let loop ((n 0))
      (cond ((nettime-synced?) #t)
            ((nettime-elapsed? t0 ms)
             (syslog "nettime-wait-synced!: budget expired; clock not set by NTP\n") #f)
            ((>= n nettime-wait-poll-cap)
             (syslog "nettime-wait-synced!: poll cap reached; clock not set by NTP\n") #f)
            ;;; YIELD BETWEEN TICKS.  With no link, or inside the backoff, a tick returns at once,
            ;;; so a bare loop here spins the CPU for the whole budget and starves the radio task
            ;;; this is waiting on.  10 ms costs the wait nothing and is a real yield on an MCU.
            (else (nettime-tick-bounded! t0 ms)
                  (if (defined? 'delay-ms) (delay-ms 10) #f)
                  (loop (+ n 1)))))))

(syslog "nettime policy loaded (P227)\n")
