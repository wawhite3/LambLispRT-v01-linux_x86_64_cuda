; Settings-Lamb.scm -- pre-heap GC config (read by the C++ pre-reader before the heap exists).
; Shipped as a runtime default so it ALWAYS exists on the FS (no "failed to open" at boot);
; the GC may rewrite it. Reboot required to apply cell_block_size, which is ABSENT HERE on
; purpose: with no explicit value the VM sizes the pool from ALL the memory the payload heap and
; the system share leave, in whole extension_block_size units.  A value pins the initial block
; instead.
;
; DO NOT PUT A PER-TARGET VALUE IN THIS FILE -- IT IS SHARED BY EVERY TARGET ([B1030]).  The C++
; pre-reader opens exactly ONE filename (LAMB_SETTINGS_PATH = "/Settings-Lamb.scm").  To give a
; target its own values, stage a different SOURCE file to this NAME from that target's manifest,
; the same `file: SRC -> DEST` idiom Settings-env uses --
;     file: runtime-defaults/Settings-Lamb.4wd.scm -> Settings-Lamb.scm
; Settings-env.scm CANNOT carry these keys: it is read by Scheme, long after the pool is built at
; ~200 ms.  Worked example: Settings-Lamb.4wd.scm.
;
; MEMORY IS PARTITIONED AT BOOT into three shares: the PAYLOAD HEAP, the SYSTEM SHARE, and the
; CELL HEAP, which gets what remains and grows into it on demand.  [P319]
;
; payload_heap_pct -- PERCENT of the part's memory carved at boot as the payload heap: strings,
;   bytevectors, vectors, bignum digits and compiled code.  DEFAULT 60.  Clamped on load to
;   [1, 90].  Nothing else allocates from it.  A full payload heap is a CONFIGURATION ERROR: the VM
;   logs "PAYLOAD HEAP FULL", collects, retries, and raises if that is not enough.  Size it from
;   the high-water figure in (Platform.payload-heap) measured under the application's real load.
;
; payload_heap_bytes -- the same share stated ABSOLUTELY.  Wins over payload_heap_pct when > 0;
;   capped at use to 90%.
;
; pool_reserve_pct -- PERCENT of the part's memory left to the SYSTEM: what the platform and its
;   drivers allocate for themselves (network buffers, a camera frame, a display buffer).  The cell
;   heap stops expanding when another block would leave less than this.  DEFAULT 10.  Clamped on
;   load to [1, 90].  The right value is a property of the APPLICATION, not the chip.  [B1030]
;
; pool_reserve_bytes -- the system share stated ABSOLUTELY.  Wins over pool_reserve_pct when > 0;
;   0 (the default) means use the percent.  Capped at use to 90%.  A zero share cannot be said in
;   bytes (0 is the unset test); the nearest is (pool_reserve_pct . 1).
;
; INTERNAL RAM IS A FOURTH SHARE AND THE PARTITION ABOVE DOES NOT DIVIDE IT.  The three shares
; divide the part's PSRAM.  Native code (NCG) and DMA-capable buffers can live ONLY in internal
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
; gc_continuous -- 1 = collect CONTINUOUSLY: a new cycle starts the moment the previous one ends,
;   so the collector is never idle and every allocation does a bounded quantum of work.  For a
;   payload-heavy program (strings, vectors, bignums) this returns dead payload every cycle
;   instead of letting it pile up between cycles, which is what makes a payload allocation wait.
;   Costs more total collector time; bounds the worst pause.  DEFAULT 0: a cycle starts only when
;   free cells fall to the start threshold.  Requires a reboot.
;
; THE GC REWRITES THIS FILE IN FULL (on the first heap expansion), preserving every key it finds.
; [B417]
;
; va_list_max -- cap on ONE formatted log/error message; longer text is TRUNCATED, not an error.
;   Clamped on load to [1024, 65536].  The ceiling is autobuf_t's own limit, past which the
;   formatter would RAISE while formatting -- i.e. throw while building the message the throw
;   needs.  Raise this if diagnostics are being clipped; it costs one buffer, grown on demand.
((va_list_max . 8192))
