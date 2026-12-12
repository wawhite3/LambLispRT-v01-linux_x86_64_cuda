;;; Copyright 2026 by Frobenius Norm LLC 2026-05-25
;;; Free for non-commercial use. Commercial use requires a license.
;;; rxrs_syntax.scm -- syntax-rules overrides for common special forms.
;;;
;;; These redefine C++ T_MOP3_NPROC versions as T_MACRO so that:
;;; (a) the bytecode compiler can inline them via macroexpand1 at compile time,
;;; (b) they expand hygienically.
;;;
;;; Load after rxrs_syntax_rules.scm so these use the Scheme syntax-rules.

;;; -----------------------------------------------------------------------
;;; R5RS 4.2.1  when / unless
;;; -----------------------------------------------------------------------

(define when
  (syntax-rules ()
    ((when test)
     (if #f #f))
    ((when test body ...)
     (if test (begin body ...) (if #f #f)))))

(define unless
  (syntax-rules ()
    ((unless test)
     (if #f #f))
    ((unless test body ...)
     (if (not test) (begin body ...) (if #f #f)))))

;;; -----------------------------------------------------------------------
;;; R5RS / R7RS 4.2.1  case
;;; -----------------------------------------------------------------------

(define case
  (syntax-rules (else =>)
    ((case key)
     (if #f #f))
    ((case key (else => proc))
     (proc key))
    ((case key (else expr ...))
     (begin expr ...))
    ((case key ((datum ...) => proc) rest ...)
     (if (memv key (quote (datum ...)))
       (proc key)
       (case key rest ...)))
    ((case key ((datum ...) expr ...) rest ...)
     (if (memv key (quote (datum ...)))
       (begin expr ...)
       (case key rest ...)))))

;;; -----------------------------------------------------------------------
;;; R5RS 4.2.2  letrec / letrec*
;;; Redefining as T_MACRO lets the bytecode compiler expand these at compile
;;; time instead of blocking on nproc-call.
;;; -----------------------------------------------------------------------

;;; An EMPTY body is a SYNTAX ERROR (R7RS 4.2.2: a <body> is one or more expressions), and letrec
;;; needs its own rule because its expansion's body is never empty.  These first rules must stay
;;; FIRST: syntax-rules tries patterns in order, and the general rules below match an empty body
;;; too.  [B190]
(define letrec
  (syntax-rules ()
    ((letrec (binding ...))
     (error "letrec: empty body -- a letrec body needs at least one expression (R7RS 4.2.2)"))
    ((letrec () body ...)
     (let () body ...))
    ((letrec ((var init) ...) body ...)
     (let ((var #f) ...)
       (set! var init) ...
       body ...))))

(define letrec*
  (syntax-rules ()
    ((letrec* (binding ...))
     (error "letrec*: empty body -- a letrec* body needs at least one expression (R7RS 4.2.2)"))
    ((letrec* () body ...)
     (let () body ...))
    ((letrec* ((var init) ...) body ...)
     (let* ((var #f) ...)
       (set! var init) ...
       body ...))))

;;; -----------------------------------------------------------------------
;;; R7RS 4.2.2  let-values / let*-values
;;; -----------------------------------------------------------------------

;;; `formals` IS ONE PATTERN VARIABLE, NOT `(var ...)`.  R7RS 4.2.2 gives each <formals> the same
;;; syntax as LAMBDA formals -- `(x y)`, `(x . rest)`, `rest`, `()` -- and an ellipsis cannot match
;;; an improper list, so the whole formals is handed to `lambda` unchanged.  [B864]
;;;
;;; This shadows the C++ `mop3_let_values`; `scm/tests/ll_tests/shadow-policy.scm` asserts which
;;; implementation is in force.  [P278]
(define let-values
  (syntax-rules ()
    ((let-values () body ...)
     (begin body ...))
    ((let-values ((formals expr) rest ...) body ...)
     (call-with-values (lambda () expr)
       (lambda formals (let-values (rest ...) body ...))))))

(define let*-values
  (syntax-rules ()
    ((let*-values () body ...)
     (begin body ...))
    ((let*-values ((formals expr) rest ...) body ...)
     (call-with-values (lambda () expr)
       (lambda formals (let*-values (rest ...) body ...))))))

;;; -----------------------------------------------------------------------
;;; R7RS 4.2.6  make-parameter / parameterize -- IMPLEMENTED, NOT STUBBED.
;;; The real definitions are in rxrs_continuations.scm (P168), which
;;; setup.scm loads BEFORE this file so the symbols are already bound when
;;; the bytecode compiler resolves them here.
;;;
;;; DO NOT RE-ADD A STUB FOR THESE.  A stub defined in this file loads
;;; AFTER rxrs_continuations.scm and therefore SILENTLY OVERRIDES the
;;; working implementation -- the symptom is that every parameterize /
;;; dynamic-wind / call/cc test raises "not yet implemented" while the
;;; implementation file loads without error, which reads like the shim
;;; failed rather than like it was overwritten.
;;; -----------------------------------------------------------------------

;;; -----------------------------------------------------------------------
;;; RE-ENTRANT call/cc is a deliberate hard-real-time design gap: it needs a heap-allocated
;;; continuation the bounded-pause GC is built to avoid.  [P168]
;;; -----------------------------------------------------------------------

;;; call/cc, call-with-current-continuation and dynamic-wind are IMPLEMENTED in
;;; rxrs_continuations.scm (P168), loaded before this file.  call/cc there is
;;; ESCAPE-ONLY -- an escape is a tagged raise -- which covers the escape-shaped
;;; uses and NOT re-entrant ones (invoking k after its extent has exited).  The
;;; remaining r5rs-pitfall cases are exactly the re-entrant ones.  Again: do not
;;; re-add a stub here, it would load later and override the real definition.

;;; define-library / import / only / except / prefix / rename are IMPLEMENTED in
;;; scm/rxrs/rxrs_library.scm (P189), loaded from setup.scm just after this file.

