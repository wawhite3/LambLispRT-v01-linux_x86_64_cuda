;;; camera-send.scm -- send this board's camera pictures to a camera-watch receiver, for ever.
;;; Copyright 2026 by Frobenius Norm LLC 2026-12-16 21:30:00
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; The receiver is demos/camera-watch.scm; the link itself is demos/hud-car.scm.  Staged only by
;;; the camera application (scm/targets/base/app-camera.manifest): where this file is on the
;;; filesystem, setup.scm loads it once the main loop exists and calls `(camera-send-start!)`.
;;;
;;;   (camera-send-start!)     add sending to the main loop; #f if this board has no camera
;;;   (camera-send-pause!)     close the link and send nothing until the next line
;;;   (camera-send-resume!)
;;;   (camera-send-status)     property list: name, linked, sent, acks, drops, last thing seen
;;;
;;; SETTINGS: hud_host and hud_port (the receiver), hud_frame_ms (time between pictures), cam_size,
;;; the exposure keys in `camera-send-tune!`, and camera_name, which is the board's own name unless set.  Two boards of one kind need
;;; different names: the receiver takes a second connection with the same name for a reconnection.
;;;
;;; IT NEVER MOVES ANYTHING.  On a vehicle the pictures are sent beside the vehicle's own loop.
;;; One picture holds that loop for as long as the capture and the send take.

(if (not (defined? 'hud-car-tick!)) (load "hud-car.scm" 0))
(if (not hud-car-name) (set! hud-car-name lamb-board))

(define camera-send-on #f)

;;;!< asked before connecting: an attempt with no network holds the loop until it times out
(define camera-send-net-up?
  (cond ((defined? 'net-up?)          net-up?)
        ((defined? 'WiFi.isConnected) WiFi.isConnected)
        (else                         (lambda () #t))))

;;; One pass.  -> #t if it was allowed to send
(define (camera-send-tick!)
  (cond ((not camera-send-on) #f)
        ((or hud-car-conn (camera-send-net-up?)) (hud-car-tick!) #t)
        (else #f)))

(define (camera-send-pause!)
  (set! camera-send-on #f)
  (hud-car-disconnect! "paused"))
(define (camera-send-resume!) (set! camera-send-on #t))

(define (camera-send-status)
  (list 'name hud-car-name 'on camera-send-on 'linked (if hud-car-conn #t #f)
        'sent hud-car-seq 'acks hud-car-acks 'drops hud-car-drops
        'seen hud-car-vision-n 'last hud-car-vision))

;;; Exposure settings, applied here so that they work on a board whose own startup ignores them.
;;; A key that is not set leaves that control as the board had it.
(define (camera-send-tune!)
  (for-each (lambda (p)
              (let ((v (setting (cdr p) #f)))
                (if (and v (defined? 'camera-set)) (guard (e (#t #f)) (camera-set (car p) v)))))
            '((gainceiling . cam_gainceiling) (aec2 . cam_aec2) (ae-level . cam_ae_level)
              (brightness . cam_brightness) (contrast . cam_contrast) (quality . cam_quality))))

;;; Wraps `loop`, the procedure the board calls for ever.  A fault in sending ends one pass of
;;; sending, not the board's own loop.
(define (camera-send-start!)
  (if (not (llip-vision-camera?))
      (begin (warn "camera-send: this board has no camera driver\n") #f)
      (let ((inner loop))
        (set! loop (lambda ()
                     (inner)
                     (guard (e (#t #f)) (camera-send-tick!))))
        (camera-send-tune!)
        (camera-send-resume!)
        (syslog "camera-send: ~a sends to ~a:~a\n" hud-car-name (hud-car-host) (hud-car-port))
        #t)))

; end of camera-send.scm
