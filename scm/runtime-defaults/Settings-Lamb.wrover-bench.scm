;;; Copyright 2026 by Frobenius Norm LLC 2026-11-26
; Settings-Lamb.wrover-bench.scm -- pre-heap config for the WROVER's BENCHMARK variants
; (-noradio, -perf).  Staged as Settings-Lamb.scm; see runtime-defaults/Settings-Lamb.scm for
; every key.
;
; THIS BOARD IS A BENCHMARK REFERENCE BOARD: it runs the benchmark tiers, and no camera, vision
; codec or radio.  So it needs none of the early PSRAM the sibling `Settings-Lamb.wrover.scm`
; describes, and its geometry is the perf leg's own.  [B1146]
;
; NO GEOMETRY KEY HERE, deliberately.  There is one heap: block 0 takes its default 32,768 cells,
; the pool expands in 4,096-cell blocks while the live set still needs them, and what remains is
; payload's [P319].  A later boot may show FEWER cells in block 0 and that is correct -- the
; persisted live set right-sizes it (`pool right-sized from the persisted live set: N -> M cells`).
; A pin the allocator has to rescue is worse than the figure that allocates; see
; `Settings-Lamb.4wd.scm`.
;
; THE SMALL-INTEGER CACHE STAYS IN INTERNAL RAM HERE (`sint_in_iram` default 1), which is the
; right call for this task and the wrong one for a camera board: every arithmetic result in
; [-2048 .. 4096] reads it, and the benchmark tiers are what this board exists to time.  Native
; code still has ample EXEC/IRAM here.  A task that needs the contiguous internal block instead
; sets the key to 0; see runtime-defaults/Settings-Lamb.scm.
((va_list_max . 8192))
