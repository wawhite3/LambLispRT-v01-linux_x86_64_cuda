; Settings-Lamb.n8r2.payload.scm -- the N8R2 partition for the subsystem tier's `payload` group, which the
; harness puts on the board as Settings-Lamb.scm for that group's boot only (w3_test.sh,
; subsystem:groups).  idle-heap-tests: radio off; the bytevector suite fills the payload heap, and the cell pool is not what runs out.  [P319]
;;; Copyright 2026 by Frobenius Norm LLC 2026-11-28 14:00:00
((va_list_max . 8192) (gc_continuous . 1) (pool_reserve_pct . 5) (payload_heap_pct . 70))
