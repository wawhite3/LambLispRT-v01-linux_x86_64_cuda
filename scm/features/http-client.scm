;;; http-client.scm -- HTTP/1.1 and HTTPS client for LambLisp.
;;; Copyright 2026 by Frobenius Norm LLC 2026-12-13 17:45:00
;;; Free for non-commercial use. Commercial use requires a license.
;;;
;;; One call makes one request and returns the whole response.  The URL's scheme picks the
;;; transport: `http://` is plain TCP, `https://` is TLS with the server's certificate checked.
;;;
;;;   (http-get "http://192.168.1.10:8080/status")                       -> body string
;;;   (http-post "https://api.example.com/v1/items"
;;;              '(("Content-Type" . "application/json"))
;;;              "{\"name\": \"boiler-7\"}"
;;;              ca-pem)                                                 -> body string
;;;   (http-request 'PUT url headers body ca-pem)                        -> (status headers body)
;;;
;;; HTTPS NEEDS A CERTIFICATE AUTHORITY.  Pass the CA's PEM text as the last argument.  Without one
;;; the connection is refused rather than made unverified; the symbol 'insecure-skip-verify accepts
;;; any certificate, and says so in its name.  The device's clock must be set before an HTTPS
;;; request: a certificate's validity dates cannot be checked against a clock still at 1970.
;;;
;;; THESE CALLS BLOCK until the response is complete or the connection fails.  The TLS handshake
;;; alone takes a few hundred milliseconds on an ESP32.  Make requests outside a loop's critical
;;; phase.
;;;
;;; RESPONSES: `http-get` and `http-post` return the body as a string and raise on any status
;;; outside 200-299, with the status and the body as irritants.  `http-request` raises only when
;;; the exchange itself fails, and returns (status headers body): status an integer, headers an
;;; alist of lower-cased names to values, body a bytevector -- `http-body-string` decodes it as
;;; UTF-8.  Bodies sent with a Content-Length, chunked, or delimited by the connection closing are
;;; all read.  A body larger than `http-max-body` bytes is refused (Content-Length) or abandoned
;;; (chunked or close-delimited) with an error, so a server cannot exhaust the heap.

(define http-max-body 1048576)                                ;;;!< bytes; set! to change

;;; ---- URLs ------------------------------------------------------------------------------------

(define (http--index-of s ch start)
  (let ((n (string-length s)))
    (let lp ((i start))
      (cond ((>= i n) #f)
            ((char=? (string-ref s i) ch) i)
            (else (lp (+ i 1)))))))

(define (http--prefix? pre s)
  (and (>= (string-length s) (string-length pre))
       (string=? (string-downcase (substring s 0 (string-length pre))) pre)))

;;; (http-parse-url "https://h:8443/p?q") -> (tls? host port path)
(define (http-parse-url url)
  (let* ((tls? (http--prefix? "https://" url))
         (rest (cond (tls? (substring url 8 (string-length url)))
                     ((http--prefix? "http://" url) (substring url 7 (string-length url)))
                     (else (error "http: URL must begin http:// or https://" url))))
         (slash (http--index-of rest #\/ 0))
         (authority (if slash (substring rest 0 slash) rest))
         (path (if slash (substring rest slash (string-length rest)) "/"))
         (colon (http--index-of authority #\: 0))
         (host (if colon (substring authority 0 colon) authority))
         (port (if colon
                   (string->number (substring authority (+ colon 1) (string-length authority)))
                   (if tls? 443 80))))
    (if (or (= (string-length host) 0) (not (integer? port)))
        (error "http: bad host or port in URL" url))
    (list tls? host port path)))

;;; ---- the wire --------------------------------------------------------------------------------

;;; One line without its line ending.  HTTP ends lines with CR LF; `read-line` stops at LF.
(define (http--read-line port)
  (let ((line (read-line port)))
    (if (eof-object? line)
        line
        (let ((n (string-length line)))
          (if (and (> n 0) (char=? (string-ref line (- n 1)) #\return))
              (substring line 0 (- n 1))
              line)))))

(define (http--trim s)
  (let* ((n (string-length s))
         (a (let lp ((i 0)) (if (and (< i n) (char-whitespace? (string-ref s i))) (lp (+ i 1)) i)))
         (b (let lp ((i n)) (if (and (> i a) (char-whitespace? (string-ref s (- i 1)))) (lp (- i 1)) i))))
    (substring s a b)))

(define (http--request-bytes method host port tls? path headers body)
  (let* ((default-port (if tls? 443 80))
         (host-hdr (if (= port default-port) host (string-append host ":" (number->string port))))
         (names (map (lambda (h) (string-downcase (car h))) headers))
         (head (string-append
                (symbol->string method) " " path " HTTP/1.1\r\n"
                "Host: " host-hdr "\r\n"
                "Connection: close\r\n"
                (if (member "user-agent" names) "" "User-Agent: LambLisp\r\n")
                (apply string-append
                       (map (lambda (h) (string-append (car h) ": " (cdr h) "\r\n")) headers))
                (if body
                    (string-append "Content-Length: " (number->string (bytevector-length body)) "\r\n")
                    "")
                "\r\n")))
    (if body (bytevector-append (string->utf8 head) body) (string->utf8 head))))

;;; Exactly n bytes, or an error if the connection ends first.
(define (http--read-n port n)
  (let lp ((need n) (parts '()))
    (if (= need 0)
        (apply bytevector-append (reverse parts))
        (let ((b (read-bytevector need port)))
          (if (eof-object? b)
              (error "http: connection closed inside the body" need)
              (lp (- need (bytevector-length b)) (cons b parts)))))))

(define (http--too-big n)
  (error "http: response body exceeds http-max-body" n http-max-body))

(define (http--read-chunked port)
  (let lp ((total 0) (parts '()))
    (let ((line (http--read-line port)))
      (if (eof-object? line) (error "http: connection closed inside a chunked body"))
      (let* ((semi (http--index-of line #\; 0))
             (size (string->number (http--trim (if semi (substring line 0 semi) line)) 16)))
        (cond ((not size) (error "http: bad chunk size" line))
              ((= size 0)                                     ;;;!< last chunk; skip trailers
               (let skip () (let ((t (http--read-line port)))
                              (if (not (or (eof-object? t) (string=? t ""))) (skip))))
               (apply bytevector-append (reverse parts)))
              ((> (+ total size) http-max-body) (http--too-big (+ total size)))
              (else
               (let ((chunk (http--read-n port size)))
                 (http--read-line port)                       ;;;!< the CR LF after the chunk
                 (lp (+ total size) (cons chunk parts)))))))))

(define (http--read-to-close port)
  (let lp ((total 0) (parts '()))
    (let ((b (read-bytevector 4096 port)))
      (cond ((eof-object? b) (apply bytevector-append (reverse parts)))
            ((> (+ total (bytevector-length b)) http-max-body)
             (http--too-big (+ total (bytevector-length b))))
            (else (lp (+ total (bytevector-length b)) (cons b parts)))))))

(define (http--read-response port method)
  (let* ((status-line (http--read-line port))
         (_ (if (eof-object? status-line) (error "http: connection closed before a response")))
         (sp1 (http--index-of status-line #\space 0))
         (status (and sp1 (http--prefix? "http/" status-line)
                      (string->number (substring status-line (+ sp1 1)
                                                 (min (string-length status-line) (+ sp1 4))))))
         (_ (if (not status) (error "http: not an HTTP response" status-line)))
         (headers (let lp ((acc '()))
                    (let ((line (http--read-line port)))
                      (cond ((or (eof-object? line) (string=? line "")) (reverse acc))
                            ((http--index-of line #\: 0)
                             => (lambda (c)
                                  (lp (cons (cons (string-downcase (substring line 0 c))
                                                  (http--trim (substring line (+ c 1)
                                                                         (string-length line))))
                                            acc))))
                            (else (lp acc))))))
         (te (assoc "transfer-encoding" headers))
         (cl (assoc "content-length" headers))
         (body (cond ((or (eq? method 'HEAD) (< status 200) (= status 204) (= status 304))
                      (bytevector))
                     ((and te (string-contains (string-downcase (cdr te)) "chunked"))
                      (http--read-chunked port))
                     (cl (let ((n (string->number (cdr cl))))
                           (cond ((not (and (integer? n) (>= n 0)))
                                  (error "http: bad Content-Length" (cdr cl)))
                                 ((> n http-max-body) (http--too-big n))
                                 (else (http--read-n port n)))))
                     (else (http--read-to-close port)))))
    (list status headers body)))

;;; ---- public ----------------------------------------------------------------------------------

;;; (http-request method url [headers [body [tls]]]) -> (status headers body)
;;; method: a symbol, e.g. 'GET.  body: a string (sent as UTF-8), a bytevector, or #f.
;;; tls: for https, the CA's PEM text or 'insecure-skip-verify.
(define (http-request method url . opt)
  (let* ((headers (if (pair? opt) (car opt) '()))
         (body0 (if (and (pair? opt) (pair? (cdr opt))) (cadr opt) #f))
         (tls (if (and (pair? opt) (pair? (cdr opt)) (pair? (cddr opt))) (caddr opt) #f))
         (body (if (string? body0) (string->utf8 body0) body0))
         (u (http-parse-url url))
         (tls? (car u)) (host (cadr u)) (port (caddr u)) (path (cadddr u))
         (conn (if tls?
                   (if tls
                       (open-tls-client-port host port tls)
                       (error "http: an https URL needs a CA certificate, or 'insecure-skip-verify" url))
                   (open-tcp-client-port host port))))
    (if (not (port? conn)) (error "http: cannot connect" host port))
    (dynamic-wind
     (lambda () #f)
     (lambda ()
       (write-bytevector (http--request-bytes method host port tls? path headers body) conn)
       (flush-output-port conn)
       (http--read-response conn method))
     (lambda () (close-port conn)))))

(define (http-status r)  (car r))
(define (http-headers r) (cadr r))
(define (http-body r)    (caddr r))
(define (http-header r name)                                  ;;;!< value string, or #f
  (let ((p (assoc (string-downcase name) (cadr r)))) (and p (cdr p))))
(define (http-body-string r) (utf8->string (caddr r)))

(define (http--ok-body r)
  (if (and (>= (car r) 200) (< (car r) 300))
      (http-body-string r)
      (error "http: HTTP status" (car r) (http-body-string r))))

;;; (http-get url [headers [tls]]) -> body string
(define (http-get url . opt)
  (http--ok-body (http-request 'GET url (if (pair? opt) (car opt) '()) #f
                               (if (and (pair? opt) (pair? (cdr opt))) (cadr opt) #f))))

;;; (http-post url headers body [tls]) -> body string
(define (http-post url headers body . opt)
  (http--ok-body (http-request 'POST url headers body (if (pair? opt) (car opt) #f))))
