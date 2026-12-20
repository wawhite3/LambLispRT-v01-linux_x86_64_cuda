;;; Copyright 2026 by Frobenius Norm LLC 2026-12-15
;;;
;;; REPORT THIS NODE'S LOOP TIME TO AN INDUSTRIAL NETWORK.  [P354]
;;;
;;; A board already answers `(node-status)` over LLIP, which is what the P350 status board polls.
;;; This file carries the SAME figure out over whatever other transports are configured -- ROS 2,
;;; EtherNet/IP, PROFINET -- so a cell controller sees what the status board sees.
;;;
;;; ONE SOURCE, DELIBERATELY.  Every transport reads `(node-status)`, so no two of them can
;;; disagree about what this node's loop time is.  A transport that computed its own figure would
;;; be a second copy of something the runtime already records.
;;;
;;; A TRANSPORT REGISTERS ONLY IF ITS CODE IS PRESENT AND IT IS CONFIGURED.  Loading this file on a
;;; board that ships none of them is inert: it defines procedures and registers nothing.  That is
;;; why each arm tests `defined?` rather than assuming a manifest.
;;;
;;; EVERY PUBLISH IS GUARDED, AND THAT IS THE LOAD-BEARING PROPERTY.  This runs ON a real-time loop
;;; to report that loop's timing.  An unreachable PLC, a closed socket or a controller mid-restart
;;; must cost one skipped sample, never a missed deadline -- a reporter that can block is worse
;;; than no reporter, because it corrupts the very figure it exists to publish.

;;; ---- the figure ------------------------------------------------------------------------------

;;; `(node-status)` answers a property list; take one key out of it.
(define (loop-report-ref st key)
  (let loop ((l st))
    (cond ((or (null? l) (null? (cdr l))) #f)
          ((eq? (car l) key) (cadr l))
          (else (loop (cddr l))))))

;;; WORST TICK IN THE WINDOW, not an instantaneous one: it is the figure a deadline is judged
;;; against, and the one the status board shows.  #f until a window has closed.
(define (loop-report-sample)
  (and (defined? 'node-status)
       (let ((st (node-status)))
         (list 'name     (loop-report-ref st 'name)
               'worst-ms (loop-report-ref st 'worst-ms)
               'target-ms (loop-report-ref st 'target-ms)
               'deadline-ms (loop-report-ref st 'deadline-ms)
               'verdict  (loop-report-ref st 'verdict)
               'uptime-s (loop-report-ref st 'uptime-s)))))

;;; ---- the transport table ---------------------------------------------------------------------

(define loop-report-sinks '())          ;;;!< ((NAME . PROCEDURE) ...), each taking one sample
(define loop-report-faults '())         ;;;!< ((NAME . LAST-ERROR-STRING) ...), for a console to read
(define loop-report-sent 0)             ;;;!< samples handed to at least one sink
(define loop-report-period-ms 1000)
(define loop-report--next 0)

(define (loop-report-sink! name proc)
  (set! loop-report-sinks (cons (cons name proc) loop-report-sinks))
  ;;; A SINK THAT REGISTERS CLEARS ITS OWN FAULT, AND ONLY ITS OWN.  [B1360]  The fault table is a
  ;;; STATE, not a log: `loop-report-tick!` retries a refused endpoint every period, so an entry left
  ;;; behind after a successful registration reports a failure that has already been undone.
  (set! loop-report-faults (loop-report--without name loop-report-faults))
  name)

(define (loop-report--fault! name e)
  (set! loop-report-faults
        (cons (cons name (cond ((error-object? e) (error-object-message e))
                               ((string? e) e)      ;;;!< a fault we DETECTED rather than caught
                               (else "raised")))
              (loop-report--without name loop-report-faults))))

(define (loop-report--without name l)
  (cond ((null? l) '())
        ((eq? (caar l) name) (cdr l))
        (else (cons (car l) (loop-report--without name (cdr l))))))

;;; Hand one sample to every sink.  A sink that raises is RECORDED and skipped; the others still
;;; get the sample, because one dead controller must not silence the rest.
(define (loop-report-now!)
  ;;; NO SINKS, NO SAMPLE.  `loop-report-sample` calls `(node-status)`, which builds the whole tick
  ;;; histogram as an alist -- on an S3 that is ~200 cells, and every allocation on a board running
  ;;; an allocated cell can drag a GC quantum [B1356].  Sampling with nothing to feed would make this
  ;;; module cost a measurable slice of the loop on a board that never configured it, which is the
  ;;; opposite of the "inert until configured" promise its manifest lines make.
  (if (null? loop-report-sinks)
      #f
  (let ((s (loop-report-sample)))
    (if s
        (begin
          (for-each (lambda (p)
                      (guard (e (#t (loop-report--fault! (car p) e)))
                        ((cdr p) s)))
                    loop-report-sinks)
          (if (pair? loop-report-sinks)
              (set! loop-report-sent (+ loop-report-sent 1)))
          #t)
        #f))))                          ;;;!< no window has closed yet: nothing to report

;;; Call from the loop.  Rate-limited to `loop_report_period_ms`, so the loop pays a clock read on
;;; most passes and a publish on few.
(define (loop-report-tick!)
  (let ((now (millis)))
    (if (>= now loop-report--next)
        (begin (set! loop-report--next (+ now loop-report-period-ms))
               ;;; RETRY THE ENDPOINT UNTIL IT TAKES, on the report period.  A board boots long
               ;;; before its radio associates, so a one-shot `loop-report-start!` registers nothing
               ;;; and the board then reports NOTHING for ever while looking configured.  That is the
               ;;; same race `wifi-tick!` and `nettime-service!` carry their own retries for, and the
               ;;; reason setup.scm's loop calls them every tick rather than once.
               (if (and (null? loop-report-sinks) (setting 'loop_report_ros_host #f))
                   (loop-report-start!))
               (loop-report-now!))
        #f)))

;;; ---- ROS 2, over Zenoh -------------------------------------------------------------------------

;;; THE TYPE IS Float32 BECAUSE THAT IS ONE OF THE TWO TYPES WE CAN HONESTLY ANNOUNCE.  A ROS 2
;;; Zenoh key carries an RIHS01 TYPE HASH, `rtps-type-hashes` holds exactly Float32_ and Twist_, and
;;; ros-rtps.scm states the rule at that table: do not invent a hash, because a wrong one asserts a
;;; type compatibility that may not hold.  Float32 is also the right shape -- a loop time in
;;; milliseconds, with room for sub-millisecond resolution later.
(define loop-report-ros-type "std_msgs/msg/Float32")
(define loop-report-ros-dds  "std_msgs::msg::dds_::Float32_")

(define loop-report-zenoh-ke 11)          ;;;!< our aliases for the two keys; local to this session
(define loop-report-zenoh-live-ke 12)
(define loop-report-zenoh-token 11)
(define loop-report-zenoh-up #f)
(define loop-report-zenoh-host #f)        ;;;!< the router to reopen when the session is lost  [B1378]
(define loop-report-zenoh-port 7447)
(define loop-report-zenoh-retry-at 0)     ;;;!< `millis` before which a lost session is not reopened
(define loop-report-zenoh-retry-ms 10000)
(define loop-report-zenoh-reopens 0)      ;;;!< sessions reopened after a loss
(define loop-report-seq 0)

;;; A GID identifies the writer in the ROS 2 graph and must be stable for this node.
;;;
;;; BUILT ON FIRST USE, NOT AT LOAD, AND THAT IS THE WHOLE POINT OF THIS FILE BEING INERT.  Its
;;; length is `zn-ros-gid-bytes`, which ros-zenoh.scm defines -- reading that at load would make
;;; merely STAGING this file raise on any target that ships it without the Zenoh transport, which
;;; is exactly the "costs filesystem space and nothing else" promise the manifests make for it.
(define loop-report--gid #f)
(define (loop-report-gid)
  (if (not loop-report--gid)
      (let ((b (make-bytevector zn-ros-gid-bytes 0)))
        ;;; STABLE FOR THIS NODE AND DISTINCT BETWEEN NODES -- the comment above demanded the
        ;;; first and a fixed constant gave only that, so every board was ONE writer in the graph.
        ;;; [B1363]
        (let loop ((i 0) (xs '(#x4c #x4c #x4c #x4f)))
          (if (pair? xs) (begin (bytevector-u8-set! b i (car xs)) (loop (+ i 1) (cdr xs)))))
        (if (defined? 'zn-identity-fill!)
            (zn-identity-fill! b 4 (zn-node-identity)))
        (set! loop-report--gid b)))
  loop-report--gid)

(define (loop-report-ros-hash)
  (let ((hit (assoc loop-report-ros-dds rtps-type-hashes)))
    (if hit (cdr hit)
        (error "loop-report: no RIHS01 type hash for" loop-report-ros-dds))))

;;; `loop_report_ros_topic`, default the node's own name -- so two boards do not publish onto one
;;; topic and leave a reader unable to say which loop it is watching.
(define (loop-report-ros-topic)
  (setting 'loop_report_ros_topic
           (string-append "lamblisp_loop_ms_"
                          (or (loop-report-ref (node-status) 'name) "node"))))

;;; ENTRY: a reachable Zenoh router.  EXIT: #t with the topic key declared and a liveliness token
;;; published, so the node appears in the ROS 2 graph AND its data key is known to the router.
(define (loop-report-zenoh-start! host port)
  (let ((domain (setting 'loop_report_ros_domain 0))
        (topic  (loop-report-ros-topic))
        (hash   (loop-report-ros-hash)))
    (set! loop-report-zenoh-host host)
    (set! loop-report-zenoh-port port)
    (and (zp-open! host port)
         (begin
           (zp-send-net!
            (list (zp-declare (zn-declare-keyexpr loop-report-zenoh-ke 0
                                                  (zn-ros-topic-key domain topic
                                                                    loop-report-ros-dds hash)))))
           (zp-send-net!
            (list (zp-declare (zn-declare-keyexpr loop-report-zenoh-live-ke 0
                                                  (zn-ros-liveliness-key-mp
                                                   domain (zn-zid-display zp-zid) 0 1
                                                   (setting 'loop_report_ros_node "lamblisp_board")
                                                   topic loop-report-ros-dds hash)))
                  (zp-declare (zn-declare-token loop-report-zenoh-token
                                                loop-report-zenoh-live-ke #f))))
           (set! loop-report-zenoh-up #t)
           #t))))

;;; The loop time as one Float32 sample.  A SHORT WRITE MEANS THE SESSION IS GONE: the router drops a
;;; session that is silent past its lease without a close we can see, after which every frame goes
;;; out short.  So a short write, or a link the peer closed, takes the session down, and the sink
;;; reopens it on a later period -- no more often than `loop-report-zenoh-retry-ms`, because an
;;; open that is not answered waits for its replies.  [B1378]
(define (loop-report-zenoh-down! why)
  (set! loop-report-zenoh-up #f)
  (set! loop-report-zenoh-retry-at (+ (millis) loop-report-zenoh-retry-ms))
  (if zp-conn (guard (e (#t #f)) (close-port zp-conn)))
  (loop-report--fault! 'ros2 why)
  #f)

(define (loop-report-zenoh-send! s)
  (cond
   ((and loop-report-zenoh-up (not zp-eof?))
    (let ((pay (cdr-encode loop-report-ros-type
                           (list (cons 'data (exact->inexact
                                              (or (loop-report-ref s 'worst-ms) -1))))))
          (att (zn-ros-attachment (+ loop-report-seq 1) (* (millis) 1000000) (loop-report-gid))))
      (set! loop-report-seq (+ loop-report-seq 1))
      (if (zp-send-net! (list (zn-push loop-report-zenoh-ke #f pay #t att)))
          #t
          (loop-report-zenoh-down! "a short write: the router has dropped the session"))))
   (loop-report-zenoh-up (loop-report-zenoh-down! "the router closed the session"))
   ((and loop-report-zenoh-host (>= (millis) loop-report-zenoh-retry-at))
    (set! loop-report-zenoh-retry-at (+ (millis) loop-report-zenoh-retry-ms))
    (if (loop-report-zenoh-start! loop-report-zenoh-host loop-report-zenoh-port)
        (begin (set! loop-report-zenoh-reopens (+ loop-report-zenoh-reopens 1))
               (set! loop-report-faults (loop-report--without 'ros2 loop-report-faults))
               (loop-report-zenoh-send! s))
        #f))
   (else #f)))

;;; ---- bring up whatever this board has ------------------------------------------------------

;;; ENTRY: the transports' own files loaded, their settings present.  EXIT: one sink registered per
;;; transport that is BOTH present and configured; the names are returned, so a caller sees what
;;; will actually report rather than what was asked for.
;;; LOAD THE TRANSPORT ON DEMAND, AND ONLY WHERE A HOST IS CONFIGURED.
;;; The ros-* modules are staged on boards that will never report, and NOTHING IN setup.scm LOADS
;;; THEM -- measured 2026-12-15 on esp32s3-n8r2-01 with a current image: all five files present on
;;; the filesystem, not one of their procedures defined.  `loop-report-start!` then fell through its
;;; `defined?` test, registered no sink AND recorded no fault, which is indistinguishable from
;;; "configured and reporting" unless you go and read `loop-report-sinks` yourself.
;;; Loading here rather than in setup.scm keeps the cost where the capability is wanted: a board
;;; with no `loop_report_ros_host` loads nothing and pays one `assq`.
(define loop-report-transport-files
  '("ros-cdr.scm" "ros-cdr-types.scm" "ros-rtps.scm" "ros-zenoh.scm" "ros-zenoh-session.scm"))

(define (loop-report--load-transport!)
  (for-each (lambda (f)
              (if (file-exists? f) (guard (e (#t #f)) (load f 0))))
            loop-report-transport-files)
  (defined? 'zp-open!))

(define (loop-report-start!)
  (set! loop-report-period-ms (setting 'loop_report_period_ms 1000))
  (let ((ros-host (setting 'loop_report_ros_host #f)))
    (if (and ros-host (not (defined? 'zp-open!)))
        (if (not (loop-report--load-transport!))
            ;;; A HOST IS CONFIGURED AND THE TRANSPORT IS NOT THERE: say so.  An absence recorded
            ;;; nowhere is the failure this module exists to avoid reporting about the loop.
            (loop-report--fault! 'ros2-transport
                                 "a loop_report_ros_host is set but the ros-* transport modules did not load")))
    (if (and ros-host (defined? 'zp-open!) (defined? 'zn-push) (defined? 'cdr-encode))
        (if (guard (e (#t (loop-report--fault! 'ros2 e) #f))
              (loop-report-zenoh-start! ros-host (setting 'loop_report_ros_port 7447)))
            (loop-report-sink! 'ros2 loop-report-zenoh-send!)
            ;;; `zp-open!` answers #f, without raising, when the router is not listening, so the refusal is
            ;;; recorded here.  It is the current state: loop-report-tick! keeps trying.  [B1360]
            (loop-report--fault! 'ros2 "the zenoh session did not open -- a refused connect OR a failed handshake"))))
  (map car loop-report-sinks))
