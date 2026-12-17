;;; blink-codes.scm -- rear centre LED pair: 1 Hz liveness blink, coloured by battery state.
;;; Copyright 2026 by Frobenius Norm LLC 2026-12-07 20:30:00
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; STEADY, as specified by the owner 2026-12-07: the two rear centre LEDs flash for 100 ms once
;;; per second at brightness 1 of 255.  The COLOUR is the battery state -- green full, yellow half,
;;; red low -- so one glance from behind the vehicle gives both liveness and charge.
;;;
;;; IT RIDES `led-bq` VIA `led-base!` (Leds.scm) AND OWNS NO TIMER OF ITS OWN.  The behaviour
;;; queue already does phase timing (`cycle`), priority signals (`led-emit!`) and base-mode
;;; restore, and `Led.loop` already ticks it from the mission loop.  An earlier draft of this file
;;; carried its own AutoTimer and a boolean pattern table, which re-implemented all of that.
;;;
;;; THE BATTERY ADC AND THE LED DATA LINE ARE THE SAME PIN -- GPIO 32 (CLAUDE-Freenove-4WD.md:
;;; "WS2812 and battery ADC share GPIO 32.  Only one active at a time").  That is not a scheduling
;;; nicety: `analogRead` reconfigures the pin and DETACHES IT FROM THE RMT PERIPHERAL, so the ring
;;; goes dark and every later write succeeds silently while emitting no light.  Measured the
;;; expensive way on 2026-12-07.  So the sample runs in the DARK phase and re-initialises the ring
;;; immediately afterwards, in that order, every cycle.
;;;
;;; LED NUMBERING is CLOCKWISE FROM THE PORT BOW (owner), 12 on the ring, so the centreline falls
;;; between 2|3 forward and 8|9 aft -- which is why `WS2812.navLights` lights (2 3) forward and
;;; (8 9) aft.  A setting, because another chassis renumbers them.

(define blink-leds      (setting 'blink_leds   '(8 9)))
(define blink-bright    (setting 'blink_bright 1))       ;;;!< the dimmest step above off
(define blink-on-ms     (setting 'blink_on_ms  100))
(define blink-off-ms    (setting 'blink_off_ms 900))     ;;;!< on+off = the 1 Hz period
(define blink-enabled   (positive? (setting 'blink_codes 1)))

;;; THRESHOLDS ARE ADC COUNTS ON GPIO 32 AT 12-BIT, AND THEY ARE NOT CALIBRATED.
;;; `blink_batt_low` 2100 is the figure CLAUDE-Freenove-4WD.md records as the low-battery
;;; threshold.  `blink_batt_full` 3000 is Leds.scm's placeholder and is a GUESS.  The real scale
;;; needs a multimeter across the pack at two points -- charged and at the safe cutoff -- recorded
;;; here.  Until then the BANDS are honest about their own provenance: red is documented, the
;;; green/yellow boundary is arithmetic on a guess.
(define blink-batt-low  (setting 'blink_batt_low  2100))
(define blink-batt-full (setting 'blink_batt_full 3000))

(define blink-batt-raw  -1)              ;;;!< last reading, -1 = never sampled
(define blink-batt-rgb  'rgb-yellow)     ;;;!< start neutral, not green: an unsampled pack is unknown

(define (blink-batt-band raw)
  (let ((mid (+ blink-batt-low (quotient (- blink-batt-full blink-batt-low) 2))))
    (cond ((< raw blink-batt-low) 'rgb-red)
          ((< raw mid)            'rgb-yellow)
          (else                   'rgb-green))))

;;;!Sample the battery and restore the ring.  DARK PHASE ONLY -- see the pin note above.
(define (blink-batt-sample!)
  (guard (e (#t #f))
    ;; THE RING'S DRIVER OWNS THE PIN -- borrow it rather than reading it here.  WS2812.borrow-adc
    ;; takes the reading and restores the RMT attachment and the brightness.
    (let ((raw (WS2812.borrow-adc)))
      (when raw
        (set! blink-batt-raw raw)
        (set! blink-batt-rgb (blink-batt-band raw)))))
  blink-batt-raw)

;;;!The STEADY base mode: flash the pair in the battery colour, then go dark and sample.
(define (blink-steady-task)
  (cycle (list blink-on-ms  (lambda () (zone-color! blink-leds blink-batt-rgb)))
         (list blink-off-ms (lambda () (zone-color! blink-leds 'rgb-black)
                                       (blink-batt-sample!)))))

;;;!Install STEADY as the persistent base mode.  A transient signal still preempts it and the
;;;!arbiter restores this afterwards, which is the whole reason for using `led-base!`.
(define (blink-steady!)
  (WS2812.brightness! blink-bright)      ;;;!< remembered, so a borrow restores this level
  (led-base! (blink-steady-task)))

;;;!Stop blinking and leave the pair dark, WITHOUT sampling.  For benchmark execution: any work in
;;;!the mission loop is work inside somebody's measurement, and a `show` pushes the whole ring.
(define (blink-codes-suppress!)
  (guard (e (#t #f))
    (led-base! (once (lambda () (zone-color! blink-leds 'rgb-black))))))

;;;!Resume STEADY after a suppression.
(define (blink-codes-resume!) (blink-steady!))

;;;!Last reading and the band it put us in, for a REPL or a telemetry frame.
(define (blink-batt-status) (list 'raw blink-batt-raw 'colour blink-batt-rgb
                                  'low blink-batt-low 'full blink-batt-full))

(when blink-enabled (blink-steady!))

(syslog "blink-codes: leds ~a ~a ms on / ~a off, brightness ~a, batt low ~a full ~a -- ~a\n"
        blink-leds blink-on-ms blink-off-ms blink-bright blink-batt-low blink-batt-full
        (if blink-enabled "steady installed" "off (blink_codes 0)"))
