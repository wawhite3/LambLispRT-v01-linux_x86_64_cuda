;;; ===========================================================================================
;;; DERIVED FROM THIRD-PARTY CODE, UNDER THE MIT LICENSE.  See NOTICE.md in this directory.
;;; ===========================================================================================
;;; A Scheme translation of tests/perf_bench/bm_hexiom.py from MicroPython v1.29.0.
;;; From python/pyperformance, MIT license.  Solver of the Hexiom board game, by Laurent Vaucher
;;; (https://github.com/slowfrog/hexiom : hexiom2.py); main function tweaked by Armin Rigo.
;;;
;;; The same procedures, data and steps as the original, one for one, except:
;;;   - a Python object is a record, a cell's list of candidates is a Scheme list, and the dict of
;;;     nodes by position is a dict keyed by one integer made from x and y;
;;;   - only what the benchmark runs is here: level 10, its strategy (the first undecided cell) and
;;;     its order (highest value first, EMPTY last).
;;; ===========================================================================================

;;; Upstream's own parameter for a processor of this class is level 10, once.

(define hxb-empty 7)
(define hxb-dirs '((1 . 0) (-1 . 0) (0 . 1) (0 . -1) (1 . 1) (-1 . -1)))

(define hxb-open 0)
(define hxb-solved 1)
(define hxb-impossible -1)

;;;--------------------------------- Done: the candidates left in each cell
(define-record-type hxb-done
  (hxb-make-done count cells)
  hxb-done?
  (count hxb-done-count)
  (cells hxb-done-cells))

(define (hxb-new-done count)
  (let ((cells (make-vector count #f)))
    (do ((i 0 (+ i 1))) ((= i count) (hxb-make-done count cells))
      (vector-set! cells i (list 0 1 2 3 4 5 6 hxb-empty)))))

(define (hxb-done-clone done)
  (hxb-make-done (hxb-done-count done) (vector-copy (hxb-done-cells done))))

(define (hxb-cell done i) (vector-ref (hxb-done-cells done) i))

(define (hxb-set-done! done i v) (vector-set! (hxb-done-cells done) i (list v)))

(define (hxb-already-done? done i)
  (let ((cell (hxb-cell done i)))
    (and (pair? cell) (null? (cdr cell)))))

;;; The cell's list without v.  Lists are shared between clones, so they are never changed in place.
(define (hxb-without v l)
  (if (eqv? (car l) v)
      (cdr l)
      (cons (car l) (hxb-without v (cdr l)))))

(define (hxb-remove! done i v)
  (let ((cell (hxb-cell done i)))
    (if (memv v cell)
        (begin (vector-set! (hxb-done-cells done) i (hxb-without v cell)) #t)
        #f)))

(define (hxb-remove-all! done v)
  (do ((i 0 (+ i 1))) ((= i (hxb-done-count done)))
    (hxb-remove! done i v)))

(define (hxb-remove-unfixed! done v)
  (let loop ((i 0) (changed #f))
    (if (= i (hxb-done-count done))
        changed
        (loop (+ i 1)
              (if (and (not (hxb-already-done? done i)) (hxb-remove! done i v)) #t changed)))))

(define (hxb-filter-tiles! done tiles)
  (do ((v 0 (+ v 1))) ((= v 8))
    (if (= (vector-ref tiles v) 0)
        (hxb-remove-all! done v))))

(define (hxb-next-cell-first done)
  (let loop ((i 0))
    (cond ((= i (hxb-done-count done)) -1)
          ((not (hxb-already-done? done i)) i)
          (else (loop (+ i 1))))))

;;;--------------------------------- Hex: the board
(define-record-type hxb-node
  (hxb-make-node x y id links)
  hxb-node?
  (x     hxb-node-x)
  (y     hxb-node-y)
  (id    hxb-node-id)
  (links hxb-node-links hxb-set-node-links!))

(define-record-type hxb-hex
  (hxb-make-hex size count nodes-by-id nodes-by-pos)
  hxb-hex?
  (size         hxb-hex-size)
  (count        hxb-hex-count)
  (nodes-by-id  hxb-hex-nodes-by-id)
  (nodes-by-pos hxb-hex-nodes-by-pos))

(define (hxb-pos-key x y) (+ (* 16 x) y))

(define (hxb-add-node! by-id by-pos id x y)
  (let ((node (hxb-make-node x y id (list))))
    (dict-bind! by-pos (hxb-pos-key x y) node)
    (vector-set! by-id id node)))

(define (hxb-new-hex size)
  (let* ((count  (+ (* 3 size (- size 1)) 1))
         (by-id  (make-vector count #f))
         (by-pos (dict-new 32))
         (id     0))
    (do ((y 0 (+ y 1))) ((= y size))
      (do ((x 0 (+ x 1))) ((= x (+ size y)))
        (hxb-add-node! by-id by-pos id x y)
        (set! id (+ id 1))))
    (do ((y 1 (+ y 1))) ((= y size))
      (do ((x y (+ x 1))) ((= x (- (* size 2) 1)))
        (hxb-add-node! by-id by-pos id x (- (+ size y) 1))
        (set! id (+ id 1))))
    (hxb-make-hex size count by-id by-pos)))

(define (hxb-get-by-pos hex x y) (dict-ref (hxb-hex-nodes-by-pos hex) (hxb-pos-key x y)))
(define (hxb-contains-pos? hex x y) (if (dict-ref? (hxb-hex-nodes-by-pos hex) (hxb-pos-key x y)) #t #f))
(define (hxb-links hex id) (hxb-node-links (vector-ref (hxb-hex-nodes-by-id hex) id)))

(define (hxb-link-nodes! hex)
  (do ((i 0 (+ i 1))) ((= i (hxb-hex-count hex)))
    (let ((node (vector-ref (hxb-hex-nodes-by-id hex) i)))
      (let loop ((dirs hxb-dirs) (links (list)))
        (if (null? dirs)
            (hxb-set-node-links! node (reverse links))
            (let ((nx (+ (hxb-node-x node) (car (car dirs))))
                  (ny (+ (hxb-node-y node) (cdr (car dirs)))))
              (loop (cdr dirs)
                    (if (hxb-contains-pos? hex nx ny)
                        (cons (hxb-node-id (hxb-get-by-pos hex nx ny)) links)
                        links))))))))

;;;--------------------------------- Pos: a board, its tiles and what is decided
(define-record-type hxb-pos
  (hxb-make-pos hex tiles done)
  hxb-pos?
  (hex   hxb-pos-hex)
  (tiles hxb-pos-tiles)
  (done  hxb-pos-done))

(define (hxb-pos-clone pos)
  (hxb-make-pos (hxb-pos-hex pos) (hxb-pos-tiles pos) (hxb-done-clone (hxb-pos-done pos))))

;;;--------------------------------- The solver
;;; Remove impossible values from free cell i; #t if that changed it.
(define (hxb-constrain-free! hex done i)
  (if (hxb-already-done? done i)
      #f
      (let around ((links (hxb-links hex i)) (vmin 0) (vmax 0))
        (cond ((null? links)
               (let loop ((num 0) (changed #f))
                 (if (= num 7)
                     changed
                     (loop (+ num 1)
                           (if (and (or (< num vmin) (> num vmax)) (hxb-remove! done i num))
                               #t
                               changed)))))
              ((hxb-already-done? done (car links))
               (if (= (car (hxb-cell done (car links))) hxb-empty)
                   (around (cdr links) vmin vmax)
                   (around (cdr links) (+ vmin 1) (+ vmax 1))))
              (else (around (cdr links) vmin (+ vmax 1)))))))

;;; Force empty or non-empty around filled cell i; #t if that changed anything.
(define (hxb-constrain-filled! hex done i)
  (if (not (hxb-already-done? done i))
      #f
      (let ((num (car (hxb-cell done i))))
        (let around ((links (hxb-links hex i)) (filled 0) (unknown (list)) (n-unknown 0))
          (cond ((pair? links)
                 (if (hxb-already-done? done (car links))
                     (if (= (car (hxb-cell done (car links))) hxb-empty)
                         (around (cdr links) filled unknown n-unknown)
                         (around (cdr links) (+ filled 1) unknown n-unknown))
                     (around (cdr links) filled (cons (car links) unknown) (+ n-unknown 1))))
                ((= n-unknown 0) #f)
                ((= num filled)
                 (let loop ((us unknown) (changed #f))
                   (cond ((null? us) changed)
                         ((memv hxb-empty (hxb-cell done (car us)))
                          (hxb-set-done! done (car us) hxb-empty)
                          (loop (cdr us) #t))
                         (else (loop (cdr us) changed)))))
                ((= num (+ filled n-unknown))
                 (let loop ((us unknown) (changed #f))
                   (if (null? us)
                       changed
                       (loop (cdr us) (if (hxb-remove! done (car us) hxb-empty) #t changed)))))
                (else #f))))))

;;; How many cells could still hold v.
(define (hxb-possible done v)
  (let loop ((i 0) (n 0))
    (if (= i (hxb-done-count done))
        n
        (loop (+ i 1) (if (memv v (hxb-cell done i)) (+ n 1) n)))))

(define (hxb-fill-all! done v)
  (let loop ((i 0) (changed #f))
    (cond ((= i (hxb-done-count done)) changed)
          ((and (not (hxb-already-done? done i)) (memv v (hxb-cell done i)))
           (hxb-set-done! done i v)
           (loop (+ i 1) #t))
          (else (loop (+ i 1) changed)))))

(define (hxb-constraint-pass pos last-move)
  (let* ((hex     (hxb-pos-hex pos))
         (tiles   (hxb-pos-tiles pos))
         (left    (vector-copy tiles))
         (done    (hxb-pos-done pos))
         (count   (hxb-done-count done))
         (changed #f))
    (if last-move
        (let loop ((l (hxb-links hex last-move)))
          (if (pair? l)
              (begin (if (hxb-constrain-free! hex done (car l)) (set! changed #t))
                     (loop (cdr l)))))
        (do ((i 0 (+ i 1))) ((= i count))
          (if (hxb-constrain-free! hex done i) (set! changed #t))))
    ;; how many of each value are still free
    (do ((i 0 (+ i 1))) ((= i count))
      (if (hxb-already-done? done i)
          (let ((v (car (hxb-cell done i))))
            (vector-set! left v (- (vector-ref left v) 1)))))
    (do ((v 0 (+ v 1))) ((= v 8))
      (if (and (> (vector-ref tiles v) 0) (= (vector-ref left v) 0))
          ;; none left: no undecided cell can hold it
          (if (hxb-remove-unfixed! done v) (set! changed #t))
          ;; as many tiles as cells that could hold it: they all do
          (if (= (vector-ref tiles v) (hxb-possible done v))
              (if (hxb-fill-all! done v) (set! changed #t)))))
    (if last-move
        (if (hxb-constrain-filled! hex done last-move) (set! changed #t))
        (do ((i 0 (+ i 1))) ((= i count))
          (if (hxb-constrain-filled! hex done i) (set! changed #t))))
    changed))

;;; The moves (cell . value) to try: higher values first and EMPTY last.
(define (hxb-find-moves pos)
  (let* ((done (hxb-pos-done pos))
         (id   (hxb-next-cell-first done)))
    (if (< id 0)
        (list)
        (let ((cell (hxb-cell done id)))
          (let loop ((l cell) (moves (if (memv hxb-empty cell) (list (cons id hxb-empty)) (list))))
            (cond ((null? l) moves)
                  ((= (car l) hxb-empty) (loop (cdr l) moves))
                  (else (loop (cdr l) (cons (cons id (car l)) moves)))))))))

(define (hxb-print-cell pos x y output)
  (let* ((done (hxb-pos-done pos))
         (id   (hxb-node-id (hxb-get-by-pos (hxb-pos-hex pos) x y))))
    (display (if (hxb-already-done? done id)
                 (let ((v (car (hxb-cell done id)))) (if (= v hxb-empty) "." v))
                 "?")
             output)
    (display " " output)))

(define (hxb-print-pos pos output)
  (let ((size (hxb-hex-size (hxb-pos-hex pos))))
    (do ((y 0 (+ y 1))) ((= y size))
      (display (make-string (- size y 1) #\space) output)
      (do ((x 0 (+ x 1))) ((= x (+ size y)))
        (hxb-print-cell pos x y output))
      (newline output))
    (do ((y 1 (+ y 1))) ((= y size))
      (display (make-string y #\space) output)
      (do ((x y (+ x 1))) ((= x (- (* size 2) 1)))
        (hxb-print-cell pos x (- (+ size y) 1) output))
      (newline output))))

(define (hxb-solved-state pos output)
  (let* ((hex   (hxb-pos-hex pos))
         (tiles (vector-copy (hxb-pos-tiles pos)))
         (done  (hxb-pos-done pos)))
    (let loop ((i 0) (exact #t) (all-done #t))
      (cond ((= i (hxb-hex-count hex))
             (if (and all-done exact)
                 (begin (hxb-print-pos pos output) hxb-solved)
                 hxb-open))
            ((null? (hxb-cell done i)) hxb-impossible)
            ((hxb-already-done? done i)
             (let ((num (car (hxb-cell done i))))
               (vector-set! tiles num (- (vector-ref tiles num) 1))
               (cond ((< (vector-ref tiles num) 0) hxb-impossible)
                     ((= num hxb-empty) (loop (+ i 1) exact all-done))
                     (else
                      (let around ((links (hxb-links hex i)) (vmin 0) (vmax 0))
                        (cond ((pair? links)
                               (if (hxb-already-done? done (car links))
                                   (if (= (car (hxb-cell done (car links))) hxb-empty)
                                       (around (cdr links) vmin vmax)
                                       (around (cdr links) (+ vmin 1) (+ vmax 1)))
                                   (around (cdr links) vmin (+ vmax 1))))
                              ((or (< num vmin) (> num vmax)) hxb-impossible)
                              (else (loop (+ i 1) (and exact (= num vmin)) all-done))))))))
            (else (loop (+ i 1) exact #f))))))

(define (hxb-settle! pos last-move)
  (if (hxb-constraint-pass pos last-move)
      (hxb-settle! pos last-move)))

(define (hxb-solve-step pos output)
  (let ((moves (hxb-find-moves pos)))
    (if (null? moves)
        (hxb-solved-state pos output)
        (let loop ((moves moves))
          (if (null? moves)
              hxb-impossible
              (let ((move    (car moves))
                    (new-pos (hxb-pos-clone pos)))
                (hxb-set-done! (hxb-pos-done new-pos) (car move) (cdr move))
                (hxb-settle! new-pos (car move))
                (let* ((status (hxb-solved-state new-pos output))
                       (ret    (if (= status hxb-open) (hxb-solve-step new-pos output) status)))
                  (if (= ret hxb-solved)
                      hxb-solved
                      (loop (cdr moves))))))))))

(define (hxb-check-valid pos)
  (let loop ((i 0) (tot 0))
    (if (< i 8)
        (loop (+ i 1) (+ tot (vector-ref (hxb-pos-tiles pos) i)))
        (if (not (= tot (hxb-hex-count (hxb-pos-hex pos))))
            (error "Invalid input: tiles" tot)))))

(define (hxb-solve pos output)
  (hxb-check-valid pos)
  (let ((first (hxb-pos-clone pos)))
    (hxb-settle! first #f)
    (hxb-solve-step first output)))

;;;--------------------------------- Reading a board
(define (hxb-split-lines s)
  (let ((n (string-length s)))
    (let loop ((i 0) (start 0) (lines (list)))
      (cond ((= i n) (reverse (cons (substring s start n) lines)))
            ((char=? (string-ref s i) #\newline)
             (loop (+ i 1) (+ i 1) (cons (substring s start i) lines)))
            (else (loop (+ i 1) start lines))))))

;;; One two-character tile, at offset p of line, for the cell at x y: count it, and fix it if locked.
(define (hxb-read-tile! line p hex tiles done x y)
  (let* ((c    (string-ref line (+ p 1)))
         (tile (if (char=? c #\.) hxb-empty (- (char->integer c) (char->integer #\0)))))
    (vector-set! tiles tile (+ (vector-ref tiles tile) 1))
    (if (char=? (string-ref line p) #\+)
        (hxb-set-done! done (hxb-node-id (hxb-get-by-pos hex x y)) tile))))

(define (hxb-read-file file)
  (let* ((lines (hxb-split-lines file))
         (size  (string->number (car lines)))
         (hex   (hxb-new-hex size))
         (tiles (make-vector 8 0))
         (done  (hxb-new-done (hxb-hex-count hex))))
    (let loop ((y 0) (ls (cdr lines)))
      (if (< y size)
          (begin
            (do ((x 0 (+ x 1)) (p (- size y 1) (+ p 2))) ((= x (+ size y)))
              (hxb-read-tile! (car ls) p hex tiles done x y))
            (loop (+ y 1) (cdr ls)))
          (let loop2 ((y 1) (ls ls))
            (if (< y size)
                (begin
                  (do ((x y (+ x 1)) (p y (+ p 2))) ((= x (- (* size 2) 1)))
                    (hxb-read-tile! (car ls) p hex tiles done x (- (+ size y) 1)))
                  (loop2 (+ y 1) (cdr ls)))))))
    (hxb-link-nodes! hex)
    (hxb-filter-tiles! done tiles)
    (hxb-make-pos hex tiles done)))

(define hxb-level10
  "3\n  +.+. .\n +. 0 . 2\n . 1+2 1 .\n  2 . 0+.\n   .+.+.")

(define hxb-level10-solution
  "  . . 1 \n . 1 . 2 \n0 . 2 2 . \n . . . . \n  0 . . \n")

(define (hxb-run loops)
  (do ((i 0 (+ i 1)) (out "" (let ((output (open-output-string)))
                               (hxb-solve (hxb-read-file hxb-level10) output)
                               (get-output-string output))))
      ((= i loops) out)))
