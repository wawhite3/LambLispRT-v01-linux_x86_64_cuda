;;; Copyright 2026 by Frobenius Norm LLC 2026-05-16
(syslog "Loading LCD1602 functions\n")
(define (LCD1602.start) (LCD1602.begin #x27 16 2))
