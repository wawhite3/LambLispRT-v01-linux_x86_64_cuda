;;; Ros.scm -- ROS 2 for LambLisp: a program is an ordinary ROS 2 node.
;;; Copyright 2026 by Frobenius Norm LLC 2026-11-30
;;;
;;; Nothing is linked: the ROS 2 installation the environment has sourced is opened at the first
;;; ros- call (ll_xmop3_Ros.cpp).  Without one, (ros-available?) is #f and every other ros- call
;;; raises an error naming what to source.
;;;
;;; Messages are alists ((field . value) ...), in the type's field order.  Numeric arrays are typed
;;; arrays (float32/float64/int32/int64 -- int8, int16 and uint16 arrive as int32, uint32 as
;;; int64), byte arrays are bytevectors, and booleans, strings and messages in an array are a
;;; vector.  Publishing accepts the same forms, or a list or vector of numbers; a wrong field name,
;;; element type, length or range RAISES -- nothing is dropped, wrapped or converted silently.
;;;
;;; Callbacks run only inside ros-spin-once! (and so inside ros-spin! and the main loop), on the
;;; LambLisp thread, never on a ROS thread.  A node that can receive -- one with a subscription,
;;; a service or a client -- is kept alive until ros-shutdown!, as in rclpy; a node with only
;;; publishers is collected with them when the program drops it.

;;; ---- records --------------------------------------------------------------------------------
;;; node:    #(ros-node    cell handlers live? params)   handlers: ((id . record) ...)
;;;                                                  params: ((name type value on-change) ...)
;;; child:   #(ros-pub     cell node)
;;;          #(ros-sub     cell node proc on-qos)
;;;          #(ros-client  cell node pending)     pending: ((seq . response-or-#f) ...)
;;;          #(ros-service cell node proc)
(define (ros--rec? x tag) (and (vector? x) (> (vector-length x) 1) (eq? (vector-ref x 0) tag)))
(define (ros--node? x) (ros--rec? x 'ros-node))
(define (ros--cell x)
  (if (and (vector? x) (> (vector-length x) 1) (memq (vector-ref x 0) '(ros-node ros-pub ros-sub ros-client ros-service)))
      (vector-ref x 1)
      (error "ros: not a ROS node, publisher, subscription, client or service" x)))
(define (ros--need-node x who) (if (ros--node? x) x (error (string-append who ": not a ROS node") x)))

(define ros--receiving '())   ;;;!< nodes with handlers: kept alive, and spun by the main loop

(define (ros--register! node rec)
  (vector-set! node 2 (cons (cons (%ros-id (vector-ref rec 1)) rec) (vector-ref node 2)))
  (if (not (memq node ros--receiving)) (set! ros--receiving (cons node ros--receiving)))
  rec)

(define (ros--unregister! node rec)
  (let ((id (%ros-id (vector-ref rec 1))))
    (vector-set! node 2 (let loop ((h (vector-ref node 2)) (out '()))
                          (cond ((null? h) (reverse out))
                                ((= (caar h) id) (loop (cdr h) out))
                                (else (loop (cdr h) (cons (car h) out))))))
    (if (null? (vector-ref node 2)) (set! ros--receiving (ros--remq node ros--receiving)))))

(define (ros--remq x lst) (cond ((null? lst) '()) ((eq? x (car lst)) (cdr lst)) (else (cons (car lst) (ros--remq x (cdr lst))))))

;;; ---- availability ---------------------------------------------------------------------------
(define (ros-available?) (%ros-available?))   ;;;!< #t when a sourced ROS 2 installation could be opened
(define (ros-distro) (car (%ros-status)))      ;;;!< "humble", "jazzy", or "" when ROS is absent
(define (ros-unavailable-reason) (cadr (%ros-status)))

;;; ---- QoS --------------------------------------------------------------------------------------
;;; A QoS is a preset name or an alist of reliability, durability, history, depth, deadline-ms and
;;; lifespan-ms; anything unset keeps ROS's default for that kind of entity.
(define (ros--qos q)
  (cond ((pair? q) q)
        ((null? q) '())
        ((eq? q 'default) '())
        ((eq? q 'sensor-data) '((reliability . best-effort) (history . keep-last) (depth . 5)))
        ((eq? q 'reliable) '((reliability . reliable)))
        ((eq? q 'best-effort) '((reliability . best-effort)))
        ((eq? q 'latched) '((durability . transient-local) (reliability . reliable) (depth . 1)))
        ((eq? q 'parameters) '((depth . 1000)))
        (else (error "ros: unknown QoS preset" q))))

;;; ---- nodes ----------------------------------------------------------------------------------
;;; (ros-node name [opts]) -- opts: ((namespace . "/r1") (domain . 17))
(define (ros-node name . opts)
  (let* ((o (if (pair? opts) (car opts) '()))
         (ns (let ((p (assq 'namespace o))) (if p (cdr p) "")))
         (dom (let ((p (assq 'domain o))) (if p (cdr p) #f))))
    (vector 'ros-node (%ros-node name ns dom) '() #t '())))

(define (ros-shutdown! node)
  (ros--need-node node "ros-shutdown!")
  (%ros-destroy! (vector-ref node 1))
  (vector-set! node 2 '())
  (vector-set! node 3 #f)
  (set! ros--receiving (ros--remq node ros--receiving)))

(define (ros-node-live? node) (and (ros--node? node) (vector-ref node 3)))

;;; ---- topics ---------------------------------------------------------------------------------
(define (ros-publisher node topic type . qos)
  (ros--need-node node "ros-publisher")
  (vector 'ros-pub (%ros-publisher (vector-ref node 1) topic type (ros--qos (if (pair? qos) (car qos) '()))) node))

(define (ros-publish! pub msg)
  (if (not (ros--rec? pub 'ros-pub)) (error "ros-publish!: not a publisher" pub))
  (%ros-publish! (vector-ref pub 1) msg))

;;; (ros-subscribe node topic type proc [qos] [on-qos]) -- proc: (lambda (msg) ...).
;;; on-qos: (lambda (policy) ...), called when a publisher's QoS is incompatible; without one, a
;;; warning names the topic and the policy.
(define (ros-subscribe node topic type proc . rest)
  (ros--need-node node "ros-subscribe")
  (let* ((qos (if (pair? rest) (car rest) '()))
         (on-qos (if (and (pair? rest) (pair? (cdr rest))) (cadr rest) #f))
         (cell (%ros-subscription (vector-ref node 1) topic type (ros--qos qos))))
    (ros--register! node (vector 'ros-sub cell node proc (or on-qos (ros--qos-warner topic))))))

(define (ros--qos-warner topic)
  (lambda (policy) (warn "ros: incompatible QoS on ~a: ~a\n" topic policy)))

(define (ros-subscription-count pub) (%ros-count (ros--cell pub)))   ;;;!< matched subscribers
(define (ros-publisher-count sub)    (%ros-count (ros--cell sub)))   ;;;!< matched publishers

;;; ---- services -------------------------------------------------------------------------------
(define (ros-client node service type)
  (ros--need-node node "ros-client")
  (ros--register! node (vector 'ros-client (%ros-client (vector-ref node 1) service type '()) node '())))

(define (ros-service-ready? client) (%ros-service-ready? (ros--cell client)))

;;; (ros-call client request timeout-ms) -> the response alist, or raises "ros-timeout".
;;; A response that arrives after the timeout is dropped, never handed to a later call.
(define (ros-call client request timeout-ms)
  (if (not (ros--rec? client 'ros-client)) (error "ros-call: not a client" client))
  (let* ((node (vector-ref client 2))
         (seq (%ros-send-request (vector-ref client 1) request))
         (t0 (millis)))
    (vector-set! client 3 (cons (cons seq #f) (vector-ref client 3)))
    (let loop ()
      (let ((p (assv seq (vector-ref client 3))))
        (cond ((and p (cdr p))
               (vector-set! client 3 (ros--drop-seq seq (vector-ref client 3)))
               (cdr p))
              ((> (- (millis) t0) timeout-ms)
               (vector-set! client 3 (ros--drop-seq seq (vector-ref client 3)))
               (error "ros-timeout: no response" timeout-ms))
              (else (ros-spin-once! node 10) (loop)))))))

(define (ros--drop-seq seq lst)
  (cond ((null? lst) '()) ((eqv? (caar lst) seq) (cdr lst)) (else (cons (car lst) (ros--drop-seq seq (cdr lst))))))

;;; (ros-service node service type proc) -- proc: (lambda (request) response-alist)
(define (ros-service node service type proc)
  (ros--need-node node "ros-service")
  (ros--register! node (vector 'ros-service (%ros-service (vector-ref node 1) service type '()) node proc)))

;;; ---- spinning -------------------------------------------------------------------------------
;;; (ros-spin-once! node timeout-ms) -> number of callbacks run.  At most one item per entity per
;;; call, so a flood on one topic cannot starve another.  A callback that raises does not stop the
;;; others; the first error is re-raised after they have run.
(define (ros-spin-once! node timeout-ms)
  (ros--need-node node "ros-spin-once!")
  (let ((items (%ros-wait (vector-ref node 1) timeout-ms))
        (count 0)
        (failure #f))
    (for-each
     (lambda (it)
       (let ((h (assv (cadr it) (vector-ref node 2))))
         (if h
             (guard (e (#t (if (not failure) (set! failure e))))
               (ros--dispatch (cdr h) it)
               (set! count (+ count 1))))))
     items)
    (ros--bridges-step! node)
    (if failure (raise failure))
    count))

(define (ros--dispatch rec it)
  (let ((kind (car it)))
    (cond ((eq? kind 'msg)  ((vector-ref rec 3) (caddr it)))
          ((eq? kind 'req)  (%ros-respond (vector-ref rec 1) (caddr it) ((vector-ref rec 3) (cadddr it))))
          ((eq? kind 'resp) (let ((p (assv (caddr it) (vector-ref rec 3))))
                              (if p (set-cdr! p (cadddr it)))))   ;; unknown sequence: a late response, dropped
          ((eq? kind 'qos)  (if (ros--rec? rec 'ros-sub) ((vector-ref rec 4) (caddr it)))))))

;;; (ros-spin! node [timeout-ms]) -- run callbacks until (ros-shutdown! node)
(define (ros-spin! node . t)
  (let ((tmo (if (pair? t) (car t) 100)))
    (let loop ()
      (if (ros-node-live? node) (begin (ros-spin-once! node tmo) (loop))))))

;;; (ros-spin-all! timeout-ms) -- every node that can receive; the main loop calls it with 0
(define (ros-spin-all! timeout-ms)
  (for-each (lambda (n) (if (ros-node-live? n) (ros-spin-once! n timeout-ms))) ros--receiving))

;;; ---- lifetime -------------------------------------------------------------------------------
;;; (ros-destroy! obj) -- finish it now; destroying a node destroys everything it owns.  Using a
;;; destroyed object raises.  Without this, an unreferenced publisher is finished by the collector.
(define (ros-destroy! obj)
  (cond ((ros--node? obj) (ros-shutdown! obj))
        (else (%ros-destroy! (ros--cell obj))
              (if (memq (vector-ref obj 0) '(ros-sub ros-client ros-service))
                  (ros--unregister! (vector-ref obj 2) obj)))))

(define (ros-drain!) (%ros-drain!))

;;; ---- messages, types, graph -----------------------------------------------------------------
(define (ros-message type) (%ros-message type))          ;;;!< a default-valued message: the type's shape
(define (ros-type-fields type) (%ros-type-fields type))  ;;;!< ((name type kind bound) ...)

;;; (ros-ref msg field ...) -- a path into a message; a missing step raises, so a typo is an error
(define (ros-ref msg . path)
  (let loop ((m msg) (p path))
    (if (null? p)
        m
        (let ((e (and (list? m) (assq (car p) m))))
          (if e (loop (cdr e) (cdr p)) (error "ros-ref: no field" (car p)))))))

(define (ros-now . _) (let ((t (%ros-now))) (list (cons 'sec (car t)) (cons 'nanosec (cdr t)))))

(define (ros-topics node)   (%ros-graph (ros--cell node) 'topics))     ;;;!< ((name type ...) ...)
(define (ros-services node) (%ros-graph (ros--cell node) 'services))
(define (ros-nodes node)    (%ros-graph (ros--cell node) 'nodes))      ;;;!< ((name . namespace) ...)

;;; ---- parameters ------------------------------------------------------------------------------
;;; ROS parameters are a protocol, not a library feature: six services under the node's name
;;; (~/get_parameters, ~/set_parameters, ...).  They are created with the first declared parameter,
;;; so `ros2 param list/get/set` work against a LambLisp node.  A set from outside calls the
;;; parameter's on-change procedure with the new value; if that raises, the set is refused and the
;;; old value kept.  A parameter's type is fixed by its default; a set of another type is refused.
;;; Types: #t/#f bool, exact integer, real, string, bytevector, and a vector of booleans, integers,
;;; reals or strings (an empty vector is an integer array).
(define ros--ptype-names '((1 . bool) (2 . integer) (3 . double) (4 . string) (5 . byte-array)
                           (6 . bool-array) (7 . integer-array) (8 . double-array) (9 . string-array)))
(define (ros--vector-of? pred v) (let loop ((i 0)) (or (= i (vector-length v)) (and (pred (vector-ref v i)) (loop (+ i 1))))))
(define (ros--ptype v)
  (cond ((boolean? v) 1) ((and (integer? v) (exact? v)) 2) ((real? v) 3) ((string? v) 4) ((bytevector? v) 5)
        ((and (vector? v) (ros--vector-of? boolean? v) (> (vector-length v) 0)) 6)
        ((and (vector? v) (ros--vector-of? (lambda (x) (and (integer? x) (exact? x))) v)) 7)
        ((and (vector? v) (ros--vector-of? real? v)) 8)
        ((and (vector? v) (ros--vector-of? string? v)) 9)
        (else (error "ros: a parameter value is a boolean, number, string, bytevector, or vector of one kind" v))))
(define ros--pv-fields '#(#f bool_value integer_value double_value string_value byte_array_value
                          bool_array_value integer_array_value double_array_value string_array_value))
(define (ros--array->vector a) (if (vector? a) a (let ((n (array-length a))) (let loop ((i 0) (out '())) (if (= i n) (list->vector (reverse out)) (loop (+ i 1) (cons (array-ref a i) out)))))))
(define (ros--value->pv t v)
  (list (cons 'type t)
        (cons (vector-ref ros--pv-fields t) (if (and (>= t 6) (vector? v)) (vector->list v) v))))
(define (ros--pv->value pv)
  (let ((t (cdr (assq 'type pv))))
    (if (= t 0) (if #f #f)
        (let ((v (cdr (assq (vector-ref ros--pv-fields t) pv))))
          (if (and (>= t 6) (not (vector? v))) (ros--array->vector v) v)))))

(define (ros--param node name) (assoc name (vector-ref node 4)))

(define (ros-declare-parameter! node name default . on-change)
  (ros--need-node node "ros-declare-parameter!")
  (let ((key (if (symbol? name) (symbol->string name) name)))
    (if (ros--param node key) (error "ros-declare-parameter!: already declared" key))
    (if (null? (vector-ref node 4)) (ros--parameter-services! node))
    (vector-set! node 4 (append (vector-ref node 4)
                                (list (list key (ros--ptype default) default (if (pair? on-change) (car on-change) #f)))))
    default))

(define (ros-parameter node name)
  (let ((p (ros--param node (if (symbol? name) (symbol->string name) name))))
    (if p (caddr p) (error "ros-parameter: not declared" name))))

;;; (ros-set-parameter! node name value) -> #t, or a string saying why it was refused
(define (ros-set-parameter! node name value)
  (let ((p (ros--param node (if (symbol? name) (symbol->string name) name))))
    (cond ((not p) "parameter not declared")
          ((not (= (guard (e (#t -1)) (ros--ptype value)) (cadr p))) "wrong type for this parameter")
          (else (guard (e (#t (let ((o (open-output-string))) (display e o) (get-output-string o))))
                  (if (cadddr p) ((cadddr p) value))
                  (set-car! (cddr p) value)
                  #t)))))

(define (ros--set-result r) (if (eq? r #t) '((successful . #t) (reason . "")) (list '(successful . #f) (cons 'reason r))))

(define (ros--parameter-services! node)
  (define (names req) (ros--array->vector (cdr (assq 'names req))))
  (ros-service node "~/get_parameters" "rcl_interfaces/srv/GetParameters"
    (lambda (req)
      (list (cons 'values (vector-map (lambda (n) (let ((p (ros--param node n))) (if p (ros--value->pv (cadr p) (caddr p)) '((type . 0)))))
                                      (names req))))))
  (ros-service node "~/get_parameter_types" "rcl_interfaces/srv/GetParameterTypes"
    (lambda (req)
      (list (cons 'types (vector->list (vector-map (lambda (n) (let ((p (ros--param node n))) (if p (cadr p) 0))) (names req)))))))
  (ros-service node "~/describe_parameters" "rcl_interfaces/srv/DescribeParameters"
    (lambda (req)
      (list (cons 'descriptors (vector-map (lambda (n) (let ((p (ros--param node n))) (list (cons 'name n) (cons 'type (if p (cadr p) 0)))))
                                           (names req))))))
  (ros-service node "~/list_parameters" "rcl_interfaces/srv/ListParameters"
    (lambda (req) (list (cons 'result (list (cons 'names (list->vector (map car (vector-ref node 4)))))))))
  (ros-service node "~/set_parameters" "rcl_interfaces/srv/SetParameters"
    (lambda (req)
      (list (cons 'results
                  (vector-map (lambda (p) (ros--set-result (ros-set-parameter! node (cdr (assq 'name p)) (ros--pv->value (cdr (assq 'value p))))))
                              (cdr (assq 'parameters req)))))))
  (ros-service node "~/set_parameters_atomically" "rcl_interfaces/srv/SetParametersAtomically"
    (lambda (req)
      (let* ((ps (vector->list (cdr (assq 'parameters req))))
             (bad (let loop ((l ps)) (cond ((null? l) #f)
                                           ((not (ros--param node (cdr (assq 'name (car l))))) "parameter not declared")
                                           (else (loop (cdr l)))))))
        (list (cons 'result (ros--set-result
                             (or bad (let loop ((l ps))
                                       (if (null? l) #t
                                           (let ((r (ros-set-parameter! node (cdr (assq 'name (car l))) (ros--pv->value (cdr (assq 'value (car l)))))))
                                             (if (eq? r #t) (loop (cdr l)) r))))))))))))

;;; ---- the LLIP bridge: a board's data on ROS topics, with no ROS on the board ------------------
;;; (ros-llip-bridge node connect entries) -> bridge
;;;   connect  a thunk returning an LLIP connection, e.g. (lambda () (llip-connect-tcp host port token));
;;;            called again to reconnect after a loss.  Load llip-client.scm first.
;;;   entries  (out topic type expr period-ms [opts])   evaluate expr ON THE BOARD every period-ms
;;;                                                      and publish the result; the result is the
;;;                                                      message alist, or opts (to-msg . proc) makes it one
;;;            (in  topic type proc [opts])             on each message, evaluate (proc msg) -- an
;;;                                                      expression -- on the board
;;;            opts: ((qos . q) (to-msg . proc))
;;; While the board is unreachable nothing is published -- a stale reading is worse than none -- and
;;; messages for the board are counted as dropped.  The loss is reported once; the bridge reconnects
;;; with a back-off of 1 s doubling to 8 s.  The bridge runs inside ros-spin-once! on its node.
;;; Bridge: #(ros-bridge node connect conn outs retry-at backoff stats subs)   stats: #(published sent dropped losses)
(define ros--bridges '())

(define (ros-llip-bridge node connect entries)
  (ros--need-node node "ros-llip-bridge")
  (if (not (defined? 'llip-eval)) (error "ros-llip-bridge: load llip-client.scm first"))
  (let ((br (vector 'ros-bridge node connect #f '() 0 1000 (vector 0 0 0 0) '())))
    (for-each
     (lambda (e)
       (let* ((dir (car e)) (topic (cadr e)) (type (caddr e))
              (opts (cond ((and (eq? dir 'out) (> (length e) 5)) (list-ref e 5))
                          ((and (eq? dir 'in) (> (length e) 4)) (list-ref e 4))
                          (else '())))
              (qos (let ((q (assq 'qos opts))) (if q (cdr q) '()))))
         (cond ((eq? dir 'out)
                (let ((to-msg (let ((t (assq 'to-msg opts))) (if t (cdr t) (lambda (v) v)))))
                  (vector-set! br 4 (cons (vector (ros-publisher node topic type qos) (list-ref e 3) (list-ref e 4) 0 to-msg)
                                          (vector-ref br 4)))))
               ((eq? dir 'in)
                (let ((proc (list-ref e 3)))
                  (vector-set! br 8 (cons (ros-subscribe node topic type (lambda (m) (ros--bridge-send br (proc m))) qos)
                                          (vector-ref br 8)))))
               (else (error "ros-llip-bridge: an entry starts with out or in" e)))))
     entries)
    (vector-set! br 4 (reverse (vector-ref br 4)))
    (set! ros--bridges (cons br ros--bridges))
    (ros--bridge-connect! br)
    br))

(define (ros--bridge-stat! br i) (let ((s (vector-ref br 7))) (vector-set! s i (+ 1 (vector-ref s i)))))

(define (ros--bridge-connect! br)
  (if (and (not (vector-ref br 3)) (>= (millis) (vector-ref br 5)))
      (let ((c (guard (e (#t #f)) ((vector-ref br 2)))))
        (if c
            (begin (vector-set! br 3 c) (vector-set! br 6 1000))
            (begin (vector-set! br 5 (+ (millis) (vector-ref br 6)))
                   (vector-set! br 6 (min 8000 (* 2 (vector-ref br 6)))))))))

(define (ros--bridge-lost! br e)
  (if (vector-ref br 3)
      (begin (warn "ros-llip-bridge: lost the board: ~a\n" (let ((o (open-output-string))) (display e o) (get-output-string o)))
             (ros--bridge-stat! br 3)
             (guard (x (#t #f)) (llip-disconnect (vector-ref br 3)))))
  (vector-set! br 3 #f)
  (vector-set! br 5 (+ (millis) (vector-ref br 6))))

;;; (ros-bridge-eval br expr) -> evaluate expr on the board over the bridge's own connection; raises
;;; if the board is unreachable (and marks the bridge lost)
(define (ros-bridge-eval br expr)
  (ros--bridge-connect! br)
  (if (not (vector-ref br 3)) (error "ros-bridge-eval: the board is unreachable"))
  (guard (e (#t (ros--bridge-lost! br e) (raise e)))
    (llip-eval (vector-ref br 3) expr)))

(define (ros--bridge-send br expr)
  (ros--bridge-connect! br)
  (if (vector-ref br 3)
      (guard (e (#t (ros--bridge-lost! br e) (ros--bridge-stat! br 2)))
        (llip-eval (vector-ref br 3) expr)
        (ros--bridge-stat! br 1))
      (ros--bridge-stat! br 2)))

(define (ros-bridge-step! br)
  (ros--bridge-connect! br)
  (let ((now (millis)))
    (for-each
     (lambda (o)
       (if (and (vector-ref br 3) (>= now (vector-ref o 3)))
           (begin
             (vector-set! o 3 (+ now (vector-ref o 2)))
             (guard (e (#t (ros--bridge-lost! br e)))
               (let ((v (llip-eval (vector-ref br 3) (vector-ref o 1))))
                 (ros-publish! (vector-ref o 0) ((vector-ref o 4) v))
                 (ros--bridge-stat! br 0))))))
     (vector-ref br 4))))

;;; (ros-bridge-status br) -> ((state . connected|lost) (published . n) (sent . n) (dropped . n) (losses . n))
(define (ros-bridge-status br)
  (let ((s (vector-ref br 7)))
    (list (cons 'state (if (vector-ref br 3) 'connected 'lost)) (cons 'published (vector-ref s 0))
          (cons 'sent (vector-ref s 1)) (cons 'dropped (vector-ref s 2)) (cons 'losses (vector-ref s 3)))))

(define (ros-bridge-stop! br)
  (for-each (lambda (o) (ros-destroy! (vector-ref o 0))) (vector-ref br 4))
  (for-each ros-destroy! (vector-ref br 8))
  (vector-set! br 4 '())
  (vector-set! br 8 '())
  (if (vector-ref br 3) (guard (x (#t #f)) (llip-disconnect (vector-ref br 3))))
  (vector-set! br 3 #f)
  (vector-set! br 5 (+ (millis) 1000000000))
  (set! ros--bridges (ros--remq br ros--bridges)))

(define (ros--bridges-step! node)
  (for-each (lambda (b) (if (eq? (vector-ref b 1) node) (ros-bridge-step! b))) ros--bridges))

;;; ---- the main loop ----------------------------------------------------------------------------
;;; Spin every receiving node without blocking, and finish collected ROS objects.  Chained into
;;; `loop` the way Cuda.scm chains its drain; Linux setup.scm defines no `loop`, so this may be first.
(define (ros--loop-step) (if (pair? ros--receiving) (ros-spin-all! 0)) (%ros-drain!))
(if (defined? 'loop)
    (set! loop (let ((inner loop)) (lambda () (inner) (ros--loop-step))))
    (define loop (lambda () (ros--loop-step))))
