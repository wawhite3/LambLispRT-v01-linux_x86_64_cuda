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
;;;   wifi_ssid / wifi_pass-- credentials used when wifi=1 (strings)

((n_initial_blocks     . 1)
 (gc_budget_ns         . 25000)
 (gcload_target_pct    . 50)
 (gc_idle_deadline_ms  . 10)
 (wifi                 . 0))
