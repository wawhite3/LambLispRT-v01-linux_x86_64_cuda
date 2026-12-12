;;; Copyright 2026 by Frobenius Norm LLC 2026-11-26
; Settings-Lamb.wrover-bench.scm -- pre-heap config for the WROVER's BENCHMARK variants
; (-noradio, -perf).  Staged as Settings-Lamb.scm; see runtime-defaults/Settings-Lamb.scm for
; every key.
;
; THIS BOARD IS A BENCHMARK REFERENCE BOARD: it runs the benchmark tiers.  It does NOT run the
; camera + vision + Wi-Fi application that the sibling `Settings-Lamb.wrover.scm` reserves 1.5 MB of
; system share for -- and on a 4 MB part that share, beside the payload heap's compiled-in 60%
; default, leaves less than one 8,192-cell block for the cell heap.  The runtime is then dead: it
; reaches `LL=>` and cannot evaluate, because evaluating needs a cell.  [B1146]
;
; THE GEOMETRY IS THE BENCHMARK HARNESS'S OWN, so a bare flash and a measured run partition memory
; the same way: a payload heap of min(2 MB, 40% of PSRAM) = 1,677,721 B on this part and 524,288 B
; of system share; the cell heap takes the rest.  A later boot shows FEWER cells in block 0 and that
; is correct: the persisted live set right-sizes block 0 (`pool right-sized from the persisted live
; set: N -> M cells`) and the remainder stays available for heap objects and for expansion.  CHANGE
; BOTH OR NEITHER, together with the harness, so the shipped default and every recorded figure on
; this board share one split.
;
; NO `cell_block_size` PIN HERE, deliberately.  The default rule (all memory less the shares) has
; room to work and reduces the initial block to the largest that leaves the reserve, which it
; reports as `initial block reduced N -> M cells`.  A pin the allocator has to rescue is worse than
; the figure that allocates; see `Settings-Lamb.4wd.scm`.
;
; THE SMALL-INTEGER CACHE STAYS IN INTERNAL RAM HERE (`sint_in_iram` default 1), which is the
; right call for this task and the wrong one for a camera board: every arithmetic result in
; [-2048 .. 4096] reads it, and the benchmark tiers are what this board exists to time.  Native
; code still has ample EXEC/IRAM here.  A task that needs the contiguous internal block instead
; sets the key to 0; see runtime-defaults/Settings-Lamb.scm.
((va_list_max . 8192)
 (payload_heap_bytes . 1677721)
 (pool_reserve_bytes . 524288))
