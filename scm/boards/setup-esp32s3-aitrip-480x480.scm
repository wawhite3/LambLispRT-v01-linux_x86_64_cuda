;;; Copyright 2026 by Frobenius Norm LLC 2026-09-23
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; TARGET SETUP for the `esp32s3-aitrip-480x480` env -- loaded by setup.scm as
;;; setup-<lamb-board>.scm, after every feature and peripheral is defined and before (loop) is
;;; built.
;;;
;;; This target is a 4.0-inch 480x480 ST7701 RGB panel node.  It brings the panel and LVGL up and
;;; shows the board's state as text, so that a running panel is distinguishable from a failed one
;;; from the front: without it both are a black screen.
;;;
;;; DRAWING GOES THROUGH LVGL, NOT THROUGH THE RAW `lcd-*` PROCEDURES.  Those write pixels straight
;;; into the framebuffer the display hardware is scanning, which means the caller owns the colour
;;; format, the orientation and the refresh pacing -- three things LVGL already does correctly.
;;; `lcd-init` is still ours because LVGL performs no panel bring-up; everything above it is LVGL's.

(syslog "Target: esp32s3-aitrip-480x480 -- 480x480 ST7701 RGB panel node\n")

;;; The state line.  RSSI is signed and small: -53 is good, -75 is marginal, -85 is trouble.  It is
;;; shown as a number rather than as bars because a number can be read out to whoever is holding
;;; the other end of the problem.
(define (aitrip-state-text)
  (if (WiFi.isConnected)
      (string-append "LINK " (WiFi.SSID) "  " (WiFi.localIP))
      (if (positive? (setting 'wifi 0))
          (string-append "NO LINK -- seeking " (setting 'wifi_ssid "?"))
          "RADIO OFF")))

;;; RSSI lives in its own widget and is written on its own.  Keeping it out of the state line is
;;; what stops that line flickering: LVGL repaints the whole of an object whose text changed, so a
;;; line carrying SSID, address and signal together redraws entirely every time the signal moves a
;;; decibel.  The address and SSID change almost never; the signal changes constantly.
(define (aitrip-rssi-text)
  (if (WiFi.isConnected)
      (string-append (number->string (WiFi.RSSI)) " dBm")
      "-- dBm"))

;;; Bring the panel and LVGL up, and put the state on the glass.
;;; NOTE WHAT IS ABSENT: `lvgl-smoke`.  That mop builds a status strip, a centre label and a bar
;;; in C++, which is the layout this file gets from Scheme instead.  Calling both puts TWO
;;; layouts on the glass at once -- a doubled top line and two bars, each half correct, which
;;; reads as a rendering fault rather than as two things drawing.
(define (aitrip-panel-start!)
  ;; ROTATION COMES FROM A SETTING, because the orientation that suits the RADIO is not
  ;; necessarily the one that suits the viewer.  The antenna is directional, so the panel gets
  ;; mounted whichever way the link wants and the IMAGE is what adapts.  0 or 180 only; see
  ;; (lcd-init).
  (lcd-init (setting 'lcd_rotation 0))
  (lvgl-init)
  (load "lvgl-widgets.scm" 0)       ;; widget layer, composed from the thin shim
  (load "hud-layout.scm" 0)         ;; which widgets exist, where, and what they mean
  ;; The BINARY FRAME CODEC, and it must be loaded BEFORE hud-panel.scm needs it.  [B641]
  ;; `hud-read-record-bounded` calls `llip-vision-read-exactly` to read a frame body; that
  ;; procedure lives here.  Being in the manifest only puts the file on the filesystem; if it is
  ;; not loaded, every frame header raises, `hud-panel-poll!`'s guard turns the raise into #f,
  ;; and #f is this protocol's EOF -- the panel hangs up on a healthy vehicle while telemetry
  ;; (which touches no codec) keeps working.
  (if (file-exists? "llip-vision.scm") (load "llip-vision.scm" 0) #f)
  ;; The HUD RECEIVER -- telemetry and camera frames from the vehicle.  Loaded here so the
  ;; app-loop's poll has something to call; without it the panel builds a display that nothing
  ;; ever feeds, which looks identical to a vehicle that is not sending.
  (if (file-exists? "hud-panel.scm") (load "hud-panel.scm" 0) #f)
  ;; SAY SO IF THE CODEC IS MISSING, rather than discovering it one dropped frame at a time.
  ;; A receiver that cannot read a body is not a receiver; announce it at boot, where it is
  ;; read, instead of laundering it into an EOF on every frame.
  (if (defined? 'llip-vision-read-exactly)
      #t
      (syslog "HUD: llip-vision.scm absent -- telemetry will work, camera frames CANNOT\n"))
  (hud-layout-build!)
  (hud-show-link! (WiFi.isConnected) (WiFi.SSID) (WiFi.localIP))
  (hud-show-rssi! (and (WiFi.isConnected) (WiFi.RSSI)))
  ;; NTP IS NOT DONE HERE: a one-shot sync at start-up fails if the radio has not associated yet,
  ;; and never runs again.  `nettime-tick!` costs nothing while there is no link and syncs ON THE
  ;; no-link -> link EDGE, so it catches the association whenever it happens.  It is called from
  ;; the refresh block below.  setup.scm's `driver!` table loads the file; loading it a second
  ;; time here would re-evaluate its defines and reset the sync state.
  (hud-clock-sync!)                 ;; sample whatever the clock says now; dashes until NTP lands
  (hud-show-clock! (hud-clock-now))
  ;; [B628] Open the listening socket ONCE here; the app-loop polls it every tick.  Guarded so a
  ;; port already in use leaves a working display rather than an unstarted panel.
  ;; The camera image: a centred 240x240 RGB565 surface the receiver decodes JPEGs into.  The
  ;; vehicle's camera is initialised at FRAMESIZE_240X240 and hud-panel.scm states the car sends
  ;; at panel scale and the panel scales nothing -- so these two numbers are one agreement, not
  ;; two settings, and changing either alone produces a wrong-sized picture rather than a resize.
  (if (defined? 'lvgl-frame-create)
      (guard (e (#t #f)) (lvgl-frame-create (hud-cam-w) (hud-cam-h)))
      #f)
  ;; CAMERA IMAGE ORIENTATION, AND IT IS NOT THE SAME THING AS `lcd_rotation`.  That one turns the
  ;; WHOLE PANEL -- clock, link line and picture together -- and exists because the glass is mounted
  ;; upside down in the enclosure.  This turns ONLY the decoded camera image inside its surface,
  ;; because the vehicle's camera has its own mounting angle that has nothing to do with the panel's.
  ;; Conflating them rotates the text along with the picture and looks like a display fault.
  ;; Applied here, at panel start, so it survives a restart like every other panel setting.
  ;; Degrees clockwise; 0, 90, 180 or 270.
  (if (and (defined? 'lvgl-frame-rotate!) (positive? (setting 'hud_frame_rot 0)))
      (guard (e (#t (syslog "[panel] frame rotation FAILED: ~a\n" e)))
        (lvgl-frame-rotate! (setting 'hud_frame_rot 0)))
      #f)
  ;; OPEN THE RECEIVER, AND SAY SO IF IT DID NOT OPEN.  The guard is deliberate -- a port that is
  ;; momentarily in use must leave a WORKING DISPLAY rather than an unstarted panel -- and the
  ;; result is reported because a panel whose socket never opened comes up fully painted, reports
  ;; `frames 0 bad 0`, and is indistinguishable from a healthy one waiting for a vehicle.
  (if (defined? 'hud-panel-listen!)
      (if (guard (e (#t #f)) (hud-panel-listen!))
          #t
          (warn "HUD: receiver did NOT open -- no vehicle can connect; will retry from the loop\n"))
      #f)
  (hud-show-sonar! -1 0 0)
  (hud-show-stats! 0 0)
  (lvgl-tick! 40)                   ;; first full render
  ;; RE-SYNC THE SCAN AFTER THE FIRST PAINT, NOT ONLY AT PANEL INIT.
  ;;
  ;; A starved RGB DMA makes the peripheral emit dummy bytes, which desynchronise the panel's read
  ;; address from its output address; the picture is then displaced and STAYS displaced, because
  ;; nothing in the ordinary refresh path re-aligns it.  The driver already re-syncs once when the
  ;; panel comes up -- but bringing LVGL up and painting the first full screen is ITSELF a starving
  ;; event, and it happens after that point: buffers are allocated, the whole framebuffer is written,
  ;; and the loader is still reading .scm files from flash.  So the init-time re-sync fires too early
  ;; to cover the very work that displaces the scan.
  ;; One re-sync alone may not align the scan, so it is done twice, a tick apart.  Each costs one
  ;; deferred flag the driver services at the next VSYNC, so the picture snaps at a frame boundary
  ;; rather than tearing.
  (if (defined? 'lcd-restart) (lcd-restart) #f)
  (lvgl-tick! 10)
  (if (defined? 'lcd-restart) (lcd-restart) #f)
  #t)

;;; THE PANEL IS BROUGHT UP ON THE FIRST LOOP TICK, NOT AT LOAD TIME, AND THE DELAY IS THE POINT.
;;;
;;; Starting the RGB scan while the runtime is still loading its library leaves the scan
;;; permanently unstable: the picture tears and loses horizontal alignment, and it does not recover
;;; when the loading finishes.  The display streams this framebuffer out of PSRAM continuously, and
;;; initialising it while files are being read and the collector is walking a PSRAM heap starves
;;; that stream at the moment it is establishing timing.
;;;
;;; `app-loop` is run by setup.scm in place of the robot loop, and its first tick happens after
;;; every file is loaded -- which is the quiet moment the panel needs.
;;; `app-loop` IS A LOOP *MAKER*, NOT THE LOOP.  setup.scm builds the main loop with
;;;     (define loop (if app-loop (app-loop) <default idle loop>))
;;; so it CALLS app-loop once and uses what comes back as the per-tick procedure.  Installing the
;;; tick procedure directly is the mistake that shape invites: it runs exactly once, at setup, and
;;; `loop` then becomes whatever that single call returned -- not a procedure.  The board still
;;; boots and the REPL still echoes, so it looks alive; what stops is everything the main loop
;;; drives, including the LLIP serial receiver and the TCP REPL.  The symptom is remote access
;;; disappearing while the console works, which does not point at the loop at all.
(define aitrip-panel-up #f)

;;; Tick counter for the status refresh.  The state line is not static: RSSI moves, the link can
;;; drop, and the IP can change on a DHCP renew.  Drawing it once at start-up produces a display
;;; that looks live and is not -- which is the failure this panel exists to prevent, so refreshing
;;; it is not a nicety.
;;;
;;; NOT EVERY TICK.  `WiFi.RSSI` queries the radio, and the loop turns over far faster than the
;;; number changes.  Once every 60 ticks is a second or two: fast enough that a dropped link is
;;; visible while someone is standing in front of the panel, slow enough not to tax the radio.
(define aitrip-tick-count 0)
(define aitrip-link-was 'unknown) ;;; last seen link state; the status line is rewritten only on
                                 ;;; change.  'unknown rather than #f so the FIRST refresh always
                                 ;;; differs and draws the line once, whatever the radio is doing.
;;; A clock displayed to the second must be REFRESHED at least that often, or it lies by
;;; up to its own resolution -- a reading that is simply late is indistinguishable from a
;;; stopped one.  20 ticks is comfortably under a second at this loop rate.
(define aitrip-status-every 20)

;;; RSSI IS REFRESHED SLOWER THAN THE CLOCK, AND FOR THE OPPOSITE REASON.
;;; `readout-set!` skips a repaint when the text is unchanged, which silences every steady field
;;; for free -- the clock included, since it holds one string for a whole second.  RSSI is the field
;;; that defeats that: dBm from the radio moves on nearly every sample, so the text genuinely
;;; differs each time and the skip never fires; refreshed at the status rate it repaints ~10x/s and
;;; flickers.  A second's resolution on signal strength loses an operator nothing, and the VALUE
;;; stays exact; only the refresh slows.  Multiplier, not a second tick counter, so it cannot drift
;;; out of step with the status tick.
(define aitrip-rssi-every 10)   ;;;!< status ticks between RSSI repaints: ~1 Hz at 10 Hz status

;;; THE PANEL IS OPT-IN AT BOOT, AND THE DEFAULT IS OFF.
;;; A display brought up automatically inside the main loop can STOP that loop: in DIRECT render
;;; mode LVGL repaints the whole 480x480 framebuffer, and a repaint that outruns the tick budget
;;; starves everything else the loop drives -- the LLIP receiver and the TCP REPL both vanish while
;;; WiFi keeps answering pings, so the board looks alive and cannot be reached.  Recovering from
;;; that costs a filesystem upload over serial, because every remote path is gone.
;;;
;;; So the board always boots to a REACHABLE state, and the panel is started deliberately:
;;;   (setting 'panel_autostart 1) in Settings-local.scm, or
;;;   (aitrip-panel-start!) over the TCP REPL once the board is up.
(define (aitrip-autostart?) (positive? (setting 'panel_autostart 0)))

(set! app-loop
  (lambda ()                            ;; <- the MAKER: called once, returns the tick below
    (lambda ()                          ;; <- the TICK: called every iteration forever
      (if (and (not aitrip-panel-up) (not (aitrip-autostart?)))
          (set! aitrip-panel-up #t))    ;; not starting: mark done so the tick stays cheap
      (if (not aitrip-panel-up)
          (begin
            (set! aitrip-panel-up #t)   ;; set FIRST: a panel fault must not retry on every tick
            ;; A panel fault must not cost the REPL -- the board still has to come up so someone
            ;; can ask it why.  Logged rather than swallowed: "nothing was drawn" is itself a
            ;; diagnosis, and on this board it is the only one visible from the front.
            (guard (e (#t (syslog "[panel] start FAILED -- panel not initialised: ~a\n" e)))
              (aitrip-panel-start!)))
          (begin
            ;; Steady state: let LVGL animate and repaint within a bounded slice, so the display
            ;; stays responsive without the tick exceeding the runtime's published pause budget.
            (set! aitrip-tick-count (+ aitrip-tick-count 1))
            ;; [B628] THE HUD RECEIVER IS POLLED, NOT SERVED.  One non-blocking step per tick:
            ;; accept if nobody is connected, read at most one record if data is ready, return.
            ;; Guarded because a receive fault must never be able to stop the display loop.
            (when (defined? 'hud-panel-poll!)
              (guard (e (#t #f)) (hud-panel-poll!)))
            ;; WHAT GETS REWRITTEN HERE, AND HOW OFTEN -- the three rates are deliberate.
            ;; The state line is drawn once at start-up and again only if the link state itself
            ;; changes, so a steady link never touches it.  The clock is offered every status
            ;; tick because a second-resolution clock must be refreshed at least that often to
            ;; avoid lying by its own resolution -- but `readout-set!` drops the ~9 in 10 of those
            ;; that would redraw an identical string, so it repaints about once a second.  RSSI is
            ;; the one field whose text really does differ every sample, so no comparison can help
            ;; it and it is rate-limited instead; see `aitrip-rssi-every`.
            (when (zero? (modulo aitrip-tick-count aitrip-status-every))
              (guard (e (#t #f))              ;; a radio hiccup must not stop the loop
                ;; RETRY THE ASSOCIATION.  This panel is headless and its only other route in is
                ;; serial, which resets the board -- so a lost association must be recovered from
                ;; inside the loop or not at all; association time varies from boot to boot.
                ;; `wifi-tick!` is self-gated and non-blocking; it starts an attempt and leaves the
                ;; result to the next tick.
                (if (defined? 'wifi-tick!) (wifi-tick!))
                ;; RETRY THE RECEIVER the way the radio is retried.  A port busy at boot is exactly
                ;; the transient the guard above exists for, and retrying turns a permanent dead
                ;; receiver into a delayed one.  Idempotent: `hud-panel-listen!` returns immediately
                ;; when the socket is already open, so this costs one test per status tick.
                ;; ONLY WITH A NETWORK.  The runtime refuses a listening socket before the network
                ;; stack is up (see ll_vm_port.cpp); this asks first as well, because a retry that
                ;; cannot succeed should not run.
                (if (and (defined? 'hud-panel-listen!) (not hud-panel-srv) (WiFi.isConnected))
                    (guard (e (#t #f))
                      (if (hud-panel-listen!)
                          (syslog "HUD: receiver opened on retry\n")
                          #f)))
                ;; Let nettime decide whether a sync is due; re-sample our epoch only when it
              ;; actually set the clock, so a failed attempt cannot overwrite a good reading.
              (if (defined? 'nettime-tick!)
                  (guard (e (#t #f))
                    (if (nettime-tick!) (hud-clock-sync!) #f)))
                (hud-show-clock! (hud-clock-now))
                (when (zero? (modulo aitrip-tick-count
                                     (* aitrip-status-every aitrip-rssi-every)))
                  (hud-show-rssi! (and (WiFi.isConnected) (WiFi.RSSI))))
                (let ((now (WiFi.isConnected)))
                  (when (not (eq? now aitrip-link-was))
                    (set! aitrip-link-was now)
                    (hud-show-link! now (WiFi.SSID) (WiFi.localIP))))))
            (lvgl-tick! 10))))))
