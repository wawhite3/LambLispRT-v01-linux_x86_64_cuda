;;; Copyright 2026 by Frobenius Norm LLC 2026-11-01
; Settings-Lamb.wrover.scm -- pre-heap GC config for the Freenove WROVER (and its -noradio / -sd
; variants, which extend that manifest).  Staged as Settings-Lamb.scm; see that file for every key.
;
; THIS BOARD'S CAMERA + VISION CONFIG (Settings-env.watcher) USES ~1 MB OF PSRAM OUTSIDE THE VM,
; and it takes it EARLY, before the cell pool asks for anything.  There is one heap and nothing is
; held back for it [P319], so the pool simply finds that much less to grow into -- which is the
; intended behaviour and needs no key.  Read `(Platform.payload-heap)`'s high-water under the full
; application; if it runs short, set `cell_block_size` below block 0's 32,768-cell default --
; the cell population is the only adjustment.
; [B1041] [B1146]
;
; THIS FILE IS THE APPLICATION TASK'S.  The benchmark variants (-noradio, -perf) stage
; `Settings-Lamb.wrover-bench.scm` instead: they run no camera, no vision codec and no radio, so
; they do not pay that early PSRAM cost, and their geometry is the perf leg's own.
;
; CONTIGUOUS INTERNAL RAM IS THIS TASK'S TIGHT RESOURCE, NOT THE CELL HEAP.  A camera frame, the
; radio's 48 KB boot reserve and any native code all want internal RAM, and the pool above does
; not compete with them -- cell blocks are PSRAM.  If native code or a driver runs short here,
; `sint_in_iram . 0` is the one key that returns a large contiguous block, at the cost of every
; in-range arithmetic result reading the cache from PSRAM.  See runtime-defaults/Settings-Lamb.scm.
((va_list_max . 8192))
