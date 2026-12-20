;;; Copyright 2026 by Frobenius Norm LLC 2026-05-16
;;; Free for non-commercial use. Commercial use requires a license.

(syslog "Initializing WiFi\n")

(define have-WiFi (dict-ref? (current-environment) 'WiFi.begin))
(unless have-WiFi
  (warn "No WiFi\n")
  (define WiFi.begin   Lambda0)
  (define WiFi.setSleep Lambda0)
  )

;; WiFi does NOT auto-connect at boot.  Set (wifi . 1) in Settings.scm (with wifi_ssid / wifi_pass)
;; to auto-connect; otherwise an app calls (WiFi.begin ssid pass) explicitly when it needs the radio.
;; Skipping the connect frees internal DRAM (the radio's rx/tx buffers) -- critical on the 2MB-PSRAM
;; S3, where the LittleFS read path needs internal RAM.  [B60]
;;; WAIT FOR THE RADIO, AND SAY WHAT HAPPENED.  [B396]
;;;
;;; Association is ASYNCHRONOUS and takes seconds, so the boot path waits for it.  The wait is
;;; BOUNDED and returns THE INSTANT the radio is up; on expiry it says so and boot CONTINUES -- a
;;; board with no network is still a board.  `wifi_wait` (tenths of a second) is settable; 0 skips
;;; the wait entirely.
;;; THE KNOWN-AP LIST.  `wifi_aps` is a list of (SSID . PASSWORD) pairs; `wifi_ssid`/`wifi_pass`
;;; remain the single-AP spelling and are used when no list is given, so an existing Settings file
;;; keeps working unchanged.  A board that can see more than one network should list them all:
;;; rotation is what turns "the one AP was busy at boot" from a dead node into a slow one.
(define (wifi-ap-list)
  (let ((aps (setting 'wifi_aps '())))
    (if (pair? aps)
        aps
        (list (cons (setting 'wifi_ssid "") (setting 'wifi_pass ""))))))

(define wifi-aps        (wifi-ap-list))
(define wifi-ap-index   0)
(define wifi-last-try   0)       ;;;!< millis of the last WiFi.begin
(define wifi-last-poll  0)       ;;;!< millis of the last status check
(define wifi-was-up     #f)      ;;;!< so the up-edge is announced once, not every tick
(define wifi-tries      0)
(define wifi-cur-ssid   "")      ;;;!< the SSID the radio was last pointed at
(define wifi-teardown   #f)      ;;;!< [B753] a disconnect was issued; `begin` waits for the next tick
(define wifi-failrun    0)       ;;;!< [B753] consecutive failed retries; triggers a radio cycle
(define wifi-radio-off  #f)      ;;;!< [B753] radio was powered down; power it back up next tick
(define wifi-backoff-ms 0)       ;;;!< current retry interval; doubles on failure, resets on success

(define (wifi-ap-ref i)
  (let ((n (length wifi-aps)))
    (if (zero? n) (cons "" "") (list-ref wifi-aps (modulo i n)))))

;;; ELAPSED, WRAP-TOLERANT.  `millis` is a 32-bit millisecond counter and wraps after ~49 days.  A
;;; bare (- now then) goes NEGATIVE across the wrap, and a retry gated on `>=` would then wait out
;;; the whole counter -- a board would stop retrying exactly once every seven weeks, which is the
;;; kind of fault nobody ever reproduces.  Treat a negative span as "due now": the worst it can do
;;; is retry one cycle early, once.
(define (wifi-since then)
  (let ((d (- (millis) then))) (if (negative? d) 999999 d)))

;;; (wifi-tick!) -- call from an application loop.  Non-blocking and cheap.
;;;
;;; WHY A TICK AND NOT A LONGER WAIT AT BOOT.  Association is ASYNCHRONOUS, so any boot-time wait is
;;; only a guess at how long the AP will take today.  Retrying from the loop is what makes a missed
;;; association recoverable on a headless node nobody can reach.
;;;
;;; IT MUST NOT BLOCK.  `WiFi.begin` starts an attempt and returns; this fires it and leaves.  The
;;; NEXT tick reads the result.  Waiting here instead would stall a cooperative loop for seconds --
;;; on a real-time target that is worse than having no network.
;;;
;;; IT MUST ALSO BE CHEAP, because a loop calls it at whatever rate it runs.  Everything is behind a
;;; time gate, so the common case (connected, nothing to do) is one subtraction and one comparison.
(define (wifi-tick!)
  ;;; THE TIME GATE IS FIRST: it is the test that is false on almost every call.  [B1356]
  (when (and have-WiFi
             (>= (wifi-since wifi-last-poll) (setting 'wifi_poll_ms 1000))
             (positive? (setting 'wifi 0))
             (dict-ref? (current-environment) 'WiFi.isConnected))
   ;;; THIS TICK NEVER RAISES: a radio fault answers #f.  The guard is BELOW the gate, so a caller
   ;;; pays it on the `wifi_poll_ms` boundary and not on every loop pass.  [B1356]
   (guard (e (#t #f))
    (set! wifi-last-poll (millis))
    (if (WiFi.isConnected)
        (begin
          (unless wifi-was-up
            (syslog "WiFi associated to ~a (~a) after ~a attempt(s)\n"
                    (car (wifi-ap-ref wifi-ap-index)) (WiFi.localIP) wifi-tries)
            (set! wifi-backoff-ms (setting 'wifi_retry_ms 15000))   ;;;!< a later drop recovers fast
            (set! wifi-failrun 0)                                   ;;;!< [B753] clear the stuck counter
            (set! wifi-radio-off #f)
            (set! wifi-was-up #t)))
        (begin
          ;; SAY SO ON THE DOWN EDGE.  A link that dropped and a link that never came up look the
          ;; same from outside, and they are different faults.
          (when wifi-was-up
            (warn "WiFi link LOST -- retrying\n")
            (set! wifi-was-up #f))
          ;; BACK OFF.  Each attempt is real radio work, and on a target whose display DMA reads from
          ;; the same memory the radio contends for, endless fixed-interval retries are sustained
          ;; interference.  `wifi_retry_ms` is the FIRST interval, doubling to `wifi_retry_max_ms`
          ;; (default 4 minutes).  The interval resets on a successful association, so a link that
          ;; drops later recovers quickly again.
          (when (>= (wifi-since wifi-last-try)
                    (if (or wifi-radio-off wifi-teardown)        ;;;!< [B1165] mid-switch: step, not back off
                        (setting 'wifi_step_ms 1000)
                        wifi-backoff-ms))
            ;; ONLY ROTATE WHEN THERE IS SOMEWHERE TO ROTATE TO.  With one configured AP every
            ;; index maps to the same entry, so advancing it is pure churn in the log.
            (let* ((next (if (> (length wifi-aps) 1) (+ wifi-ap-index 1) wifi-ap-index))
                   (ap   (wifi-ap-ref next)))
              ;; DO NOT TEAR DOWN AN ATTEMPT THAT IS STILL IN PROGRESS: disconnect only when the SSID
              ;; CHANGES, or the disconnect aborts the attempt that was about to succeed.
              ;; DISCONNECT AND BEGIN MUST NOT SHARE A TICK.  Both calls are ASYNCHRONOUS, and a
              ;; `begin` issued while the STA is still tearing down is refused by the driver
              ;; (ESP_ERR_WIFI_STATE) while the retry is still counted.  So the disconnect gets its
              ;; own tick and `begin` happens on the NEXT one -- no blocking wait.  [B753]
              ;; A STUCK STA IS NOT CLEARED BY `disconnect`, ONLY BY A RADIO CYCLE.  After
              ;; `wifi_reset_after` consecutive failures, power the radio down and back up -- on
              ;; SEPARATE TICKS, for the same asynchrony reason.  [B753]
              (cond
                (wifi-radio-off
                 (WiFi.mode 1)                   ;;;!< tick 2 of the cycle: radio back up
                 (set! wifi-radio-off #f)
                 (set! wifi-failrun 0)
                 (set! wifi-last-try (millis))
                 (syslog "WiFi radio back up after reset\n"))
                ((and (>= wifi-failrun (setting 'wifi_reset_after 5))
                      (dict-ref? (current-environment) 'WiFi.mode))
                 (WiFi.mode 0)                   ;;;!< tick 1 of the cycle: radio down
                 (set! wifi-radio-off #t)
                 (set! wifi-teardown #f)
                 (set! wifi-last-try (millis))
                 (syslog "WiFi stuck after ~a tries -- cycling the radio [B753]\n" wifi-failrun))
                ((and (not (string=? (car ap) wifi-cur-ssid))
                       (dict-ref? (current-environment) 'WiFi.disconnect)
                       (not wifi-teardown))
                 ;; ONE BLOCK: two asynchronous WiFi calls in one tick race.  [B763] [B753]
                 ;; Cycle the radio rather than disconnect: a disconnect does not clear a STA stuck
                 ;; on the old AP, so the switch would be refused.  [B1165]
                 (begin
                   (if (dict-ref? (current-environment) 'WiFi.mode)
                       (begin (WiFi.mode 0) (set! wifi-radio-off #t))
                       (WiFi.disconnect))
                   (set! wifi-teardown #t)       ;;;!< begin on a LATER tick, not this one
                   (set! wifi-last-try (millis))))
                (else
                 (set! wifi-teardown #f)
                 (set! wifi-ap-index next)
                 (set! wifi-cur-ssid (car ap))
                 (set! wifi-tries (+ wifi-tries 1))
                 (set! wifi-failrun (+ wifi-failrun 1))
                 (set! wifi-last-try (millis))
                 (set! wifi-backoff-ms
                       (min (* 2 (max wifi-backoff-ms (setting 'wifi_retry_ms 15000)))
                            (setting 'wifi_retry_max_ms 240000)))
                 (syslog "WiFi retry ~a -> '~a'\n" wifi-tries (car ap))
                 (WiFi.begin (car ap) (cdr ap)))))))))))

(when (positive? (setting 'wifi 0))
  (let ((ap0 (wifi-ap-ref 0)))
    (WiFi.begin (car ap0) (cdr ap0))
    (set! wifi-cur-ssid (car ap0))
    (WiFi.setSleep #f)           ;disable modem sleep: eliminates ~10ms WiFi preemptions
    (set! wifi-last-try (millis))
    (set! wifi-backoff-ms (setting 'wifi_retry_ms 15000))
    (let ((tenths (setting 'wifi_wait 100)))          ;;; 100 tenths = 10 s, as net-wait-associated
      (if (and (positive? tenths) (dict-ref? (current-environment) 'WiFi.isConnected))
          (let loop ((n tenths))
            (cond ((WiFi.isConnected)
                   (set! wifi-was-up #t)
                   (syslog "WiFi associated to ~a after ~a ms\n"
                           (car ap0) (* 100 (- tenths n))))
                  ((<= n 0)
                   ;; `wifi-tick!` keeps trying, and rotates through `wifi_aps` if more than one is
                   ;; configured.  Say which, so a reader of the boot log knows whether to expect
                   ;; recovery or to go and look at the AP.
                   (warn "WiFi did not associate to '~a' in ~a ms -- continuing; retrying every ~a ms across ~a known AP(s)\n"
                         (car ap0) (* 100 tenths) (setting 'wifi_retry_ms 15000) (length wifi-aps)))
                  (else (delay-ms 100) (loop (- n 1)))))
          (syslog "WiFi: not waiting for association (wifi_wait ~a)\n" tenths)))))
;;; (wifi-await! MS) -- run `wifi-tick!` until associated or MS elapse; answers (WiFi.isConnected).
;;; BLOCKING, so for a caller that cannot proceed without the network (a test that needs a listener),
;;; never for an application loop.  The tick runs only between REPL commands, so code that runs as
;;; one long evaluation -- a test file -- otherwise never reaches the rotation off a refusing AP.
(define (wifi-await! ms)
  (let ((t0 (millis)))
    (let w ()
      (cond ((not (dict-ref? (current-environment) 'WiFi.isConnected)) #f)
            ((WiFi.isConnected) #t)
            ((>= (wifi-since t0) ms) #f)
            (else (wifi-tick!) (delay-ms 50) (w))))))   ;;;!< yield the core to the WiFi task

(syslog "WiFi loaded\n")
