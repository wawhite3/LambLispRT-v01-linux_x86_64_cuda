;;;; node-board.scm -- a desktop window showing every LambLisp node's health, live.
;;; Copyright 2026 by Frobenius Norm LLC 2026-12-13
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; One tile per node.  Each tile shows the node's name, its worst loop tick in the last window (in
;;; milliseconds), and a colour:
;;;
;;;   green    every tick in the window met the node's target
;;;   yellow   the loop is running but needs attention; a letter says why --
;;;            T over target, G the collector had to catch up, L no network link, U clock not set
;;;   red      at least one tick missed the node's deadline (letter D)
;;;   grey     the node has not answered for 2 seconds
;;;
;;; The colour is decided BY THE NODE, from the same verdict that drives its LED, so the screen and
;;; the board cannot disagree.  Click a tile for the node's detail: its tick-time histogram since
;;; boot, a strip chart of its worst tick, and the rest of what it reports.  Click again to close.
;;;
;;; RUNNING IT (the desktop build of LambLisp, which can open a window):
;;;
;;;   (load "node-board.scm")
;;;   (node-board-run '(("bench-s3" "192.168.1.40" 8080)
;;;                     ("jetson"   "192.168.1.20" 8080)))
;;;
;;; or put the same list in the `node_board_nodes` setting and call `(node-board-run)`.  Each entry
;;; is (NAME ADDRESS PORT) or (NAME ADDRESS PORT TOKEN).  ADDRESS is a numeric IPv4 address.  The
;;; token defaults to the `node_board_token` setting, then `llip_token`.  Keep tokens in the
;;; untracked Settings-local file: an LLIP token lets its holder run any expression on that node.
;;;
;;; WHAT A NODE MUST RUN: a board answers once `llip_net` and `llip_token` are set; a Linux node
;;; runs `(node-serve)` from node-serve.scm.  Either way the node answers `(node-status)`.
;;;
;;; THE WINDOW: `node_board_width` x `node_board_height` (default 1280 x 800).  The program runs
;;; until the window is closed or `(node-board-stop!)` is called.
;;;
;;; HOW IT ASKS, AND WHY ONE SLOW NODE COSTS NOTHING: every node has one connection, and each pass
;;; of the loop takes ONE step for every node -- start a connect, see whether it finished, send
;;; `(node-status)`, or see whether the reply is in.  No step waits.  A node asked once a second
;;; that has not answered within 2 s turns grey, its connection is closed, and it is tried again
;;; after a delay that doubles up to 30 s.

(if (not (defined? 'llip-connect-tcp-start)) (load "llip-client.scm" 0))

;;; ---- constants -------------------------------------------------------------------------------

(define nb-ask-ms       1000)    ;;;!< how often each node is asked
(define nb-silent-ms    2000)    ;;;!< no answer for this long -> grey
(define nb-connect-ms   3000)    ;;;!< a connect not finished by then is abandoned
(define nb-backoff-max  30000)
(define nb-history      180)     ;;;!< worst-tick samples kept per node, for the strip chart

(define nb-green  #x1e9e4a)
(define nb-yellow #xd4a017)
(define nb-red    #xc8102e)
(define nb-grey   #x4a4f57)
(define nb-bg     #x101418)
(define nb-white  #xffffff)
(define nb-ink    #x101418)

(define nb-tile-w 220)
(define nb-tile-h 150)
(define nb-gap    12)
(define nb-top    56)            ;;;!< room for the summary line

;;; ---- one node --------------------------------------------------------------------------------
;;; A node is a vector; the accessors name the slots.

(define (nb-node name host port token)
  (let ((n (make-vector 17 #f)))
    (vector-set! n 0 name) (vector-set! n 1 host) (vector-set! n 2 port) (vector-set! n 3 token)
    (vector-set! n 4 'idle)          ;;; idle connecting ready waiting
    (vector-set! n 7 0)              ;;; next connect attempt, ms
    (vector-set! n 8 1000)           ;;; backoff, ms
    (vector-set! n 9 0)              ;;; when the request in flight was sent
    (vector-set! n 10 #f)            ;;; last good answer, ms
    (vector-set! n 11 #f)            ;;; last status plist
    (vector-set! n 12 '())           ;;; worst-tick history, newest first
    (vector-set! n 13 "not yet asked") ;;; what the tile says while grey
    (vector-set! n 16 0)             ;;; when the connect was started
    n))
(define (nb-name n)    (vector-ref n 0))
(define (nb-host n)    (vector-ref n 1))
(define (nb-port n)    (vector-ref n 2))
(define (nb-token n)   (vector-ref n 3))
(define (nb-state n)   (vector-ref n 4))
(define (nb-pc n)      (vector-ref n 5))   ;;; connect in progress
(define (nb-conn n)    (vector-ref n 6))
(define (nb-tile n)    (vector-ref n 14))  ;;; the tile's handles: #(tile name number unit letter foot)
(define (nb-status n)  (vector-ref n 11))

;;; (plist-get '(a 1 b 2) 'b) -> 2, or #f
(define (nb-get pl key)
  (cond ((or (not (pair? pl)) (not (pair? (cdr pl)))) #f)
        ((eq? (car pl) key) (cadr pl))
        (else (nb-get (cddr pl) key))))

;;; ---- colour and letter from a verdict ----------------------------------------------------------

(define (nb-colour v)
  (cond ((eq? v 'ok) nb-green)
        ((eq? v 'deadline) nb-red)
        ((memq v '(overtarget collector nolink noclock)) nb-yellow)
        (else nb-grey)))

(define (nb-letter v)
  (cond ((eq? v 'overtarget) "T") ((eq? v 'collector) "G") ((eq? v 'nolink) "L")
        ((eq? v 'noclock) "U") ((eq? v 'deadline) "D") (else "")))

;;; ---- tiles -----------------------------------------------------------------------------------

(define nb-scr #f)

(define (nb-label parent pt x y text)
  (let ((l (lv-label-create parent)))
    (lv-obj-set-style-text-font l pt)
    (lv-obj-set-pos l x y)
    (lv-label-set-text l text)
    l))

(define (nb-make-tile! n x y)
  (let ((t (lv-obj-create nb-scr)))
    (lv-obj-set-pos t x y)
    (lv-obj-set-size t nb-tile-w nb-tile-h)
    (lv-obj-set-style-radius t 10)
    (lv-obj-set-style-border t 0 nb-bg)
    (lv-obj-remove-flag t 'scrollable)
    (lv-obj-add-flag t 'clickable)
    (vector-set! n 14 (vector t
                              (nb-label t 16 0 0 (nb-name n))
                              (nb-label t 48 0 22 "--")
                              (nb-label t 16 0 52 "")
                              (nb-label t 32 150 30 "")
                              (nb-label t 14 0 98 "")))))

;;; HOW MANY TILES FIT ACROSS W PIXELS.  One formula, used for the first layout AND for every
;;; reflow, so a resized window cannot disagree with a fresh one about where tile 5 goes.
(define (nb-cols w) (max 1 (quotient (- w nb-gap) (+ nb-tile-w nb-gap))))

(define nb-last-w #f)   ;;;!< the width the tiles are currently laid out for
(define nb-last-h #f)

;;; The panel's CURRENT size, or #f where it cannot be asked.  `lcd-size` postdates this demo, so
;;; an older runtime simply never reflows rather than failing to start.
(define (nb-screen-size)
  (if (defined? 'lcd-size) (guard (e (#t #f)) (lcd-size)) #f))

;;; Place every tile for a window W wide.  Tiles KEEP THEIR SIZE -- a bigger window shows more of
;;; them per row, it does not magnify them.
(define (nb-layout! nodes w)
  (let ((cols (nb-cols w)))
    (let place ((l nodes) (i 0))
      (if (pair? l)
          (begin
            (lv-obj-set-pos (vector-ref (nb-tile (car l)) 0)
                            (+ nb-gap (* (remainder i cols) (+ nb-tile-w nb-gap)))
                            (+ nb-top (* (quotient i cols) (+ nb-tile-h nb-gap))))
            (place (cdr l) (+ i 1)))))
    (set! nb-last-w w)))

;;; Paint node N's tile from what is known about it now.
(define (nb-paint! n now)
  (let* ((h      (nb-tile n))
         (st     (nb-status n))
         (fresh? (and (vector-ref n 10) (< (- now (vector-ref n 10)) nb-silent-ms)))
         (v      (if fresh? (nb-get st 'verdict) #f))
         (bg     (if fresh? (nb-colour v) nb-grey))
         (ink    (if (= bg nb-yellow) nb-ink nb-white))
         (worst  (if fresh? (nb-get st 'worst-ms) #f))
         (num    (if (and fresh? v worst) (number->string worst) "--")))
    (lv-obj-set-style-bg-color (vector-ref h 0) bg 0)
    (do ((i 1 (+ i 1))) ((> i 5)) (lv-obj-set-style-text-color (vector-ref h i) ink))
    (lv-label-set-text (vector-ref h 2) num)
    (lv-obj-set-pos (vector-ref h 3) (+ 8 (* 29 (string-length num))) 50)
    (lv-label-set-text (vector-ref h 3) (if (and fresh? v) "ms" ""))
    (lv-label-set-text (vector-ref h 4) (if fresh? (nb-letter v) ""))
    (lv-label-set-text (vector-ref h 5)
                       (string-append (nb-host n) "   "
                                      (cond ((and fresh? (not v)) "no window yet")
                                            (fresh? "live")
                                            ((vector-ref n 10)
                                             (string-append "silent "
                                                            (number->string (quotient (- now (vector-ref n 10)) 1000))
                                                            " s"))
                                            (else (vector-ref n 13)))))))

;;; ---- the conversation with one node -------------------------------------------------------------

(define (nb-drop! n now why)
  (if (nb-pc n) (llip-connect-tcp-abandon! (nb-pc n)))
  (if (nb-conn n) (guard (e (#t #f)) (close-port (llip-port (nb-conn n)))))
  (vector-set! n 5 #f)
  (vector-set! n 6 #f)
  (vector-set! n 4 'idle)
  (vector-set! n 13 why)
  (vector-set! n 7 (+ now (vector-ref n 8)))
  (vector-set! n 8 (min nb-backoff-max (* 2 (vector-ref n 8)))))

(define (nb-answer! n now st)
  (vector-set! n 11 st)
  (vector-set! n 10 now)
  (vector-set! n 8 1000)
  (let ((w (nb-get st 'worst-ms)) (hist (vector-ref n 12)))
    (vector-set! n 12 (cons (if (and (nb-get st 'verdict) w) w #f)
                            (if (>= (length hist) nb-history) (nb-take hist (- nb-history 1)) hist)))))

;;; One step for node N.  Never waits.
(define (nb-step! n now)
  (let ((s (nb-state n)))
    (cond ((eq? s 'idle)
           (if (>= now (vector-ref n 7))
               (begin
                 (vector-set! n 5 (llip-connect-tcp-start (nb-host n) (nb-port n) (nb-token n)))
                 (vector-set! n 16 now)
                 (vector-set! n 13 "connecting")
                 (vector-set! n 4 'connecting))))
          ((eq? s 'connecting)
           (let ((c (llip-connect-tcp-step! (nb-pc n))))
             (cond (c (vector-set! n 6 c) (vector-set! n 5 #f) (vector-set! n 4 'ready))
                   ((> (- now (vector-ref n 16)) nb-connect-ms) (nb-drop! n now "no answer")))))
          ((eq? s 'ready)
           (if (or (not (vector-ref n 10)) (>= (- now (vector-ref n 9)) nb-ask-ms))
               (begin
                 (llip-eval-send (nb-conn n) '(node-status))
                 (vector-set! n 9 now)
                 (vector-set! n 4 'waiting))))
          ((eq? s 'waiting)
           (let ((st (llip-eval-recv (nb-conn n))))
             (cond (st (nb-answer! n now st) (vector-set! n 4 'ready))
                   ((> (- now (vector-ref n 9)) nb-silent-ms) (nb-drop! n now "no answer"))))))))

;;; A step that raises -- refused connect, bad token, a node without `node-status` -- closes the
;;; connection and backs off; the message is what the grey tile shows.
(define (nb-step-guarded! n now)
  (guard (e (#t (nb-drop! n now (nb-why e))))
    (nb-step! n now)))

(define (nb-contains? s pat)
  (let ((n (string-length s)) (m (string-length pat)))
    (let scan ((i 0))
      (cond ((> (+ i m) n) #f)
            ((string=? (substring s i (+ i m)) pat) #t)
            (else (scan (+ i 1)))))))

(define (nb-take l k) (if (or (null? l) (<= k 0)) '() (cons (car l) (nb-take (cdr l) (- k 1)))))

(define (nb-why e)
  (let ((m (cond ((error-object? e) (error-object-message e))
                 ((string? e) e)
                 (else "error"))))
    (cond ((not (string? m)) "error")
          ((nb-contains? m "auth") "token refused")
          ((nb-contains? m "remote") "no node-status")
          ((nb-contains? m "connect failed") "refused")
          (else (if (> (string-length m) 24) (substring m 0 24) m)))))

;;; ---- the detail view ---------------------------------------------------------------------------

(define nb-detail #f)        ;;;!< the overlay's handle, or #f
(define nb-detail-node #f)
(define nb-detail-body #f)   ;;;!< the overlay's contents, rebuilt on each refresh

(define (nb-detail-close!)
  (if nb-detail (lv-obj-delete nb-detail))
  (set! nb-detail #f)
  (set! nb-detail-body #f)
  (set! nb-detail-node #f))

(define (nb-fmt v) (cond ((string? v) v) ((number? v) (number->string v)) ((eq? v #t) "yes")
                         ((eq? v #f) "no") ((symbol? v) (symbol->string v)) (else "?")))

(define (nb-plain-box parent x y w h)
  (let ((o (lv-obj-create parent)))
    (lv-obj-set-pos o x y)
    (lv-obj-set-size o w h)
    (lv-obj-set-style-radius o 0)
    (lv-obj-set-style-border o 0 nb-bg)
    (lv-obj-set-style-bg-color o nb-bg 0)
    (lv-obj-remove-flag o 'scrollable)
    o))

;;; THE OVERLAY STAYS PUT AND ONLY ITS CONTENTS ARE REBUILT.  It is what receives the click that
;;; closes it, and a press on an object deleted before the release is never a click.
(define (nb-detail-open! n W H)
  (nb-detail-close!)
  (set! nb-detail (nb-plain-box nb-scr 0 0 W H))
  (lv-obj-add-flag nb-detail 'clickable)
  (set! nb-detail-node n)
  (nb-detail-fill! W H))

(define (nb-detail-fill! W H)
  (if nb-detail-body (lv-obj-delete nb-detail-body))
  (let* ((n  nb-detail-node)
         (st (nb-status n))
         (o  (nb-plain-box nb-detail 0 0 (- W 40) (- H 40))))
    (set! nb-detail-body o)
    (lv-obj-remove-flag o 'clickable)
    (let ((t (nb-label o 32 0 0 (string-append (nb-name n) "   "
                                                (nb-fmt (if st (nb-get st 'verdict) "no answer"))))))
      (lv-obj-set-style-text-color t (nb-colour (and st (nb-get st 'verdict)))))
    (lv-obj-set-style-text-color
     (nb-label o 16 0 48
               (if (not st) (string-append (nb-host n) "  -- has not answered")
                   (string-append
                    (nb-host n) ":" (number->string (nb-port n))
                    "    worst " (nb-fmt (nb-get st 'worst-ms)) " ms"
                    "    target " (nb-fmt (nb-get st 'target-ms)) " ms"
                    "    deadline " (nb-fmt (nb-get st 'deadline-ms)) " ms"
                    "    window " (nb-fmt (quotient (or (nb-get st 'window-ms) 0) 1000)) " s"
                    "    verdict age " (nb-fmt (and (nb-get st 'age-ms) (quotient (nb-get st 'age-ms) 1000))) " s\n"
                    "up " (nb-fmt (nb-get st 'uptime-s)) " s"
                    "    free cells " (let ((f (nb-get st 'free-cells)))
                                        (if (and (integer? f) (>= f 2147483647)) "no limit" (nb-fmt f)))
                    "    link " (nb-fmt (nb-get st 'link))
                    "    clock " (nb-fmt (nb-get st 'clock)))))
     nb-white)
    ;;; Both boxes are padded, so the drawing area is about W-80 by H-80.
    (if st (nb-draw-hist! o (or (nb-get st 'hist) '()) 0 110 (- W 80) 260))
    (nb-draw-strip! o n st 0 410 (- W 80) (- H 540))
    (lv-obj-set-style-text-color (nb-label o 14 0 (- H 110) "click anywhere to close") #x8a9099)))

;;; Tick-time histogram: one bar per millisecond bucket, heights on a log scale so a rare slow
;;; tick is visible beside thousands of fast ones.
(define (nb-draw-hist! o hist x y w h)
  (lv-obj-set-style-text-color
   (nb-label o 16 x y "tick time since boot -- count per 1 ms bucket, log scale") nb-white)
  (if (pair? hist)
      (let* ((maxb (apply max (map car hist)))
             (nb   (+ maxb 1))
             (bw   (max 2 (min 40 (quotient w (max nb 1)))))
             (maxc (apply max (map cdr hist)))
             (top  (+ y 30))
             (ph   (- h 60)))
        (for-each
         (lambda (pr)
           (let* ((c   (cdr pr))
                  (bh  (max 2 (exact (round (* ph (/ (log (+ 1 c)) (log (+ 1 maxc))))))))
                  (b   (lv-obj-create o)))
             (lv-obj-set-pos b (+ x (* bw (car pr))) (+ top (- ph bh)))
             (lv-obj-set-size b (max 1 (- bw 1)) bh)
             (lv-obj-set-style-radius b 0)
             (lv-obj-set-style-border b 0 nb-bg)
             (lv-obj-set-style-bg-color b (if (= (car pr) 99) nb-red #x6fa8dc) 0)
             (lv-obj-remove-flag b 'clickable)))
         hist)
        (lv-obj-set-style-text-color (nb-label o 14 x (+ top ph 4) "0 ms") #x8a9099)
        (lv-obj-set-style-text-color
         (nb-label o 14 (+ x (min (* bw maxb) (- w 70))) (+ top ph 4)
                   (string-append (number->string maxb) (if (= maxb 99) "+ ms" " ms")))
         #x8a9099))))

;;; Strip chart of the worst tick, one sample per answer, newest at the right; the target and the
;;; deadline drawn as horizontal lines.
(define (nb-draw-strip! o n st x y w h)
  (lv-obj-set-style-text-color
   (nb-label o 16 x y (string-append "worst tick per answer, last "
                                     (number->string nb-history) " answers")) nb-white)
  (let* ((samples (reverse (vector-ref n 12)))
         (vals    (let f ((l samples)) (cond ((null? l) '()) ((car l) (cons (car l) (f (cdr l)))) (else (f (cdr l))))))
         (dl      (or (and st (nb-get st 'deadline-ms)) 10))
         (tg      (or (and st (nb-get st 'target-ms)) 3))
         (top     (+ y 30))
         (ch      (- h 40))
         (ymax    (max 1 dl (if (pair? vals) (apply max vals) 0)))
         (ypix    (lambda (v) (+ top (- ch (exact (round (* ch (/ (min v ymax) ymax)))))))))
    (define (hline v colour)
      (let ((l (lv-line-create o)))
        (lv-line-set-points l (list x (ypix v) (+ x w) (ypix v)))
        (lv-line-style l 1 colour)))
    (hline tg #xffe0)                    ;;; RGB565 yellow
    (hline dl #xf800)                    ;;; RGB565 red
    (lv-obj-set-style-text-color (nb-label o 14 (+ x w -150) (- (ypix dl) 18)
                                           (string-append "deadline " (number->string dl) " ms")) #x8a9099)
    (if (>= (length vals) 2)
        (let* ((dx  (/ w (max 1 (- nb-history 1))))
               (off (- nb-history (length samples)))
               (pts (let f ((l samples) (i off))
                      (cond ((null? l) '())
                            ((car l) (cons (+ x (exact (round (* i dx))))
                                           (cons (ypix (car l)) (f (cdr l) (+ i 1)))))
                            (else (f (cdr l) (+ i 1))))))
               (ln  (lv-line-create o)))
          (lv-line-set-points ln pts)
          (lv-line-style ln 2 #x07ff)))))   ;;; RGB565 cyan

;;; ---- the summary line --------------------------------------------------------------------------

(define nb-summary #f)

(define (nb-paint-summary! nodes now)
  (let loop ((l nodes) (g 0) (y 0) (r 0) (s 0))
    (if (null? l)
        (lv-label-set-text nb-summary
                           (string-append "LambLisp nodes    "
                                          (number->string g) " green    "
                                          (number->string y) " yellow    "
                                          (number->string r) " red    "
                                          (number->string s) " silent"))
        (let* ((n (car l))
               (fresh? (and (vector-ref n 10) (< (- now (vector-ref n 10)) nb-silent-ms)))
               (c (if fresh? (nb-colour (nb-get (nb-status n) 'verdict)) nb-grey)))
          (cond ((= c nb-green)  (loop (cdr l) (+ g 1) y r s))
                ((= c nb-yellow) (loop (cdr l) g (+ y 1) r s))
                ((= c nb-red)    (loop (cdr l) g y (+ r 1) s))
                (else            (loop (cdr l) g y r (+ s 1))))))))

;;; ---- the program -------------------------------------------------------------------------------

;;;!< A procedure called with the time (millis) on every repaint pass, or #f.  For a program that
;;;!< embeds the board -- to add its own widgets, take snapshots, or stop it on a condition.
(define node-board-hook #f)

(define nb-run #f)
(define (node-board-stop!) (set! nb-run #f) #t)
(define node-board-nodes '())        ;;;!< the running board's nodes, for a console to inspect

(define (nb-parse-nodes spec)
  (let ((dflt (setting 'node_board_token (setting 'llip_token #f))))
    (map (lambda (e)
           (if (or (not (list? e)) (< (length e) 3) (not (string? (cadr e))) (not (integer? (caddr e))))
               (error "node-board: each node is (NAME ADDRESS PORT [TOKEN])" e))
           (nb-node (if (string? (car e)) (car e) (nb-fmt (car e))) (cadr e) (caddr e)
                    (if (pair? (cdddr e)) (cadddr e) dflt)))
         spec)))

(define (node-board-run . args)
  (let* ((spec  (if (pair? args) (car args) (setting 'node_board_nodes '())))
         (nodes (nb-parse-nodes spec))
         (W     (setting 'node_board_width 1280))
         (H     (setting 'node_board_height 800)))
    (if (null? nodes)
        (error "node-board: no nodes -- pass a list of (NAME ADDRESS PORT) or set node_board_nodes"))
    (if (not (lcd-init 0 W H)) (error "node-board: could not open the window"))
    (if (not (lvgl-init)) (error "node-board: could not start the graphics"))
    (set! nb-scr (lv-screen-active))
    (lv-obj-set-style-bg-color nb-scr nb-bg 0)
    (set! nb-summary (nb-label nb-scr 24 nb-gap 14 "LambLisp nodes"))
    (lv-obj-set-style-text-color nb-summary nb-white)
    (for-each (lambda (n) (nb-make-tile! n nb-gap nb-top)) nodes)
    (nb-layout! nodes W)
    (set! nb-last-h H)
    (set! node-board-nodes nodes)
    (set! nb-run #t)
    (let pass ((last-paint 0))
      (let ((now (millis)))
        ;;; THE WINDOW IS RESIZABLE, so W and H are not constants for the life of the run.  Reflow
        ;;; on a change rather than every pass: `lcd-size` is two reads, the reflow is N tiles.
        (let ((sz (nb-screen-size)))
          (if (and (pair? sz) (pair? (cdr sz))
                   (not (and (= (car sz) nb-last-w) (= (cadr sz) nb-last-h))))
              (begin
                (set! W (car sz))
                (set! H (cadr sz))
                (set! nb-last-h H)
                (nb-layout! nodes W)
                (if nb-detail (nb-detail-fill! W H)))))
        (for-each (lambda (n) (nb-step-guarded! n now)) nodes)
        (for-each (lambda (h)
                    (cond ((and nb-detail (= h nb-detail)) (nb-detail-close!))
                          (else (let ((n (let f ((l nodes)) (cond ((null? l) #f)
                                                                   ((= h (vector-ref (nb-tile (car l)) 0)) (car l))
                                                                   (else (f (cdr l)))))))
                                  (if n (nb-detail-open! n W H))))))
                  (lvgl-clicked))
        (let ((repaint? (>= (- now last-paint) 250)))
          (if repaint?
              (begin
                (for-each (lambda (n) (nb-paint! n now)) nodes)
                (nb-paint-summary! nodes now)
                (if node-board-hook (node-board-hook now))
                (if (and nb-detail-node (>= (- now (or (vector-ref nb-detail-node 15) 0)) 1000))
                    (begin
                      (nb-detail-fill! W H)
                      (vector-set! nb-detail-node 15 now)))))
          (lvgl-tick! 10)
          (delay-ms 5)
          (if (and nb-run (not (lvgl-quit?)))
              (pass (if repaint? now last-paint))
              (begin
                (for-each (lambda (n) (nb-drop! n now "stopped")) nodes)
                #t)))))))
