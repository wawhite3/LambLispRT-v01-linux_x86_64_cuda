;;; Copyright 2026 by Frobenius Norm LLC 2026-07-05 01:30:00
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; TARGET SETUP for the `esp32-s3-eye-n8r8` env -- loaded by setup.scm as setup-<lamb-board>.scm,
;;; after every feature/peripheral is defined and before (loop) is built.
;;;
;;; A "target" is a combo of language / application / hardware, keyed by the pio env name.  This one
;;; is a dedicated LambLisp CAMERA NODE: ESP32-S3-EYE (OV2640 DVP camera + built-in ST7789 LCD), no
;;; sonar / no motors / no LED strip.  So it runs the eye's OWN main loop (live camera preview + GC),
;;; installed here via the app-loop hook.
(syslog "Target: esp32-s3-eye-n8r8 -- LambLisp camera node (OV2640 + ST7789), REPL on native USB-Serial/JTAG\n")

;; Install the eye's application loop, `eye-make-loop` from eye-cam.scm [P136]: a maker returning
;; the per-tick loop, which starts the live camera preview on the first tick and then donates spare
;; time to the GC.
;; GUARDED: if eye-make-loop is unbound or not a procedure, fall back to a no-op app-loop so the
;; eye still boots to a clean, usable REPL over the native USB-Serial/JTAG link.  [B87]
(set! app-loop
  (guard (e (#t (syslog "eye: eye-make-loop unavailable -- no-op app-loop (clean REPL)\n")
                (lambda () (lambda () #f))))
    (if (procedure? eye-make-loop)
        eye-make-loop
        (lambda () (lambda () #f)))))
