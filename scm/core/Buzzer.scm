;;; Copyright 2026 by Frobenius Norm LLC 2026-06-03 16:30:00
;;; Free for non-commercial use. Commercial use requires a license.
(syslog "Loading Buzzer\n")

(define have-Buzzer-pin (dict-ref? Pins 'pin-buzzer))
(define have-Buzzer have-Buzzer-pin)
(syslog "Buzzer pin ~a\n" have-Buzzer-pin)

(define Buzzer.pin (if have-Buzzer (cdr have-Buzzer-pin) #f))
(define Buzzer.tone tone)
;;; Silence is `noTone`, not `(tone pin 0)`; captured by value at load time, like `Buzzer.tone`.
;;; [B1032]
(define Buzzer.notone noTone)
;;; Buzzer behaviour queue.  [P123]
(define Buzzer.bq (make-behavior-queue))

;;; ===========================================================================================
;;; THE BUZZER GATE -- `(setting 'buzzer 0)` silences the board outright.  Default on.
;;; ===========================================================================================
;;;
;;; GATED AT `Buzzer.on`, WHICH IS THE ONLY PLACE A TONE CAN START.  Everything audible goes
;;; through here -- `Buzzer.click`, `Buzzer.onoff`, `Buzzer.offon`, `Buzzer.chirp`, and any future
;;; caller.  One gate at the bottom cannot be bypassed.  [B625]
;;;
;;; `Buzzer.off` is deliberately NOT gated -- silencing must work even when sound is disabled, or
;;; a tone started before the setting changed could never be stopped.
(define Buzzer.enabled (positive? (setting 'buzzer 1)))

;;; `(setting 'buzzer 0)` removes the TONE, not the pin actuation: the ungated `Buzzer.off` still
;;; drives the pin.  [B58]
;;;
;;; TO INSTRUMENT THIS, rebind `Buzzer.tone` AND `Buzzer.notone`, not `tone` / `noTone`: both are
;;; captured by VALUE at load time, so a stub over the globals is never consulted.  [B1032]
(define (Buzzer.on freq)
  (when Buzzer.enabled (Buzzer.tone Buzzer.pin (floor freq))))
;;; `noTone`, NOT `(tone pin 0)`.  Arduino-ESP32 3.x's tone task refuses a zero frequency when it
;;; attaches the pin, and retries that failing attach on every later call.  `noTone` performs no
;;; attach and cannot fail.  [B1032]
(define (Buzzer.off) (Buzzer.notone Buzzer.pin))

;;; ===========================================================================================
;;; HARD CAP: NO TONE LONGER THAN `Buzzer.max-on-ms`.
;;; ===========================================================================================
;;;
;;; Enforced in the ONE place every tone must pass through, rather than trusting each caller.  A
;;; setting, so a board that genuinely wants a siren can raise it deliberately.  The queue drains one
;;; entry per `Buzzer.loop` tick, so a long SEQUENCE of capped chirps is still possible -- the cap
;;; bounds each TONE, not the total.  [B632]
(define Buzzer.max-on-ms (setting 'buzzer_max_on_ms 10))

;;; -> ms clamped into [0, Buzzer.max-on-ms].  Applied to every on-time, from anywhere.
(define (Buzzer.cap-ms ms)
  (cond ((not (number? ms)) 0)
        ((< ms 0)                  0)
        ((> ms Buzzer.max-on-ms)   Buzzer.max-on-ms)
        (else                      ms)))

;;; TONE PITCH: low by default.  A brief low burst reads as a mechanical click; 3-4 kHz is the band
;;; alarms use because the ear is most sensitive there.  A setting, so a board can raise it.
;;;
;;; AUDIBILITY IS CYCLES, NOT MILLISECONDS: `cycles = hz * ms / 1000`.  400 Hz for 5 ms is 2 cycles,
;;; which a passive buzzer may barely voice.  Within the 10 ms `Buzzer.max-on-ms` ceiling, 400 Hz
;;; buys at most 4 cycles, 1000 Hz 10, 2000 Hz 20, 4000 Hz 40.  Low frequency, under 10 ms, and
;;; audible cannot all hold -- compute cycles before changing either number.  [B788]
(define Buzzer.click-hz (setting 'buzzer_click_hz 400))

;;; Gap between the two ticks.  Long enough to hear TWO events rather than one ragged buzz, short
;;; enough to read as one signal ("tick tick") rather than two unrelated clicks.
(define Buzzer.tick-gap-ms (setting 'buzzer_tick_gap_ms 120))

;;; TICK LENGTH -- the duration a tick actually uses.  Separate from `Buzzer.max-on-ms`, which is the
;;; CEILING no caller may exceed; this must stay under that ceiling.
(define Buzzer.click-ms (setting 'buzzer_click_ms 5))

;; A single short click: ONE queue entry that turns the tone on, holds it with `delay-ms` (the real
;; sleep -- `delay` is the R7RS promise macro), and turns it off.  A tone split across queue entries
;; lasts as long as the loop takes to drain them, so it has no bounded duration.
;;
;; THE COST: this blocks the main loop for up to `Buzzer.max-on-ms`.  For anything PERIODIC, use
;; the queue and accept scheduling-dependent length -- `Buzzer.onoff` and `Buzzer.chirp` are
;; sequence builders and are deliberately left queued.
(define (Buzzer.click)
  (Buzzer.bq 'push
    (lambda ()
      (Buzzer.on Buzzer.click-hz)
      (delay-ms (Buzzer.cap-ms Buzzer.click-ms))
      (Buzzer.off)
      #t)))

(define (Buzzer.onoff freq on-time off-time)
  (when (> on-time 0)  (Buzzer.bq 'push (once-for (floor (Buzzer.cap-ms on-time))  (lambda () (Buzzer.on freq)))))
  (when (> off-time 0) (Buzzer.bq 'push (once-for (floor off-time) Buzzer.off)))
  )

(define (Buzzer.offon freq off-time on-time)
  (when (> off-time 0) (Buzzer.bq 'push (once-for (floor off-time) Buzzer.off)))
  (when (> on-time 0)  (Buzzer.bq 'push (once-for (floor (Buzzer.cap-ms on-time)) (lambda () (Buzzer.on freq)))))
  )

(if have-Buzzer
  (define (Buzzer.chirp from to nsteps interval_ms)
    ;;; letrec*, NOT let* -- `queue-all` CALLS ITSELF, and a let* binding is not in scope for its
    ;;; own initializer: the compiled tiers resolve the self-reference as a global and fail with
    ;;; "Unbound key 'queue-all'".  letrec* keeps left-to-right evaluation and is correct in all
    ;;; three tiers.
    (letrec* ((f_range   (- to from 0.0))	;0.0 coerces Real_t
	   (f_quantum (/ f_range nsteps))	;freq step change
	   (t_quantum (/ interval_ms nsteps))	;time step change
	   (queue-step (lambda (freq) (Buzzer.onoff freq t_quantum 0)))
	   (queue-all  (lambda (n)
			 (let ((f (+ from (* n f_quantum))))
			   (when (<= f to)
			     (queue-step f)
			     (queue-all (+ 1 n))))))
	   )
      (queue-all 0)
      (Buzzer.bq 'push (once-for 1 (lambda () (Buzzer.off))))
      nil))
  (define (Buzzer.chirp . ignord) nil))

;;; (Buzzer.beep1) -- THE startup signal: exactly one 5 ms beep.  ONE QUEUE ENTRY, ATOMIC.
;;;
;;; It turns the tone on, holds it with `delay-ms`, and turns it off before returning, so the loop
;;; cannot interleave anything and 5 ms means 5 ms.  A tone split across queue entries would last as
;;; long as the loop takes to drain them.
;;;
;;; THE COST: this blocks the main loop for `Buzzer.click-ms`.  Do NOT reuse this for a repeating
;;; signal; for anything periodic, queue it and accept that its length is scheduling-dependent.
(define (Buzzer.beep1)
  (Buzzer.bq 'push
    (lambda ()
      (Buzzer.on Buzzer.click-hz)
      (delay-ms (Buzzer.cap-ms Buzzer.click-ms))
      (Buzzer.off)
      #t)))                             ;;;!< one-and-done: the queue pops it

(define (Buzzer.arf-sweep) (Buzzer.chirp 60 4000 100 1000))
(define (Buzzer.arf) (Buzzer.click))

(define (Buzzer.loop)
  (Buzzer.bq 'tick)
  )

;;; No click on load: setup.scm makes the single startup signal, once the board is ready.
(news "Buzzer loaded (no click here -- setup.scm clicks once the board is ready)\n")

;;; B312: a buzzer left sounding is the harmless member of this family, and it is the one a
;;; person actually notices -- so it is worth registering for the same reason the motors are.
(when have-Buzzer (register-safe-state! Buzzer.off))

(news "Buzzer loaded\n")
