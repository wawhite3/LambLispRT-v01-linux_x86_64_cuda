;;; Copyright 2026 by Frobenius Norm LLC 2026-10-31
; Settings-Lamb.b773.scm -- the [B773] reproduction geometry, as a PIN.
;
; Staged to Settings-Lamb.scm from a target manifest, the idiom Settings-Lamb.4wd.scm uses:
;     file: runtime-defaults/Settings-Lamb.b773.scm -> Settings-Lamb.scm
;
; A pin is delivered BY assemble, so regenerating the staged filesystem cannot erase it.
;
; THE GEOMETRY: one initial block of 524288 cells (gc-nblocks-warm 1).  524288 cells x 12 bytes =
; 6.3 MB, so this needs an 8 MB PSRAM part or larger.
;
; max_cell_blocks is NOT pinned here; with a 6.3 MB initial block the recorded blocks=1/1 comes
; from the block size, not from the cap.  Confirm it on the board: the arm reads back
; gc-nblocks-warm and refuses to measure if it is not 1.
((va_list_max . 8192)
 (cell_block_size . 524288))
