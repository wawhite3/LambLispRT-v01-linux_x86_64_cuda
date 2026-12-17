; Settings-Lamb.portenta-iram.scm -- pre-heap GC config for the Portenta H7 with no SDRAM
; (portenta-h7-iram).  Staged as Settings-Lamb.scm by the target's manifest.  Keys are documented
; in Settings-Lamb.scm.  [P335]
;;; Copyright 2026 by Frobenius Norm LLC 2026-12-13 19:40:00
;
; The part has three RAM regions the VM uses: AXI SRAM (the one system heap, which also holds every
; string, vector, bignum and compiled procedure), D2 SRAM1+2 (256 KB) and DTCM (128 KB).  The cell
; pool may take D2 and DTCM; whatever it takes from AXI is taken from the payloads.
;
; cell_block_size 20480 -- 240 KB at 12 bytes a cell, so block 0 fits in D2, which gives no more
;   than about 250 KB in one piece.  A block 0 that D2 cannot give comes from AXI instead, out of
;   the payloads' memory; the default 32,768 cells (384 KB) does that.
; extension_block_size 5120, max_cell_blocks 3 -- block 0 plus two 5,120-cell blocks (120 KB),
;   which DTCM holds.  Block 0 must be a whole number of expansion blocks.  30,720 cells in all,
;   above the 29,696 the resident controller needs (P335 milestone 3(b)).
; `gc_continuous` IS DELETED (owner, 2026-12-16).  It was 1 here because 30,720 cells is close to
;   the resident controller's floor and the collector paced normally ran that program out of cells.
;   `max_cell_blocks 3` means the pool IS at its cap, so this is the case the gc-quanta fallback is
;   for: it raises the budget until `yuasa_N` fits the 30,720 cells there are.  THAT PATH, NOT A
;   PINNED THRESHOLD, is what keeps the promise -- verify on the part before trusting it.  [B1339]
((va_list_max . 8192) (cell_block_size . 20480) (extension_block_size . 5120) (max_cell_blocks . 3))
