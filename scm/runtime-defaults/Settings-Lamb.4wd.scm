; Copyright 2026 by Frobenius Norm LLC 2026-10-31
; Settings-Lamb.scm for the Freenove 4WD Car Kit -- pre-heap GC config, read by the C++
; pre-reader (LambPreSettings::load) before the heap exists.  [B1030]
;
; WHY THIS TARGET HAS ITS OWN COPY, when every other target shares runtime-defaults/
; Settings-Lamb.scm: the pre-reader opens exactly ONE path (LAMB_SETTINGS_PATH =
; "/Settings-Lamb.scm"), so a per-target pool size can ONLY be stated by staging a
; different source file to that name.  `Settings-env.scm` is not consulted for these keys
; -- it is read by Scheme, long after the pool has been built.
;
; cell_block_size PINS the initial pool to a cell count, which is what this board needs and
; what the generic computation cannot know.  [B1024] [B1029]
;
; THIS BOARD IS AN APPLICATION RUNNER: what runs on top of the VM here is WiFi, lwIP, the camera,
; the vision codec, two listeners (TCP REPL 3141, LLIP 8080) and the bytecode for ~300
; auto-compiled procedures, and the generic sizing leaves too little for it.
;
; 131072 = 16 x 8192 IS A FIGURE THIS BOARD CAN ACTUALLY ALLOCATE.  A larger request is halved by
; the allocator's fallback [B248], so a pin it cannot meet only adds a warning and a settings file
; that disagrees with the running system.  A pin rather than a reserve percentage, because a
; percentage would make the built pool depend on how much PSRAM happens to be free at boot.
; Revisit if the application changes.  CONFIRM WITH Ncells AFTER ANY CHANGE.
; [P319] THE NON-CELL MEMORY IS NOT STATED, AND CANNOT BE: there is one heap, this pin takes
; 131,072 cells of it, and what remains serves payloads (the camera, vision codec, Wi-Fi and lwIP)
; and expansion.  Read (Platform.payload-heap)'s high-water under the full application: if it
; crowds the remainder, LOWER THE PIN -- that is the only adjustment.
((va_list_max . 8192)
 (cell_block_size . 131072))
