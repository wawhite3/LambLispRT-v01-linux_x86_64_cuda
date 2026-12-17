;;;; loop-status-led.scm -- the onboard LED as the shipping board's only status channel.
;;; Copyright 2026 by Frobenius Norm LLC 2026-12-12
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; A shipping board is headless: no console, nobody reading the log.  The LED answers the three
;;; questions a board cannot otherwise be asked -- is it alive, is the loop meeting its deadline,
;;; and is anything specific wrong.
;;;
;;;   ALIVE      a short pulse once a second.  A dark LED means stopped, not merely quiet.
;;;   HEALTH     the pulse COLOUR: green on target, amber over target, red over the deadline.
;;;   DETAIL     a morse letter once per reporting window, when there is something to say.
;;;
;;; The letters are deliberately few, because a code nobody remembers is a code nobody reads:
;;;
;;;   D  -..   a tick exceeded `loop-deadline-ms`
;;;   G  --.   the collector had to catch up in this window (adaptation, not a fault)
;;;   L  .-..  no network link
;;;   U  ..-   the clock is not set, so a verified TLS connect cannot succeed
;;;
;;; TWO ENTRY POINTS, AND THE SPLIT IS THE WHOLE DESIGN.  `loop-status-led-tick!` is called every
;;; pass and must stay a COMPARE on the common path -- the loop it rides must not allocate per tick.
;;; `loop-status-led-report!` is called once per reporting window, where the verdict is known and a
;;; little work is affordable.  Nothing here owns a timer: both are driven by the caller's loop.
;;;
;;; IT IS THE SHIPPING CONFIG ONLY.  `loop_led` 0 disables every write, because a blinking LED during
;;; a timed run is a second uncontrolled variable.  Conformance and performance runs set it 0.

(define lsl-enabled   (positive? (setting 'loop_led 1)))
(define lsl-bright    (setting 'loop_led_bright 6))      ;;;!< dim: an indicator, not illumination
(define lsl-beat-ms   (setting 'loop_led_beat_ms 1000))  ;;;!< one pulse per second
(define lsl-pulse-ms  (setting 'loop_led_pulse_ms 50))   ;;;!< how long the alive pulse is lit
(define lsl-dot-ms    (setting 'loop_led_dot_ms 120))    ;;;!< morse dot; a dash is three of these

;;; Morse patterns, built ONCE at load: 0 = dot, 1 = dash.  Building one per window would allocate
;;; in the reporting path for no benefit, and these never change.
(define lsl-pat-D (vector 1 0 0))
(define lsl-pat-G (vector 1 1 0))
(define lsl-pat-L (vector 0 1 0 0))
(define lsl-pat-U (vector 0 0 1))

;;; The state machine.  `lsl-due` is a COUNTDOWN in ms, decremented by the elapsed time the caller
;;; already measured, so this file never reads a clock and cannot disagree with the loop's own.
(define lsl-due   0)        ;;;!< ms until the next transition
(define lsl-lit   #f)       ;;;!< is the LED on right now
(define lsl-pat   #f)       ;;;!< the pattern being emitted, or #f for the plain heartbeat
(define lsl-ix    0)        ;;;!< index into `lsl-pat`
(define lsl-gap   #f)       ;;;!< #t when the next step is the dark gap after an element
(define lsl-r     0)        ;;;!< the health colour, set once per window
(define lsl-g     0)
(define lsl-b     0)

;;; Health colours.  Amber is red plus half-green, which reads as amber on a WS2812 at low duty.
(define (lsl-colour-green!) (set! lsl-r 0) (set! lsl-g lsl-bright) (set! lsl-b 0))
(define (lsl-colour-amber!) (set! lsl-r lsl-bright) (set! lsl-g (quotient lsl-bright 2)) (set! lsl-b 0))
(define (lsl-colour-red!)   (set! lsl-r lsl-bright) (set! lsl-g 0) (set! lsl-b 0))
(define (lsl-colour-blue!)  (set! lsl-r 0) (set! lsl-g 0) (set! lsl-b lsl-bright))

;;; THE ONE WRITE GOES THROUGH `ledrgb!` AND NOWHERE ELSE.
;;;
;;; `ledrgb!` IS THE FACTORING OF A REAL PER-BOARD DIFFERENCE (owner, 2026-12-12: "all the boards
;;; have different leds on different pins, and the ledrgb! was an attempt to factor out the
;;; differences.  not every led will be neopixel-compatible").  So this file must not know the pin
;;; and must not know the protocol.  A status indicator that reached for `neopixelWrite` would be
;;; correct on a WS2812 board and would drive a wrong waveform at a wrong pin on any board whose
;;; LED is something else -- and at the call site it would read exactly like the portable version.
;;;
;;; A BOARD WHOSE LED IS NOT NEOPIXEL-COMPATIBLE SUPPLIES ITS OWN `ledrgb!` (r g b, 0-255 each).
;;; That is the entire contract.  Define it before this file loads and the status LED works with
;;; no change here; which driver defines it is selected per target by the manifest.
;;;
;;; WITH NO `ledrgb!` THIS IS A NO-OP, DELIBERATELY.  That is what keeps the decision logic above
;;; testable on a host with no LED at all -- the colour and the letter are still computed and still
;;; inspectable through `(loop-status-led-state)` instead of raising on the first pulse -- and it is
;;; also the right behaviour on a board that genuinely has no RGB LED.
(define lsl-write!
  (if (defined? 'ledrgb!) ledrgb! (lambda (r g b) #f)))

;;;!< #t when a real driver was found, so a board can be asked whether its LED is truly driven
(define lsl-live (defined? 'ledrgb!))

(define (lsl-off!) (set! lsl-lit #f) (lsl-write! 0 0 0))
(define (lsl-on!)  (set! lsl-lit #t) (lsl-write! lsl-r lsl-g lsl-b))

;;; (loop-status-led-report! WORST-MS TARGET-MS DEADLINE-MS URGENT?) -- the window's verdict.
;;; Sets the colour and queues at most ONE letter, most significant first: a missed deadline, then
;;; the collector catching up, then no link, then no clock.  Silence means none of those applied.
;;; ONE VERDICT, DERIVED ONCE.  The colour and the letter are two VIEWS of the same decision, so
;;; the thresholds are tested in one place: the first draft tested `>= deadline-ms` separately for
;;; each, and breaking one copy left the other still reporting a miss -- the colour and the letter
;;; could disagree about the same window, and no test could see it.
(define (lsl-verdict worst-ms target-ms deadline-ms urgent?)
  (cond ((>= worst-ms deadline-ms) 'deadline)
        (urgent?                   'collector)
        ((and (defined? 'nettime-link-up?) (not (nettime-link-up?))) 'nolink)
        ((and (defined? 'nettime-synced?)  (not (nettime-synced?)))  'noclock)
        ((>  worst-ms target-ms)   'overtarget)
        (else                      'ok)))

(define (loop-status-led-report! worst-ms target-ms deadline-ms urgent?)
  (if (not lsl-enabled) #f
      (lsl-show! (lsl-verdict worst-ms target-ms deadline-ms urgent?) worst-ms target-ms)))

;;; Show verdict V on the LED: the colour and at most one letter.
(define (lsl-show! v worst-ms target-ms)
  (begin
    ;;; The colour still reports LOOP HEALTH even when the letter is about the world: a board
    ;;; with no link whose loop is over target must not look healthy.
    (cond ((eq? v 'deadline)                        (lsl-colour-red!))
          ((> worst-ms target-ms)                   (lsl-colour-amber!))
          ((or (eq? v 'nolink) (eq? v 'noclock))    (lsl-colour-blue!))
          (else                                     (lsl-colour-green!)))
    (set! lsl-pat (cond ((eq? v 'deadline)  lsl-pat-D)
                        ((eq? v 'collector) lsl-pat-G)
                        ((eq? v 'nolink)    lsl-pat-L)
                        ((eq? v 'noclock)   lsl-pat-U)
                        (else               #f)))
    (set! lsl-ix 0)
    (set! lsl-gap #f)
    #t))

;;; (loop-status-led-tick! ELAPSED-MS) -- called every pass with the time the caller already
;;; measured.  Returns #f having done nothing on the common path.
(define (loop-status-led-tick! elapsed-ms)
  (if (not lsl-enabled) #f
      (begin
        (set! lsl-due (- lsl-due elapsed-ms))
        (if (> lsl-due 0) #f                    ;;; the common path: one subtract and one compare
            (if lsl-lit
                (begin (lsl-off!)
                       (set! lsl-due (if lsl-pat lsl-dot-ms lsl-beat-ms))
                       (set! lsl-gap #t)
                       #t)
                (if (and lsl-pat (< lsl-ix (vector-length lsl-pat)))
                    (let ((dash? (= 1 (vector-ref lsl-pat lsl-ix))))
                      (set! lsl-ix (+ lsl-ix 1))
                      (lsl-on!)
                      (set! lsl-due (if dash? (* 3 lsl-dot-ms) lsl-dot-ms))
                      #t)
                    (begin (set! lsl-pat #f)
                           (set! lsl-ix 0)
                           (lsl-on!)
                           (set! lsl-due lsl-pulse-ms)
                           #t)))))))

;;; What the LED is saying, for a test or a console: the colour, the pending letter and the countdown.
(define (loop-status-led-state)
  (list 'rgb (list lsl-r lsl-g lsl-b)
        'lit lsl-lit
        'pattern (cond ((eq? lsl-pat lsl-pat-D) 'D) ((eq? lsl-pat lsl-pat-G) 'G)
                       ((eq? lsl-pat lsl-pat-L) 'L) ((eq? lsl-pat lsl-pat-U) 'U) (else #f))
        'due lsl-due
        'enabled lsl-enabled))

;;; ===========================================================================================
;;; ONE ENTRY POINT FOR EVERY LOOP: `ll-led-heartbeat!`
;;; ===========================================================================================
;;;
;;; EVERY BOARD WITH AN APP-CONTROLLABLE LED GETS THE HEARTBEAT (owner, 2026-12-12), and the boards
;;; do not share a loop: `setup.scm` has a default one, and the S3-EYE, the aitrip panel and the
;;; 4WD each install their own through the `app-loop` hook.  Four loops needing the same behaviour
;;; is exactly where a block gets pasted four times and then drifts, so the windowing lives HERE
;;; and a loop spends one call on it.
;;;
;;; WHAT A CALLER OWES: the elapsed milliseconds of the tick it just finished, and its own timing
;;; budget.  Nothing else -- no worst-tick variable, no idler, no collector query.  A loop that
;;; already has an idler for its histogram does not need a second one for the LED.
;;;
;;; THE WINDOW IS COUNTED IN ELAPSED TICKS, NOT READ FROM A CLOCK, for the same reason the pulse is
;;; (above): this file must not be able to disagree with the loop about how much time has passed.
;;; The cost is that the window tracks BUSY time, so a loop that blocks outside its own measurement
;;; reports less often -- which is the honest answer for a loop that is not running.
(define lsl-window-ms (setting 'loop_led_window_ms 10000))

;;;!< the collector overran its budget in this window.  Resolved ONCE -- `defined?` per tick is a
;;;!< dict lookup on the hot path, and the idle loop must not pay for one.  NOT the same thing as
;;;!< `gc_urgent`, which Scheme cannot read: this is the only pair the runtime exposes.
(define lsl-urgent?
  (if (and (defined? 'Platform.gc-budget-achieved-ns) (defined? 'Platform.gc-budget-ns))
      (lambda () (>i (Platform.gc-budget-achieved-ns) (Platform.gc-budget-ns)))
      (lambda () #f)))

(define lsl-w-worst 0)                   ;;;!< worst tick THIS window; a histogram cannot say this
(define lsl-w-left  lsl-window-ms)       ;;;!< countdown to the next verdict

;;; ===========================================================================================
;;; NODE STATUS: the same verdict, for anyone who asks over the network
;;; ===========================================================================================
;;;
;;; The LED is one way to show a window's verdict; `(node-status)` is the other, for a status board
;;; or any program that asks over LLIP.  Both come from ONE verdict per window, so the screen and
;;; the LED cannot disagree about the same window.  The verdict is kept after the window closes, so
;;; it can be read at any time until the next one replaces it.
;;;
;;; IT RUNS WITH THE LED OFF.  `loop_led` 0 silences the LED for timed runs; `node_status` 0 stops
;;; this bookkeeping too, for a run that wants the loop to do nothing extra at all.
(define ns-enabled  (positive? (setting 'node_status 1)))
(define ns-verdict  #f)                  ;;;!< the last closed window's verdict, #f before the first
(define ns-worst    0)                   ;;;!< that window's worst tick, ms
(define ns-target   0)
(define ns-deadline 0)
(define ns-at       0)                   ;;;!< (millis) when that window closed
(define ns-hist     (make-vector 100 0)) ;;;!< tick-time histogram since boot, 1 ms buckets, last = 99+

;;; Close the window: one verdict, kept for `node-status`, shown on the LED when it is on.
(define (lsl-close-window! target-ms deadline-ms)
  (let ((v (lsl-verdict lsl-w-worst target-ms deadline-ms (lsl-urgent?))))
    (set! ns-verdict v)
    (set! ns-worst lsl-w-worst)
    (set! ns-target target-ms)
    (set! ns-deadline deadline-ms)
    (set! ns-at (millis))
    (if lsl-enabled (lsl-show! v lsl-w-worst target-ms))))

;;; Call once per loop tick.  Drives the pulse every tick and re-decides the verdict once a window.
(define (ll-led-heartbeat! elapsed-ms target-ms deadline-ms)
  (if (not (or lsl-enabled ns-enabled)) #f
      (begin
        (if (>i elapsed-ms lsl-w-worst) (set! lsl-w-worst elapsed-ms))
        (if ns-enabled
            (let ((b (if (>=i elapsed-ms 99) 99 (if (<i elapsed-ms 0) 0 elapsed-ms))))
              (vector-set! ns-hist b (+i 1 (vector-ref ns-hist b)))))
        (if lsl-enabled (loop-status-led-tick! elapsed-ms))
        (set! lsl-w-left (-i lsl-w-left elapsed-ms))
        (if (<=i lsl-w-left 0)
            (begin
              (lsl-close-window! target-ms deadline-ms)
              (set! lsl-w-worst 0)
              (set! lsl-w-left  lsl-window-ms)))
        #t)))

;;; (node-status) -> a property list describing this node, for a status board:
;;;
;;;   (name "esp32s3-n8r2-01" verdict ok worst-ms 2 target-ms 3 deadline-ms 10 window-ms 10000
;;;    age-ms 4210 uptime-s 86400 free-cells 41233 link #t clock #t hist ((0 . 812) (1 . 40)))
;;;
;;; VERDICT is one of ok, overtarget, collector, nolink, noclock, deadline -- or #f when no window
;;; has closed yet (the node's loop is not reporting).  AGE-MS is how old that verdict is.  LINK and
;;; CLOCK are `unknown` where this node cannot tell.  NAME is the `node_name` setting, or the build's
;;; board name.  HIST is the tick-time histogram since boot as (MS . COUNT) pairs for the buckets
;;; that are not empty; the last bucket, 99, counts every tick of 99 ms or more.
(define (node-status)
  (list 'name        (setting 'node_name lamb-board)
        'verdict     ns-verdict
        'worst-ms    ns-worst
        'target-ms   ns-target
        'deadline-ms ns-deadline
        'window-ms   lsl-window-ms
        'age-ms      (if ns-verdict (- (millis) ns-at) #f)
        'uptime-s    (quotient (millis) 1000)
        'free-cells  (if (defined? 'Platform.cell-pool-free) (Platform.cell-pool-free) #f)
        'link        (if (defined? 'nettime-link-up?) (nettime-link-up?) 'unknown)
        'clock       (if (defined? 'nettime-synced?) (nettime-synced?) 'unknown)
        'hist        (let loop ((i 99) (acc '()))
                       (if (< i 0) acc
                           (loop (- i 1) (if (zero? (vector-ref ns-hist i)) acc
                                             (cons (cons i (vector-ref ns-hist i)) acc)))))))
