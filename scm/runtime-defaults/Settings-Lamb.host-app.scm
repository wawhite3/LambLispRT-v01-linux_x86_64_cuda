;;; Copyright 2026 by Frobenius Norm LLC 2026-12-10 16:05:00
;;; Settings-Lamb.host-app.scm -- boot settings for an APPLICATION on a Linux host (x86-64, aarch64).
;;;
;;; The default Settings-Lamb.scm sizes the cell heap like the embedded parts, which is what a
;;; correctness run wants: it exercises the collector under the same pressure a board sees.  An
;;; application on a host has gigabytes, and at that sizing it spends much of its time collecting
;;; once it holds a few hundred thousand live cells.  This file starts the cell heap at 2,097,152
;;; cells instead; expansion and every other setting are unchanged.
;;;
;;; Use it in place of Settings-Lamb.scm on the host's file system.

((va_list_max . 8192)
 (cell_block_size . 2097152))
