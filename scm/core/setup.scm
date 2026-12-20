;;; Copyright 2026 by Frobenius Norm LLC 2026-05-16
;;; Free for non-commercial use. Commercial use requires a license.
(syslog "LambLisp has control\n")

(load "Compiler.scm" 0)

;;; The dialect is stated positively, never deduced from an unspecified value such as `(if #f #t)`.
;;; This file is LambLisp-only in any case (`syslog`, `lamb-board`).  [B200]
(define LambLisp?   #t)
(define TinyScheme? #f)
(define ChezScheme? #f)

(define linux?
  (or (string=? lamb-board "linux_x86_64")
      (string=? lamb-board "linux_aarch64")
      (string=? lamb-board "linux_x86_64_cuda")
      (string=? lamb-board "linux_aarch64_cuda")))

(define esp32?
  (or (string=? lamb-board "esp32-s3-devkitc-1")
      (string=? lamb-board "esp32s3-n8r2")
      (string=? lamb-board "Freenove-4WD-Car-Kit-ESP32")))

(define jetson?
  (or (string=? lamb-board "linux_aarch64")
      (string=? lamb-board "linux_aarch64_cuda")))

(if ChezScheme? (load "Chez.scm"))	;some adapters for testing


(define Lambda0 (lambda x nil))
;; Fallback stub for builds without the C++ analogRead mop (e.g. linux); keeps the real
;; primitive when it is already installed.  [B75]
(define analogRead
  (if (dict-ref? (current-environment) 'analogRead) analogRead (lambda x 0)))

;;; No-op fallbacks for the reactive layer, overridden by llip-reactive.scm where it is staged;
;;; they keep the shared (loop) and the LLIP executor valid on targets without it.  [P123]
(define (reactive-tick!)     #f) ;; overridden by llip-reactive.scm; called in the shared loop
(define (llip-feed-deadman!) #f) ;; overridden by llip-reactive.scm

(load "Terminal.scm" 0)
(load "rxrs.scm" 0)
(load "rxrs_cxr.scm" 0)           ;;; R5RS cXXXr / cXXXXr accessor compositions
(load "rxrs_exceptions.scm" 0)    ;;; R7RS error objects + guard
(load "rxrs_continuations.scm" 0) ;;; P168 raise-continuable, dynamic-wind, parameters, escape call/cc
(load "rxrs_promises.scm" 0)      ;;; R5RS/R7RS delay / force / promise?
(load "rxrs_quasiquote.scm" 0)    ;;; quasiquote as a code-generating macro
(load "rxrs_syntax.scm" 0)        ;;; when unless case letrec letrec* let-values etc.
(load "rxrs_library.scm" 0)       ;;; P189 R7RS define-library / import (needs syntax-rules, for-each)
(load "rxrs_srfi.scm" 0)          ;;; SRFI 8/2/26/111/145 bundle (receive, and-let*, cut, boxes, assume)
(when (file-exists? "rxrs_srfi1.scm")  ;;; SRFI 1 list library; the lean perf images leave it out
  (load "rxrs_srfi1.scm" 0))
(load "Lobs.scm")
(load "Behaviors.scm" 0)   ;; P123 A1 cooperative behaviour queue -- CORE infra: the Motor/LED/
;; Buzzer drivers and the LLIP executor are all consumers, so it must
;; load before them.

;;; ─────────────────────────────────────────────────────────────────────────────
;;; SAFE STATE (B312) -- AN ESCAPING EXCEPTION MUST NOT LEAVE ACTUATORS RUNNING.
;;;
;;; The hazard is a property of the RUNNING PROGRAM, not of any test.  A motor is commanded and
;;; then stopped by a later form; if anything between the two raises, the stop never runs and the
;;; wheels keep turning while the error propagates.  On the 4WD that means a car driving off a
;;; bench, and the only visible symptom is an error message about something else entirely.
;;;
;;; Each driver registers its own stop as it loads, so the set is exactly the hardware present and
;;; nothing here needs to know which board it is on.  [B312]
(define *safe-state-thunks* (list))   ;;;!< innermost-last; a global written by many closures and
                                      ;;;!< read by one.  [B205]

;;!Register a nullary thunk that puts one subsystem into its safe state.  Called by drivers at load.
(define (register-safe-state! thunk)
  (set! *safe-state-thunks* (cons thunk *safe-state-thunks*)))

;;!Run every registered safe-state thunk.  EACH IS GUARDED SEPARATELY: a driver whose stop itself
;;!throws (an unbound binding on a half-configured board, a bus error on the very fault we are
;;!reacting to) must not prevent the OTHER actuators from being stopped.  That is the whole reason
;;!this is a loop over guarded calls rather than one guard around the lot.
(define (run-safe-state!)
  (let run-next ((ts *safe-state-thunks*))
    (when (pair? ts)
      (guard (e (#t #t))                ;;; deliberately swallowed -- see above
        ((car ts)))
      (run-next (cdr ts)))))

;;; ─────────────────────────────────────────────────────────────────────────────
;;; DEAD MODE -- WHEN THE VM IS UNFIT TO CONTINUE, HAND THE UNIT TO THE LOADER.
;;;
;;; `run-safe-state!` above answers "an error is propagating, stop the actuators".  This answers
;;; the harder case: the VM cannot usefully continue AT ALL, and something outside it has to take
;;; over.  The factory loader is that something -- it is a separate application in its own
;;; partition, so it is still there when this one is not.
;;;
;;; THE ORDER IS THE WHOLE REQUIREMENT, AND IT IS OUTPUTS FIRST.  A machine whose VM dies with the
;;; motors running does not need a diagnostic; it needs to stop.  So `run-safe-state!` runs before
;;; a single byte is recorded and before the reboot is requested -- and because each registered
;;; thunk is guarded separately, a driver whose own stop throws cannot keep the others from running.
;;;
;;; THE REASON IS REQUIRED AND IS NOT DEFAULTED.  `ota-die!` refuses a reason that is not a symbol
;;; of at most 24 characters from [a-z0-9_-], rather than substituting one: a default would be this
;;; code's opinion about a failure it knows nothing about, recorded as if the application had said
;;; it.  The loader never interprets a reason, only carries it, so an application picks its own
;;; vocabulary and needs no change in the loader to add to it.
;;;
;;; WHAT IT DOES NOT COVER, SAID PLAINLY: this is a mode the program must REACH.  A hard crash or a
;;; hang never gets here -- and the VM deliberately disables the task watchdog (see main.cpp) so a
;;; long evaluation is not killed, which means a hung VM does not reboot either.  Those cases are
;;; the loader's own fall-through and a watchdog question, not this procedure's.
;;;
;;; It lives in setup.scm so that it is present on every target.  [P251]

;;; THE Nth DEATH LATCHES; THE ONES BEFORE IT RETRY.  A first death may be a transient (a brown-out,
;;; a bus glitch), so early deaths are recorded, safed and RETRIED; only when the count reaches
;;; `dead-latch-after` does the unit ASK the loader to take over.
;;;
;;; The ask is read by the LOADER, so it takes effect only if the loader runs -- which is why the
;;; latch arm calls `(ota-reboot-to-loader)`, which selects the `factory` partition first, and not
;;; `(Platform.reboot)`, which would boot straight back into this application.
;;;
;;; At the Nth death the factory loader offers the image ladder -- aux storage, then network (WiFi +
;;; HTTP), then the UART console, then BLE -- and accepts a press-and-hold on the board button
;;; (GPIO0, 3 s) as "one more normal boot".  That hold clears `pending_update` and NOT `death_count`,
;;; so one more death latches again immediately.
;;;
;;; PRECONDITION: all of this requires that the `factory` slot actually holds the loader; a partition
;;; table that defines `factory` says nothing about what was written there.  [B771] [B772]
(define dead-latch-after 3)   ;;;!< Nth death hands the unit to the loader.  3 matches the loader's
                              ;;;!< own OTA_MAX_INSTALL_TRIES, so the two anti-loop limits agree.

;;!#t when a death count means "ASK the loader to take over" -- a request, not a guarantee [B771].
;;!A pure function, separate from `dead!`, so the policy can be exercised for every n on a host build.
(define (dead-latch? n)
  (and (number? n) (>= n dead-latch-after)))

;;!Declare this VM unfit to continue.  Makes every registered actuator safe, records `reason` and
;;!bumps the death count, then either RETRIES (an early death) or hands the unit to the factory
;;!loader's operator console (the Nth).  DOES NOT RETURN on device, either way -- both arms reboot.
;;!Returns #f if nothing could be recorded -- on a host build, or because `reason` was refused --
;;!having still made the outputs safe, which is the half that matters most and always works.
(define (dead! reason)
  (run-safe-state!)                        ;;; outputs safe FIRST -- see above
  (let ((n (if (defined? 'ota-record-death!) (ota-record-death! reason) #f)))
    (cond
      ((not n)
       ;;; Nothing was recorded: no OTA builtins, a host build, or a reason the recorder refused.
       ;;; The three are distinguished by what the recorder logged, not here.  Returning is the
       ;;; honest move -- the outputs are safe and there is nothing to hand over to.
       (warn "dead!: nothing recorded -- outputs are safe, but no handoff is possible\n")
       #f)
      ((dead-latch? n)
       ;;; `syslog` is printf-style: its FIRST argument is a format string and the rest are its
       ;;; arguments.  Passing several strings would print only the first and silently drop the
       ;;; numbers -- so the message is assembled, not listed.
       (syslog (string-append "dead!: death " (number->string n)
                              " of " (number->string dead-latch-after)
                              " -- handing the unit to the loader\n"))
       (ota-request-console!)
       (ota-reboot-to-loader))             ;;; no return
      (else
       (syslog (string-append "dead!: death " (number->string n)
                              " of " (number->string dead-latch-after)
                              " -- retrying a normal boot\n"))
       (Platform.reboot)))))                ;;; no return

;;!Declare the application healthy and clear the death streak.  CALL THIS ON EVIDENCE OF WORKING --
;;!a completed work cycle, a passed self-test -- and NOT merely on having started.  `(ota-boot-ok!)`
;;!deliberately does not do it: that runs early in a boot, so clearing the count there would reset
;;!the streak before the failure that increments it, and a unit dying every cycle would never reach
;;!the latch threshold.
(define (dead-clear!)
  (if (defined? 'ota-clear-death!) (ota-clear-death!) #f))

(define most-positive-fixnum  2147483647)   ;; max T_INT on ESP32 (int32)
(define most-negative-fixnum -2147483648)

;; Board-specific configuration: load <board-name>.scm if it exists
(let ((board-scm (string-append lamb-board ".scm")))
  (when (file-exists? board-scm)
    (load board-scm 0)))

;;; P6: Load runtime settings (n_initial_blocks, extension_block_size, gc params, etc.)
(define Settings '())
(when (file-exists? "Settings.scm")
  (let ((port (open-input-file "Settings.scm")))
    (set! Settings (read port))
    (close-input-port port))
  (unless (pair? Settings) (set! Settings '())))


;;; Settings-local.scm -- OPTIONAL, UNTRACKED overlay read straight after Settings.scm.
;;; Bench WiFi credentials live here rather than in Settings.scm, because Settings.scm is tracked
;;; AND rides data/ into the per-target customer packages that `w3 make publish_one` force-pushes
;;; to PUBLIC GitHub repos -- an SSID and password typed into Settings.scm gets published on the
;;; next release.  This name is .gitignore'd, manifests pull it with `optional:` so its absence is
;;; silent, and w3_make_release_one deletes it from the package.  See Settings-local.scm.example.
;;; Its keys override Settings.scm; everything it does not mention is left alone.  Prepending is
;;; enough to override, because `setting` uses assq and takes the FIRST match.
(when (file-exists? "Settings-local.scm")
  (let ((port (open-input-file "Settings-local.scm")))
    (let ((local (read port)))
      (close-input-port port)
      (when (pair? local) (set! Settings (append local Settings))))))

;;; PER-ENV OVERLAY, MERGED ON TOP -- `Settings-env.scm`.
;;;
;;; Three layers, each answering a different question: Settings.scm is what the RUNTIME needs,
;;; Settings-local.scm is what this SITE provides (credentials, shared by every target), and this
;;; file is what THIS TARGET differs by -- a panel's rotation, a vehicle's HUD port, an NTP server.
;;; It is staged under a fixed name; the manifest maps
;;; `runtime-defaults/Settings-env.<target>.scm -> Settings-env.scm`.
;;;
;;; An overlay can only override keys it NAMES and removes none, so a target that does not differ
;;; in a setting does not mention it.  Credentials stay in the layer below: this file is tracked and
;;; ships publicly.  Prepended AFTER the local file so it wins -- `setting` takes the FIRST assq match.
(when (file-exists? "Settings-env.scm")
  (let ((port (open-input-file "Settings-env.scm")))
    (let ((envset (read port)))
      (close-input-port port)
      (if (pair? envset)
          (begin (set! Settings (append envset Settings))
                 (syslog "Settings-env.scm: ~a per-env override(s)\n" (length envset)))
          ;; SAY SO RATHER THAN IGNORE IT.  A malformed overlay that is silently skipped leaves a
          ;; board running the shared defaults while the tree says it is configured otherwise, which
          ;; is the same class of silent-wrong-state this layer exists to remove.
          (warn "Settings-env.scm present but not an alist -- per-env settings IGNORED\n")))))

;;; (setting KEY DEFAULT) -- first `assq` match in `Settings` wins, else DEFAULT.
;;;
;;; `Settings` is RUNTIME state: an override injected with `(set! Settings (cons ... Settings))`
;;; outranks any default for the rest of that boot, and `(load ...)` does not clear it.  To test a
;;; default, reboot or strip the key from `Settings` first; to see whether an override is in force,
;;; use `(assq 'key Settings)`.  [B785]
(define (setting key default)
  (let ((p (assq key Settings))) (if p (cdr p) default)))

;;; extension_block_size is a PRE-HEAP setting and is not set from Scheme.  [B1072] [B1073]
(Platform.expand-to-n-blocks!   (setting 'n_initial_blocks 1))
(Platform.gc-budget-ns!         (setting 'gc_budget_ns 25000))
;;; 0 = LEAVE IT ALONE (the setter ignores 0).  `max_cell_blocks` is a PRE-HEAP key (Settings-Lamb.scm);
;;; a Settings.scm key here still works but applies late.  [B1127]
(Platform.max-cell-blocks!      (setting 'max_cell_blocks 0))
(Platform.verbosity!            (setting 'verbosity 0))

;;; One statistic out of a (Mem.gc-diag) record, by key; #f when the record lacks it.  [B1395]
;;; `gc-diag-get` reads a SNAPSHOT -- use it for several statistics of one instant, which `ref`
;;; cannot give you because it re-reads the collector per call.
(define (gc-diag-get d key)
  (let ((p (assq key d)))
    (if p (cdr p) #f)))
(define (gc-diag-ref key) (gc-diag-get (Mem.gc-diag) key))

;;; THE PIN MAP IS GUARDED BECAUSE IT IS NOT IN EVERY TARGET'S CHAIN.  14 manifests stage a board
;;; map as `Pins.scm` (`file: boards/pins/<board>.scm -> Pins.scm`); the 13 host, wasm32_wasi, qemu
;;; and windows targets stage none, and on those an unguarded load printed a file-open failure at
;;; every boot and left `Pins` undefined anyway.  [B1316]
(if (file-exists? "Pins.scm") (load "Pins.scm" 0) #f)
(load "Timers.scm" 0)

;;; THE RGB LED DRIVER, WHICH DEFINES `ledrgb!` -- THE FACTORING OF A PER-BOARD DIFFERENCE.
;;; Boards carry different LEDs on different pins and not every one is neopixel-compatible, so
;;; `ledrgb!` is the portable call and the DRIVER behind it is chosen per target by the manifest:
;;; a board whose LED is not a WS2812 stages a different file defining the same `ledrgb!`.
;;; Guarded by `file-exists?` so a target that stages no driver still boots -- there the name stays
;;; undefined and a caller degrades to a no-op rather than raising.  [P349]
;;; THIS LOAD WAS COMMENTED OUT FROM 2026-06-16 TO 2026-12-12, so `ledrgb!` did not exist on a
;;; booted board and every LED write in the tree was silently going nowhere.
(if (file-exists? "Neopixel.scm") (load "Neopixel.scm" 0) #f)
;;; THE STATUS LED, AFTER `Pins.scm` BECAUSE IT READS `pin-RGBLED` AT LOAD, and far above the
;;; `(loop)` definition that calls it.  Absent on a target whose manifest does not stage it, which
;;; is how a conformance or perf build runs unlit.  [P349]
(if (file-exists? "loop-status-led.scm") (load "loop-status-led.scm" 0) #f)
;;; [P354] THE LOOP-TIME REPORTER, after the status LED because both read the same tick record, and
;;; above the `(loop)` definition below, which resolves `loop-report-tick!` ONCE at closure creation.
;;; Absent on a target whose manifest does not stage it, and inert on one that does until a
;;; `loop_report_*` setting names an endpoint.
(if (file-exists? "loop-report.scm") (load "loop-report.scm" 0) #f)
(load "ESP32.scm" 0)
(load "CommonIO.scm" 0)

;;; ===========================================================================================
;;; ===========================================================================================
;;; BUZZER ACTUATION TRACE -- records every `tone` actuation, to find an unexpected one.  [B58]
;;; ===========================================================================================
;;;
;;; THIS WRAPS `tone` AND MUST STAY ABOVE `(load "Buzzer.scm")`: Buzzer.scm captures the builtin by
;;; value at load time, so a wrapper installed after that load is never consulted by Buzzer.
;;;
;;; READ IT WITH `(Buzzer.trace)`.  Every actuation is COUNTED; only the first `buzzer_trace_max` are
;;; STORED, timestamped with the board clock.  On by default; `buzzer_trace 0` disables it.  The
;;; recording is guarded so the trace can never break the buzzer.  The trace is blind before it is
;;; armed, so the arming time is returned too.
(define Buzzer.trace-armed 0)              ;;;!< millis when the wrapper went in
(define Buzzer.trace-max   (setting 'buzzer_trace_max 64))
(define Buzzer.trace-count 0)                ;;;!< EVERY actuation, including beyond the cap
(define Buzzer.actuations   (list))           ;;;!< the FIRST trace-max, newest-first internally
;;; `tone` is absent on targets built without LL_COMMONIO, and `set!` on an unbound name raises.
(when (and (defined? 'tone) (positive? (setting 'buzzer_trace 1)))
  (set! tone
        (let ((raw tone))
          (lambda args
            (guard (e (#t #f))
              (set! Buzzer.trace-count (+ Buzzer.trace-count 1))
              (when (<= Buzzer.trace-count Buzzer.trace-max)
                (set! Buzzer.actuations (cons (cons (millis) args) Buzzer.actuations))))
            (apply raw args))))
  (set! Buzzer.trace-armed (millis))
  (syslog "Buzzer actuation trace ON at ~a ms (max ~a) -- (Buzzer.trace) to read\n"
          Buzzer.trace-armed Buzzer.trace-max))

;;; -> (count N first ((MS PIN FREQ ...) ...)), chronological.  `count` exceeding the length of
;;; `first` means actuations were dropped, which is itself worth seeing.
(define (Buzzer.trace)
  (list 'armed-ms Buzzer.trace-armed
        'count    Buzzer.trace-count
        'first    (reverse Buzzer.actuations)))

;;; DRIVERS AND OPTIONAL LIBRARIES -- ONE TABLE, ONE LOADER.  [P317]
;;; Each optional file loads only when (1) the boot SELECTS it and (2) what it needs is PRESENT:
;;; the C++ side built for this target, the board's pins, or a driver it depends on.  A file that
;;; does not load defines nothing -- there are no do-nothing stubs, so calling a driver that is not
;;; here raises an unbound-variable error that names it.  Code that runs either way asks
;;; `(driver-loaded? 'name)`.  A driver file DEFINES its procedures and drives no hardware at load;
;;; an application starts the parts it uses.
;;;
;;; THE SELECTION is the `drivers` setting: `all` (the default), `none`, or a list of names.  A boot
;;; tuned for timing sets `none` and loads no driver, no feature library and no target application.
;;; Always loaded, outside the table: the core and rxrs files above, WiFi.scm, llip-frame/llip-serial
;;; (the serial file tunnel) and array.scm.
(define drivers-wanted (setting 'drivers 'all))
(define drivers-loaded '())                              ;;;!< in load order
(define (driver-loaded? name) (and (memq name drivers-loaded) #t))
(define (driver-wanted? name)
  (cond ((eq? drivers-wanted 'none) #f)
        ((pair? drivers-wanted)     (and (memq name drivers-wanted) #t))
        (else #t)))
(define (have? sym) (and (dict-ref? (current-environment) sym) #t))   ;;;!< the C++ side is built in
(define (pin? key)  (and (dict-ref? Pins key) #t))                     ;;;!< the board has the wiring
(define (driver! name file present?)
  (when (and (driver-wanted? name) (file-exists? file) (present?))
    (load file 0)
    (set! drivers-loaded (append drivers-loaded (list name)))))
(define (always) #t)

;; app-loop: a target's application layer (loaded below) may install its OWN main loop here.
;; Without one, (loop) further down is a safe idle loop.
(define app-loop #f)

(driver! 'buzzer        "Buzzer.scm"        (lambda () (pin? 'pin-buzzer)))
(driver! 'sonar         "Sonar.scm"         (lambda () (and (have? 'Sonar.begin) (pin? 'pins-sonar))))
(load "WiFi.scm" 0)
(driver! 'ethernet      "Ethernet.scm"      (lambda () (and (have? 'Ethernet.begin) (pin? 'pin-eth-cs))))
;;; NTP, immediately after WiFi because it uses it.  THIS LOAD is what makes the default (loop)'s
;;; `nettime-service!` call live: a manifest that ships the file without this leaves the call
;;; behind a `defined?` guard that never opens, and the clock silently unset.  [P333 item 6]
(driver! 'nettime       "nettime.scm"       (lambda () (have? 'WiFi.isConnected)))
(driver! 'i2c           "I2C.scm"           (lambda () (and (have? 'Wire.begin) (pin? 'pins-i2c))))
(driver! 'pca9685       "PCA9685.scm"       (lambda () (have? 'PCA9685.begin)))
(driver! 'pcf8574       "PCF8574.scm"       (lambda () (driver-loaded? 'i2c)))
(driver! 'ws2812        "WS2812.scm"        (lambda () (and (have? 'WS2812.begin) (pin? 'pin-WS2812))))
(driver! 'leds          "Leds.scm"          (lambda () (driver-loaded? 'ws2812)))
(driver! 'blink-codes   "blink-codes.scm"   (lambda () (driver-loaded? 'leds)))
(when (file-exists? "llip-frame.scm")  (load "llip-frame.scm" 0))    ;; LLIP framing + validation
(driver! 'llip-signals  "llip-signals.scm"  (lambda () (driver-loaded? 'leds)))
(driver! 'llip-executor "llip-executor.scm" (lambda () (driver-loaded? 'pca9685)))
(driver! 'llip-reactive "llip-reactive.scm" (lambda () (driver-loaded? 'llip-executor)))
(when (file-exists? "llip-serial.scm") (load "llip-serial.scm" 0))  ;; the serial file tunnel
(driver! 'light-sensor  "LightSensor.scm"   (lambda () (pin? 'pin-photo)))
;; One ping, not an initialisation: a display that is not fitted costs one bus transaction.
(driver! 'lcd1602       "LCD1602.scm"       (lambda () (and (have? 'LCD1602.begin) (driver-loaded? 'i2c)
                                                            (not (I2C.ping #x27)))))
(driver! 'eye-cam       "eye-cam.scm"       always)    ;; ESP32-S3-EYE camera + ST7789 glue
(driver! 'cuda          "Cuda.scm"          always)
(driver! 'ros           "Ros.scm"           (lambda () (have? '%ros-available?)))   ;; ROS 2 is opened at the first ros- call
(driver! 'base64        "base64.scm"        always)    ;; before llip-auth, which uses it
(driver! 'rsa           "rsa.scm"           always)
(driver! 'dh-groups     "dh_groups.scm"     always)
(driver! 'llip-auth     "llip-auth.scm"     (lambda () (and (driver-loaded? 'base64) (driver-loaded? 'rsa)
                                                            (driver-loaded? 'dh-groups))))
(driver! 'csv           "csv.scm"           always)
(driver! 'bacnet        "bacnet.scm"        always)
(news "drivers loaded: ~a (selection: ~a)\n" drivers-loaded drivers-wanted)
(news "All LambLisp files loaded\n")

;; Per-target APPLICATION setup.  A "target" is now a combo of language / application / hardware,
;; keyed by the pio ENV NAME (= lamb-board, set per-env via -DLL_BOARD_NAME).  Each target may ship
;; a setup-<env>.scm that wires up its own application -- e.g. install its own app-loop (see the
;; app-loop hook above and the (loop) definition below).  Loaded HERE: after every feature and
;; peripheral is defined, and before (loop) is built.  Absence is harmless (default = robot loop).
(let ((target-setup (string-append "setup-" lamb-board ".scm")))
  (when (and (not (eq? drivers-wanted 'none)) (file-exists? target-setup))   ;;; the application [P317]
    (news "Loading target setup ~a\n" target-setup)
    (load target-setup 0)))

(load "array.scm" 0)

#|
(load "Tak.scm")
(define (test-tak)
(term "Starting tak\n")
(let* ((t_start (millis))
(res (tak 18 12 6))
(t_end (millis))
(t_elapsed (- t_end t_start))
)
(syslog "T_st ~a T_end ~a T_elapsed ~a res ~a\n" t_start t_end t_elapsed res)
)
)
|#

(define (factorial n)
  (letrec ((fn (lambda (n accum)
		 (if (zero? n) accum
		     (fn (- n 1) (* accum n))
		     )
		 )
	       )
	   )
    (fn n 1)
    )
  )

;;; ALERTING AND DRIVING ARE SEPARATE DECISIONS, AND ONLY THE ALERT IS ON BY DEFAULT.  [B632]
;;; `guard_dog` enables the dog; `guard_dog_drive` lets it move.  A sonar reports 4.0 m for a
;;; timeout, an over-range echo and a dead 5 V rail alike, so one reading cannot tell "clear" from
;;; "not answering" -- motion is a second, deliberate setting.
(define guard-dog-drive? (positive? (setting 'guard_dog_drive 0)))  ;;;!< motion: OFF unless asked

(define (guard-dog)
  (when (< Sonar.latest 0.100)
    (term "Arf!\n")
    (Buzzer.arf)                        ;;;!< one short click
    (Led.blinkAll 'rgb-red 5000 1)
    (when guard-dog-drive?
      ;;; Reached only when BOTH `guard_dog` and `guard_dog_drive` are set.
      (Motor.motion 1000 1 1 1 1)
      (Motor.motion 100 0 0 0 0)
      (Motor.motion 2000 -0.5 -0.5 -0.5 -0.5)
      (Motor.motion 100 0 0 0 0))
    )
  )

#|
(define incf (nlambda (sym . delta)
(let* ((dt (if (null? delta) 1 (eval (car delta))))
)
(macro () (apply set! `(,sym (+ `,sym `,dt))))
)
)
)
|#
(syslog "free stack is ~a\n" (Platform.free-stack))

;;; P48: bench normalization -- ESP32 only.
;;; Lets lispbm_benchmarks.lisp run on LambLisp with the same names
;;; it uses on LispBM: (systime), (gc), (lbm-heap-state sym).
(when esp32?
  (define systime micros)
  (define (gc) (Platform.gc-idle-task! 200000))  ; 200 ms donation -- completes any cycle
  (define (lbm-heap-state sym) 0))              ; stub: GC count not yet exposed (P37)

#|

(let ((test 0)
)
(syslog "incf is ~a\n" incf)
(syslog "(incf test) is ~a\n" (incf test))

(syslog "test is ~a\n" test)
(incf test 5.0)
(syslog "test is ~a\n" test)
(incf test)
(syslog "test is ~a\n" test)
)
(term "30\n")

;;Fibonacci test
(define (fib n)
(if (< n 3) 1
(+ (fib (- n 1)) (fib (- n 2)))
)
)

(syslog "Starting fib mega 2560 claims 30 sec\n")
(syslog "free stack is ~a\n" (Platform.free-stack))
(define t (Stopwatch_ms))
(syslog "~a\n" (fib 23))
(syslog "Finished fib ~a ms\n" (t))
(syslog "free stack is ~a\n" (Platform.free-stack))

;Hofstadter Q sequence			;
(syslog "free stack is ~a\n" (Platform.free-stack))
(define (hofq n)
(syslog "free stack is ~a\n" (Platform.free-stack))
(if (<= n 2) 1
(+
(hofq (- n (hofq (- n 1))))
(hofq (- n (hofq (- n 2))))
)
)
)
(syslog "Starting hofq mega 2560 claims 58 sec\n")
(define t (Stopwatch_ms))
(syslog "~a\n" (hofq 21))
(syslog "Finished hofq ~a ms\n" (t))

(syslog "free stack is ~a\n" (Platform.free-stack))
(define (hofq2 x y)
(syslog "free stack is ~a\n" (Platform.free-stack))
(if (or (< x 1) (< y 1)) 1
(+ (hofq2 (- x (hofq2 (sub1 x) y)) y)
(hofq2 x (- y (hofq2 x (sub1 y))))
)
)
)

(syslog "Starting hofq2 esp32 goal 5.6 sec\n")
(define t (Stopwatch_ms))
(syslog "~a\n" (hofq2 7 8))
(syslog "Finished hofq2 ~a ms\n" (t))
|#

;;; STARTUP SIGNAL: exactly ONE 5 ms beep at 400 Hz, the only sound a healthy boot makes.  It fires
;;; here because here is where the board is READY.  `Buzzer.beep1` is atomic -- one queue entry that
;;; turns the tone on, holds it, and turns it off -- because a tone split across queue entries lasts
;;; as long as the loop takes to drain them.  [B58]
;;;
;;; NO-OP BOOT CYCLE: while the file `noop-cycles` holds a positive count, the startup beep -- the
;;; only software actuation of the buzzer pin -- is skipped and each boot decrements the count; the
;;; last one deletes the file and boots normally, so it self-terminates.  WiFi and the REPL are kept
;;; so the board stays reachable.  [B58]
(define noop-boot-left
  (if (file-exists? "noop-cycles")
      (let* ((p (open-input-file "noop-cycles"))
             (v (guard (e (#t 0)) (read p))))
        (close-input-port p)
        (if (and (number? v) (> v 0)) (inexact->exact (round v)) 0))
      0))

(if (or (> noop-boot-left 0) (not (driver-loaded? 'buzzer)))   ;;; no buzzer, no beep [P317]
    (syslog "B58 no-op boot cycle or no buzzer: ~a left -- SKIPPING the startup beep\n" noop-boot-left)
    (begin
      (syslog "Starting beep\n")
      (Buzzer.beep1)
      (syslog "Finished beep\n")))

;;;;;;;;
;;;
;;;(loop) start here -- embedded only; on Linux loop is left undefined so Lamb::loop() skips it.
;;;
;;;;;;;;
(define loop-target-ms 3)		;loop budget in ms -- must match idler short threshold
(define loop-deadline-ms (setting 'gc_idle_deadline_ms 10))  ;runtime-settable hard loop ceiling (ms);
					;the GC idle-donation gates on THIS, not the soft target -- set! to retune live
					;10 is also LL_LOOP_DEADLINE_DEFAULT_MS: any other value > 0 holds the settings save [B1336]
;;; WHICH idle-GC pacing strategy the C++ loop uses.  Two strategies, both supported, because
;;; they regulate different things and neither replaces the other:  [B273]
;;;   'deadline -- give the collector (loop-deadline-ms - elapsed).  Frames become equal against a
;;;                FIXED reference and the leftover is real headroom, so a STEADY loop still feeds
;;;                the collector.
;;;   'jitter   -- give it (mean-of-recent-frames - elapsed), positive only.  Lengthens short frames
;;;                toward the running mean, so frame times bunch up; needs NO declared period, which
;;;                is what you want when the workload has no meaningful one.  A steady loop is never
;;;                below its own average, so this donates NOTHING -- fine as a regulator, useless as
;;;                a way to feed the collector.
;;;   'auto     -- 'deadline when loop-deadline-ms is set and positive, else 'jitter.  (default)
;;;   'off      -- no idle collection (diagnostic only).
;;; An unrecognised value behaves as 'auto: a typo must never silently stop the collector.
(define gc-idle-strategy 'auto)

(if linux? #f  ;;; skip loop definition on Linux
    (define loop
      (if app-loop (app-loop)   ;;; a target's app layer may install its own loop-MAKER thunk via app-loop
	  ;; No app-loop installed -> a safe IDLE loop that measures the tick and donates spare time to
	  ;; the incremental GC, so an unconfigured board runs clean.  Each target owns its mission via
	  ;; its own app-loop.
	  ;;; THE IDLE LOOP MUST NOT ALLOCATE PER TICK: a plain millisecond stamp, not a Stopwatch_ms
	  ;;; closure.  `t_last` is written and read by the SAME closure -- keep it that way.  [B288] [B205]
	  (letrec* ((me "(loop)")
		    (hist (make-vector 100 0))
		    (t_last (millis))
		    (idler (make-idler loop-target-ms 10000 15000))
		    ;;; THE STATUS LED, RESOLVED ONCE.  A `(defined? ...)` per tick costs a lookup per
		    ;;; tick; these are read as variables instead.  #f on a target that does not stage
		    ;;; `loop-status-led.scm`, which is also how a measurement run switches it off.
		    (hbeat      (if (defined? 'll-led-heartbeat!) ll-led-heartbeat! #f))
		    ;;; [P354] THE LOOP-TIME REPORT, RESOLVED ONCE for the same reason as the LED
		    ;;; above: a `(defined? ...)` per tick is a lookup per tick.  #f where
		    ;;; `loop-report.scm` is not staged, so this costs one `if` on those targets.
		    (lrtick     (if (defined? 'loop-report-tick!) loop-report-tick! #f))
		    ;;; [P333] THE TIME SERVICE, RESOLVED ONCE, same reason as the two above.
		    ;;; `nettime-service-poll!` spreads one NTP exchange over calls; the blocking
		    ;;; `nettime-service!` is kept for the REPL and for callers that can wait.
		    ;;; `ntlog` prints what an exchange completed, on the idler edge where a pause
		    ;;; is free -- never on an ordinary tick.
		    (ntsvc      (if (defined? 'nettime-service-poll!) nettime-service-poll! #f))
		    (ntlog      (if (defined? 'nettime-service-log!)  nettime-service-log!  #f))
		    )
	    (lambda ()
	      ;;Measure elapsed; donate spare time UP TO loop-deadline-ms (hard ceiling) to GC lookahead.
	      (let* ((now (millis))
		     (elapsed (-i now t_last))
		     (spare-us (* 1000 (- loop-deadline-ms elapsed))))
		;;; THE LED SEES THE UNCLAMPED TICK.  The clamp below belongs to the HISTOGRAM, which has
		;;; 100 buckets; applying it first would cap the worst tick at 99 ms, so a 400 ms stall
		;;; would be reported as 99.  [P349]
		(if hbeat (hbeat elapsed loop-target-ms loop-deadline-ms))
		(if (>=i elapsed 100) (set! elapsed 99))
		(vector-set! hist elapsed (+i 1 (vector-ref hist elapsed)))
		(if (idler)
		    (begin (news "~a (loop-stats ~a)\n" me (vector->sparsevec hist 0))
		           (if ntlog (ntlog))))
		;;; KEEP THE RADIO COMING BACK.  Association is asynchronous and its boot-time wait is
		;;; bounded, so a board that is slow on one boot ends up enabled-but-unassociated and,
		;;; without this, never tries again -- a headless node then needs a power cycle, and the
		;;; only way in is a serial port whose own reset re-runs the race that lost.  `wifi-tick!`
		;;; is self-gated (it does nothing until `wifi_poll_ms` has passed, and nothing at all
		;;; when `wifi` is 0), but the call and the `guard` around it allocate every tick --
		;;; ~39 cells/tick on the C5 [B1057].
		;;; UNGUARDED: `wifi-tick!` does not raise -- it owns a guard below its own time gate,
		;;; so this loop pays one only when there is radio work to do.  [B1356]
		(if (defined? 'wifi-tick!) (wifi-tick!))
		;;; STEP THE WALL CLOCK ON THE LINK EDGE -- same shape as `wifi-tick!` and for the same
		;;; reason: a one-shot sync at boot loses the race against an asynchronous association
		;;; and then never runs again.  Self-gated (nothing until its period or backoff has
		;;; elapsed) and guarded, because a time server must not stop the loop that feeds the
		;;; collector -- `nettime-service-poll!` owns that guard, and `nettime-service-enabled`
		;;; is how a board or a test takes the schedule over.  Costs a call per tick, as
		;;; `wifi-tick!` does [B1057].
		;;; ONE POLL PER CALL, NOT ONE EXCHANGE: an unreachable server costs a full timeout,
		;;; and spread over calls that is milliseconds each instead of seconds in one tick --
		;;; which this loop's own deadline and histogram would otherwise record as a stall.
		;;; [P333 item 6]
		(if ntsvc (ntsvc))
		;;; [P354] Report the loop time.  Self-gated on its own period and, with no sink
		;;; registered, it does NOT sample -- so an unconfigured board pays the period
		;;; check and nothing else.  Unguarded deliberately: every sink is already
		;;; wrapped per-sink inside `loop-report-now!`, so one transport cannot stop the
		;;; loop, and a second guard here would allocate on every tick [B1356].
		(if lrtick (lrtick))
		(when (> spare-us 0) (Platform.gc-idle-task! spare-us))
		(set! t_last now)
		)
	      )
	    ))
      )
    ) ;;; end (if linux? #f (define loop ...))

;;; DRAIN AN ARMED `db` PAYLOAD FROM THE LOOP (P132 sec.6.2).  [B589]
;;;
;;; Wrapped after the definition, so it covers a target's own app-loop too; applied FIRST, so B312's
;;; guard encloses it and a receiver fault reaches run-safe-state!.  GATED ON THE FILE: `db-armed`
;;; exists only when llip-serial.scm is staged.
(if (or linux? (not (file-exists? "llip-serial.scm"))) #f
    (set! loop
      (let ((inner loop))            ;;; read-only capture, as B312 does; not the B205 shape
        (lambda ()
          (if db-armed (db-tick!))   ;;; a VARIABLE test, not a call, when idle -- P132 sec.6.2.4
          (inner)))))

;;; STEP THE WALL CLOCK FROM A TARGET'S OWN LOOP TOO.  [P333 item 6]
;;;
;;; The default loop above calls `nettime-service-poll!` itself.  A target that installs its own
;;; `app-loop` never runs that body, so without this a camera node or a vehicle keeps whatever clock
;;; it booted with.  Wrapped rather than written into each board's loop, for the same reason B312's
;;; guard below is wrapped: one piece of code covers every target, where a per-board copy is a
;;; per-board chance to leave it out.  GATED ON `app-loop`, so a target running the default loop does
;;; not get the call twice, and on the file, since `nettime.scm` is not on every manifest.
;;;
;;; AFTER the tick, never before: a mission loop senses, decides and actuates first, and the time
;;; service is the one thing in a tick that nothing downstream is waiting for.  It is self-gated
;;; (nothing until its period or backoff has elapsed), owns its own guard, and spreads one exchange
;;; over calls -- so no tick pays a server timeout.  The per-server detail of a completed exchange
;;; waits in `nettime-service-result` for a caller that wants to print it; `nettime-install!` still
;;; reports THAT the clock moved.
(if (or linux? (not app-loop) (not (defined? 'nettime-service-poll!))) #f
    (set! loop
      (let ((inner loop)                 ;;; read-only capture, as the wraps around it do
            (ntsvc nettime-service-poll!))
        (lambda ()
          (inner)
          (ntsvc)))))

;;; LLIP OVER TCP -- THE SAME RPC THE SERIAL RESIDENT ABOVE CARRIES, WITHOUT THE CABLE.
;;;
;;; LLIP is Lisp remote procedure calls; the transport is not part of it.  `tools/llip-server.scm`
;;; serves one operation set and does not know where its bytes came from, and
;;; `features/llip-transport.scm` says so in its own header.  The serial resident wrapped directly
;;; above and this block are two transports onto the same server.
;;;
;;; WHY IT IS WORTH HAVING AT ALL: every serial path asserts DTR/RTS into the auto-program circuit
;;; and REBOOTS the board, so the serial tunnel cannot touch a target without destroying the live
;;; state on it, and cannot reach a board whose USB hangs off a different machine.  Neither limit is
;;; a property of LLIP.  Over TCP a board can be read, written, loaded and evaluated while it runs.
;;;
;;; *** IT IS OFF BY DEFAULT, AND IT REFUSES TO START WITHOUT AN EXPLICIT TOKEN.  The operation set
;;; includes `(eval <expr>)`, so an LLIP listener IS ARBITRARY REMOTE CODE EXECUTION on this board,
;;; and a default token would be a published credential.  A board that wants this says so twice --
;;; `llip_net` in its per-env overlay, `llip_token` in the untracked Settings-local layer, which is
;;; where credentials live and which is removed from every package.
;;;
;;; GATED ON THE FILE as well: `llip-make-tcp-server` exists only when llip-server.scm is staged.
;;; WRAPPED, NOT WRITTEN INTO THE DEFAULT BODY, and INSIDE B312's guard, for the same two reasons
;;; the serial wrap above states.
;;;
;;; `app-loop` IS A LOOP-MAKER, NOT A TICK -- it is called ONCE to BUILD `loop`, so assigning it
;;; after startup does nothing; wrap `loop` instead.
(define llip-net-srv #f)                ;;;!< the TCP LLIP server descriptor, or #f when disabled

(if (or linux?
        (not (file-exists? "llip-server.scm"))
        (not (setting 'llip_net #f))
        (not (setting 'llip_token #f)))
    #f
    (begin
      (load "llip-server.scm" 0)
      (set! llip-net-srv (llip-make-tcp-server (setting 'llip_port 8080)
                                               (setting 'llip_token #f)))
      ;;; Say which happened, and do not poll a server that was never opened.  [B1035]
      (if (not llip-net-srv)
          (syslog "LLIP/TCP NOT listening on ~a -- port could not be opened\n"
                  (setting 'llip_port 8080))
          (begin
            (syslog "LLIP/TCP listening on ~a\n" (setting 'llip_port 8080))
            (set! loop
              (let ((inner loop))      ;;; read-only capture, as the two wraps around it do
                (lambda ()
                  (inner)
                  ;;; GUARDED SEPARATELY from B312: a malformed request from a peer is not a reason
                  ;;; to put the actuators into safe state.  `llip-server-poll` already guards the
                  ;;; session; this covers the accept itself.
                  (guard (e (#t #f)) (llip-server-poll llip-net-srv)))))))))

;;; THE CAMERA APPLICATION.  Staged only by base/app-camera.manifest; it adds itself to `loop`.
(if (or linux? (not (file-exists? "camera-send.scm"))) #f
    (guard (e (#t (syslog "camera-send did not start: ~a\n" e) #f))
      (load "camera-send.scm" 0)
      (camera-send-start!)))

;;; B312: GUARD THE LOOP, WHATEVER THE LOOP TURNED OUT TO BE.
;;; Wrapping here rather than inside the default loop above is the point: a target may install its
;;; own via `app-loop`, and each target owns its mission -- so a guard written into the default
;;; body would protect exactly the loop that drives no hardware, and miss every real robot.
;;; Wrapping AFTER the definition covers both cases with one piece of code.
;;;
;;; The exception is RE-RAISED, not swallowed.  Stopping the actuators is not the same as handling
;;; the fault: the error must still reach whoever is watching, or a robot that silently stops and
;;; keeps looping is a worse failure than one that halts loudly.  Safe state FIRST, then propagate.
(if linux? #f
    (set! loop
      (let ((inner loop))            ;;; read-only capture; not the cross-closure shape B205 broke
        (lambda ()
          (guard (e (#t (run-safe-state!) (raise e)))
            (inner))))))


;;; CONFIRM THIS IMAGE.  [B724]  `ota-boot-ok!` cancels the native rollback and erases
;;; `pending_update` and the loader's `install_tries` retry counter.
;;;
;;; WHAT THIS CALL CLAIMS, PRECISELY: *this image completed its own initialisation* -- everything
;;; loaded, the target's `setup-<env>.scm` ran, and `(loop)` is built and guarded.  It does NOT claim
;;; the application WORKS.  It is early and unconditional because the units shipped carry no
;;; application able to judge its own health.
;;;
;;; THE DEATH COUNT IS DELIBERATELY NOT CLEARED HERE: it answers "does it keep WORKING", and clearing
;;; it on a boot would reset the streak before the failure that increments it.  `(dead-clear!)` is
;;; the explicit reset, for an application that has evidence it is working.
;;;
;;; GATED ON `defined?`: the OTA builtins exist only on an ESP32 target.
(if (defined? 'ota-boot-ok!) (ota-boot-ok!) #f)

;;; [B58] THE NO-OP BOOT CYCLE'S SECOND HALF -- decrement, then reboot.  See the gate at the beep
;;; above for what the experiment is and why the network path is kept.
;;;
;;; IT RUNS LAST, AFTER `ota-boot-ok!`, AND BOTH OF THOSE MATTER.
;;;   * LAST, so WiFi and the LLIP/TCP REPL are already listening when the delay starts: every cycle
;;;     leaves a window to reach the board and stop the experiment by hand, rather than betting the
;;;     vehicle on the countdown being right.
;;;   * AFTER `ota-boot-ok!`, so each cycle CONFIRMS the image before rebooting.  Without that, a
;;;     deliberate reboot loop looks exactly like a failing image to the loader, and ~20 unconfirmed
;;;     boots would trip the install-tries latch and roll the vehicle back -- an experiment that
;;;     destroys its own subject.
;;;
;;; THE DECREMENT HAPPENS BEFORE THE DELAY, so a reset during the wait still consumes a cycle.  The
;;; alternative -- write after the delay -- makes a mid-wait reset free, and a board that resets for
;;; any other reason would then cycle forever.  Fail toward STOPPING.
(if (> noop-boot-left 0)
    (begin
      (if (<= noop-boot-left 1)
          (begin
            (if (file-exists? "noop-cycles") (delete-file "noop-cycles") #f)
            (syslog "B58 no-op cycle: last one -- file removed, this board is back to normal\n"))
          (let ((p (open-output-file "noop-cycles")))
            (write (- noop-boot-left 1) p)
            (close-output-port p)
            (syslog "B58 no-op cycle: ~a remaining after this boot\n" (- noop-boot-left 1))))
      (if (<= noop-boot-left 1)
          #f
          (begin
            ;;; THE DELAY IS THE INTERVENTION WINDOW, which is why it is a setting and not a
            ;;; constant.  The boot itself already costs ~11 s to reach this line, so the cycle is
            ;;; boot + this; shortening it below a few seconds removes the only chance to reach the
            ;;; board by hand and leaves the countdown as the sole way out.
            (let ((wait (setting 'noop_boot_delay_ms 5000)))
              (syslog "B58 no-op cycle: rebooting in ~a ms -- reach me now if you want it stopped\n"
                      wait)
              (delay-ms wait))
            (if (defined? 'Platform.reboot) (Platform.reboot) #f))))
    #f)
