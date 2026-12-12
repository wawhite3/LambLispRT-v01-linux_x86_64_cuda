; Settings-Lamb.n8r2.scm -- pre-heap GC config for the 2 MB-PSRAM ESP32-S3 (N8R2), tuned for its
; applications: the conformance and performance tests.  Staged as Settings-Lamb.scm by the target's
; manifest.  Keys are documented in Settings-Lamb.scm.  [P319]
;;; Copyright 2026 by Frobenius Norm LLC 2026-11-26 16:10:00
;
; gc_continuous -- the subsystem suites are payload-heavy (bignums, bytevectors, native code), and on
;   this part the payload heap and the cell pool cannot both be sized for the peak; collecting
;   continuously returns dead payload every cycle instead of letting it pile up between cycles.
;
; pool_reserve_pct 5 (default 10) -- at the default, the cell pool stops one 8,192-cell block
;   short of what the suites need; the suites need the cells more than the system needs the share
;   on this part.
; payload_heap_pct 65 (default 60) -- the bytevector suite needs the extra room for its 4 KB
;   allocations.
((va_list_max . 8192) (gc_continuous . 1) (pool_reserve_pct . 5) (payload_heap_pct . 65))
