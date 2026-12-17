;;; Copyright 2026 by Frobenius Norm LLC 2026-09-25
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; TARGET SETUP for the `Freenove-4WD-Car-Kit-ESP32` env -- the vehicle's MISSION LOOP.
;;;
;;; A target that installs no app-loop gets a safe IDLE loop that ticks nothing robotic; this file
;;; installs the vehicle's mission -- sonar, LLIP control, LEDs, buzzer, reflexes, motors.  [B625]
;;;
;;; THE ORDER OF THESE CALLS IS LOAD-BEARING.  `reactive-tick!` applies the P123 B5 safety vetoes
;;; -- reflexes and deadman -- and it MUST run BEFORE `Motor.loop`, so a veto lands in the same
;;; tick that acts on it.  Moving motion ahead of the veto would let the vehicle execute a move
;;; the safety layer had already decided against.
;;;
;;; SONAR USES THE INTERRUPT PAIR, NOT THE BLOCKING PING.  `Sonar.loop` drives P126 A3
;;; (`Sonar.start` / `Sonar.result`) which returns immediately; `Sonar.ping` BLOCKS for up to the
;;; ~50 ms timeout and is bench-only.  A blocking ping here would blow the 3 ms loop budget on
;;; every tick.

(syslog "Target: Freenove-4WD-Car-Kit-ESP32 -- 4WD vehicle node\n")

;;;!< Guard-dog cadence (ms).
(define fourwd-guard-dog-ms 1000)

;;; THE GUARD-DOG IS OFF BY DEFAULT, AND IT IS NOT A WATCHDOG.  [B632]
;;;
;;; `guard-dog` (`scm/core/setup.scm`) fires when `Sonar.latest` drops below 0.100 m: it clicks the
;;; buzzer once and blinks red, and -- only when `guard_dog_drive` is also set (default 0) -- drives
;;; all four motors forward for 1 s and then in reverse.  It is a demo behaviour, not a reflex.
;;; Enabling it takes `guard_dog 1`; letting it move the vehicle takes the second setting.  One
;;; reading from one ultrasonic sensor cannot distinguish "clear" from "not answering": a sonar
;;; reports 4.0 m for a timeout, an over-range echo and a dead 5 V rail.
;;;
;;; A LOW READING IS NOT EVIDENCE OF AN OBSTACLE RIGHT NOW, and an untrustworthy reading that can
;;; start the motors is exactly the combination to refuse by default.
;;;
;;; The real obstacle REFLEX is `reactive-tick!` further down: it trips at 0.15 m, re-arms at
;;; 0.25 m with hysteresis, and VETOES motion rather than commanding it.  That is the safety path
;;; and it stays on.  This is the noisy demo, and it is opt-in.
(define fourwd-guard-dog? (positive? (setting 'guard_dog 0)))

;;; LLIP IS THE CONTROL CHANNEL FOR THIS ROBOT, so its poll belongs here, in the mission loop.
;;;
;;; `llip-server-poll` is deliberately NON-BLOCKING and documented "call from main loop"; without
;;; a loop calling it, the board has the whole LLIP server on its filesystem and answers nothing.
;;; The TCP REPL is an observation channel, not an authenticated control one.
;;;
;;; ONE CONNECTION PER CALL, AND THE SESSION RUNS TO COMPLETION.  That is the poll's contract, and
;;; it has a consequence worth stating rather than discovering: a large LLIP file transfer holds
;;; the mission loop for its duration, so sonar, reflexes and motor ticks all pause.  Do not
;;; command motion across a big push.  The alternative -- draining a transfer a few bytes per tick
;;; -- would put partially-applied file state in the robot's hot loop, which is worse.
;;; --- CAMERA, AND IT COMES UP BEFORE ANYTHING ELSE LOADS -------------------------------
;;; Being in the manifest only puts a file on the flash; this is what brings the camera and the
;;; frame codec up at boot, so the vehicle can send frames without anyone typing at its REPL.
;;;
;;; ORDER IS LOAD-BEARING: CAMERA FIRST, CODEC SECOND.  `esp_camera_init` needs a CONTIGUOUS
;;; ~23 KB internal-DMA block, and internal DRAM is also where Scheme definitions land (see
;;; setup-Freenove-ESP32-WROVER.scm), so the camera goes first and the codec after it.
;;;
;;; 'jpeg, NOT the default 'rgb565: rgb565 drives an LCD, and this vehicle's job is to CAPTURE.
;;; Guarded and logged both ways -- a vehicle whose camera did not come up must still reach its
;;; REPL, because that is where someone asks it why, and "no camera" is a diagnosis while silence
;;; is not.
(define fourwd-camera-ok
  (guard (e (#t (syslog "4wd: camera-init raised -- continuing without a camera\n") #f))
    (if (defined? 'camera-init)
        (camera-init 'jpeg (setting 'cam_size (string->symbol "240")))   ;;;!< a symbol, not 240
        #f)))
(syslog "4wd: camera ~a\n" (if fourwd-camera-ok "ready (jpeg)" "NOT available"))

;;; [B814] THIS CAMERA IS MOUNTED UPSIDE-DOWN: vflip + hmirror rotate every frame 180 deg.  It is
;;; not cosmetic -- recognisers score an inverted frame markedly worse.  It is set here, per board,
;;; because other boards mount their camera upright and a global `vflip`/`hmirror` would break them.
;;;
;;; Guarded like the init above: a board whose camera did not come up must still reach its REPL.
(define (fourwd-camera-orient!)
  (guard (e (#t (syslog "4wd: camera orientation NOT applied -- ~a\n" e) #f))
    (if (defined? 'camera-set)
        (begin (camera-set 'vflip 1)
               (camera-set 'hmirror 1)
               #t)
        (begin (syslog "4wd: camera-set absent -- orientation NOT corrected [B814]\n") #f))))

;;; [B814] ORIENTATION IS RE-APPLIED ON EVERY `camera-init`.  A fresh `esp_camera_init` restores the
;;; sensor's own register defaults, orientation among them, and callers re-initialise to choose a
;;; frame size.  Shadowing `camera-init` here keeps the correction per-board: any caller -- a
;;; capture, a demo, a REPL user -- gets it without knowing to ask.  The same wrap-by-value
;;; pattern `setup.scm` uses for `tone`.
;;;
;;; IT MUST CAPTURE THE ORIGINAL BY VALUE FIRST, or the wrapper calls itself forever.
(when (and fourwd-camera-ok (defined? 'camera-init))
  (let ((fourwd-camera-init-raw camera-init))
    (set! camera-init
          (lambda args
            (let ((r (apply fourwd-camera-init-raw args)))
              (fourwd-camera-orient!)
              r)))))

(when fourwd-camera-ok
  (if (fourwd-camera-orient!)
      (syslog "4wd: camera orientation corrected, and camera-init wrapped to re-apply it [B814]\n")
      (syslog "4wd: camera orientation NOT corrected -- frames will be upside-down [B814]\n")))

;;; The binary frame codec.  Loaded even when the camera did not come up: the receive half and
;;; the wire format are useful without one, and a missing procedure raising mid-flight is far
;;; harder to read than a line at boot saying it is absent.
(define fourwd-vision-ok
  (guard (e (#t (syslog "4wd: llip-vision.scm failed to load -- cannot send frames\n") #f))
    (if (file-exists? "llip-vision.scm")
        (begin (load "llip-vision.scm" 0) (defined? 'llip-vision-capture-send!))
        (begin (syslog "4wd: llip-vision.scm not staged -- cannot send frames\n") #f))))
(syslog "4wd: vision codec ~a\n" (if fourwd-vision-ok "loaded" "UNAVAILABLE"))

(define fourwd-llip-port  (setting 'llip_port 3142))   ;;;!< NOT 3141: that is the plain TCP REPL
(define fourwd-llip-token (setting 'llip_token "testtoken"))

;;; Guarded, and #f is a legitimate answer: a board with no llip-server.scm staged, or a port
;;; already taken, must still boot to a working vehicle rather than dying in setup.
(define fourwd-llip-srv
  (guard (e (#t (syslog "4wd: LLIP server NOT started -- control channel unavailable\n") #f))
    (if (file-exists? "llip-server.scm")
        (begin (load "llip-server.scm" 0)
               (llip-make-tcp-server fourwd-llip-port fourwd-llip-token))
        (begin (syslog "4wd: llip-server.scm not staged -- no LLIP control\n") #f))))

(syslog "4wd: LLIP control ~a (port ~a)\n"
        (if fourwd-llip-srv "listening" "UNAVAILABLE") fourwd-llip-port)

;;; app-loop is a loop MAKER: setup.scm does `(define loop (if app-loop (app-loop) <default>))`,
;;; so this returns a procedure rather than being one.  Installing the tick directly here is the
;;; mistake that shape invites, and it costs the board its REPL.
;;;
;;; THE COMPONENTS ARE RESOLVED ONCE, IN THE MAKER, AND THAT IS DELIBERATE TWICE OVER:
;;;   * an unbound component throws HERE, at boot, where the `guard` below turns it into a named
;;;     diagnostic and a safe idle loop -- instead of throwing on the first tick, out of the main
;;;     loop, where it takes the REPL and every remote path down with it;
;;;   * the tick then calls locals rather than re-resolving six globals 333 times a second.
;;; The guard is INSIDE the maker, round the resolution: that is where an unbound name raises.  [B1220]
(set! app-loop
  (lambda ()
    (guard (e (#t (syslog "4wd: mission components unavailable -- idle app-loop, REPL stays up\n")
                  (if fourwd-llip-srv
                      (lambda () (guard (e (#t #f)) (llip-server-poll fourwd-llip-srv)))
                      (lambda () #f))))
      (let ((llip-poll (if fourwd-llip-srv
                           (lambda () (llip-server-poll fourwd-llip-srv))
                           (lambda () #f)))   ;;;!< resolved ONCE; no per-tick branch on a global
            (sonar     Sonar.loop)
            (led       Led.loop)         ;;;!< led-bq: WS2812 blink + A2 arbiter
            (buzzer    Buzzer.loop)      ;;;!< Buzzer.bq
            (reactive  reactive-tick!)   ;;;!< P123 B5 safety vetoes -- BEFORE motion
            (motor     Motor.loop)       ;;;!< motor-bq: Motor.motion + B3 executor moves
            ;; Resolved once: an off guard-dog costs a no-op call, not a per-tick settings lookup.
            (watchdog  (if fourwd-guard-dog? guard-dog (lambda () #f)))
            (t_guard   (AutoTimer_ms fourwd-guard-dog-ms)))
        ;;; ORDER: sense -> receive commands -> safety vetoes -> act.  LLIP sits after sensing so
        ;;; a command is decided against fresh sonar, and before `reactive`/`motor` so a move it
        ;;; queues is vetted and executed in the SAME tick rather than the next one.
        (lambda ()
          (sonar)
          (unless (t_guard) (watchdog))
          (llip-poll)
          (led)
          (buzzer)
          (reactive)
          (motor))))))

(syslog "4wd: mission loop installed (sonar ISR, led, buzzer, reflexes, motor); guard-dog ~a\n"
        (if fourwd-guard-dog? "ON -- it will BARK AND DRIVE" "off (set guard_dog 1 to enable)"))
