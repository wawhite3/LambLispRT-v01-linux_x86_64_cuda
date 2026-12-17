;;; Copyright 2026 by Frobenius Norm LLC 2026-12-16 18:20:00
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; Ethernet.scm -- bring up the wired network at boot, on a board that has it.
;;;
;;; Settings, all optional:
;;;   (eth . 0)              do not start Ethernet (default 1)
;;;   (eth_wait . 100)       tenths of a second to wait for an address; 0 does not wait
;;;   (eth_ip . ("10.0.0.5" "10.0.0.1" "255.255.255.0" "10.0.0.1"))
;;;                          fixed address, gateway, subnet mask and DNS server, in place of DHCP
;;;
;;; The wait ends as soon as there is an address, and after 4 seconds if no cable is connected.  A
;;; cable connected later still gets an address; `(net-up?)` says when.  The LLIP server opens once,
;;; at boot, so it needs a network by then.

(define (eth-start!)
  (let ((pin (lambda (name) (cdr (dict-ref? Pins name)))))
    (Ethernet.begin (pin 'pin-eth-cs) (pin 'pin-eth-int) (pin 'pin-eth-rst)
		    (pin 'pin-eth-sclk) (pin 'pin-eth-miso) (pin 'pin-eth-mosi))))

(define (eth-await! tenths)
  (let loop ((n 0))
    (cond ((Ethernet.isConnected) #t)
	  ((>= n tenths) #f)
	  ((and (>= n 40) (not (Ethernet.linkUp))) #f)
	  (else (delay-ms 100) (loop (+ n 1))))))

(when (positive? (setting 'eth 1))
  (if (not (eth-start!))
      (warn "Ethernet: the chip did not answer\n")
      (let ((ip (setting 'eth_ip #f)))
	(if ip (apply Ethernet.config ip))
	(if (eth-await! (setting 'eth_wait 100))
	    (syslog "Ethernet up: ~a, ~a Mbit/s\n" (Ethernet.localIP) (Ethernet.linkSpeed))
	    (warn "Ethernet: no ~a yet -- continuing\n" (if (Ethernet.linkUp) "address" "cable"))))))

