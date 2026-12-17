; Settings-Lamb.n8r2.scm -- pre-heap GC config for the 2 MB-PSRAM ESP32-S3 (N8R2), tuned for its
; applications: the conformance and performance tests.  Staged as Settings-Lamb.scm by the target's
; manifest.  Keys are documented in Settings-Lamb.scm.  [P319]
;;; Copyright 2026 by Frobenius Norm LLC 2026-11-26 16:10:00
;
; `gc_continuous` IS DELETED (owner, 2026-12-16): expansion, with the gc-quanta adjustment as its
;   fallback, covers every case and is what keeps the continuous cell production promise.  Pinning
;   the cycle-start threshold at the whole pool cost a GC quantum on EVERY allocation -- 19.0 ms per
;   application tick against 9.1 ms, and every tick over its deadline against 13.8% [B1356].  [P319]
;
((va_list_max . 8192))
