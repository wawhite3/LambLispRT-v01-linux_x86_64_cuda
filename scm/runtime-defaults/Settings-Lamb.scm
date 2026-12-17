; Settings-Lamb.scm -- pre-heap GC config (read by the C++ pre-reader before the heap exists).
; Shipped as a runtime default so it ALWAYS exists on the FS (no "failed to open" at boot);
; the GC may rewrite it. Reboot required to apply cell_block_size, which is ABSENT HERE on
; purpose: with no explicit value the VM sizes block 0 from the memory the part reports, in whole
; extension_block_size units.  A value pins the initial block instead.
;
; DO NOT PUT A PER-TARGET VALUE IN THIS FILE -- IT IS SHARED BY EVERY TARGET ([B1030]).  The C++
; pre-reader opens exactly ONE filename (LAMB_SETTINGS_PATH = "/Settings-Lamb.scm").  To give a
; target its own values, stage a different SOURCE file to this NAME from that target's manifest,
; the same `file: SRC -> DEST` idiom Settings-env uses --
;     file: runtime-defaults/Settings-Lamb.4wd.scm -> Settings-Lamb.scm
; Settings-env.scm CANNOT carry these keys: it is read by Scheme, long after the pool is built at
; ~200 ms.  Worked example: Settings-Lamb.4wd.scm.
;
; MEMORY IS NOT PARTITIONED.  There is ONE heap: block 0 is taken from it and everything still free
; serves payloads AND expansion blocks.  So THE ONLY ADJUSTMENTS ARE TO THE CELL POPULATION --
; cell_block_size, max_cell_blocks, extension_block_size -- and the payload heap is what is left.
; A key the pre-reader does not know is reported and dropped at the next rewrite.  [P319]
;
; INTERNAL RAM IS NOT PART OF THAT ONE HEAP.  The heap above is the part's PSRAM.  Native code (NCG) and DMA-capable buffers can live ONLY in internal
; RAM, where the VM keeps a small resident set from boot and the NCG exec pool claims LAST, out of
; whatever is left -- so the keys below, not the pool size, decide how much executable space a
; board has.
;
; THE CELL HEAP COSTS NO INTERNAL RAM.  Cell blocks are PSRAM.  Growing the pool does not take
; space from native code, and shrinking it to make room for native code buys nothing.
;
; sint_in_iram -- 1 (the default) places the small-integer cache in internal RAM: 6,145 cells,
;   the hottest permanently-resident structure in the VM, read by every arithmetic result in
;   [-2048 .. 4096].  0 places it in the payload heap instead, which frees its internal RAM and
;   enlarges the LARGEST CONTIGUOUS internal block.  Watch the contiguous figure, not the total:
;   an exec allocation and the radio's 48 KB boot reserve each need one unbroken block.  The boot
;   log states the outcome -- `sint_cache: [...] 6145 cells in INTERNAL`, or `in PSRAM`.
;
; THE CHOICE IS PER TASK, AND IT IS A CONFIGURATION, NOT A DEFECT.  A target that runs benchmarks
; or arithmetic-heavy Scheme keeps the cache internal and pays nothing for it.  A target that must
; hold native code, a camera frame and a radio at once is short of CONTIGUOUS internal RAM, and
; this key returns the largest single block available to it.  Say which in that task's own
; settings file rather than inheriting it: the default is right for one of those tasks and wrong
; for the other.  rootstack_in_iram, markstack_in_iram (the GC mark stacks, ~3 KB), rootstack_init,
; markstack_init and ncg_frame_pool_size are the knobs on the rest of the resident set.
;
; THE COLLECTOR PACES ITSELF AND HAS NO SETTING FOR IT.  The pool grows to what the collector needs,
;   and when it cannot grow the quanta rise until a cycle fits the pool there is.  To return dead
;   payload sooner, give the sweep less to cross -- `cell_block_size`.  [P319]
;
; THE GC REWRITES THIS FILE IN FULL (on the first heap expansion), preserving every key it finds.
; [B417]
;
; va_list_max -- cap on ONE formatted log/error message; longer text is TRUNCATED, not an error.
;   Clamped on load to [1024, 65536].  The ceiling is autobuf_t's own limit, past which the
;   formatter would RAISE while formatting -- i.e. throw while building the message the throw
;   needs.  Raise this if diagnostics are being clipped; it costs one buffer, grown on demand.
((va_list_max . 8192))
