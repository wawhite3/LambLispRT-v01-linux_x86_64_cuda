;;; Copyright 2026 by Frobenius Norm LLC 2026-05-16
;;; Free for non-commercial use. Commercial use requires a license.
(syslog "Loading LCD1602 functions\n")

;;; Loaded only when setup.scm's driver table found a display answering at #x27.  It starts
;;; nothing at load: an application calls (LCD1602.start) -- or LCD1602.begin with its own
;;; geometry -- when it wants the display.  [P317]
(define (LCD1602.start) (LCD1602.begin #x27 16 2))
