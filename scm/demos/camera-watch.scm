;;; camera-watch.scm -- watch several cameras at once and report what each one sees.
;;; Copyright 2026 by Frobenius Norm LLC 2026-12-16 19:50:00
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; Camera boards connect over TCP and send JPEG pictures; this recognises them and replies.
;;;
;;;   (load "camera-watch.scm")
;;;   (camera-watch-run "/path/to/detector.engine")    ; serve until (node-serve-stop!)
;;;   (camera-watch-status)                            ; one list per camera, at any time
;;;
;;; THE WIRE FORMAT is the one in llip-vision.scm, so any board that can send to vision-server.scm
;;; can send here.  A camera may first name itself:
;;;   camera  -> (vision-camera "porch")               optional, once per connection
;;;   camera  -> (vision-frame SEQ LEN jpeg) and then LEN bytes
;;;   this    -> (vision-id GROUP "name" CONFIDENCE X Y W H)   one per thing seen
;;;   this    -> (vision-ack SEQ LEN)                  for every picture, recognised or skipped
;;;
;;; NOTHING HERE WAITS FOR A CAMERA.  Each pass takes only the bytes that have arrived, so a camera
;;; that stalls halfway through a picture does not hold up the others.  Only the newest complete
;;; picture of each camera is kept, and each pass recognises at most one, the cameras taking turns.
;;;
;;; SELECTED PICTURES ARE KEPT when `camera_keep_dir` names a directory: one when something newly
;;; appears, and one the recogniser was unsure about, at most once per `camera_unsure_ms`.  The
;;; oldest are deleted once the directory holds more than `camera_keep_mb`.
;;;
;;; THE PORT HAS NO PASSWORD.  Anything that can reach it can send pictures, so use it on a network
;;; you control.

(define (cw-cam-port)      (setting 'camera_port 8082))
(define (cw-max-cameras)   (setting 'camera_max 8))
(define (cw-max-bytes)     (setting 'camera_max_bytes 2000000))    ;;;!< a longer picture is refused
(define (cw-idle-ms)       (setting 'camera_idle_ms 15000))        ;;;!< silence before it is dropped
(define (cw-min-conf)      (setting 'camera_min_conf 40))          ;;;!< percent; below this is "unsure"
(define (cw-clear-ms)      (setting 'camera_clear_ms 6000))        ;;;!< unseen this long = it has left
(define (cw-unsure-ms)     (setting 'camera_unsure_ms 60000))
(define (cw-keep-dir)      (setting 'camera_keep_dir #f))
(define (cw-keep-bytes)    (* 1000000 (setting 'camera_keep_mb 500)))

;;; --- one record per camera NAME: its totals outlive a reconnection --------------------------
(define cw-records '())                 ;;;!< alist name -> record

(define cw-r-received   0)              ;;;!< complete pictures
(define cw-r-recognised 1)
(define cw-r-skipped    2)              ;;;!< replaced by a newer one, or lost with its connection
(define cw-r-failed     3)              ;;;!< the recogniser raised an error
(define cw-r-connects   4)
(define cw-r-last-ms    5)              ;;;!< millis of the newest picture, or #f
(define cw-r-last-seen  6)              ;;;!< newest (GROUP NAME CONFIDENCE X Y W H), or #f
(define cw-r-present    7)              ;;;!< alist GROUP -> millis last seen
(define cw-r-arrivals   8)
(define cw-r-unsure-ms  9)              ;;;!< millis of the last unsure picture kept, or #f
(define cw-r-kept      10)

(define (cw-new-record) (vector 0 0 0 0 0 #f #f '() 0 #f 0))

(define (cw-record name)
  (let ((p (assoc name cw-records)))
    (if p (cdr p)
        (let ((r (cw-new-record)))
          (set! cw-records (append cw-records (list (cons name r))))
          r))))

(define (cw-add! r i) (vector-set! r i (+ 1 (vector-ref r i))))

;;; --- one slot per CONNECTION -----------------------------------------------------------------
(define cw-slots '())

(define cw-s-conn  0)
(define cw-s-name  1)                   ;;;!< #f until the camera names itself or sends a picture
(define cw-s-line  2)                   ;;;!< bytes of an unfinished header line, newest first
(define cw-s-nline 3)
(define cw-s-body  4)                   ;;;!< the picture being received, or #f between pictures
(define cw-s-got   5)
(define cw-s-seq   6)
(define cw-s-ready 7)                   ;;;!< newest complete picture not yet recognised: (SEQ . BYTES)
(define cw-s-heard 8)                   ;;;!< millis of the last byte

(define (cw-new-slot conn) (vector conn #f '() 0 #f 0 0 #f (millis)))
(define (cw-slot-record s) (cw-record (vector-ref s cw-s-name)))

(define cw-refused 0)                   ;;;!< connections turned away because camera_max was reached
(define cw-last-drop #f)                ;;;!< (NAME REASON) of the most recent disconnection

(define (cw-drop! s why)
  (if (vector-ref s cw-s-ready)
      (begin (cw-add! (cw-slot-record s) cw-r-skipped)
             (vector-set! s cw-s-ready #f)))
  (set! cw-slots (let loop ((l cw-slots))
                   (cond ((null? l) '()) ((eq? s (car l)) (cdr l)) (else (cons (car l) (loop (cdr l)))))))
  (set! cw-last-drop (list (vector-ref s cw-s-name) why))
  (guard (e (#t #f)) (close-port (vector-ref s cw-s-conn)))
  (syslog "camera-watch: ~a disconnected (~a)\n" (or (vector-ref s cw-s-name) "camera") why))

;;; A name goes into file names and onto a status board, so keep letters, digits, - and _ only.
(define (cw-clean-name str)
  (let loop ((l (string->list str)) (n 0) (acc '()))
    (if (or (null? l) (>= n 32))
        (if (null? acc) "camera" (list->string (reverse acc)))
        (let* ((c (car l)) (i (char->integer c)))
          (if (or (<= 48 i 57) (<= 65 i 90) (<= 97 i 122) (= i 45) (= i 95))
              (loop (cdr l) (+ n 1) (cons c acc))
              (loop (cdr l) n acc))))))

(define (cw-name-in-use name)
  (let loop ((l cw-slots))
    (cond ((null? l) #f) ((equal? name (vector-ref (car l) cw-s-name)) (car l)) (else (loop (cdr l))))))

;;; A camera that lost its link comes back while the old connection still looks open, so a second
;;; connection under the same name replaces the first.
(define (cw-set-name! s name)
  (let ((old (cw-name-in-use name)))
    (if (and old (not (eq? old s))) (cw-drop! old 'replaced))
    (vector-set! s cw-s-name name)
    (cw-add! (cw-record name) cw-r-connects)
    (syslog "camera-watch: ~a connected\n" name)))

(define (cw-need-name! s)
  (if (not (vector-ref s cw-s-name))
      (let loop ((n 1))
        (let ((name (string-append "camera-" (number->string n))))
          (if (cw-name-in-use name) (loop (+ n 1)) (cw-set-name! s name))))))

;;; --- replies ---------------------------------------------------------------------------------
;;; -> #t, or #f when the camera can no longer be written to
(define (cw-reply! s seq nbytes hits)
  (let ((conn (vector-ref s cw-s-conn)))
    (guard (e (#t #f))
      (for-each (lambda (h) (write (cons 'vision-id h) conn) (write-string "\n" conn)) hits)
      (write (list 'vision-ack seq nbytes) conn)
      (write-string "\n" conn)
      (flush-output-port conn)
      #t)))

;;; --- receiving -------------------------------------------------------------------------------
(define cw-byte (make-bytevector 1 0))
(define cw-line-max 256)

(define (cw-picture-done! s)
  (let ((r (cw-slot-record s)) (old (vector-ref s cw-s-ready)) (bv (vector-ref s cw-s-body)))
    (cw-add! r cw-r-received)
    (vector-set! r cw-r-last-ms (millis))
    (vector-set! s cw-s-ready (cons (vector-ref s cw-s-seq) bv))
    (vector-set! s cw-s-body #f)
    ;; The picture this one replaces is acknowledged too: silence reads as a dead link.
    (if old
        (begin (cw-add! r cw-r-skipped)
               (cw-reply! s (car old) (bytevector-length (cdr old)) '()))
        #t)))

;;; -> #f to go on reading, or a symbol saying why the connection must end
(define (cw-header! s)
  (let* ((line (list->string (map integer->char (reverse (vector-ref s cw-s-line)))))
         (h    (guard (e (#t #f)) (read (open-input-string line)))))
    (vector-set! s cw-s-line '())
    (vector-set! s cw-s-nline 0)
    (cond
      ((not (and (pair? h) (list? h))) #f)
      ((and (eq? 'vision-camera (car h)) (= 2 (length h)) (string? (cadr h)))
       (cw-set-name! s (cw-clean-name (cadr h))) #f)
      ((and (eq? 'vision-frame (car h)) (= 4 (length h)))
       (let ((seq (cadr h)) (len (caddr h)))
         (cond
           ((not (and (integer? seq) (exact? seq) (integer? len) (exact? len))) 'bad-header)
           ((or (< len 1) (> len (cw-max-bytes))) 'bad-length)
           (else (cw-need-name! s)
                 (vector-set! s cw-s-seq seq)
                 (vector-set! s cw-s-got 0)
                 (vector-set! s cw-s-body (make-bytevector len 0))
                 #f))))
      (else #f))))                      ;;; telemetry, or a line for someone else

;;; Nothing arrived.  A connection that is readable and yet gives no byte has been closed.
(define (cw-closed? conn) (and (u8-ready? conn) (eof-object? (peek-u8 conn))))

;;; Take what has arrived, up to one complete picture.  -> #f, or why the connection must end
(define (cw-receive! s)
  (let ((conn (vector-ref s cw-s-conn)))
    (let loop ()
      (let ((body (vector-ref s cw-s-body)))
        (if body
            (let* ((got (vector-ref s cw-s-got))
                   (n   (read-bytevector-avail! body got (- (bytevector-length body) got) conn)))
              (cond
                ((zero? n) (if (cw-closed? conn) 'closed #f))
                (else
                 (vector-set! s cw-s-heard (millis))
                 (vector-set! s cw-s-got (+ got n))
                 (cond ((< (+ got n) (bytevector-length body)) (loop))
                       ((cw-picture-done! s) #f)
                       (else 'write-failed)))))
            (if (zero? (read-bytevector-avail! cw-byte 0 1 conn))
                (if (cw-closed? conn) 'closed #f)
                (let ((b (bytevector-u8-ref cw-byte 0)))
                  (vector-set! s cw-s-heard (millis))
                  (cond
                    ((= b 10) (or (cw-header! s) (loop)))
                    ((>= (vector-ref s cw-s-nline) cw-line-max) 'not-a-camera)
                    (else (vector-set! s cw-s-line (cons b (vector-ref s cw-s-line)))
                          (vector-set! s cw-s-nline (+ 1 (vector-ref s cw-s-nline)))
                          (loop))))))))))

;;; --- keeping selected pictures ---------------------------------------------------------------
(define cw-kept '())                    ;;;!< (FILE . BYTES), oldest first
(define cw-kept-bytes 0)

(define (cw-path file) (string-append (cw-keep-dir) "/" file))

(define (cw-picture-file? f)
  (let ((n (string-length f))) (and (> n 4) (equal? ".jpg" (substring f (- n 4) n)))))

;;; File names begin with the time, so name order is age order.
(define (cw-insert f l)
  (if (or (null? l) (string<? (car f) (car (car l)))) (cons f l) (cons (car l) (cw-insert f (cdr l)))))

(define (cw-trim!)
  (let loop ()
    (if (and (pair? cw-kept) (> cw-kept-bytes (cw-keep-bytes)))
        (let ((f (car cw-kept)))
          (set! cw-kept (cdr cw-kept))
          (set! cw-kept-bytes (- cw-kept-bytes (cdr f)))
          (guard (e (#t #f)) (delete-file (cw-path (car f))))
          (guard (e (#t #f))
            (delete-file (cw-path (string-append (substring (car f) 0 (- (string-length (car f)) 4)) ".txt"))))
          (loop)))))

(define (cw-keep-init!)
  (set! cw-kept '())
  (set! cw-kept-bytes 0)
  (if (cw-keep-dir)
      (begin
        (make-directory (cw-keep-dir))
        (for-each (lambda (f)
                    (if (cw-picture-file? f)
                        (let ((n (file-size (cw-path f))))
                          (set! cw-kept (cw-insert (cons f n) cw-kept))
                          (set! cw-kept-bytes (+ cw-kept-bytes n)))))
                  (directory-list (cw-keep-dir)))
        (cw-trim!))))

;;; The picture, and beside it a .txt holding (CAMERA SECONDS WHY HITS).
(define (cw-keep! name r why seq bv hits)
  (if (cw-keep-dir)
      (guard (e (#t (warn "camera-watch: could not keep a picture from ~a\n" name) #f))
        (let* ((now  (exact (floor (current-second))))
               (base (string-append (number->string now) "-" name "-" (number->string seq)))
               (file (string-append base ".jpg")))
          (let ((p (open-binary-output-file (cw-path file))))
            (write-bytevector bv p) (close-port p))
          (let ((p (open-output-file (cw-path (string-append base ".txt")))))
            (write (list name now why hits) p) (newline p) (close-port p))
          (set! cw-kept (append cw-kept (list (cons file (bytevector-length bv)))))
          (set! cw-kept-bytes (+ cw-kept-bytes (bytevector-length bv)))
          (cw-add! r cw-r-kept)
          (cw-trim!)
          #t))))

;;; --- deciding what a recognition means ---------------------------------------------------------
(define (cw-conf h) (if (and (pair? h) (pair? (cdr h)) (pair? (cddr h))) (caddr h) 0))

(define (cw-note! name r seq bv hits)
  (let ((now (millis)) (arrived #f) (unsure #f))
    (vector-set! r cw-r-present
      (let loop ((l (vector-ref r cw-r-present)))
        (cond ((null? l) '())
              ((> (- now (cdr (car l))) (cw-clear-ms)) (loop (cdr l)))
              (else (cons (car l) (loop (cdr l)))))))
    (for-each
      (lambda (h)
        (if (< (cw-conf h) (cw-min-conf))
            (set! unsure #t)
            (let ((p (assq (car h) (vector-ref r cw-r-present))))
              (vector-set! r cw-r-last-seen h)
              (if p (set-cdr! p now)
                  (begin
                    (set! arrived #t)
                    (cw-add! r cw-r-arrivals)
                    (syslog "camera-watch: ~a sees ~a\n" name h)
                    (vector-set! r cw-r-present (cons (cons (car h) now) (vector-ref r cw-r-present))))))))
      hits)
    (cond
      (arrived (cw-keep! name r 'arrived seq bv hits))
      ((and unsure (or (not (vector-ref r cw-r-unsure-ms))
                       (>= (- now (vector-ref r cw-r-unsure-ms)) (cw-unsure-ms))))
       (vector-set! r cw-r-unsure-ms now)
       (cw-keep! name r 'unsure seq bv hits)))))

;;; --- the pass ----------------------------------------------------------------------------------
(define cw-listener  #f)
(define cw-recognise #f)                ;;;!< (lambda (BYTES) HITS)

(define (cw-accept!)
  (let ((conn (server-accept cw-listener)))
    (if conn
        (if (>= (length cw-slots) (cw-max-cameras))
            (begin (set! cw-refused (+ cw-refused 1))
                   (guard (e (#t #f)) (close-port conn)))
            (set! cw-slots (append cw-slots (list (cw-new-slot conn))))))))

(define (cw-service! s)
  (let ((why (guard (e (#t 'read-failed)) (cw-receive! s))))
    (cond (why (cw-drop! s why))
          ((> (- (millis) (vector-ref s cw-s-heard)) (cw-idle-ms)) (cw-drop! s 'silent)))))

;;; The first slot with a picture waiting is served, then moves to the back of the list.
(define (cw-recognise-one!)
  (let ((s (let loop ((l cw-slots))
             (cond ((null? l) #f) ((vector-ref (car l) cw-s-ready) (car l)) (else (loop (cdr l)))))))
    (if s
        (let* ((pic (vector-ref s cw-s-ready)) (seq (car pic)) (bv (cdr pic))
               (name (vector-ref s cw-s-name)) (r (cw-slot-record s)))
          (vector-set! s cw-s-ready #f)
          (set! cw-slots (append (let loop ((l cw-slots))
                                   (cond ((null? l) '()) ((eq? s (car l)) (loop (cdr l)))
                                         (else (cons (car l) (loop (cdr l))))))
                                 (list s)))
          (let ((hits (guard (e (#t #f)) (cw-recognise bv))))
            (if hits
                (begin (cw-add! r cw-r-recognised) (cw-note! name r seq bv hits))
                (cw-add! r cw-r-failed))
            (if (not (cw-reply! s seq (bytevector-length bv) (or hits '())))
                (cw-drop! s 'write-failed)))
          #t)
        #f)))

;;; (camera-watch-tick!) -- one pass.  Returns #t if it recognised a picture.
(define (camera-watch-tick!)
  (if cw-listener
      (begin
        (cw-accept!)
        ;; Serving one camera can drop another (cw-set-name!), so ask again before each.
        (for-each (lambda (s) (if (memq s cw-slots) (cw-service! s))) cw-slots)
        (cw-recognise-one!))
      #f))

;;; (camera-watch-start! PORT RECOGNISE) -- RECOGNISE takes a JPEG bytevector and returns a list of
;;; (GROUP NAME CONFIDENCE X Y W H).  -> #t, or #f if the port could not be opened.
(define (camera-watch-start! port recognise)
  (cw-keep-init!)
  (set! cw-recognise recognise)
  (set! cw-listener (open-tcp-server-port port))
  (if cw-listener (syslog "camera-watch: listening on ~a\n" port)
      (warn "camera-watch: cannot listen on ~a\n" port))
  (if cw-listener #t #f))

(define (camera-watch-stop!)
  (for-each (lambda (s) (cw-drop! s 'stopped)) cw-slots)
  (if cw-listener (guard (e (#t #f)) (close-port cw-listener)))
  (set! cw-listener #f)
  #t)

;;; (camera-watch-status) -> a list per camera, connected or not:
;;;   (NAME connected ?  received N  recognised N  skipped N  failed N  arrivals N  kept N
;;;         connects N  age-ms MS-or-#f  present (GROUP ...)  last HIT-or-#f)
;;; received = recognised + skipped + failed, plus one while a picture waits.
(define (camera-watch-status)
  (map (lambda (p)
         (let* ((r (cdr p)) (v (lambda (i) (vector-ref r i))))
           (list (car p)
                 'connected  (if (cw-name-in-use (car p)) #t #f)
                 'received   (v cw-r-received)
                 'recognised (v cw-r-recognised)
                 'skipped    (v cw-r-skipped)
                 'failed     (v cw-r-failed)
                 'arrivals   (v cw-r-arrivals)
                 'kept       (v cw-r-kept)
                 'connects   (v cw-r-connects)
                 'age-ms     (if (v cw-r-last-ms) (- (millis) (v cw-r-last-ms)) #f)
                 'present    (map car (v cw-r-present))
                 'last       (v cw-r-last-seen))))
       cw-records))

;;; (camera-watch-run ENGINE [CONF]) -- load the detector and serve, answering status requests on
;;; the node's LLIP port too.  Runs until (node-serve-stop!).  A pass that recognises a picture takes
;;; about 100 ms, so the node's target and deadline are raised unless the settings give them.
(define (camera-watch-run engine . conf-arg)
  (if (not (defined? 'vision-detect))
      (error "camera-watch: this build cannot recognise pictures -- it needs a TensorRT target"))
  (if (not (defined? 'node-serve)) (load "node-serve.scm" 0))
  (if (not (assq 'node_serve_target_ms Settings))
      (set! Settings (cons (cons 'node_serve_target_ms 150) Settings)))
  (if (not (assq 'node_serve_deadline_ms Settings))
      (set! Settings (cons (cons 'node_serve_deadline_ms 500) Settings)))
  (let ((conf (if (pair? conf-arg) (car conf-arg) 0.25)))
    (vision-engine-load! engine)
    (if (camera-watch-start! (cw-cam-port) (lambda (bv) (vision-detect bv conf)))
        (begin
          (node-serve (setting 'llip_port 8080) camera-watch-tick!)
          (camera-watch-stop!))
        #f)))

