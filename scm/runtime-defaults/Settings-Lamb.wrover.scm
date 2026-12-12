;;; Copyright 2026 by Frobenius Norm LLC 2026-11-01
; Settings-Lamb.wrover.scm -- pre-heap GC config for the Freenove WROVER (and its -noradio / -sd
; variants, which extend that manifest).  Staged as Settings-Lamb.scm; see that file for every key.
;
; pool_reserve_bytes 1.5 MB -- the SYSTEM share: with this board's camera + vision config
; (Settings-env.watcher) boot alone uses ~1 MB of PSRAM outside the VM's heaps.  [B1041] [P319]
;
; THE PAYLOAD LINE IS REQUIRED.  Without it the payload heap takes its compiled-in 60% default,
; and 60% + 37.5% of a 4 MB part is committed before the cell heap is asked for anything -- less
; than one 8,192-cell block, so the runtime reaches `LL=>` and cannot evaluate.  1 MB matches
; `Settings-Lamb.4wd.scm`, which carries the same system share for the same camera + vision
; application on the same part class.  Read `(Platform.payload-heap)`'s high-water under the full
; application before trusting it.  [B1146]
;
; THIS FILE IS THE APPLICATION TASK'S.  The benchmark variants (-noradio, -perf) stage
; `Settings-Lamb.wrover-bench.scm` instead: they run no camera, no vision codec and no radio, so
; they do not pay this file's system share, and their geometry is the perf leg's own.
;
; CONTIGUOUS INTERNAL RAM IS THIS TASK'S TIGHT SHARE, NOT THE CELL HEAP.  A camera frame, the
; radio's 48 KB boot reserve and any native code all want internal RAM, and the pool above does
; not compete with them -- cell blocks are PSRAM.  If native code or a driver runs short here,
; `sint_in_iram . 0` is the one key that returns a large contiguous block, at the cost of every
; in-range arithmetic result reading the cache from PSRAM.  See runtime-defaults/Settings-Lamb.scm.
((va_list_max . 8192)
 (payload_heap_bytes . 1048576)
 (pool_reserve_bytes . 1572864))
