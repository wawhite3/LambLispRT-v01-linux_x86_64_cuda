;;; Settings.scm -- LambLisp runtime heap configuration.
;;; Copyright 2026 by Frobenius Norm LLC 2026-05-23 00:00:00
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; Loaded by setup.scm at startup.  Keys:
;;;   n_initial_blocks     -- expand heap to this many blocks before loading Scheme files
;;;   (extension_block_size is NOT set here -- it is a PRE-HEAP key in Settings-Lamb.scm.  [B1072])
;;;   gc_budget_ns         -- GC work budget per allocation event in ns (default 25000)
;;;   gcload_target_pct    -- GC load target as pct of allocation rate (default 50)
;;;   gc_idle_deadline_ms  -- hard loop ceiling (ms); spare time below it is donated to GC
;;;                          lookahead (loop-deadline-ms; runtime-settable; default 10)
;;;   max_cell_blocks      -- NOT SET HERE.  It is a pre-heap key in Settings-Lamb.scm, beside
;;;                          cell_block_size.  A value here applies LATE and would override that
;;;                          one, raising as well as lowering it.  [B1131]
;;;   wifi                 -- 1 = auto-connect WiFi at boot, 0 = do not (default 0; saves internal DRAM)
;;;   loop_led             -- 1 = the onboard LED reports loop status, 0 = never written
;;;                          (`features/loop-status-led.scm`; default 1).  **SET IT 0 FOR ANY TIMED
;;;                          RUN** -- a blinking LED during a measurement is a second uncontrolled
;;;                          variable.  The `-perf` manifests do not stage the feature at all, which
;;;                          is the stronger form of the same thing.  Colour = loop health, a morse
;;;                          letter = the specific condition, a 1 Hz pulse = alive.  [P349]
;;;   loop_led_bright      -- 0..255 duty for the indicator (default 6; an indicator, not a lamp)
;;;   loop_led_beat_ms     -- heartbeat period (default 1000)
;;;   loop_led_pulse_ms    -- how long the alive pulse is lit (default 50)
;;;   loop_led_dot_ms      -- morse dot; a dash is three of these (default 120)
;;;   rtps_vendor_id       -- the RTPS vendorId, as ONE 16-bit value with the high octet first
;;;                          (`features/ros-rtps.scm`; default #x0f0f).  NOT SET HERE: the default
;;;                          lives with the code that sends it, so there is one copy of it.  Set it
;;;                          to an OMG assignment if one is obtained -- written the way OMG
;;;                          publishes it, so eProsima's would be #x010f -- or to #x0000, which is
;;;                          VENDORID_UNKNOWN.  The default is deliberately OUTSIDE OMG's 0x01.xx
;;;                          range, which is still being allocated, so it can neither collide with
;;;                          a real vendor's id nor claim to be them.  [P331]
;;;   wifi_ssid / wifi_pass-- credentials used when wifi=1 (strings)

((n_initial_blocks     . 1)
 (gc_budget_ns         . 25000)
 (gcload_target_pct    . 50)
 (gc_idle_deadline_ms  . 10)
 (wifi                 . 0))
