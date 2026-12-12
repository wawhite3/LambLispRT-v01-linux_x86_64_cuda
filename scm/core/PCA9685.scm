;;; Copyright 2026 by Frobenius Norm LLC 2026-05-16
;;; Free for non-commercial use. Commercial use requires a license.
#| @name PCA9685 Interface

PCA9685 originally designed as a 16 channel LED controller, now used as a general-purpose PWM controller.

|#
(news "Loading PCA9685 Interface\n")

(define have-pca9685 (dict-ref? (current-environment) 'PCA9685.begin))

(news "Loading PCA9685 Interface 10\n")
(news "Loading PCA9685 Interface 30\n")

(define pca9685-info (2list->obj
		      `(
			;;device attributes
			(default-address #x5f)
			(servo-frequency 50.0)
			
			;;servo name, pin number, operating region pulse width min & max in us
			(Xservo  (0 500 2500))
			(Yservo  (1 1500 2500))	;can't go all the way down due to mechanical interference
			(Servo2  (2 500 2500))
			(Servo3  (3 500 2500))
			(Servo4  (4 500 2500))
			(Servo5  (5 500 2500))
			(Servo6  (6 500 2500))
			(Servo7  (7 100 2500))

			;;Motors are listed clockwise from fl, fr, rr, rl
			;;Motors are operated by duty cycle 0 .. 100% at the PWM level.
			;;!THIS LINE IS THE AUTHORITY ON MOTOR NUMBERING -- 0 fl, 1 fr, 2 rr, 3 rl, clockwise
			;;!from front left viewed from above.  **So LEFT is {0,3} and RIGHT is {1,2}**, and that
			;;!derived grouping is the part callers actually need; write it down once, here, rather
			;;!than re-deriving it per call site.  `hud-car-motor-l`/`-r` in scm/demos/hud-car.scm
			;;!point at this line for their defaults (0 and 1, the front motor of each side).
			;;!
			;;!AND THE PAIRS BELOW CORROBORATE IT: 0 and 3 ascend, 1 and 2 descend, which is exactly
			;;!{left} against {right}.  A mirror-image motor needs opposite wiring to turn the same
			;;!way, so the right side's pairs are reversed IN THE TABLE.  Consequence: `Motor.setAll
			;;!+x` drives all four FORWARD -- a caller never applies the reversal itself.
			(MotorPins ,'#((14 15) (13 12) (11 10) (8  9)))
			)
		      )
  )

(news "Loading PCA9685 Interface 35\n")

(PCA9685.begin (pca9685-info 'default-address))

(news "Loading PCA9685 Interface 40\n")
;;(PCA9685.setSingleDeviceToFrequency (dict-ref 'PCA9685-Info 'servo-frequency))

;;Set a channel to a pulsewidth given in microseconds.
;(define pcapw PCA9685.setChannelServoPulseDuration)

;;Return a (lambda (frac) ...) that will set the servo channel pulse width to the range -1..1, scaled into the operating region

(define (make-servo chan pwmin pwmax)
  (let* ((pwspan (- pwmax pwmin)))
    (lambda (plusminus1) (PCA9685.setChannelServoPulseDuration chan (+ pwmin (* (+ 0.5 (/ plusminus1 2.0)) pwspan))))
    )
  )

(news "Creating servos\n")

(define xservo
  (let ((xsv (apply make-servo (pca9685-info 'Xservo))))
    (lambda (plusminus1) (xsv (- plusminus1)))
    )
  )

(define yservo (apply make-servo (pca9685-info 'Yservo)))
(define servo2 (apply make-servo (pca9685-info 'Servo2)))
(define servo3 (apply make-servo (pca9685-info 'Servo3)))
(define servo4 (apply make-servo (pca9685-info 'Servo4)))
(define servo5 (apply make-servo (pca9685-info 'Servo5)))
(define servo6 (apply make-servo (pca9685-info 'Servo6)))
(define servo7 (apply make-servo (pca9685-info 'Servo7)))

(syslog "all servos created\n")

;; Startup: just CENTER the servos -- no exercise sweep.
(syslog "pan/tilt center (startup sweep removed)\n")
(xservo 0)
(yservo 0)

#|!
The motors respond over the full range of the PWM at 50 Hz (which is what it's set to).
Therefore we can use the duty cycle setter rather than scaling the pulsewidth over an application-specific operating range, as was done above.
|#
(define (Motor.setpins pin-fwd pin-bak frac)
  (if (< frac 0) (let ((tmp pin-fwd))
		   (set! pin-fwd pin-bak)
		   (set! pin-bak tmp)
		   (set! frac (- frac))
		   )
      )
  (PCA9685.setChannelDutyCycle pin-fwd (* 100.0 frac) 0)	;0 == no phase shift
  (PCA9685.setChannelDutyCycle pin-bak 0 0)
  )

;;!Last value written to each motor channel ('unset forces the first write).  The
;;!loop and the motion queue re-assert the same value every tick, so without this
;;!Motor.set would spam 8 I2C writes per loop -- the dominant loop cost (and far
;;!worse when the bus NAKs on a flat battery).  I2C only on change.
;;;!DO NOT WRITE TO THIS VECTOR TO SIMULATE MOTOR STATE.  It is a WRITE-SUPPRESSION CACHE, not a
;;;!readout: `Motor.set` compares against it and touches I2C only on a change, so a hand-set entry
;;;!makes the next IDENTICAL command a silent no-op while the hardware sits at the old value.
;;;!`(Motor.estop!)` resynchronises it; to force the next command through regardless, set an entry
;;;!to `'unset`.
(define Motor.last (make-vector 4 'unset))

;;!Set the motor to the range -1..1, where 1 is FULL duty.  Touches I2C ONLY when the command
;;!changes.
;;
;;; Magnitude passes straight through: `Motor.setpins` handles sign by SWAPPING the forward and
;;; reverse pins.  The clamp matters because the PCA9685 library maps duty linearly and does NOT
;;; clamp, so an out-of-range command would ask for more than 100%.  [B847]
(define (Motor.clamp1 x) (cond ((> x 1.0) 1.0) ((< x -1.0) -1.0) (else x)))

;;; MOTOR DUTY CEILING -- a commanded 1.0 is `motor_duty_max` of full duty.  The default 0.8 is a
;;; motor/battery fact: a 2S pack is ~7.4 V into motors commonly rated 6 V, and 6/7.4 = 0.81, so the
;;; average motor voltage stays at about its rating.  Set it to 1.0 for no ceiling.
(define (Motor.duty-max) (setting 'motor_duty_max 0.8))

(define Motor.set
  (let ((allmotorpins (pca9685-info 'MotorPins)))
    (lambda (n plusminus1)
      (unless (eqv? plusminus1 (vector-ref Motor.last n))
	(vector-set! Motor.last n plusminus1)
	(let* ((motorpins (vector-ref allmotorpins n))
	       (frac (* (Motor.clamp1 plusminus1) (Motor.duty-max))))
	  (Motor.setpins (car motorpins) (cadr motorpins) frac))))))

(define (Motor.set4 m0 m1 m2 m3) (Motor.set 0 m0) (Motor.set 1 m1) (Motor.set 2 m2) (Motor.set 3 m3))

(define (Motor.setAll speed)
  (letrec ((fn (lambda (Mz)
		 (Motor.set Mz speed)
		 (when (< Mz 3) (fn (+ 1 Mz)))
		 )
	       )
	   )
    (fn 0)
    )
  )

(Motor.setAll 0)

;;; Motion behaviour queue.  [P123]
;;; SHARED with the LLIP executor (llip-executor.scm); ticked by Motor.loop each main loop.
(define motor-bq (make-behavior-queue))

;;!Queue a timed motion: hold (m0 m1 m2 m3) for `duration` ms, then the next task runs.
(define (Motor.motion duration m0 m1 m2 m3)
  (motor-bq 'push (once-for duration (lambda () (Motor.set4 m0 m1 m2 m3)))))

;;!Tick the motion queue; call once per main-loop iteration.  Auto-stops the motors
;;!whenever the queue is idle (no motion queued) -- the safe default on empty.
(define Motor.loop
  (let ((was-idle #t))   ;; motors are 0 at load; auto-stop only on the running->idle EDGE,
    (lambda ()           ;; not every idle loop (that re-ran Motor.set4 = 5 wasted closure calls/loop)
      (motor-bq 'tick)
      (let ((idle (motor-bq 'idle?)))
        (when (and idle (not was-idle)) (Motor.set4 0 0 0 0))
        (set! was-idle idle)))))

;;!Emergency stop (P123 B3/B5): drop all queued/running motion and cut all four motors NOW.
(define (Motor.estop!)
  (motor-bq 'abort)
  (do ((i 0 (+ i 1))) ((= i 4)) (vector-set! Motor.last i 'unset))  ;; force the stop to the bus (bypass the change-cache)
  (Motor.set4 0 0 0 0))

;;!(Motor.warn! [pause-ms]) -- announce that the wheels are about to move: a rising chirp and amber
;;!lights, then the lights blink for pause-ms (setting `motor_warn_ms`, default 3000) so hands can be
;;!moved clear and eyes turned to the car.  Returns with the buzzer and lights off.  Call it before
;;!commanding motion from rest; a board without a buzzer or LED ring still gets the pause.
(define (Motor.warn! . opt)
  (let ((pause-ms (if (pair? opt) (car opt) (setting 'motor_warn_ms 3000)))
	(amber (lambda () (guard (e (#t #f)) (WS2812.setAll 160 60 0))))
	(dark  (lambda () (guard (e (#t #f)) (WS2812.off)))))
    (amber)
    (guard (e (#t #f))
      (Buzzer.chirp 600 2400 12 360)
      (let ((deadline (+ (millis) 2000)))        ;; drain the tone queue: its off is queued last
	(let drain () (Buzzer.bq 'tick)
	     (cond ((Buzzer.bq 'idle?) #t) ((< (millis) deadline) (drain)) (else (Buzzer.bq 'abort))))))
    (guard (e (#t #f)) (Buzzer.off))
    (let ((end (+ (millis) pause-ms)))
      (let blink ((on #t))
	(when (< (millis) end)
	  (if on (amber) (dark))
	  (delay_ms 250)
	  (blink (not on)))))
    (dark)))

;;; B312: register the motor stop for the escaping-exception path.  Motor.estop! is the right
;;; thunk rather than Motor.set4: it also ABORTS the motion queue, so a queued move cannot
;;; re-command the wheels on the next tick after we have just stopped them.
(when have-pca9685 (register-safe-state! Motor.estop!))

(when have-pca9685
  (Motor.motion 1000 0.5 0.5 0.5 0.5)
  (Motor.motion 1000 0 0 0 0)
  (Motor.motion 1000 -0.5 -0.5 -0.5 -0.5)
  (Motor.motion 1000 0 0 0 0))

(syslog "PCA9685 loaded\n")
