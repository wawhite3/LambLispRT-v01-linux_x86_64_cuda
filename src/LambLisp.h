// Copyright 2026 by Frobenius Norm LLC 2026-05-16
// Free for non-commercial use. Commercial use requires a license.
#ifndef LL_LAMB_H
#define LL_LAMB_H

#include "ll_platform_generic.h"

/*! @file
  This file is the header file required to use LambLisp.

  The LambLisp abstract machine is built on a solution stack of several parts:
  -  Part 0 is in the generic platform header file, containing definitions for foundational element of the underlying system.
  -  Part 1 contains definitions for general-purpose low-level data types and utility functions.
  -  Part 2 defines the Cell structure and its accessors.
  -  Part 3 defines the LambLisp Virtual Machine.
*/

//! @name Scheme partially defines *ports*, but LambLisp tries to keep them abstracted as far as possible, traceable back to the RxRS specifications.
//!@{
class LL_Port;			//!<This is a placeholder for the underlying C++ port defined elsewhere,  Here we only need pointers to instances of it.
typedef LL_Port Port_t;		//!<An alias for the underlying port implementation, conforming to the LambLisp VM shared type nomenclature.
typedef Port_t *Portst_t;	//!<A pointer to the shared type representing a *port* as described in the RxRS specifications.
//!@}

//!Facility to automatically delete C++ objects from Lisp.
typedef void CPPDeleter(void *cpp_obj);
typedef CPPDeleter *CPPDeleterPtr;

class Cell;		//forward
extern void (*ll_bvec_ext_hook)(const void *data);	//!< When set, called with the data pointer before the data of a T_BVEC_EXT is handed out.  The CUDA driver sets it while kernels it launched without waiting may still be writing GPU array memory, so the CPU never reads that memory early, and while device-memory GPU arrays exist, so the CPU never reads memory it cannot address.
typedef Cell *Sexpr_t;	//!<A symbolic expression is a pointer to a cell.

//! THE SENTINELS ARE COMPILE-TIME CONSTANTS.
extern Cell _NIL_, _HASHT_, _HASHF_, _OBJ_EOF_, _OBJ_UNDEF_, _OBJ_VOID_, _OBJ_NOSLOT_, _OBJ_FREED_, _OBJ_SYSERROR_;
extern Cell _OBJ_EMPTY_STR_, _OBJ_EMPTY_SVEC_, _OBJ_EMPTY_BVEC_;

class DatumLabels;	//!<Per-cell colour/label table used when writing cyclic or shared structure.
//! R7RS write modes: which datum labels the writer emits (SRFI-38 / R7RS 6.13.3).
enum class WriteMode { Simple, Cyclic, Shared };	//!<Simple=no labels; Cyclic=label cycle nodes (write/display); Shared=label all nodes seen >=2 (write-shared).
//! Render `obj` to a String, applying datum labels according to `mode`.

/*! @name These singletons exist outside the general cell population.
  Lisp implementations are notoriously variable on the type and details of NIL.  In some, NIL is a *well-known symbol*, whose type is *list* and
  whose *car* and *cdr* are also NIL (pointing to itself).

  In *Scheme*, there is no symbol NIL but the empty parenthesis are used as in ().  The empty list is its own type, which is is a list, and an atom, but not a pair.
  In LambLisp, the singleton Cell NIL is allocated statically with the appropriate initializers to fill the role.
  
  Several other statically allocated symbols are also defined in this group.  They are available at compile time.
*/
//!@{
constexpr Sexpr_t NIL = &_NIL_;		//!<The empty list.
constexpr Sexpr_t HASHT = &_HASHT_;		//!<The canonical *true* value.
constexpr Sexpr_t HASHF = &_HASHF_;		//!<The canonical *false* value.
constexpr Sexpr_t OBJ_EOF = &_OBJ_EOF_;		//!<A single EOF object is used to indicate end-of-file on all ports.
constexpr Sexpr_t OBJ_UNDEF = &_OBJ_UNDEF_;	//!<A single UNDEF object, used to initialize a Cell having no immediate default value, and as the UNBOUND-VARIABLE marker. It is **NOT** the RxRS unspecified value -- that is `OBJ_VOID`.  If you are reaching for a value meaning "no result", you want OBJ_VOID; UNDEF means "no binding", and the two must stay distinct or a failed lookup becomes indistinguishable from a legitimate unspecified result.
constexpr Sexpr_t OBJ_VOID = &_OBJ_VOID_;	//!<The RxRS unspecified value.
constexpr Sexpr_t OBJ_FREED = &_OBJ_FREED_;	//!<The car of EVERY cell sitting on the free list.
constexpr Sexpr_t OBJ_NOSLOT = &_OBJ_NOSLOT_;	//!<The T_SVEC_IMM "this slot does not exist" marker.
constexpr Sexpr_t OBJ_EMPTY_STR  = &_OBJ_EMPTY_STR_;	//!<THE zero-length string.  Every `(string)`, `(make-string 0)`, `(substring s i i)` and `(string-copy "")` IS this cell, so `(eqv? "" "")` is `#t` -- R7RS leaves that unspecified and this is the answer Chez gives.  Sharing is safe because no index into a zero-length string is valid, so nothing can mutate or distinguish one.  @internal [B1081] @endinternal
constexpr Sexpr_t OBJ_EMPTY_SVEC = &_OBJ_EMPTY_SVEC_;	//!<THE zero-length vector; same contract as OBJ_EMPTY_STR.  @internal [B1081] @endinternal
constexpr Sexpr_t OBJ_EMPTY_BVEC = &_OBJ_EMPTY_BVEC_;	//!<THE zero-length bytevector; same contract as OBJ_EMPTY_STR.  @internal [B1081] @endinternal
constexpr Sexpr_t OBJ_SYSERROR = &_OBJ_SYSERROR_;	//!<A single instance of T_ERROR, statically allocated with a fixed size buffer (also statically allocated) for use by Cell-level errors
//!@}

/*! \name Small-integer cache bounds -- THESE TWO NUMBERS ARE A 12-BIT ADC, NOT A GUESS.
  A 12-bit ADC reads `-2048..2047` signed or `0..4095` unsigned, and the union
  of those two conventions is exactly the range below.  On a sensor-driven embedded target ADC
  samples are the highest-frequency small integers a program handles, so every reading -- and every
  intermediate that stays in range -- costs NO ALLOCATION AT ALL: `mk_integer()` returns the cached
  cell.  That is the whole reason the cache exists at this width.
*/
//!@{
#ifndef SINT_CACHE_MIN_CFG
#define SINT_CACHE_MIN_CFG (-2048)
#endif
#ifndef SINT_CACHE_MAX_CFG
#define SINT_CACHE_MAX_CFG ( 4096)
#endif
static const LL_int32 SINT_CACHE_MIN  = SINT_CACHE_MIN_CFG;                               //!<Smallest cached integer -- signed 12-bit ADC floor.
static const LL_int32 SINT_CACHE_MAX  = SINT_CACHE_MAX_CFG;                               //!<Largest cached integer -- the EXCLUSIVE bound of a 12-bit ADC range check, `(< adc 4096)`; the ceiling itself is 4095.
static const LL_int32 SINT_CACHE_SIZE =  SINT_CACHE_MAX - SINT_CACHE_MIN + 1; //!<Number of cached cells (6145).
extern Cell *sint_cache_cells;                                             //!<Base of the cache array; index = value - SINT_CACHE_MIN.
//!@}

/*! @class Cell
  The Cell class is the foundational class for the LambLisp Virtual Machine.

  Nearly all the Cell methods are *inline* for performance.
  A Cell has only getters and setters; there are no other side effects.
  Cell fields are changed only through explicit requests, and not as the result of any other mutations.
  This means that Cells do not participate in garbage collection, which is managed from outside the Cell class.
  Indeed, there is no concept within the Cell that there might be a plurality of them; only the behavior of a single Cell is defined.

  A Cell may be one of several types.  Historically, the number of types varied with the variant of Lisp.
  In LambLisp, there are Cell types that correspond directly to the types described in the *Scheme RxRS* specifications (integers, procedures etc),
  and there are additional types that implement underlying behavior to support the higher-level language (thunks, dictionaries).

  For example, LambLisp supports several types of *strings* internally, depending on whether the character are stored on the heap,
  in externally-provided memory, or immediately within the cell (for fast operations on short strings).  Each of these *string* types
  is compatible with the string type in the *Scheme RxRS* specifications.  Likewise, bytevectors have external and immediate variants.
  
  LambLisp also supports specialized *pair* types, such as the LambLisp *dictionary*.
  These act as *Lisp* pairs for purposes of allocation and garbage collection, but their specialized operators are executed by the underlying LambLisp virtual machine and therefore operate at C++ speed.

  The Cell type enumeration is purposefully ordered in such a way as to allow efficient integer comparisons instead of a C switch in most cases,
  enhancing runtime performance as well as garbage collection.

  | Cell enumeration characteristics:                                              |
  |--------------------------------------------------------------------------------|
  | Cells requiring submarking                                                     |
  | Cells requiring finalizing                                                     |
  | Simple atoms: immediate cell types like bool char int real etc                 |
  | External (non-GC) objects and pointers to native C++ code                      |
  | Cells that point to C++-allocated objects, paired with optional GC finalizers. |
  | "well-known singleton atoms" such as NIL, undefined, and void types.           |
  | Pair - the Cell type that responds to the Lisp *pair?* predicate.              |
  | Other pairs - specialized pair types                                           |

  With this ordering of Cell types, the solution to many common cases during expression evaluation can be obtained with an inequality,
  rather than a C++ *switch* statement.
  This provides a significant performance boost, because the most common cases are checked first, and the total number of cases is reduced.
  
  | Cell optimized type tests                                                                                                          |
  |-------------------------------------------------------------------------------------------------------------------------------|
  | (Types <  "simple atoms") need specialized GC marking and heap reclamation.                                                   |
  | (Types <= "cells requiring finalizing") need specialized GC heap reclamation.                                                 |
  | (Types >= T_NIL) are lists.                                                                                                   |
  | (Types >= T_PAIR) are pairs (but not only *Lisp* pairs, extended pairs too).                                                   |
  | (Types != T_PAIR) are atoms, including numbers, strings, vectors, and singletons such as NIL.                                 |
  | (Types >  T_PAIR) are extended pairs, used for specialized lists known to LambVM, but receiving regular *pair* GC processing. |

  There are cases where the ordering does not help so much.  For example the LambLisp type system allows for several types of strings.
  Because the type system is ordered according to GC requirements, these are not adjacent in the enumeration and less amenable to inequality tests.
  For these cases, there is a cell feature matrix available to be queried by type and feature.
  This allows the determination to be made with an array lookup, which is faster than several sequential tests or a C *switch*,
  putting a permanent cap on the cost of a type check.  It also allows other details such as `is-immediate?` to be implemented inexpensively.

  The garbage collector states are ordered for similar reasons.  See the garbage collector chapter for details on the Cell life cycle.
*/
unsigned long roundup(unsigned long val, unsigned long nearest);	//!<Round up the value to the nearest multiple, and return the result.
unsigned long roundup2n(unsigned long val);				//!<Round up the value to the nearest power of 2, and return the result.

//!Raise a catchable error when an autobuf_t is asked to exceed its hard cap.  Out of line
//!because ll_vm_util.h is included before Cell is visible in some translation units; the
//!definition lives in ll_vm_util.cpp, which has LambLisp.h.  NEVER RETURNS.
void autobuf_overflow(const char *me, unsigned long needed, unsigned long maxsz);
//!Raise "out of memory" for an autobuf_t whose growth allocation failed below its cap.  NEVER RETURNS.
void autobuf_nomem(const char *me, unsigned long needed, unsigned long bytes);

/*!
  This template type provides a simple auto-sizing buffer, using the target type copy constructor.
  DEBT make special autobuf types for char and byte to reduce resizing time.
*/
template <typename _T_>
class autobuf_t {
public:
  autobuf_t()	{ _min_ = 32; _incr_ = 8; _max_ = 65536; Nitems = 0;  items = 0; _fastram_ = false; }
  ~autobuf_t()	{ reset(); }
  void reset()	{ if (items) { if (_fastram_) ll_fastram_free(items); else delete[] items; }  items = 0;  Nitems = 0; }

  /*! Ask for this buffer's storage to prefer FAST RAM, with automatic migration to SLOW RAM if it
    ever outgrows what fast can give.  OFF BY DEFAULT: fast RAM is the scarce pool, so a buffer
    takes it only by saying so.
  */
  void use_fastram()
  {
    if (_fastram_) return;				//!< idempotent
    if (!items) { _fastram_ = true; return; }	//!< the normal case: nothing allocated yet
    _T_ *newitems = (_T_ *) ll_fastram_alloc_bytes(Nitems * sizeof(_T_));
    if (!newitems) return;			//!< cannot move -- keep the buffer AND the old policy
    for (int i=0; i<Nitems; i++) newitems[i] = items[i];
    delete[] items;				//!< still the OLD policy's allocator here, by construction
    items  = newitems;
    _fastram_ = true;				//!< flipped only once the storage actually matches it
  }

  //!Set the size limits for this autobuf.  Buffer will be resized if needed.
  unsigned long size(   unsigned long minsz, unsigned long incr, unsigned long maxsz) { _min_ = minsz;  _incr_ = incr;  _max_ = maxsz; upsize(_min_);  return Nitems; }

  unsigned long size(	unsigned long needed)	{ if (needed > Nitems) upsize(needed);  return Nitems; }	//!<Ensure that the buffer is at least the given size, and return the size.
  _T_ *fill(	 _T_ f, unsigned long needed)	{ if (needed > Nitems) upsize(needed);  for (int i=0; i<Nitems; i++) items[i] = f; return items; }	//!<Fill this autobuf with a given value.
  _T_ *buf(		unsigned long needed)	{ if (needed > Nitems) upsize(needed);  return items; }		//!<Return the address of this autobuf's elements.

  unsigned long size(void)	{ return Nitems; }		//!<Return the current size of this autobuf.
  unsigned long maxsize(void)	{ return _max_; }		//!<Return the hard upper bound (_max_) on this autobuf's size.
  _T_ *fill(_T_ f)		{ return fill(f, Nitems); }	//!<Fill this autobuf with a given value.
  _T_ *buf(void)		{ return items; }		//!<Return a pointer to the elements in this autobuf.
  
private:
  unsigned long _min_, _incr_, _max_;
  unsigned long Nitems;
  _T_ *items;
  bool _fastram_;		//!< true => storage from ll_fastram_alloc_bytes(); see use_fastram().

  void upsize(unsigned long needed)
  {
    ME("autobuf_t<>::upsize()");
    
    const unsigned long asked = needed;   //!< what the CALLER requires, BEFORE any rounding
    if (needed < _min_) needed = _min_;
    else needed = roundup(needed, _incr_);
    if (needed > _max_ && asked <= _max_) needed = _max_;
    if (needed > _max_) autobuf_overflow(me, needed, _max_);

    if (needed > Nitems) {
      _T_ *newitems = _fastram_ ? (_T_ *) ll_fastram_alloc_bytes(needed * sizeof(_T_))
	: new _T_[needed];	//DEBT no c++ equivalent of realloc()
      if (!newitems) autobuf_nomem(me, needed, needed * sizeof(_T_));   //!< fast-RAM arm is nothrow; new[] throws
      if (items) {
	for (int i=0; i<Nitems; i++) newitems[i] = items[i];
	if (_fastram_) ll_fastram_free(items); else delete[] items;
	items  = 0;
	Nitems = 0;
      }
      items  = newitems;
      Nitems = needed;
    }
  }
  
};

typedef autobuf_t<Sexpr_t> autobuf_Sexpr_t;
typedef autobuf_t<byte> autobuf_byte_t;
typedef autobuf_t<char> autobuf_char_t;

class Cell {
public:
  /*! \name Static Cell constructors, used only for "well-known" atomic cells (nil, true, false etc).
    
    In general, it is best not to do anything complex at static construction time.  There is no guarantee that dependencies will be ready.
    In particular, use of the terminal may cause the system to crash.
    Most applications should leave any construction activities to more purposeful code at runtime, using only cells obtained through *cons*.
  */
  ///@{
  Cell() {}
  
  Cell(Word_t typ, Word_t  w1, Word_t  w2)	{ type(typ);  rplaca(w1);  rplacd(w2); }
  Cell(Word_t typ, Sexpr_t w1, Sexpr_t w2)	{ type(typ);  rplaca((Word_t) w1);  rplacd((Word_t) w2); }
  ///@}

  /*! \name Cell type enumeration

    | Note the following properties of this enumeration:                                                                             |
    |--------------------------------------------------------------------------------------------------------------------------------|
    | NIL is a singleton, in the middle of the enumeration.                                                                          |
    | Types <= NIL are atoms.                                                                                                        |
    | Types >= NIL are lists.                                                                                                        |
    | Types >  NIL are pairs.                                                                                                        |
    | Types <= T_PORT_HEAP are heap-allocated objects, requiring specialized finalizing but not specialized marking.                 |
    | Types <= T_ANY_HEAP_SVEC are heap allocated vectors requiring specialized marking in addition to finalizing.                   |
    | For Scheme purposes, there is one `pair` type, but there are several other specialized `pair` types that facilitate execution. |
    | These additional `pair` types are *atoms*, but list operations such as `car`, `cdr`, and `append` can operate on them.         |

  */
  //!@{
  enum {
    //Complex atoms first
    T_SVEC_HEAP=0,	//!<(LL_int32 Sexpr_t[])	A vector of Sexprs is a (len Sexpr_t*) pair.
    T_SVEC2N_HEAP,	//!<(LL_int32 Sexpr_t[]) 	Same as vector, but length must be a power of 2; useful for hash tables.
    
    T_ANY_HEAP_SVEC = T_SVEC2N_HEAP,	//!<Any types less than or equal to this are heap-stored vectors of S-expressions.  They need specialized marking at GC time.
    
    T_SYM_HEAP,		//!<(LL_int32 Charst_t)	Symbol is a (hash char*) pair.
    T_BVEC_HEAP,	//!<(LL_int32 Bytest_t)	Bytevector is a (len byte*) pair.
    T_BIGNUM,		//!<(LL_int32 Bytest_t) Arbitrary-precision integer; same layout as T_BVEC_HEAP: car=byte-length, cdr=ptr to payload [sign_nlimbs int32][limb0 LL_int32]...

    T_STR_HEAP,		//!<(LL_int32 Charst_t)	car=BYTE length, cdr=ptr to a payload allocated len+1 and ZEROED -- EXACTLY the shape of T_BVEC_HEAP above, which is the physical half of "a string is a bytevector".  The car IS maintained at every site that builds or resizes a string; what is missing is a READER -- any_str_get_length() still calls strlen(), so string-length scans the buffer twice while the byte length sits here.  The CHARACTER length is genuinely absent.
    T_CPP_HEAP,		//!<(ptr-to-cpp-deleter ptr-to-cpp-object)   Deleter is a function ```void f(void *cpp_obj)``` of the appropriate type T of the C++ object, and performs ```delete (T *) cpp_obj;```

    T_PORT_HEAP,	//!<(reserved  Ptr_t)	car is unused, cdr is ptr to underlying C++ port instance
    T_NEEDS_FINALIZING = T_PORT_HEAP,	//!<Any types less than or equal to this have data stored in the heap, and need specialized finalizing at GC time.
    
    T_BVEC_EXT,		//!<(LL_int32 Bytest_t)	Same as T_BYTEVEC but externally allocated; the byte array is not freed at GC time.
    T_STR_EXT,		//!<(reserved Charst_t)	Same as T_STR_HEAP but externally allocated; the character array is not freed at GC time. UNLIKE T_STR_HEAP the car really is unused here -- _OBJ_SYS_STR_ (ll_vm_cell.cpp:23) is built with car=0 -- so an external string's length comes from strlen and nowhere else.

    T_BVEC_IMM,		//!<Special format: type and flag bytes as usual, byte 2 is vector length, remaining bytes are vector elements.
    T_STR_IMM,		//!<Special format: type and flag bytes as usual, remaining bytes are 0-terminated string embedded in the cell.
    T_GENSYM,		//!<Runtime symbol generation with no heap operations.

    //Simple atoms next
    T_BOOL,		//!<(Bool_t reserved)   Boolean atom
    T_CHAR,		//!<(Char_t reserved)   Character atom
    T_INT32,		//!<(LL_int32 reserved)  Exact 32-bit integer; value in car via memcpy(4).
    T_INT64,		//!<(LL_int64 wide)      Exact 64-bit integer; 8-byte value at &car (spans car+cdr on ESP32).  GC-safe: type < T_NIL.
    T_FLOAT32,		//!<(LL_float32 reserved)    Inexact 32-bit LL_float32; value in car via memcpy(4).
    T_FLOAT64,		//!<(LL_float64 wide)       Inexact 64-bit LL_float64; 8-byte value at &car (spans car+cdr on ESP32).  GC-safe: type < T_NIL.
    //Interface atoms to C++ functions.  No garbage collection finalization required.
    T_MOP3_PROC,	//!<(reserved *Mop3st_t)	pointer to native function - args are evaluated before calling
    T_MOP3_NPROC,	//!<(reserved *Mop3st_t)	pointer to native macro processor - args are not evaluated before calling

    //T_VOID and T_UNDEF are singletons
    T_VOID,		//!<(don't care) VOID has its own type and a singleton instance OBJ_VOID
    T_UNDEF,		//!<(ERROR ERROR) UNDEF has its own type and a singleton instance OBJ_UNDEF

    /*!
      - The NIL singleton is both a list and an atom, but not a pair.
      - Types <= T_NIL are atoms, types >= T_NIL are lists, types > T_NIL are pairs, but only T_PAIR responds to the Scheme *pair?* predicate.
    */
    T_NIL,		//!<(ERROR ERROR) NIL has its own type and a singleton instance.
    //! (Sexpr_t Sexpr_t) Every cell on the free list.  Below T_PAIR, so `car`/`cdr` raise on a
    //! stale read instead of walking it.  car is OBJ_FREED, cdr is the next free cell.  @internal [P298] @endinternal
    T_FREE,

    /*!
      - Pair types.  Types > NIL and types >= T_PAIR are pairs, but only T_PAIR responds to Scheme (pair?).
      - All pair types can be garbage collected without type-specific GC marking or finalizing.
    */
    T_PAIR,		//!<(slot Sexpr_t) Normal cons cell.  EACH SLOT holds a reference to another cell OR an embedded LL_int32 or LL_float32 -- `cons` packs small numbers directly into the slot rather than allocating a cell for them, and Lamb::car()/cdr() materialise them again on the way out.  Types below T_PAIR are atoms.
    T_COMPLEX,		//!<(slot-typed) Complex number, an any-pair; car=real part, cdr=imaginary part.  EACH SLOT is an embedded LL_int32/LL_float32 OR a reference to another number cell, so the collector DOES traverse the slots -- a complex is an atom to your program but not to the collector.  @internal [B1099] @endinternal
    T_RATIONAL,		//!<(slot-typed) Exact rational, an any-pair; car=numerator, cdr=denominator (>=2, GCD-reduced).  EACH SLOT is an embedded LL_int32 OR a reference to a boxed T_INT32/T_INT64/T_BIGNUM, so the collector DOES traverse the slots -- a rational is an atom to your program but not to the collector.  @internal [B1099] @endinternal
    T_SVEC_IMM,		//!<(Sexpr_t Sexpr_t) Vector of 0, 1 or 2 elements.
    T_PROC,		//!<(Sexpr_t Sexpr_t) Procedure pair; car is lambda (formals + body containing free variables), cdr is environment.
    T_NPROC,		//!<(Sexpr_t Sexpr_t) Non-evaluating procedure pair; car is nlambda (formals + body containing free variables), cdr is environment.
    T_MACRO,		//!<(Sexpr_t Sexpr_t) Macro; car is transformer (proc of 1 arg) and cdr is env.
    T_DICT,		//!<(Sexpr_t Sexpr_t) Dictionary pair; car is local frame, cdr is list of parent frames, used for environments & object instances.
    T_THUNK_SEXPR,	//!<(Sexpr_t Sexpr_t) S-expression thunk pair; car is sexpr, cdr is environment with all variable bindings.
    T_THUNK_BODY,	//!<(Sexpr_t Sexpr_t) Code body thunk pair; car is body (i.e., list of sexprs), cdr is environment with all variable bindings.
    T_ERROR,		//!<(Sexpr_t Sexpr_t) An error cell; car is a T_STRING, cdr is a pointer to *irritants*.
    T_VALUES,		//!<(Sexpr_t Sexpr_t) Multiple return values; car is first value, cdr is list of remaining values.
    T_BYTECODE,		//!<(Sexpr_t Sexpr_t) Compiled bytecode procedure; car is T_SVEC_HEAP[bvec,arity,maxloc,maxstk,const...], cdr is closure env.
    T_BYTECODE_N,	//!<(Sexpr_t Sexpr_t) Compiled bytecode nlambda (non-evaluating); same layout as T_BYTECODE, but caller does NOT evaluate arguments.

    Ntypes	//!<Number of LambLisp virtual machine types
  };
  //!@}
  
  //! \name Cell flags, including gc states for multi-pass incremental gc, tail marker, and spares.
  ///@{
  static const int F_GC01 = 0x01;	//!<gc flag
  static const int F_GC02 = 0x02;	//!<gc flag
  static const int F_GC04 = 0x04;	//!<gc flag
  static const int F_TAIL = 0x08;	//!<trampoline tail marker
  /*! @name THE SUBTYPE BITS -- flags bits 4-7 (`flags & 0xF0`).

    ```
    bit   7   6   5   4   3   2   1   0
    +---+---+---+---+---+---+---+---+
    |  subtype bits |TAI|  gc state |
    +---+---+---+---+---+---+---+---+
    0xF0          0x08   0x07
    ```

    Four bits whose meaning is decided by the cell's top-level type.  PAIRS use all four, as the
    booleans below: is the car an embedded int, is it an embedded float, and the same two for the
    cdr.  STRINGS use bit 4 as F_RDONLY, and the same bit is RESERVED for bytevectors with the
    same meaning.  A newly allocated cell has all four clear.
  */
  //!@{
  static const int F_SUBTYPE_MASK = 0xF0;	//!<The subtype bits. Meaning is per top-level type; today only pairs use them.
  static const int F_CAR_IS_INT   = 0x10;	//!<PAIR subtype: car holds an embedded LL_int32 (not a traced pointer).
  static const int F_CAR_IS_FLOAT = 0x20;	//!<PAIR subtype: car holds an embedded LL_float32 (not a traced pointer).
  static const int F_CDR_IS_INT   = 0x40;	//!<PAIR subtype: cdr holds an embedded LL_int32 (not a traced pointer).
  static const int F_CDR_IS_FLOAT = 0x80;	//!<PAIR subtype: cdr holds an embedded LL_float32 (not a traced pointer).
  static const int F_RDONLY       = 0x10;	//!<STRING / BYTEVECTOR subtype: read-only; every mutator refuses the cell.  Strings set it (symbol->string); reserved for bytevectors.
  //!@}
  static const int GC_STATE_MASK  = F_GC01 | F_GC02 | F_GC04;	//!<Mask for obtaining garbage collection state bits from Cell flag byte.
  ///@}
  
  /*! \name Low-level cell field manipulation.

    Note that the type field occupies all of byte 0, although not all bits are required.
    This speeds up the very common type-checking operation, because no mask is required to extract the type bits.
    
    The flags are in byte 1, and a mask operation is required to access the individual flag fields.
  */
  //!@{
#define _type_		(_contents._byte[0])
#define _flags_		(_contents._byte[1])
#define _car_		(_contents._word[1])
#define _cdr_		(_contents._word[2])
#define _car_addr_	(&(_car_))
#define _int_ptr_	((LL_int32 *) _car_addr_)
#define _real_ptr_	((LL_float32 *) _car_addr_)
#define _byte2_ptr_	(&(_contents._byte[2]))

  void  zero()			{ _contents._word[0] = _contents._word[1] = _contents._word[2] = 0; }	//!<Set all cell bits to zero.
  LL_int32 type(void)		{ return _type_; }	//!<Return the type of the cell as a small integer.
  void  type(LL_int32 t)	{ _type_  = t; }	//!<Set the type of this cell.

  LL_int32 flags(void)		{ return _flags_; }	//!<Return the entire set of cell flags.
  Sexpr_t flags_clear(void)	{ _flags_ = 0;  return this; }	//!<Clear every flag, for a cell that did not come from the heap.
  void  flags_set(LL_int32 f)	{ _flags_ |= f; }	//!<Set the selected flags.
  void  flags_clr(LL_int32 f)	{ _flags_ &= ~f; }	//!<Clear the selected flags.

  void  rplaca(Word_t p)	{ _car_ = p; }		//!<Replace the cell car field.  Called rplaca for historical reasons, and to distinguish it from set-car!, which must respect the GC flags.
  void  rplacd(Word_t p)	{ _cdr_ = p; }		//!<Replace the cell cdr field.  Called rplacd for historical reasons, and to distinguish it from set-cdr!, which must respect the GC flags.
  //!@}

  /*! \name Cell type testing

    The cell type enumeration has been designed to group together cell types according to their most common operations.
    
    The main groups are those needing special sweep and finalizing during garbage collection, those that are treated as pairs, and simple atoms.
    There is a subgroup of those needing special sweep, that also need specialised marking during the garbage collection mark phase.

    There are some types that have optimized subtypes (such as **immediate** types), and they differ in their processing at GC time.
    Type-testing functions below have `is_any_x()` predicates that group all subtypes together (e.g., `is_any_str_atom()` returns **true** for any type of string (heap, immediate, external).
    There are also functions further down that will return the contents of complex cells, and throw an error if called with incorrect type.
    Therefore it is often not necessary to use the predicates before accessing the atom internals with `any_x_get_info()`.

    Note also: it is sometimes faster to check the types directly, rather than check the cell feature table.
    Preliminary testing indicates more than 2 type tests should use the table instead.
  */
  //!@{

  //! Answers every type predicate below.  Columns with no reader are kept for orthogonality;
  //! `init_static_data()` asserts each against its predicate.
  typedef struct {
    LL_int32 typ;
    bool is_any_pair, is_any_svec, is_any_svec2n, is_any_str, is_any_sym, is_any_bvec;
    bool is_atom, is_pair, is_slot_typed, is_any_int, is_any_real, is_exact, is_inexact;
    const char *type_name;
  } CellFeatures;
  
  static const CellFeatures features[Ntypes];

  void init_static_data();
  
  /*! THE TYPE ORDER IS THE CLASSIFICATION -- one comparison each, no per-type lists:
        type <= T_NIL   an ATOM ('() is an atom AND a list)       -- is_atom(): < T_PAIR (T_FREE is no value)
        type >= T_NIL   a LIST: '(), or a node of one
        type >= T_PAIR  collected as a PAIR: car and cdr are slots, and ANY slot may hold an embedded
                        int32/float32 (its type bits say which) -- cons cells, rationals, complexes,
                        procedures, dicts, ...                     -- is_any_pair()
        type == T_PAIR  a true Scheme pair: the only type `pair?` answers #t for, and the only type a
                        LIST WALKER continues on.  Anything else at the end of a walk is the improper
                        tail -- an int, a rational, a string alike -- and is never walked into.  @internal [B1099] @endinternal
                                                                   -- is_pair() */
  Bool_t is_atom(void)			{ return _type_ < T_PAIR; }
  Bool_t is_pair(void)			{ return _type_ == T_PAIR; }				//!<Return true if the cell is a cons pair.

  //! True for every cell whose car and cdr hold Scheme values -- not just `T_PAIR` but procedures,
  //! dictionaries, thunks, errors, bytecode and the rest of the pair region.  This is the question
  //! `car` and `cdr` ask.  It is NOT the collector's question: see `is_slot_typed()`.
  Bool_t is_any_pair(void)		{ return _type_ >= T_PAIR; }
  Bool_t is_any_svec_atom()		{ return features[_type_].is_any_svec; }				//!<Return true if the cell is any kind of Sexpr_t vector.
  Bool_t is_any_svec2n_atom()		{ return (_type_ == T_SVEC2N_HEAP) || (_type_ == T_SVEC_IMM); }		//!<Return true if the cell is Sexpr_t vector of size 2^n.
  Bool_t is_any_str_atom(void)		{ return features[_type_].is_any_str; }					//!<Return true if the cell is any kind of string.
  Bool_t is_any_sym_atom(void)		{ return (_type_ == T_SYM_HEAP) || (_type_ == T_GENSYM); }		//!<Return true if the cell is any kind of symbol
  Bool_t is_any_bvec_atom(void)		{ return features[_type_].is_any_bvec; }				//!<Return true if the cell is any kind of bytevector.
  Bool_t is_rdonly(void)		{ return (is_any_str_atom() || is_any_bvec_atom()) && (_flags_ & F_RDONLY); }	//!<True for a string or bytevector that mutators must refuse (F_RDONLY).
  Bool_t is_any_int(void)		{ return _type_ == T_INT32 || _type_ == T_INT64 || _type_ == T_BIGNUM; }  //!<Return true if the cell is any exact integer type (T_INT32, T_INT64, or T_BIGNUM).
  Bool_t is_integer_valued(void);  //! does this cell's VALUE denote an integer?  This is what R7RS `integer?` exactness is a different question, so (integer? 2.0) is #t.
  Bool_t is_bignum(void)		{ return _type_ == T_BIGNUM; }                                            //!<Return true if the cell is T_BIGNUM.
  Bool_t is_any_real(void)		{ return _type_ == T_FLOAT32 || _type_ == T_FLOAT64; }			//!<Return true if the cell is any inexact real type (T_FLOAT32 or T_FLOAT64).

  //! @name PAIR subtype accessors -- the four subtype bits as pairs use them.
  //! Meaningful for T_PAIR and the slot-typed types (T_RATIONAL, T_COMPLEX) only.  When another
  //! type starts using the subtype bits it will name its own predicates for them; do not reach
  //! for these there.
  //!@{
  /*! @brief True when the collector traverses this cell's two slots.
   */
  bool is_slot_typed()  const  { return _type_ > T_NIL; }
  /*! The two NUMERIC types whose slots the collector walks.  They sit ABOVE T_PAIR in the enum,
      so `is_any_pair()` is true for them -- that is what admits them to `car`/`cdr` and what made
      `Lamb::eq_q`'s branches for them unreachable.  Use this wherever "any pair" is being asked as
      a question about SCHEME rather than about the collector.  @internal [B1167] @endinternal */
  bool is_slot_numeric() const { return _type_ == T_COMPLEX || _type_ == T_RATIONAL; }
  bool car_is_int()      const  { return (_flags_ & F_CAR_IS_INT)   != 0; }			//!<True when the car slot holds an embedded LL_int32.
  bool car_is_float()    const  { return (_flags_ & F_CAR_IS_FLOAT) != 0; }			//!<True when the car slot holds an embedded LL_float32.
  bool cdr_is_int()      const  { return (_flags_ & F_CDR_IS_INT)   != 0; }			//!<True when the cdr slot holds an embedded LL_int32.
  bool cdr_is_float()    const  { return (_flags_ & F_CDR_IS_FLOAT) != 0; }			//!<True when the cdr slot holds an embedded LL_float32.
  bool car_is_embedded() const  { return (_flags_ & (F_CAR_IS_INT | F_CAR_IS_FLOAT)) != 0; }	//!<True when the car holds an embedded value of either kind (one bitwise op).
  bool cdr_is_embedded() const  { return (_flags_ & (F_CDR_IS_INT | F_CDR_IS_FLOAT)) != 0; }	//!<True when the cdr holds an embedded value of either kind (one bitwise op).
  bool car_is_ptr()      const  { return !car_is_embedded(); }
  bool cdr_is_ptr()      const  { return !cdr_is_embedded(); }
  //!@}

  LL_int32    car_int32()   const  { return (LL_int32)    _car_; }				//!<Car word as a signed int32.  ONLY meaningful when `car_is_int()`; on any other slot this returns the bit pattern of whatever is there, including a pointer.
  LL_float32  car_float32() const  { return *(LL_float32*) &_car_; }				//!<Car word as a float32.  ONLY meaningful when `car_is_float()`.
  LL_int32    cdr_int32()   const  { return (LL_int32)    _cdr_; }				//!<Cdr word as a signed int32.  Same caution as `car_int32()`.
  LL_float32  cdr_float32() const  { return *(LL_float32*) &_cdr_; }				//!<Cdr word as a float32.  Same caution as `car_float32()`.
  //!@}

  //!@}

  /*! @name Flag testing & setting for garbage collection and tail recursion.

    The collector is incremental, and a cell's `gc_state()` records its position in a LIFECYCLE
    rather than a colour: idle, issued, stacked, marked, free.  A cell surviving a collection
    returns to idle.
    The original set of 3 colors was enlarged to 4 with *Kung and Song 1977*, with their correctness proof of the incremental GC algorithm.
    In LambLisp, is is useful to have a fifth state, and to think of the state or color as a stage in the Cell life cycle.
    When GC is in progress, Cells may advance in their life cycle, but may also be moved back to an earlier gc state as the result of an assignment.
    This enumeration allows some tests to be combined in an inequality rather than a sequence of equality tests or a C `switch`.

    *LambLisp* uses a **trampoline technique** to implement tail recursion.
    The **tail** of a series of expressions is the last one evaluated; this is the expression that will return the value of the series.

    In the *trampoline*, instead of evaluating the last expression in the series and returning the value (as in C/C++),
    the expression is returned unevaluated, with the **tail flag** set.
    The evaluator checks every result to see if it is a *tail* that needs additional evaluation, or is a final result to be returned.

    This removes the need for an additional stack frame during recursion.
  */
  //!@{
  enum { gcst_idle, gcst_issued, gcst_stacked, gcst_marked, gcst_free, Ngcstates };
  
  LL_int32   gc_state(void)	{ return _flags_ & GC_STATE_MASK; }							//!<Return the garbage-collection state of this cell.
  Sexpr_t gc_state(LL_int32 st)	{ _flags_ =  (_flags_ & ~GC_STATE_MASK) | (st & GC_STATE_MASK);  return this; }		//!<Set the garbage collection state of this cell, and return the cell.
  LL_int32   tail_state(void)	{ return _flags_ & F_TAIL; }								//!<Return the tail-call state of this cell.
  Sexpr_t tail_state_set(void)	{ _flags_ |=  F_TAIL;  return this; }							//!<Set the tail state flag on this cell, and return the cell.
  Sexpr_t tail_state_clr(void)	{ _flags_ &= ~F_TAIL;  return this; }							//!<Clear the tail state flag on this cell, and return the cell.

  static const int F_BC_VARIADIC = 0x01;         //!< byte 2 bit 0: final locals slot holds rest-arg list (T_BYTECODE only).
  bool bytecode_is_variadic() const               { return (_contents._byte[2] & F_BC_VARIADIC) != 0; }  //!< Ph9: true if T_BYTECODE with rest-arg.
  void bytecode_set_variadic()                    { _contents._byte[2] |= F_BC_VARIADIC; }               //!< Ph9: mark T_BYTECODE as variadic.
  //!@}
  
  //! @name Cell value extractors, dependent on Cell type.
  //!@{
  Ptr_t  get_car_addr()		{ return _car_addr_; }			//!<Return the address of the cell car.
  Word_t get_car(void)		{ return _car_; }			//!<Return the value of the cell car.
  Word_t get_cdr(void)		{ return _cdr_; }			//!<Return the value of the cell cdr.

  /*! @par Reading a cell's value -- four prefixes, and the difference matters

    The accessors come in four families.  Choosing the wrong one is the commonest way to write a
    mop3 that works on your bench and fails on a customer's data.

    `as_X()`          Reads the bits and TRUSTS YOU.  No type check.  If the cell is not the type
    you assumed, you get a meaningless value rather than an error -- an integer
    made from a pointer, a float made from a length.  Use it only where the type
    is already established.
    `mustbe_X()`      CHECKS the type and raises a LambLisp error if it is wrong.  This is what a
    procedure should call on its arguments: the error names the offending value
    and reaches the user as a normal Scheme error rather than a crash.
    `prechecked_X()`  Unchecked, and named so you can see at a glance that the check was done
    elsewhere -- typically by a `mustbe_` or a predicate a line or two earlier.
    `any_X_get_*()`   The safe compound: checks, then reads.  Usually what you want.

    The rule of thumb: validate arguments with `mustbe_`, then work with `prechecked_` or the raw
    accessors.  Reach for `as_` only inside code that has just tested the type itself.
  */
  Bool_t  as_Bool_t()     { return (Bool_t) _car_; }						//!<Return the value of this cell as a boolean.
  Char_t  as_Char_t()     { return (Char_t) _car_; }						//!<Return the value of this cell as a character.
  ll_codepoint_t as_codepoint() { return (ll_codepoint_t) _car_; }  //!< Return full Unicode codepoint stored in T_CHAR cell.
  LL_int32   as_int32()   const { return (LL_int32)    _car_; }				//!<T_INT32 cell value.
  LL_int64   as_int64()   const { return *(LL_int64*)   &_car_; }			//!<T_INT64 cell value; spans car+cdr on ESP32.
  LL_float32 as_float32() const { return *(LL_float32*) &_car_; }			//!<T_FLOAT32 cell value.
  LL_float64 as_float64() const { return *(LL_float64*) &_car_; }			//!<T_FLOAT64 cell value; spans car+cdr on ESP32.

  Ptr_t     as_Ptr_t()		{ return (Ptr_t)     _cdr_; }		//!<Return the value of this cell as a generic pointer (i.e., void*).
  Charst_t  as_Charst_t()	{ return (Charst_t)  as_Ptr_t(); }	//!<Return the value of this cell as a pointer to a zero-terminated character array.
  Bytest_t  as_Bytest_t()	{ return (Bytest_t)  as_Ptr_t(); }	//!<Return the value of this cell as a pointer to an array of bytes.
  CharVec_t as_CharVec_t()	{ return (CharVec_t) as_Ptr_t(); }	//!<Return the value of this cell as a pointer to a zero-terminated character array.
  ByteVec_t as_ByteVec_t()	{ return (ByteVec_t) as_Ptr_t(); }	//!<Return the value of this cell as a pointer to an array of bytes.
  Portst_t  as_Portst_t()	{ return (Portst_t)  as_Ptr_t(); }	//!<Return the value of this cell as a pointer to an instance of the system underlying "port" implementation.
  
  //!@}

  /*! @name Cell hash value

    Hashing is used extensively throughout *LambLisp*.  Each Cell has a hash value, calculated as follows:
    - If the Cell is a symbol, the Cell's hash value is the hash value of the symbol.
    - Otherwise, the address of the Cell is hashed, and that is the result.
    
  */
  //!@{
  /*! @brief The hash a T_INT32 / T_FLOAT32 cell holding this value WOULD give, without a cell.
    `hash_sexpr()` below computes its own numeric cases by calling these, so an embedded slot and
    a boxed cell holding the same number cannot hash to different buckets -- which would put a
    binding in one bucket and look for it in another.  One formula, two entry points; do not
    re-implement either at a call site. */
  static LL_int32 hash_int32_value(LL_int32 v);
  static LL_int32 hash_float32_value(LL_float32 v);
  LL_int32 hash_sexpr(void);	//!<For symbols, the hash of its characters; for numbers,  the hash of the number; otherwise the hash of the S-expression itself (i.e., the address of a cell).
  LL_int32 hash_contents(void);	//!<For symbols, the hash of its characters; for numbers, strings, vectors, and bytevectors, the hash of the contents; otherwise the hash of the S-expression itself.
  LL_int32 hash(void)	{ return (type() == T_SYM_HEAP) ? prechecked_sym_heap_get_hash() : hash_sexpr(); }	//!<Return the hash value of this cell.
  //!@}
  
  //! @name Cell setters converting the C types into S-expressions.
  //!@{
  Sexpr_t set(LL_int32 typ, Word_t w1, Word_t w2)	{ _type_ = typ;  _car_ = w1;  _cdr_ = w2;  return this; }			//!<This is the lowest-level generic "set" function.
  Sexpr_t set(LL_int32 typ, LL_int32 a,  Sexpr_t b)	{ _type_ = typ;  _car_ = (Word_t) a;  _cdr_ = (Word_t) b;  return this; }	//!<Convenience: car is a raw (sign-extended) int32.  ATOMS only -- never a pair type (a pair car must be a full pointer; see the Word_t/Sexpr_t overload below, added for ).
  //! Link onto the free list.  The ONLY writer of T_FREE + gcst_free, so the two cannot
  //! disagree.  `next` may be NIL.  @internal [P298] @endinternal
  Sexpr_t make_free(Sexpr_t next)
  {
    set(T_FREE, (Word_t) OBJ_FREED, next);
    gc_state(gcst_free);
    return this;
  }

  Sexpr_t set(LL_int32 typ, Word_t a, Sexpr_t b)	{ _type_ = typ;  _car_ = a;  _cdr_ = (Word_t) b;  return this; }	//!<FULL-WIDTH car.  This overload exists so a (Word_t, Sexpr_t) call does not resolve to the (LL_int32, Sexpr_t) overload above and SIGN-TRUNCATE the car.
  Sexpr_t set(LL_int32 typ, Sexpr_t a, Sexpr_t b)	{ _type_ = typ;  _car_ = (Word_t) a;  _cdr_ = (Word_t) b;  return this; }	//!<This is a convenience function for common cases.
  
  Sexpr_t set(Bool_t b)				{ return set(T_BOOL, (Word_t) b, (Word_t) 0); }				//!<Set cell as boolean
  Sexpr_t set(Char_t c)				{ return set(T_CHAR, (Word_t) c, (Word_t) 0); }				//!<Set cell as character
  Sexpr_t set(LL_int32 i)			{ _type_ = T_INT32;   _car_ = _cdr_ = 0; memcpy(&_car_, &i, 4); return this; }	//!<Set cell as T_INT32
  Sexpr_t set(LL_int64 v)			{ _type_ = T_INT64;   _car_ = _cdr_ = 0; memcpy(&_car_, &v, 8); return this; }	//!<Set cell as T_INT64 (8 bytes at &car; spans cdr on ESP32)
  Sexpr_t set(LL_float32 r)			{ _type_ = T_FLOAT32; _car_ = _cdr_ = 0; memcpy(&_car_, &r, 4); return this; }	//!<Set cell as T_FLOAT32
  Sexpr_t set(LL_float64 d)			{ _type_ = T_FLOAT64; _car_ = _cdr_ = 0; memcpy(&_car_, &d, 8); return this; }	//!<Set cell as T_FLOAT64 (8 bytes at &car; spans cdr on ESP32)

  Sexpr_t set(LL_float32 r, LL_float32 i) {	//!<Set cell as T_COMPLEX (single precision)
    _type_ = T_COMPLEX; _car_ = _cdr_ = 0;
    memcpy(&_car_, &r, 4); memcpy(&_cdr_, &i, 4);
    _flags_ = (_flags_ & 0x0F) | F_CAR_IS_FLOAT | F_CDR_IS_FLOAT;   //!< both slots an embedded float32 (bit1 set, bit0 clear)
    return this;
  }

  /*! @name T_COMPLEX components.  Either slot holds an embedded LL_int32 or LL_float32 -- the
      optimization for the two common cases -- or a REFERENCE to any other non-complex number cell
      (T_INT64, T_FLOAT64, T_BIGNUM, T_RATIONAL).  So READ THE TAG, never the raw word: reading a
      slot as a float32 unconditionally is what crushed every other component type on the way in,
      turning a finite float64 real part into `+inf.0` and an exact one into a float.  @internal [B1166] @endinternal */
  //!@{
  Sexpr_t cpx_car_ptr() const { return (Sexpr_t) _car_; }   //!< the referenced real cell      (valid when car_is_ptr())
  Sexpr_t cpx_cdr_ptr() const { return (Sexpr_t) _cdr_; }   //!< the referenced imaginary cell (valid when cdr_is_ptr())
  bool cpx_car_exact() const { return car_is_int() || (car_is_ptr() && ((const Cell*) _car_)->is_exact()); }
  bool cpx_cdr_exact() const { return cdr_is_int() || (cdr_is_ptr() && ((const Cell*) _cdr_)->is_exact()); }
  bool cpx_is_exact()  const { return _type_ == T_COMPLEX && cpx_car_exact() && cpx_cdr_exact(); }   //!< exact iff BOTH components are
  LL_float64 cpx_real() { return car_is_int() ? (LL_float64) car_int32() : car_is_float() ? (LL_float64) car_float32() : ((Cell*) _car_)->coerce_float64(); }  //!<Real part as float64, whatever the slot holds.
  LL_float64 cpx_imag() { return cdr_is_int() ? (LL_float64) cdr_int32() : cdr_is_float() ? (LL_float64) cdr_float32() : ((Cell*) _cdr_)->coerce_float64(); }  //!<Imaginary part as float64, whatever the slot holds.
  //!@}

  Sexpr_t set(LL_int32 num, LL_int32 den) {
    _type_ = T_RATIONAL; _car_ = _cdr_ = 0; memcpy(&_car_, &num, 4); memcpy(&_cdr_, &den, 4);
    _flags_ = (_flags_ & 0x0F) | F_CAR_IS_INT | F_CDR_IS_INT;   //!< both slots an embedded int32 (preserve gc_state/F_TAIL)
    return this;
  }
  //! @name Slot stores for the slot-typed types (T_RATIONAL, T_COMPLEX).
  //! An embedded store tags the slot; a ptr store clears both tags, which is what makes the
  //! collector trace it.  Shared by both types -- the slot machinery is not rational-specific.
  //!@{
  void slot_set_car_i32(LL_int32 v)   { _car_ = 0; memcpy(&_car_, &v, 4); _flags_ = (_flags_ & ~(F_CAR_IS_INT|F_CAR_IS_FLOAT)) | F_CAR_IS_INT; }    //!< embedded int32 in the car slot
  void slot_set_car_f32(LL_float32 v) { _car_ = 0; memcpy(&_car_, &v, 4); _flags_ = (_flags_ & ~(F_CAR_IS_INT|F_CAR_IS_FLOAT)) | F_CAR_IS_FLOAT; }  //!< embedded float32 in the car slot
  void slot_set_car_ptr(Sexpr_t p)    { _car_ = (Word_t) p;              _flags_ =  _flags_ & ~(F_CAR_IS_INT|F_CAR_IS_FLOAT);              }        //!< a traced reference in the car slot
  void slot_set_cdr_i32(LL_int32 v)   { _cdr_ = 0; memcpy(&_cdr_, &v, 4); _flags_ = (_flags_ & ~(F_CDR_IS_INT|F_CDR_IS_FLOAT)) | F_CDR_IS_INT; }    //!< embedded int32 in the cdr slot
  void slot_set_cdr_f32(LL_float32 v) { _cdr_ = 0; memcpy(&_cdr_, &v, 4); _flags_ = (_flags_ & ~(F_CDR_IS_INT|F_CDR_IS_FLOAT)) | F_CDR_IS_FLOAT; }  //!< embedded float32 in the cdr slot
  void slot_set_cdr_ptr(Sexpr_t p)    { _cdr_ = (Word_t) p;              _flags_ =  _flags_ & ~(F_CDR_IS_INT|F_CDR_IS_FLOAT);              }        //!< a traced reference in the cdr slot
  //!@}
  LL_int64 int_as_i64() const { return _type_ == T_INT64 ? as_int64() : (LL_int64) as_int32(); }   //!< value of a boxed T_INT32/T_INT64 (NOT T_BIGNUM)
  Sexpr_t rat_car_ptr() const { return (Sexpr_t) _car_; }   //!< boxed numerator cell   (valid when car_is_ptr())
  Sexpr_t rat_cdr_ptr() const { return (Sexpr_t) _cdr_; }   //!< boxed denominator cell (valid when cdr_is_ptr())
  bool rat_car_big() const { return car_is_ptr() && ((Cell*) _car_)->type() == T_BIGNUM; }
  bool rat_cdr_big() const { return cdr_is_ptr() && ((Cell*) _cdr_)->type() == T_BIGNUM; }
  bool rat_is_big()   const { return _type_ == T_RATIONAL && (rat_car_big() || rat_cdr_big()); }   //!< a component is a T_BIGNUM
  bool exact_is_big() const { return _type_ == T_BIGNUM || rat_is_big(); }                          //!< does not fit the int64 fast path
  LL_int64 as_numerator() const   { return car_is_int() ? (LL_int64) car_int32() : ((const Cell*) _car_)->int_as_i64(); }  //!<Numerator as int64 (guard rat_is_big()).
  LL_int64 as_denominator() const { return cdr_is_int() ? (LL_int64) cdr_int32() : ((const Cell*) _cdr_)->int_as_i64(); }  //!<Denominator as int64 (guard rat_is_big()).

  int exact_sign() {  //! Sign (-1/0/+1) of any exact number; for a rational, the numerator's sign (denominator is positive).
    switch (_type_) {
    case T_INT32:  { LL_int32 v = as_int32(); return v > 0 ? 1 : v < 0 ? -1 : 0; }
    case T_INT64:  { LL_int64 v = as_int64(); return v > 0 ? 1 : v < 0 ? -1 : 0; }
    case T_BIGNUM: { const int32_t *pay = (const int32_t *) as_ByteVec_t(); int n = pay[0] & 0x7fffffff; return n == 0 ? 0 : (((uint32_t) pay[0]) >> 31 ? -1 : 1); }
    case T_RATIONAL:
      if (car_is_int()) { LL_int32 v = car_int32(); return v > 0 ? 1 : v < 0 ? -1 : 0; }
      return ((Cell*) _car_)->exact_sign();
    default: return 0;
    }
  }
  Sexpr_t set(Port_t &p)			{ return set(T_PORT_HEAP, (Word_t) 0, (Word_t) &p); }	//!<Set cell as port
  
  Sexpr_t set(LL_int32 typ, LL_int32 a, Charst_t b)	{ return set(typ, (Word_t) a, (Word_t) b); }	//!<Set cell as a immutable string
  Sexpr_t set(LL_int32 typ, LL_int32 a, Bytest_t b)	{ return set(typ, (Word_t) a, (Word_t) b); }	//!<Set cell as a immutable bytevector
  Sexpr_t set(LL_int32 typ, LL_int32 a, CharVec_t b)	{ return set(typ, (Word_t) a, (Word_t) b); }	//!<Set cell as a mutable string 
  Sexpr_t set(LL_int32 typ, LL_int32 a, ByteVec_t b)	{ return set(typ, (Word_t) a, (Word_t) b); }	//!<Set cell as a mutable bytevector
  //!@}
  
  Sexpr_t mk_error(const char *fmt, ...) CHECKPRINTF_pos2;			//!<Fill and return OBJ_SYSERROR, the ONE statically allocated error cell.  Allocates nothing, so it still works when the heap cannot -- but only one exists, so a second call overwrites the first.  For an error you may hold alongside others, use Lamb::mk_error().
  Sexpr_t mk_error(Sexpr_t irritants, const char *fmt, ...) CHECKPRINTF_pos3;	//!<As above, with an irritants list.  Same single shared cell.
  
  /*! @name Accessors for use when the type is known.
    
    If the cell type is already known, then these accessors can be used to efficiently access the cell contents.
  */
  //!@{
  Sexpr_t   prechecked_anypair_get_car()		{ return (Sexpr_t) get_car(); }
  Sexpr_t   prechecked_anypair_get_cdr()		{ return (Sexpr_t) get_cdr(); }
  
  LL_int32     prechecked_sym_heap_get_hash()				{ return as_int32(); }
  Charst_t  prechecked_sym_heap_get_chars()				{ return (Charst_t) as_Ptr_t(); }
  void      prechecked_sym_heap_get_info(LL_int32 &hsh, Charst_t &chars)	{ hsh = as_int32();  chars = (Charst_t) as_Ptr_t(); }

  //!@{
  static const int LL_STR_HDR = (int) sizeof(LL_int32);	//!<Bytes of block header before the characters.
  Ptr_t     prechecked_str_heap_get_block()				{ return as_Ptr_t(); }			//!<The BLOCK base == the cdr == what payload_alloc returned.  This is the only thing that may be freed.
  CharVec_t prechecked_str_heap_get_chars()				{ return (CharVec_t) ((char *) as_Ptr_t() + LL_STR_HDR); }	//!<The characters, LL_STR_HDR bytes into the block.  INTERIOR POINTER -- never free this.
  LL_int32  prechecked_str_heap_get_charlength()			{ LL_int32 n; memcpy(&n, as_Ptr_t(), sizeof(n)); return n; }	//!<Character count, read from the block head.
  void      prechecked_str_heap_set_charlength(LL_int32 n)		{ memcpy(as_Ptr_t(), &n, sizeof(n)); }				//!<Write the character count into the block head.
  //!@}
  CharVec_t prechecked_str_ext_get_chars()				{ return as_CharVec_t(); }		//!<Return a pointer to the character array located outside the heap.
  CharVec_t prechecked_str_imm_get_chars()				{ return (CharVec_t) _byte2_ptr_; }	//!<Return a pointer to the character array embedded in this cell.

  void      prechecked_bvec_imm_set_length(LL_int32 l)			{ _contents._byte[2] = l; }
  
  Charst_t  prechecked_gensym_get_chars() {
    static Char_t buf[32];					//!< one instance program-wide (inline fn local static)
    const String  s   = str();					//!< keep the temporary alive across the copy
    Charst_t      src = (Charst_t) s.c_str();
    LL_int32      i   = 0;
    for (; src[i] && i < (LL_int32) (sizeof(buf) - 1); i++) buf[i] = src[i];
    buf[i] = '\0';
    return (Charst_t) buf;
  }
  void      prechecked_gensym_get_info(LL_int32 &hsh, Charst_t &chars)	{ hsh = as_int32();  chars = prechecked_gensym_get_chars(); }
  
  Sexpr_t   prechecked_error_get_irritants()				{ return (Sexpr_t) get_cdr(); }
  Sexpr_t   prechecked_error_get_str()					{ return (Sexpr_t) get_car(); }
  Charst_t  prechecked_error_get_chars()				{ return prechecked_error_get_str()->any_str_get_chars(); }
  //! @}

  /*! @name Accessors for use when the cell type is unverified.
    The **any** and **mustbe** accessors will perform type checking and throw an error if an improper access is attempted.
    The **coerce** operators will perform C coercion on its operand if possible, otherwise throw an error.
  */
#define THROW_BAD_TYPE { throw mk_error("%s Bad type %s", me, dump().c_str()); }
  //!@{
  Bool_t  mustbe_Bool_t()	{ ME("Cell::mustbe_Bool_t()");     if (type() == T_BOOL)    return as_Bool_t();    THROW_BAD_TYPE; }	//!<Return the value of this cell as a boolean.
  Char_t  mustbe_Char_t()	{ ME("Cell::mustbe_Char_t()");     if (type() == T_CHAR)    return as_Char_t();    THROW_BAD_TYPE; }	//!<Return the value of this cell as a character.
  ll_codepoint_t mustbe_codepoint() { ME("Cell::mustbe_codepoint()"); if (type() == T_CHAR) return as_codepoint(); THROW_BAD_TYPE; }  //!< Return full codepoint; throw if not T_CHAR.
  LL_int32 mustbe_int32()	{ ME("Cell::mustbe_int32()");    if (type() == T_INT32)   return as_int32();  THROW_BAD_TYPE; }	//!<Return the value of this T_INT32 cell as int32.
  LL_float32  mustbe_float32()	{ ME("Cell::mustbe_float32()");     if (type() == T_FLOAT32)  return as_float32();   THROW_BAD_TYPE; }	//!<Return the value of this T_FLOAT32 cell as a real.

  Sexpr_t mustbe_any_str_t()	{ ME("Cell::mustbe_any_str_t()"); if (is_any_str_atom()) return this;        THROW_BAD_TYPE; }		//!<Return this cell if it is a string.
  Sexpr_t mustbe_cppobj_t()	{ ME("Cell::mustbe_cppobj_t()");  if (type() == T_CPP_HEAP) return this;     THROW_BAD_TYPE; }		//!<Return this cell if it is a CPP object.

  CPPDeleterPtr prechecked_cppobj_get_deleter()		{ return (CPPDeleterPtr) _car_; }	//!<Return the function to be called at garbage collection time to recycle the C++ object.
  Ptr_t prechecked_cppobj_get_ptr()			{ return as_Ptr_t(); }			//!<Return a pointer to a C++ object obtained earlier.

  CPPDeleterPtr any_cppobj_get_deleter()		{ return mustbe_cppobj_t()->prechecked_cppobj_get_deleter(); }
  Ptr_t any_cppobj_get_ptr()				{ return mustbe_cppobj_t()->prechecked_cppobj_get_ptr(); }
  void any_cppobj_get_info(CPPDeleterPtr &d, Ptr_t &p)	{ Sexpr_t o = mustbe_cppobj_t();  d = o->prechecked_cppobj_get_deleter();  p = o->prechecked_cppobj_get_ptr(); }

  LL_float32 coerce_float32()	//!<Coerce any numeric cell to float32 (lossy for INT64/FLOAT64).
  {
    ME("Cell::coerce_float32()");
    LL_int32 typ = type();
    if (typ == T_FLOAT32)   return as_float32();
    else if (typ == T_INT32)    return (LL_float32) as_int32();
    else if (typ == T_INT64)    return (LL_float32) as_int64();
    else if (typ == T_FLOAT64)  return (LL_float32) as_float64();
    else if (typ == T_RATIONAL) {  //!< a component may be a boxed bignum -> coerce it via the boxed cell
      LL_float64 n = (car_is_int()) ? (LL_float64) car_int32() : ((Cell*) _car_)->coerce_float64();
      LL_float64 d = (cdr_is_int()) ? (LL_float64) cdr_int32() : ((Cell*) _cdr_)->coerce_float64();
      return (LL_float32) (n / d);
    }
    else if (typ == T_BIGNUM)   return (LL_float32) coerce_float64();
    else if (typ == T_CHAR)     return (LL_float32) as_codepoint();
    THROW_BAD_TYPE;
  }

  LL_float64 coerce_float64()	//!<Coerce any numeric cell to LL_float64 (lossless for all except RATIONAL/BIGNUM).
  {
    ME("Cell::coerce_float64()");
    LL_int32 typ = type();
    if (typ == T_FLOAT64)   return as_float64();
    else if (typ == T_FLOAT32)  return (LL_float64) as_float32();
    else if (typ == T_INT32)    return (LL_float64) as_int32();
    else if (typ == T_INT64)    return (LL_float64) as_int64();
    else if (typ == T_RATIONAL) {  //!< a component may be a boxed bignum -> coerce it via the boxed cell
      LL_float64 n = (car_is_int()) ? (LL_float64) car_int32() : ((Cell*) _car_)->coerce_float64();
      LL_float64 d = (cdr_is_int()) ? (LL_float64) cdr_int32() : ((Cell*) _cdr_)->coerce_float64();
      return n / d;
    }
    else if (typ == T_BIGNUM) {
      // limb-by-limb: payload = [int32 sign_nlimbs][LL_int32 limb0 ... limbN-1], little-endian.
      const int32_t *pay   = (const int32_t *) as_ByteVec_t();
      int            n     = (int)(pay[0] & 0x7fffffff);
      int            neg   = (int)((uint32_t) pay[0] >> 31);
      const LL_int32 *limbs = (const LL_int32 *)(pay + 1);
      LL_float64 r = 0.0;
      for (int i = n - 1; i >= 0; i--)
        r = r * 4294967296.0 + (LL_float64)(uint32_t) limbs[i];
      return neg ? -r : r;
    }
    THROW_BAD_TYPE;
  }

  /*! Truncate `d` toward zero to a signed int of `bits` width, raising unless the result is
      representable -- which excludes every NaN and infinity.  C leaves that conversion undefined,
      so there is no answer to carry over; an EXACT integer, by contrast, narrows by wrapping.
      `ll_c_int` in `ll_vm_mop3_rxrs.cpp` is the `int32`/`int64` procedures' use of this.  @internal [B1158] @endinternal */
  LL_int64 int_of_float(LL_float64 d, int bits, const char *me)
  {
    bool fits = (bits == 32) ? (d > -2147483649.0 && d < 2147483648.0)
                             : (d >= -9223372036854775808.0 && d < 9223372036854775808.0);
    if (!fits) throw mk_error("%s %g does not fit in int%d", me, d, bits);
    return (LL_int64) d;
  }

  /*! A T_RATIONAL's exact quotient, truncated toward zero.  Division of the components is exact
      where a float64 of the quotient is not; a bignum component has no int64 value at all, and
      this accessor has no memory manager with which to divide one.  @internal [B1158] @endinternal */
  LL_int64 rat_trunc64(const char *me)
  {
    if (rat_is_big()) throw mk_error("%s %s does not fit in int64", me, dump().c_str());
    LL_int64 n = as_numerator(), d = as_denominator();
    if (d == 0 || (n == INT64_MIN && d == -1)) throw mk_error("%s %s does not fit in int64", me, dump().c_str());
    return n / d;
  }

  LL_int32 coerce_int32()		//!<Coerce any numeric cell to int32, truncating toward zero.  An exact value wraps to the width; an inexact one out of range raises.  @internal [B1158] @endinternal
  {
    ME("Cell::coerce_int32()");
    LL_int32 typ = type();
    if (typ == T_INT32)   return as_int32();
    else if (typ == T_INT64)   return (LL_int32) as_int64();                                 //!< wraps, as C narrows
    else if (typ == T_FLOAT32) return (LL_int32) int_of_float((LL_float64) as_float32(), 32, me);
    else if (typ == T_FLOAT64) return (LL_int32) int_of_float(as_float64(), 32, me);
    else if (typ == T_RATIONAL) return (LL_int32) rat_trunc64(me);
    else if (typ == T_CHAR)    return (LL_int32) as_codepoint();
    THROW_BAD_TYPE;
  }

  LL_int64 coerce_int64()		//!<Coerce any numeric cell to int64, truncating toward zero.  An inexact value out of range raises.  @internal [B1158] @endinternal
  {
    ME("Cell::coerce_int64()");
    LL_int32 typ = type();
    if (typ == T_INT64)   return as_int64();
    else if (typ == T_INT32)   return (LL_int64) as_int32();
    else if (typ == T_FLOAT32) return int_of_float((LL_float64) as_float32(), 64, me);
    else if (typ == T_FLOAT64) return int_of_float(as_float64(), 64, me);
    else if (typ == T_RATIONAL) return rat_trunc64(me);
    THROW_BAD_TYPE;
  }

  //! Exact numeric rank: 0=T_INT32  1=T_INT64  2=T_RATIONAL  3=T_BIGNUM  -1=not exact.
  int exact_rank() const { switch (_type_) { case T_INT32: return 0; case T_INT64: return 1; case T_RATIONAL: return 2; case T_BIGNUM: return 3; default: return -1; } }
  //! Inexact numeric rank: 0=T_FLOAT32  1=T_FLOAT64  2=T_COMPLEX  -1=not inexact.
  //! T_COMPLEX sits at the top as a DISPATCH position -- any complex operand makes the result
  //! complex -- not as a claim that it is inexact.  Ask `is_exact()` for that.  @internal [B1166] @endinternal
  int inexact_rank() const { switch (_type_) { case T_FLOAT32: return 0; case T_FLOAT64: return 1; case T_COMPLEX: return 2; default: return -1; } }
  //! A T_COMPLEX is exact iff BOTH its components are, so for that one type exactness is  @internal [B1166] @endinternal
  //! a property of the VALUE and not of the type -- which is why neither of these can be written
  //! as a rank test any more.  The ranks below remain a DISPATCH ORDER and say nothing about it.
  bool is_exact()   const { return _type_ == T_COMPLEX ? cpx_is_exact() : exact_rank() >= 0; }
  bool is_inexact() const { return _type_ == T_COMPLEX ? !cpx_is_exact() : inexact_rank() >= 0; }
  bool is_complex() const { return _type_ == T_COMPLEX; }  //!< True iff T_COMPLEX.
  //! Legacy scalar rank: 0=int  1=float  2=rational  3=complex  -1=non-numeric.
  int num_rank() const {
    switch (_type_) {
    case T_INT32: case T_INT64: case T_BIGNUM: return 0;
    case T_FLOAT32: case T_FLOAT64:            return 1;
    case T_RATIONAL:                           return 2;
    case T_COMPLEX:                            return 3;
    default:                                   return -1;
    }
  }
  LL_int64 numerator64()   const { if (_type_ == T_RATIONAL) return (LL_int64) as_numerator(); if (_type_ == T_INT64) return as_int64(); return (LL_int64) as_int32(); }  //!< Numerator of any exact number as LL_int64.
  LL_int64 denominator64() const { return _type_ == T_RATIONAL ? (LL_int64) as_denominator() : (LL_int64) 1; }  //!< Denominator of any exact number as LL_int64 (1 for integer types).
  LL_float64 coerce_cpx_real() { return _type_ == T_COMPLEX ? cpx_real() : coerce_float64(); }  //!< Real part: T_COMPLEX → cpx_real; others → coerce_float64.
  LL_float64 coerce_cpx_imag() { return _type_ == T_COMPLEX ? cpx_imag() : 0.0; }               //!< Imaginary part: T_COMPLEX → cpx_imag; others → 0.

  Sexpr_t   error_get_str()		{ ME("Cell::error_get_str()");        if (_type_ == T_ERROR) return prechecked_error_get_str(); THROW_BAD_TYPE; }
  Sexpr_t   error_get_irritants()	{ ME("Cell::error_get_irritants()");  if (_type_ == T_ERROR) return prechecked_error_get_irritants(); THROW_BAD_TYPE; }
  Charst_t  error_get_chars()		{ ME("Cell::error_get_chars()");      if (_type_ == T_ERROR) return prechecked_error_get_chars(); THROW_BAD_TYPE; }
  //! any_error_get_*: like error_get_* but the T_ERROR typecheck is folded in and a non-error yields
  //! a benign sentinel (NIL) instead of throwing -- lets a predicate write o->any_error_get_irritants()
  //! without a separate type() guard (less source, no missed-check bug).
  Sexpr_t   any_error_get_str()		{ return (_type_ == T_ERROR) ? prechecked_error_get_str()       : NIL; }
  Sexpr_t   any_error_get_irritants()	{ return (_type_ == T_ERROR) ? prechecked_error_get_irritants() : NIL; }

  LL_int32 any_sym_get_hash()		{ ME("any_sym_get_hash()");	      if (is_any_sym_atom()) return as_int32(); THROW_BAD_TYPE; }
  
  Charst_t any_sym_get_chars() {
    ME("Cell::any_sym_get_chars()");
    if (_type_ == T_SYM_HEAP) return prechecked_sym_heap_get_chars();
    else if (_type_ == T_GENSYM) return prechecked_gensym_get_chars();
    else THROW_BAD_TYPE;
  }
  
  void any_sym_get_info(LL_int32 &hsh, Charst_t &chars) {
    ME("Cell::any_sym_get_info()");
    if (_type_ == T_SYM_HEAP) prechecked_sym_heap_get_info(hsh, chars);
    else if (_type_ == T_GENSYM) prechecked_gensym_get_info(hsh, chars);
    else THROW_BAD_TYPE;
  }
  
  //!@}

  /*! @name Operations on strings

    LambLisp supports several subtypes of **strings**.  At the time of writing, there are heap-allocated strings (read-write),
    strings whose characters outside of LambLisp's managed memory, (aka external or EXT strings),
    and short **immediate** strings that are contained completely within a single cell.
    Additional subtypes (such as load-on-demand strings) may be added in future.
  
    There are functions of the form any_xxx() that can be used with any subtype, and there are type-specific functions of the form
    any_xxx_yyy() for use where the type is already known, with yyy being a code hint.
  */
  //!@{
  
  //!If the cell is any kind of string, return a pointer to the zero-terminated character array.
  CharVec_t any_str_get_chars() {
    ME("Cell::anystring_get_chars()");
    if (_type_ == T_STR_IMM) return prechecked_str_imm_get_chars();
    else if (_type_ == T_STR_HEAP) return prechecked_str_heap_get_chars();
    else if (_type_ == T_STR_EXT) return prechecked_str_ext_get_chars();
    else THROW_BAD_TYPE;
  }

  //! BYTE length.  T_STR_HEAP keeps it in the car, written at every site that builds or resizes one,
  //! so this reads it with no scan.  T_STR_IMM is bounded by `imm_limit`, so its scan is bounded by
  //! construction; T_STR_EXT is a static literal whose car really is 0 and which mutation refuses.
  LL_int32 any_str_get_length() {
    if (_type_ == T_STR_HEAP) return (LL_int32) _car_;
    return (LL_int32) strlen(any_str_get_chars());
  }
  void any_str_get_info(LL_int32 &len, CharVec_t &chars) {
    chars = any_str_get_chars();
    len   = (_type_ == T_STR_HEAP) ? (LL_int32) _car_ : (LL_int32) strlen(chars);
  }
  //! CHARACTER length -- what R7RS `string-length` returns.  Stored for a heap string; counted for
  //! the other two, where the buffer is bounded by the cell.
  /*! @brief Mark a heap string's cached character count UNKNOWN.  No-op for anything else.

    CALL THIS AFTER ANY WRITE THAT REACHES A STRING'S BYTES WITHOUT RESIZING IT.  The resize path
    (ll_str_splice) already invalidates, because it is the only way the BYTE length can change -- but
    the CHARACTER count can change with the byte count fixed.  Writing one UTF-8 lead byte over an
    ASCII byte merges it with its successor: 26 bytes stay 26 bytes and become 25 characters.
    The byte view of a string is exactly such a path: `bytevector-u8-set!` and
    `bytevector-copy!` accept a string and write its bytes raw, with no UTF-8 validation and without
    A stale flag is a WRONG ANSWER, not a slow one: after `(bytevector-u8-set! s 0 206)` on a
    26-char ASCII string, an uninvalidated `string-length` still answers 26.
  */
  void str_invalidate_charlength() {
    if (_type_ == T_STR_HEAP) prechecked_str_heap_set_charlength(0);
  }

  //! A STORED 0 MEANS "NOT KNOWN", AND THAT POLARITY IS DELIBERATE.  ll_str_splice() only makes
  //! ROOM -- its callers write the new bytes AFTER it returns -- so the count cannot be computed
  //! there; the buffer is not final yet.  Every resize therefore stores 0 and the count is
  //! recomputed on the next ask and cached here.
  //! Choosing 0 rather than -1 as the sentinel makes the failure mode free in both directions: a
  //! freshly payload_alloc'd block is memzero'd, and a construction path that forgets to write the
  //! header gets a RECOMPUTE (slow, correct) instead of a silent 0-length string.  The one value it
  //! collides with is a genuinely empty string, whose recount is a scan of zero bytes.
  //! A missed update costs speed, never correctness -- the same rule as the GC state bits.
  LL_int32 any_str_get_charlength() {
    if (_type_ != T_STR_HEAP) return ll_u8_strlen(any_str_get_chars());
    LL_int32 n = prechecked_str_heap_get_charlength();
    if (n == 0) {
      n = ll_u8_strlen_n(prechecked_str_heap_get_chars(), (LL_int32) _car_);
      prechecked_str_heap_set_charlength(n);
    }
    return n;
  }
  //!@}

  /*! \name Operations on vectors and sub-types of vectors

    Within the LambLisp virtual machine, a *Lisp vector* is referred to as *svec*.  This is an array of S-expressions having a fixed dimension.
    There are also *bytevectors*; these are an array of bytes, also of fixed dimension.
    
    As with *strings*, there are several subtypes of S-expression vectors.
    There is a heap-allocated vector, which may be of any size.
    There is a second type of heap-allocated vector, that is always sized to be a power of 2.  These are provided to support efficient hash tables.
    There are immediate vectors, which may be of 0, 1, or 2 elements.
    The 2-element immediate vector can also be used as a hash table.
    This can reduce search time by half without requiring any heap allocation, at the cost of 1 extra cell allocation.

    Bytevectors are also diverse, having heap, external, and immediate variants.
    Heap bytevectors are allocated, obviously, on the system heap, and the heap space is freed when the bytevector is garbage-collected.

    External bytevectors operate on bytes provided externally to LambLisp's memory manager.
    This space may have been dynamically allocated from outside LambLisp, or may be located in read-only memory.
    When a C++ object os injected into *LambLisp*, it can optionally be provided with a garbage collector callback;
    in that case the external object can be automatically garbage collected when no it's longer used in the *Lisp* program.

    Immediate bytevectors are contained within a LambLisp Cell.  The maximum size is limited by the word size of the underlying platform.
    
    Within the *LambLisp* virtual machine, there are generic functions of the form any_xvec_xxx() that can operate on any xvec (svec or bvec) subtype,
    as well as type-specific functions of the form xvec_yyy_xxx(), where yyy is a code hint for the cell storage type (heap, immediate, ROM).
  */
  
  //!@{
  void any_svec_get_info(LL_int32 &Nelems, Sexpr_t *&elems) {
    ME("Cell::any_svec_get_info()");
    LL_int32 typ = _type_;
    if (typ <= T_SVEC2N_HEAP) {
      Nelems = as_int32();
      elems  = (Sexpr_t *) as_Ptr_t();
    }
    else if (typ == T_SVEC_IMM) {	//could be 0, 1 or 2 elems
      Nelems = 2;	//assume
      if (prechecked_anypair_get_cdr() == OBJ_NOSLOT) Nelems--;	//!<NOT OBJ_VOID -- that is a real value
      if (prechecked_anypair_get_car() == OBJ_NOSLOT) Nelems--;
      elems  = (Sexpr_t *) _car_addr_;
    }
    else THROW_BAD_TYPE;
  }

  Sexpr_t *any_svec_get_elems()
  {
    ME("Cell::any_svec_get_elems()");
    Sexpr_t *res = 0;
    LL_int32 typ    = _type_;

    if (typ <= T_SVEC2N_HEAP) res = (Sexpr_t *) as_Ptr_t();
    else if (typ == T_SVEC_IMM) res  = (Sexpr_t *) _car_addr_;
    else THROW_BAD_TYPE;

    return res;
  }
  
  //! A T_BIGNUM shares T_BVEC_HEAP's layout and payload free, but is NOT a bytevector: these three
  //! accessors refuse it, so no bytevector operation can read or write a bignum's limbs.  @internal [B1075] @endinternal
  LL_int32 any_bvec_get_length()
  {
    ME("Cell::any_bvec_get_length()");
    LL_int32 Nelems = -1;
    if (_type_ == T_BVEC_IMM) {
      ByteVec_t b = (ByteVec_t) _byte2_ptr_;
      Nelems = b[0];
    }
    else if ((_type_ == T_BVEC_HEAP) || (_type_ == T_BVEC_EXT)) Nelems = as_int32();
    else if (is_any_str_atom()) Nelems = any_str_get_length();  //!< BYTE length of a string
    else THROW_BAD_TYPE;

    return Nelems;
  }
  
  /*! @name Byte access to STRINGS.
    strings are indexed by CHARACTER (R7RS), which is correct but removed the only
    way to reach the underlying UTF-8 BYTES from Scheme.  Both views are wanted -- a character
    index for text, a byte index for encoding work -- so the bytevector operations accept a string
    and expose its bytes.  `(bytevector-length "<alpha>X")` is 3 where `(string-length "<alpha>X")`
    is 2, and that is the point, not an inconsistency.
    `bytevector?` deliberately still answers #f for a string: R7RS type predicates partition the
    types, and a string is not a bytevector.  What is shared is the OPERATIONS, not the type.

    THIS IS AN EXTENSION, NOT R7RS -- SAY SO IN ANY DOCUMENTATION.  R7RS 6.9 defines the bytevector
    procedures over bytevectors; a string is a type error, and the standard bridge is
    `string->utf8` / `utf8->string`, both of which LambLisp already provides.  Verified
    against two independent R7RS implementations rather than assumed:

    chibi-scheme (R7RS reference)   guile --r7rs
    (bytevector-length "abc")   ->  ERROR            ERROR
    (bytevector-u8-ref "abc" 0) ->  ERROR            ERROR
    (bytevector-length (string->utf8 "<alpha>X")) -> 3   3
    (string-length "<alpha>X")                     -> 2   2

    So portable code must use `string->utf8`, and anything written against this extension will not
    move to another Scheme.  What the extension buys, and the reason it is worth having HERE, is
    that it is a ZERO-COPY VIEW: `string->utf8` allocates a bytevector and copies the bytes, which
    on a microcontroller with a fixed cell pool is exactly the allocation you were trying to avoid
    when you asked for the bytes in the first place.
    The length is strlen -- strings here are NUL-terminated UTF-8 byte buffers -- so a string
    containing a NUL byte reports short.  That is the same limit `string-length` has always had on
    this representation, not a new one introduced here.
  */
  ByteVec_t any_bvec_get_elems()
  {
    ME("Cell::any_bvec_get_elems()");
    ByteVec_t res = 0;
    if (_type_ == T_BVEC_IMM) {
      ByteVec_t b = (ByteVec_t) _byte2_ptr_;
      res = (ByteVec_t) &(b[1]);
    }
    else if ((_type_ == T_BVEC_HEAP) || (_type_ == T_BVEC_EXT)) {
      if (_type_ == T_BVEC_EXT && ll_bvec_ext_hook) ll_bvec_ext_hook(as_ByteVec_t());
      res = as_ByteVec_t();
    }
    else if (is_any_str_atom()) res = (ByteVec_t) any_str_get_chars();  //!< byte view of a string
    else THROW_BAD_TYPE;
    return res;
  }

  void any_bvec_get_info(LL_int32 &Nelems, ByteVec_t &elems)
  {
    ME("Cell::any_bvec_get_info()");
    if (_type_ == T_BVEC_IMM) {
      ByteVec_t b = (ByteVec_t) _byte2_ptr_;
      Nelems      = b[0];
      elems       = (ByteVec_t) &(b[1]);
    }
    else if ((_type_ == T_BVEC_HEAP) || (_type_ == T_BVEC_EXT)) {
      if (_type_ == T_BVEC_EXT && ll_bvec_ext_hook) ll_bvec_ext_hook(as_ByteVec_t());
      Nelems = as_int32();
      elems  = as_ByteVec_t();
    }
    else if (is_any_str_atom()) {  //!< byte view of a string -- see the note above
      CharVec_t s;
      any_str_get_info(Nelems, s);                   //!< strlen: BYTES, not characters
      elems = (ByteVec_t) s;
    }
    else THROW_BAD_TYPE;
  }

  //! @name Array element-type tag -- HEAP AND EXT SHAPES ONLY.  NOT VALID ON T_BVEC_IMM.
  //! These read and write Cell byte 3, which is free on T_BVEC_HEAP / T_BVEC_EXT (car holds the
  //! length, cdr the payload pointer) -- but on T_BVEC_IMM BYTE 3 IS ELEMENT 0.  The immediate
  //! layout is [0]=type [1]=flags [2]=element count [3..]=elements, so calling these on an
  //! immediate READS A DIMENSION BYTE AS A TYPE, or OVERWRITES the first element with one.  There
  //! is no type check here to stop you: `_contents._byte[3]` is taken unconditionally.
  //! NOT valid for all bvec subtypes, which is the
  //! opposite of the truth for the one subtype where it matters.
  //! A PLAIN BYTEVECTOR HAS NO ELEMENT TYPE AT ALL.  mk_bytevector() sets no tag; an R7RS
  //! bytevector is just bytes.  This tag belongs to the ARRAY feature (ll_vm_mop3_extra.cpp),
  //! where an array is a SHAPE bytevector plus a DATA bytevector: the shape carries the element
  //! type and the dims, the data is untagged.  `array-type` reads it from the shape.
  //! HOW THE ARRAY CODE HANDLES THE IMMEDIATE CASE, and copy it if you add a caller: it does NOT
  //! use these accessors.  When the shape fits immediate (`1 + 4*ndim <= sizeof(Cell) - 3`) it
  //! stores the type as sdata[0] -- element 0 of the payload -- and puts the dims at sdata+1,
  //! sizing the vector with that leading byte included.  Only the heap branch calls
  //! bvec_set_elem_type().  See ll_vm_mop3_extra.cpp:533, which is the whole convention.
  //! Element types are Cell::T_INT32, T_INT64, T_FLOAT32, T_FLOAT64.
  LL_int32  bvec_elem_type(void) const { return _contents._byte[3]; }			//!<Get the array element-type tag from Cell byte 3.  HEAP/EXT SHAPES ONLY -- on T_BVEC_IMM this is element 0, not a type.
  void      bvec_set_elem_type(LL_int32 t) { _contents._byte[3] = (Byte_t)t; }		//!<Set the array element-type tag in Cell byte 3.  HEAP/EXT SHAPES ONLY -- on T_BVEC_IMM this OVERWRITES element 0.
  //!@}
    
#undef THROW_BAD_TYPE
#undef _type_
#undef _flags_
#undef _car_
#undef _cdr_
#undef _car_addr_
#undef _int_ptr_
#undef _real_ptr_
#undef _byte2_ptr_
    
  /*! @name Cell conversions to printable representation
    
    These functions convert a Cell (or parts of a Cell) to a printable representation of the S-expression contents of the Cell.
    Because environments are often included in the descendants of the Cell being printed, the depth of environment recursiveness is limited.
  */
  //!@{
  String   cell_name(void);		//!<A convenience feature to produce a string name for cells which are "well known" like NIL.  Otherwise the name is the hex representation of the cell address.

  Charst_t type_name(LL_int32 typ);	//!<Return a pointer to the C string corresponding to the cell type.
  Charst_t type_name(void) { return type_name(this->type()); }
  Charst_t gcstate_name(void);		//!<Return a pointer to a C string corresponding to the given GC state.

  String dump();			//!<Return a printable representation of the Cell internals.

  //! @internal P138: the recursive core takes an external DatumLabels table (nullptr => Simple/legacy tree print).
  //! @endinternal
  String str(Sexpr_t sx, Bool_t as_write_or_display, DatumLabels *lbl, LL_int32 max_depth);
  // Legacy 4-arg form kept for source compat: env_depth is now ignored (environments print via labels + max_depth backstop).
  String str(Sexpr_t sx, Bool_t as_write_or_display, LL_int32 env_depth, LL_int32 max_depth)	{ (void) env_depth; return str(sx, as_write_or_display, (DatumLabels *) 0, max_depth); }
  String str(Bool_t as_write_or_display, LL_int32 env_depth, LL_int32 max_depth)	{ (void) env_depth; return str(this, as_write_or_display, (DatumLabels *) 0, max_depth); }
  String str(Bool_t as_write_or_display, LL_int32 env_depth)			{ (void) env_depth; return str(this, as_write_or_display, (DatumLabels *) 0, 10); }
  String str(Bool_t as_write_or_display)					{ return str(this, as_write_or_display, (DatumLabels *) 0, 10); }
  String str(LL_int32 env_depth) 							{ (void) env_depth; return str(this, true, (DatumLabels *) 0, 10); }
  String str(void)								{ return str(this, true, (DatumLabels *) 0, 10); }
  //!@}
  
private:
  union {
    Byte_t _byte[3 * sizeof(Word_t)];
    Word_t _word[3];
  } _contents;

};

static_assert(sizeof(Cell) == 3*sizeof(Word_t), "Cell size != 3*Word_t size\n");
static_assert(sizeof(Cell) == 3*sizeof(Ptr_t),  "Cell size != 3*Ptr_t size\n");

//! @name The LambLisp VM can accept S-expression generated externally, evaluate them, and produce the result as an S-expression.
//!@{
extern Sexpr_t LAMB_INPUT;	//!<If the variable is non-NIL, LambLisp will evaluate it and put the results in LAMB_OUTPUT;
extern Sexpr_t LAMB_OUTPUT;	//!<The result of evaluating LAMB_INPUT is placed here.
//!@}

class LambMemoryManager;
struct LambNcgOps;     //!< The native code generator's access to a Lamb; private to the VM.

/*! \class Lamb
  
  The Lamb class represents a single Lisp virtual machine.
  To closely match the Arduino-style of loop-based control, LambLisp provides begin(), loop(), and end().

  To initialize the LambLisp VM, begin() should be called once before any other call.  Generally LambLisp loop() will be called one time for every main loop(), but it is not necessary.
  If end() is called, all LambLisp resources are freed; Lamb::setup() can be called again to restart that LambLisp VM.

  The LambLisp VM functions are grouped this way:
  - Logging functions
  - Build and version informational functions.
  - Cell constructors, getters & setters
  - Base data structures for the interpreter: alist, hash tables, and environments, along with their getters & setters.
  - Printers
  - Partial evaluation and application
  - Port access from *Lisp*
  - Vector, list, and dictionary utilities, used internally and also available in *Lisp*.
  - GC interface functions to protect critical sections.
  - Bindings
  - Makers
*/

//! LL_CALL_MOP3 -- invoke a mop3 C function DIRECTLY (bypassing apply_proc_partial) while still
//! honoring the mop3 GC contract, INLINED at the call site with zero call overhead.  That contract
//! (see the garbage-collection rules for C++ procedures):
//! a mop3 body assumes its argument LIST and env are ALREADY ROOTED for the whole call and protects
//! only its own locally-built temps.  `apply_proc_partial` provides that with a frame rooting (proc,
//! args, env); a caller that reaches the mop3 WITHOUT apply must reproduce it or the collector sweeps
//! the freshly-consed arg spine mid-call and the mop3 reads a freed cell (a trivial builtin
//! like abs/append throwing "not a number"/bad-type).  A comment cannot enforce the contract; this
//! macro does -- route EVERY direct mop3 call through it (bytecode-VM fast path, eval fast path, NCG
//! call shims, argv fast-path fallbacks) so no site can silently omit the rooting.
//! Exception-safe by the same mechanism as before: apply_proc_partial/eval/the NCG shims restore
//! gc_root depth on throw, so the two pushes are reclaimed even if `func` throws before the pop.
//! Statement-expression (gnu++17) yielding the mop3 result as an rvalue; args/env/lambref are each
//! evaluated EXACTLY ONCE (bound to locals), so a side-effecting arg expression -- e.g.
//! argv_to_list(...) -- is safe.  `lambref` is a Lamb& (pass `*lamb` at pointer call sites).
#define LL_CALL_MOP3(lambref, func, args, env) __extension__({	\
      Lamb   &_llcm_l = (lambref);				\
      Sexpr_t _llcm_a = (args);					\
      Sexpr_t _llcm_e = (env);					\
      LL_int32 _llcm_top = rootstack.depth();			\
      rootstack.push(_llcm_a);					\
      rootstack.push(_llcm_e);					\
      Sexpr_t _llcm_r = (func)(_llcm_l, _llcm_a, _llcm_e);	\
      _llcm_l.gc_root_setdepth(_llcm_top);			\
      _llcm_r; })
//! THE DEPTH IDIOM, WRITTEN OUT RATHER THAN USING A FRAME MACRO.  `gc_root_pop(n)` is deprecated,
//! and a COUNTED pop is its worst form: the number is maintained by hand and nothing checks it
//! against the pushes above.  A depth restore has no count to get wrong.
//! The `*_gc_frame` macros cannot be used here because each hardcodes the name of the Lamb it
//! reaches through (`lamb.`, `lamb->`, `mem->`), and this macro's is `_llcm_l` -- a local bound so
//! that `lambref` is evaluated exactly once.  So the two lines are spelled out; they are the same
//! `{ top = depth(); ...; setdepth(top); }` shape the macros expand to.

/*! @brief Define a native procedure once, on an argument array, and get both calling conventions.

    `LL_MOP3_ARGV(name)` followed by a body defines two functions (`LL_ARGV_PROC(fn)` does the same
    for a function of any name, `fn` and `fn_argv`):
    - `mop3_name_argv(Lamb &lamb, Sexpr_t *argv, int nargs, Sexpr_t env_exec)` -- the body itself.
      `argv[0..nargs-1]` are the evaluated arguments; the caller keeps them rooted for the whole
      call, so the body roots only what it allocates and holds.  The body checks `nargs` itself.
    - `mop3_name(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)` -- the standard list entry.  It copies
      up to LL_MOP3_ARGV_STACK elements into a stack array and calls the body directly, so the
      compiler may inline it; a longer list goes through Lamb::apply_argv, which uses a vector.

    Register both with `mk_Mop3_procst_argv_t(mop3_name, mop3_name_argv, env)`.  Compiled code then
    calls the body with its arguments in place and builds no list; the interpreter and `apply` call
    the list entry and reach the same body.

    @code
    LL_MOP3_ARGV(first_or_false)          // (first-or-false a b ...) => a, and (first-or-false) => #f
    {
      return (nargs > 0) ? argv[0] : HASHF;
    }
    @endcode
*/
#define LL_ARGV_PROC(fn)								\
  Sexpr_t fn##_argv(Lamb &lamb, Sexpr_t *argv, int nargs, Sexpr_t env_exec);	\
  Sexpr_t fn(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)			\
  {											\
    Sexpr_t _llav_res = NIL;								\
    mop3_gc_frame({									\
      rootstack.push(sexpr);								\
      Sexpr_t _llav_buf[LL_MOP3_ARGV_STACK];						\
      const int _llav_n = lamb.argv_fill_stack(sexpr, _llav_buf, env_exec);			\
      _llav_res = (_llav_n >= 0) ? fn##_argv(lamb, _llav_buf, _llav_n, env_exec)	\
                                 : lamb.apply_argv(fn##_argv, sexpr, env_exec);	\
    });											\
    return _llav_res;									\
  }											\
  Sexpr_t fn##_argv(Lamb &lamb, Sexpr_t *argv, int nargs, Sexpr_t env_exec)

//! LL_ARGV_PROC for a function named `mop3_<name>`.
#define LL_MOP3_ARGV(name) LL_ARGV_PROC(mop3_##name)

//! Installer-table row for a procedure defined with LL_ARGV_PROC(fn), bound as *sname*.
#define LL_ARGV_DEF(fn, sname)    { fn, fn##_argv, sname, false }
//! LL_ARGV_DEF for a function named `mop3_<name>`.
#define LL_MOP3_DEF(name, sname)  LL_ARGV_DEF(mop3_##name, sname)

//! In an LL_MOP3_ARGV body: raise unless lo <= nargs <= hi.  Use INT32_MAX for "no upper bound".
#define LL_ARGV_ARITY(lo, hi)								\
  do { if (nargs < (lo) || nargs > (hi)) lamb.argv_arity_error(me, (lo), (hi), nargs); } while (0)

//! Arguments Lamb::apply_argv passes in a stack array; a longer list is copied into a vector.  @internal [P351] @endinternal
#define LL_MOP3_ARGV_STACK 8

//! THE rootstack.  Holds its own storage, so there is nothing to allocate, free or adopt.

//! A chop that overtakes the capture boundary processes the slots it is about to abandon:  @internal [P298] @endinternal
//! each is MARKED IN PLACE and only its children go to the markstack, exactly as a marking
//! quantum would, and the cell count is banked in `gc_pass_extra` so a later pass can skip.
//! A free function for the same reason `ll_trap_root_push_free` is one: `rootstack` is a global
//! and no collector type may appear in this header.  Defined in ll_vm_mem.cpp.
//! DECLARE IT OUTSIDE ANY DIAGNOSTIC GATE: `depth()` below calls it unconditionally, so a
//! declaration compiled out by default fails three translation units 50 lines from the cause.
void ll_rootstack_capture_below(LL_int32 d);

class Sexpr_t_Stack {
public:
  Sexpr_t_Stack()  { Nitems = 0; }

  //! Once, from the LambMemoryManager ctor -- not the ctor here: rootstack_in_iram is a runtime
  //! setting.  use_fastram() must precede the first size()/buf().
  void init(void)
  {
    if (ll_pre_settings.rootstack_in_iram) buf.use_fastram();
    //! SIZED BY SETTING, compiled values as the fallback.  `_max_cap` is cached because  @internal [P298] @endinternal
    //! `push()` tests it on every call and must not reach into the settings struct there.
    const LL_int32 _mx = (ll_pre_settings.rootstack_max  > 0) ? ll_pre_settings.rootstack_max  : (LL_int32) LL_ROOTSTACK_MAX;
    const LL_int32 _in = (ll_pre_settings.rootstack_init > 0) ? ll_pre_settings.rootstack_init : (LL_int32) LL_ROOTSTACK_INIT;
    _max_cap = _mx;
    buf.size((unsigned long) _in, 8, (unsigned long) _mx + LL_ROOTSTACK_SLACK);
  }

  //! Raise at the LOGICAL cap rather than write out of bounds.  The buffer holds
  //! LL_ROOTSTACK_SLACK beyond it so the error overflow() builds can push its own roots.
  void push(Sexpr_t p)
  {
    if (!overflow_active && (unsigned long) (Nitems + 1) > (unsigned long) _max_cap) overflow();   //!< the SETTING, cached at init  @internal [P298] @endinternal
    buf.buf(Nitems + 1)[Nitems++] = p;
#if LL_ROOT_HIGH_WATER
    if (Nitems > _high_water) _high_water = Nitems;	//!< the only place the depth grows
#endif
  }
  //! No `pop()`: `depth(LL_int32)` is the only way the depth falls.  @internal [P298] @endinternal
  LL_int32 depth(void)            { return Nitems; }
  void     depth(LL_int32 d)      { if (d < Rm) ll_rootstack_capture_below(d);  Nitems = d; }	//!< no clamp either way: a frame chop IS a setdepth
  LL_int32 Rm = 0;
  LL_int32 _max_cap = (LL_int32) LL_ROOTSTACK_MAX;   //!< the live cap; init() applies the setting  @internal [P298] @endinternal
  Sexpr_t  at(LL_int32 i)         { return buf.buf()[i]; }	//!< slot read for the in-place marker  @internal [P298] @endinternal
  Sexpr_t *items(void)            { return buf.buf(); }
  Sexpr_t *items(LL_int32 needed) { return buf.buf(needed); }	//!< grows first
  LL_int32 size(void)             { return (LL_int32) buf.size(); }	//!< capacity in entries
  LL_int32 find(Sexpr_t s)        { for (LL_int32 i = 0; i < Nitems; i++) if (buf.buf()[i] == s) return i; return -1; }

  //! Peak depth since boot or the last reset; -1 when compiled out, because 0 could be true.
  //! The reset is to the CURRENT depth, not to 0: a peak below the live depth cannot be true.
  LL_int32 high_water(void)       { return LL_ROOT_HIGH_WATER ? _high_water : -1; }
  void     high_water_reset(void) { _high_water = Nitems; }

private:
  void overflow();			//!< ll_vm_mem.cpp: builds and throws the cap error.  NEVER RETURNS

  autobuf_Sexpr_t buf;
  LL_int32        Nitems;
  bool            overflow_active = false;	//!< true while overflow() builds its error, so those pushes land in the slack
  LL_int32        _high_water = 0;
};

extern Sexpr_t_Stack rootstack;		//!< ll_vm_mem.cpp

class Lamb {
public:

  Lamb();
  
  /*!This is a pointer to a C++ native function that interacts directly with the S-expression in the given environment.
    Every LambLisp native function shares this signature.
    New external functions that conform to this signature can be used from within LambLisp and will run at full speed.
  */
  typedef Sexpr_t (*Mop3st_t)(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec);
  typedef Sexpr_t (*Mop3st_argv_t)(Lamb &lamb, Sexpr_t *argv, int nargs, Sexpr_t env_exec); //!< Array calling convention: argv[0..nargs-1] are the evaluated arguments, rooted by the caller for the whole call.  Define one with LL_MOP3_ARGV.
  //! One row of an installer table.  *argv* is the array entry of a procedure defined with
  //! LL_MOP3_ARGV (write the row with LL_MOP3_DEF), or nullptr for one that has only a list entry;
  //! *syntax* marks an nlambda, whose arguments arrive unevaluated and which has only a list entry.
  struct Mop3Def { Mop3st_t func; Mop3st_argv_t argv; const char *name; bool syntax; };
  void mop3_install(Sexpr_t env_target, const Mop3Def *defs, int ndefs, Sexpr_t env_exec);	//!<Bind each row of *defs* in *env_target*.
  [[noreturn]] void argv_arity_error(const char *who, int lo, int hi, int got);	//!<Raise the wrong-argument-count error for *who*, which takes *lo* to *hi* arguments.
  //! @name Arduino-compatible loop-based control interface.
  //!@{
  Sexpr_t setup(void);	//!<Run once after base platform has started.  In particular, *Serial* should be initialized before calling setup().
  Sexpr_t loop(void);	//!<Run often to maintain control.  The main responsibility of C++ Lamb::loop() is to call the LambLisp function of the same name (loop).
  void end(void);	//!<Reset roots and force a full collection.  Does NOT release anything.
  ~Lamb();		//!<Real teardown: finalize every cell, free the blocks and the memory manager.
  //!@}

  //! @name A few foundational functions for embedded debugging.
  //!@{
  void log(const char *fmt, ...) CHECKPRINTF_pos2;	//!<C-level printf feature with a limit on the length of strings produced.  Takes care of log prompt.
  void printf(const char *fmt, ...) CHECKPRINTF_pos2;	//!<C-level printf feature with a limit on the length of strings produced.
  bool debug(void);					//!<Return the state of the Lamb internal debug flag.
  void debug(bool onoff);				//!<Set the state of the Lamb debug flag.
  //!@}

  //! @name Information about the current build.
  //!@{
  bool build_isDebug();			//!<Return true if this build is not checked in.  This is unrelated to the runtime `debug` flag.
  unsigned long build_version();	//!<Return the build version as a long integer (implemented as a UTC time stamp).
  unsigned long build_UTC();		//!<Return the UTC time of this build.
  unsigned long build_pushUTC();	//!<Return the UTC time this repo was last pushed.
  const char *build_buildRelease();	//!<Return a pointer to a character array containing the release description.
  const char *build_buildDate();	//!<Return a pointer to a character array containing the build date.
  const char *build_pushDate();		//!<Return a pointer to a character array containing the date this repo was last pushed.
  //@}

  /*! \name Cell constructors
    
    Garbage collection may happen at any time during the execution of the Cell constructors.
    The cell constructors that accept S-expression arguments will protect those arguments from GC during the operation, using the gc root push/pop functions.
  */
  //!@{
  void expand();							//!<Add another block of cells to the population.
  Sexpr_t tcons(LL_int32 typ, Word_t a,  Word_t  b, Sexpr_t env_exec);	//!<Generic cell constructor with no GC protection for its arguments.
  Sexpr_t tcons(LL_int32 typ, Sexpr_t a, Sexpr_t b, Sexpr_t env_exec);	//!<Constructor for any pair type; protects both S-expression arguments.

  Sexpr_t cons(Sexpr_t a,  Sexpr_t b, Sexpr_t env_exec)	{ return tcons(Cell::T_PAIR, a, b, env_exec); }	//!<Cell constructor for normal pairs.

  Sexpr_t materialized(Sexpr_t box);	//!<Hand back an accessor's fresh box, ROOTED first -- unconditional; see the definition.

  LL_int32 gc_root_depth_max()		{ return rootstack.high_water(); }	//!<Peak rootstack depth since boot or the last reset.  rootstack.depth() is instantaneous and cannot tell a loop that pushes per allocation from a deep call chain; the peak can, and an overflow otherwise leaves no record of how fast the depth got there.
  void  gc_root_depth_max_reset()	{ rootstack.high_water_reset(); }	//!<Re-baseline the peak to the CURRENT depth, so one workload can be measured in isolation.  Not a reset to 0: a peak below the live depth could not be true.
#ifdef LL_GC_POISON
  LL_int32 gc_root_find(Sexpr_t s)	{ return rootstack.find(s); }	//!<DIAGNOSTIC: index of s in the rootstack, or -1.  Separates a missing protect from a collector fault.
  LL_int32 gc_phase_now();		//!<DIAGNOSTIC: current gcphase, so a death can be placed in the cycle.
#endif
  void  gc_root_setdepth(LL_int32 n)	{ rootstack.depth(n); }	//!<Restore rootstack to saved depth, discarding entries above n (call in catch to drop orphaned roots without disturbing the caller's entries).
  void  gc_idle_task_us(LL_int32 us, Sexpr_t env_exec);  //!<Run GC for up to us microseconds of spare time; bank extra quanta as credit to skip during later allocations.
  void  gc_collect(Sexpr_t env_exec);                    //!<Run one complete GC cycle (mark + sweep); leaves heap in idle phase with all unreachable cells freed.

  uint32_t eval_progress() const;
  LL_int32 gc_Qm() const;               //!< return current mark quantum size.
  void gc_pass_n(LL_int32 nsteps);      //!< run nsteps mark steps; no-op if not in marking phase.

  // ── P6 LambSettings accessors (delegate to LambMemoryManager) ────────────
  LL_int32 mem_cell_block_size();
  LL_int32 mem_n_cell_blocks();
  LL_int32 mem_total_cells();
  LL_int32 mem_ngc();
  LL_int32 mem_markstack_grows();
  LL_int32 mem_urgent_calls();
  LL_int32 mem_urgent_max_us();
  LL_int32 mem_expand_max_us();
  LL_int32 mem_expand_max_cells();
  LL_int32 mem_expand_calls();
  LL_int32 mem_expand_cells();
  LL_int32 mem_soft_allocs();
  LL_int32 mem_persist_max_us();
  LL_int32 mem_persist_calls();
  LL_int32 mem_settings_writes();
  LL_int32 mem_settings_skipped();
  LL_int32 mem_markq_max_us();
  LL_int32 mem_markq_cells();
  LL_int32 mem_sweepq_max_us();
  LL_int32 mem_sweepq_cells();
  LL_int32 mem_markq_n();
  LL_int32 mem_markq_sum_us();
  LL_int32 mem_markq_iters();
  LL_int32 mem_markq_pushes();
  LL_int32 mem_markq_fsx();
  LL_int32 mem_markq_fvec();
  LL_int32 mem_markq_froot();
  LL_int32 mem_markq_vtype();
  LL_int32 mem_markq_vn();
  void     mem_quantum_reset();
  void     mem_diag_quiet(Bool_t q);
  LL_int32 mem_startmark_max_us();
  LL_int32 mem_startmark_nroots();
  void     mem_startmark_reset();   //!< zero the startmark/extraroots high-waters ()  @internal [P298] @endinternal
  LL_int32 mem_extraroots_max_us();
  LL_int32 mem_extraroots_pushes();
  LL_int32 mem_nfree();
  LL_int32 mem_extension_block_size();
  void     mem_set_extension_block_size(LL_int32 sz);
  bool     mem_expand_to_n_blocks(LL_int32 n, Sexpr_t env_exec);   //!< true iff n blocks are now present
  LL_int32 mem_max_cell_blocks();
  void     mem_set_max_cell_blocks(LL_int32 n);
  LL_int32 mem_gc_budget_ns();
  LL_int32 mem_stat_urgent_max_us();
  LL_int32 mem_stat_urgent_calls();
  unsigned long mem_stat_t_gc_total_us();   //!< monotonic total us in gc_pass -- measured GC load
  LL_int32 mem_stat_nfree();		//!<free cells right now (instantaneous)
  LL_int32 mem_stat_amax();
  LL_int32 mem_stat_budget_achieved_ns();   //!< one quantum's real cost in ns, against the requested gc-budget-ns
  LL_int32 mem_stat_gcphase();          //!< 0 idle, 1 marking, 2 sweeping -- no fourth phase  @internal [B995] @endinternal
  LL_int32 mem_stat_payload_collect();  //!< bulk payload allocations that had to collect  @internal [B995] @endinternal
  LL_int32 mem_stat_payload_miss_max_us();  //!< longest synchronous collection a payload miss ran  @internal [P319] @endinternal
  LL_int32 mem_stat_cycles();               //!< collection cycles completed since boot  @internal [P319] @endinternal
  LL_int64 mem_stat_payload_cycle_max();    //!< most payload bytes allocated within one cycle  @internal [P319] @endinternal
  LL_int32 mem_stat_live_marked();
  unsigned long mem_stat_n_idle();
  unsigned long mem_stat_n_work();
  LL_int32 mem_stat_t_mark_ns();
  LL_int32 mem_stat_t_sweep_ns();
  LL_int32 mem_stat_mark_q();
  LL_int32 mem_stat_sweep_q();
  LL_int32 mem_stat_yuasa_M();
  LL_int32 mem_stat_yuasa_N();
  void     mem_set_gc_budget_ns(LL_int32 ns);
  LL_float32 mem_stat_gcload_pct();   //!< GC load the last completed cycle measured, in percent
  Sexpr_t  mem_gc_diag(Sexpr_t env_exec);  //!< the collector's statistics, a symbol-keyed alist
  LL_int32 verbosity()              { return _verbosity; }
  void     set_verbosity(LL_int32 v){ _verbosity = v; }

  void     set_repl_quiet(bool q);
  bool     repl_quiet(void) const;
  void     ncg_frame_pool_init(LL_int32 n);  //!< Allocate n frames and push them onto the pool free list.
  void  ncg_frame_pool_free();  //!< release them; nothing did, so every instance leaked the pool.
  //!@}
  
  //! @name A subset of the car/cdr accessors for list cells.  This is the subset used within LambLisp.
  //!@{
  Sexpr_t car(Sexpr_t l, Sexpr_t env_exec);					//!<Return the first element (*car*) of a pair cell; throws if `l` is not a pair type.
  Sexpr_t cdr(Sexpr_t l, Sexpr_t env_exec);					//!<Return the second element (*cdr*) of a pair cell; throws if `l` is not a pair type.
  Sexpr_t prechecked_anypair_get_car(Sexpr_t c, Sexpr_t env_exec);		//!<Car of a known pair; handles embedded int32/float32; no type check.
  Sexpr_t prechecked_anypair_get_cdr(Sexpr_t c, Sexpr_t env_exec);		//!<Cdr of a known pair; handles embedded int32/float32; no type check.
  Sexpr_t caar(Sexpr_t l, Sexpr_t env_exec)	{ return car(car(l, env_exec), env_exec); }		//!<Composition: `car(car(l))`.
  Sexpr_t cadr(Sexpr_t l, Sexpr_t env_exec)	{ return car(cdr(l, env_exec), env_exec); }		//!<Composition: `car(cdr(l))`; returns the second element of a list.

  Sexpr_t car_view(Sexpr_t c, Cell &v);			//!<The car of `c`; a number held in the slot is copied into the caller's `v`, so nothing is allocated.  Do not keep the result.
  Sexpr_t cdr_view(Sexpr_t c, Cell &v);			//!<The cdr of `c`; as `car_view()`.

  int car_type(Sexpr_t c) {
    if (c->car_is_int())   return Cell::T_INT32;
    if (c->car_is_float()) return Cell::T_FLOAT32;
    return c->prechecked_anypair_get_car()->type();
  }

  int cdr_type(Sexpr_t c) {
    if (c->cdr_is_int())   return Cell::T_INT32;
    if (c->cdr_is_float()) return Cell::T_FLOAT32;
    return c->prechecked_anypair_get_cdr()->type();
  }

  LL_int32 car_mustbe_int32(Sexpr_t c)	{ if (c->type() >= Cell::T_PAIR && c->car_is_int())   return c->car_int32();   Cell v; return car_view(c, v)->mustbe_int32(); }	//!<`car(c)->mustbe_int32()` with no box.
  LL_int32 cdr_mustbe_int32(Sexpr_t c)	{ if (c->type() >= Cell::T_PAIR && c->cdr_is_int())   return c->cdr_int32();   Cell v; return cdr_view(c, v)->mustbe_int32(); }	//!<`cdr(c)->mustbe_int32()` with no box.
  LL_float32 car_mustbe_float32(Sexpr_t c)	{ if (c->type() >= Cell::T_PAIR && c->car_is_float()) return c->car_float32(); Cell v; return car_view(c, v)->mustbe_float32(); }	//!<`car(c)->mustbe_float32()` with no box.
  LL_float32 cdr_mustbe_float32(Sexpr_t c)	{ if (c->type() >= Cell::T_PAIR && c->cdr_is_float()) return c->cdr_float32(); Cell v; return cdr_view(c, v)->mustbe_float32(); }	//!<`cdr(c)->mustbe_float32()` with no box.

  Sexpr_t car_eqv_q(Sexpr_t c, Sexpr_t obj)
  {
    if (c->type() >= Cell::T_PAIR) {
      if (c->car_is_int() && obj->type() == Cell::T_INT32)
        return (c->car_int32() == obj->as_int32()) ? HASHT : HASHF;
      if (c->car_is_float() && obj->type() == Cell::T_FLOAT32)
        return (c->car_float32() == obj->as_float32()) ? HASHT : HASHF;
    }
    Cell v;
    return eqv_q(car_view(c, v), obj);
  }

  /*! @brief `car(c)->hash()` with no box -- the slot's own value when it holds an immediate.
    The hashed-frame builders rehash EVERY binding pair in a frame, and `car(pair)->hash()`
    materialised a cell per numeric key to read a number the slot already holds.  Same class as
    `car_eqv_q` (): the box exists only to be consumed by the next operation.  @internal [B994] @endinternal */
  LL_int32 car_hash(Sexpr_t c)
  {
    if (c->type() >= Cell::T_PAIR) {
      if (c->car_is_int())   return Cell::hash_int32_value(c->car_int32());
      if (c->car_is_float()) return Cell::hash_float32_value(c->car_float32());
    }
    Cell v;
    return car_view(c, v)->hash();
  }

  Sexpr_t car_eq_q(Sexpr_t c, Sexpr_t obj)
  {
    if (c->type() >= Cell::T_PAIR) {
      if (c->car_is_int()   && obj->type() == Cell::T_INT32)
        return (c->car_int32()   == obj->as_int32())   ? HASHT : HASHF;
      if (c->car_is_float() && obj->type() == Cell::T_FLOAT32)
        return (c->car_float32() == obj->as_float32()) ? HASHT : HASHF;
    }
    Cell v;
    return eq_q(car_view(c, v), obj);
  }

  /*! The `equal_q` twin, for `member`/`assoc`'s DEFAULT comparator.  Same fast path as the
    other two, and sound for the same reason: `equal?` on numbers IS `eqv?` (R7RS 6.1), so for an
    embedded int32 against a `T_INT32` all three predicates agree.  A structural argument -- a
    string, a vector, a pair -- is a pointer in the slot, takes the fallback, and recurses in
    `equal_q` exactly as before.  The ONLY thing removed is the box.
    @internal
    [B994]
    @endinternal */
  Sexpr_t car_equal_q(Sexpr_t c, Sexpr_t obj, Sexpr_t env_exec)
  {
    if (c->type() >= Cell::T_PAIR) {
      if (c->car_is_int()   && obj->type() == Cell::T_INT32)
        return (c->car_int32()   == obj->as_int32())   ? HASHT : HASHF;
      if (c->car_is_float() && obj->type() == Cell::T_FLOAT32)
        return (c->car_float32() == obj->as_float32()) ? HASHT : HASHF;
    }
    return equal_q(car(c, env_exec), obj, env_exec);
  }

  LL_int32 car_coerce_int32(Sexpr_t c)	{ if (c->type() >= Cell::T_PAIR) { if (c->car_is_int()) return c->car_int32(); if (c->car_is_float()) return (LL_int32) c->int_of_float((LL_float64) c->car_float32(), 32, "car_coerce_int32()"); } Cell v; return car_view(c, v)->coerce_int32(); }	//!<`car(c)->coerce_int32()` with no box.
  LL_int32 cdr_coerce_int32(Sexpr_t c)	{ if (c->type() >= Cell::T_PAIR) { if (c->cdr_is_int()) return c->cdr_int32(); if (c->cdr_is_float()) return (LL_int32) c->int_of_float((LL_float64) c->cdr_float32(), 32, "cdr_coerce_int32()"); } Cell v; return cdr_view(c, v)->coerce_int32(); }	//!<`cdr(c)->coerce_int32()` with no box.
  LL_int64 car_coerce_int64(Sexpr_t c)	{ if (c->type() >= Cell::T_PAIR) { if (c->car_is_int()) return (LL_int64) c->car_int32(); if (c->car_is_float()) return c->int_of_float((LL_float64) c->car_float32(), 64, "car_coerce_int64()"); } Cell v; return car_view(c, v)->coerce_int64(); }	//!<`car(c)->coerce_int64()` with no box.
  LL_int64 cdr_coerce_int64(Sexpr_t c)	{ if (c->type() >= Cell::T_PAIR) { if (c->cdr_is_int()) return (LL_int64) c->cdr_int32(); if (c->cdr_is_float()) return c->int_of_float((LL_float64) c->cdr_float32(), 64, "cdr_coerce_int64()"); } Cell v; return cdr_view(c, v)->coerce_int64(); }	//!<`cdr(c)->coerce_int64()` with no box.
  LL_float32 car_coerce_float32(Sexpr_t c)	{ if (c->type() >= Cell::T_PAIR) { if (c->car_is_float()) return c->car_float32(); if (c->car_is_int()) return (LL_float32) c->car_int32(); } Cell v; return car_view(c, v)->coerce_float32(); }	//!<`car(c)->coerce_float32()` with no box.
  LL_float32 cdr_coerce_float32(Sexpr_t c)	{ if (c->type() >= Cell::T_PAIR) { if (c->cdr_is_float()) return c->cdr_float32(); if (c->cdr_is_int()) return (LL_float32) c->cdr_int32(); } Cell v; return cdr_view(c, v)->coerce_float32(); }	//!<`cdr(c)->coerce_float32()` with no box.
  LL_float64 car_coerce_float64(Sexpr_t c)	{ if (c->type() >= Cell::T_PAIR) { if (c->car_is_float()) return (LL_float64) c->car_float32(); if (c->car_is_int()) return (LL_float64) c->car_int32(); } Cell v; return car_view(c, v)->coerce_float64(); }	//!<`car(c)->coerce_float64()` with no box.
  LL_float64 cdr_coerce_float64(Sexpr_t c)	{ if (c->type() >= Cell::T_PAIR) { if (c->cdr_is_float()) return (LL_float64) c->cdr_float32(); if (c->cdr_is_int()) return (LL_float64) c->cdr_int32(); } Cell v; return cdr_view(c, v)->coerce_float64(); }	//!<`cdr(c)->coerce_float64()` with no box.
  //!@}
  Sexpr_t cdar(Sexpr_t l, Sexpr_t env_exec)	{ return cdr(car(l, env_exec), env_exec); }		//!<Composition: `cdr(car(l))`.
  Sexpr_t cddr(Sexpr_t l, Sexpr_t env_exec)	{ return cdr(cdr(l, env_exec), env_exec); }		//!<Composition: `cdr(cdr(l))`.
  Sexpr_t caddr(Sexpr_t l, Sexpr_t env_exec)	{ return car(cddr(l, env_exec), env_exec); }	//!<Composition: `car(cdr(cdr(l)))`; returns the third element of a list.
  Sexpr_t cdddr(Sexpr_t l, Sexpr_t env_exec)	{ return cdr(cddr(l, env_exec), env_exec); }	//!<Composition: `cdr(cdr(cdr(l)))`.
  Sexpr_t cadddr(Sexpr_t l, Sexpr_t env_exec)	{ return car(cdddr(l, env_exec), env_exec); }	//!<Composition: `car(cdr(cdr(cdr(l))))`; returns the fourth element of a list.
  Sexpr_t cddddr(Sexpr_t l, Sexpr_t env_exec)	{ return cdr(cdddr(l, env_exec), env_exec); }	//!<Composition: `cdr(cdr(cdr(cdr(l))))`.
  //!@}
  
  //! @name The "bang" functions are the "mutators" of GC literature.
  //!@{
  void set_car_bang(Sexpr_t c, Sexpr_t val);			//!<Replace the car field in the cell with *val*.  GC flags will be maintained as required.
  void set_cdr_bang(Sexpr_t c, Sexpr_t val);			//!<Replace the cdr field in the cell with *val*.  GC flags will be maintained as required.
  void vector_set_bang(Sexpr_t vec, LL_int32 k, Sexpr_t val);	//!<Replace the specified vector element with *val*.  GC flags will be maintained as required.
  Sexpr_t reverse_bang(Sexpr_t l);				//!<Reverse the list in-place and return the new list head (the former list tail).  The result is ROOTED, in the caller's frame: call it in a loop only if the loop body has its own frame.
  //!@}
  
  //! @name Equivalence tests and sequential search
  //!@{
  Sexpr_t eq_q(Sexpr_t obj1, Sexpr_t obj2);	//!<Return true if 2 cells are the same cell, or are atoms with the same value.
  Sexpr_t eqv_q(Sexpr_t obj1, Sexpr_t obj2);	//!<Return true if 1 cells are the same cell, or are atoms with the same value.
  Sexpr_t equal_q(Sexpr_t obj1, Sexpr_t obj2, Sexpr_t env_exec);	//!<Returns true when obj1 and obj2 are eqv?, and also all their descendants.  May allocate: pending comparisons are held in cells.
  Sexpr_t assq(Sexpr_t obj, Sexpr_t alist, Sexpr_t env_exec);	//!<Search an association list for a matching key, and return the `(key . value)` pair, or **false** if not found.
  //!@}

  /*!
    \name Interned symbols

    There are just a few operations on symbols:
    - Remember a new symbol.
    - Check if symbol has already been seen.
    - Compare 2 symbols for equality.
    - At evaluation time, lookup the symbol in the *current environment*.

    For best performance, symbols in LambLisp are *interned*.
    This means a single copy of the symbol's characters are stored in a data structure containing the set of all *interned symbols*.
    Once interned, symbols can be tested for equality by address rather than character-by-character.
    
    Traditionally, the data structure was called *oblist* if an association list was used, or called *obarray* if an array was used.
    Arrays allow for a hash table implementation, which greatly reduces search time, and can be further optimized if the array size is a power of 2 (2^n).

    LambLisp uses the term *oblist* for the interned symbol table, implemented using a 2^n hash table.
    Symbol hashes are computed only once and are stored with the symbol, speeding runtime lookups.
  */
  
  //!@{
  Sexpr_t oblist_query(Sexpr_t oblist, const char *identifier, Bool_t force, Sexpr_t env_exec);	//!<Look up `identifier` in `oblist`. If `force` is true, intern the symbol (creating it if absent) and return it. If `force` is false, return the existing symbol or `HASHF` if not found.
  Sexpr_t oblist_test(Sexpr_t oblist, const char *identifier, Sexpr_t env_exec)		{ return oblist_query(oblist, identifier, false, env_exec); }	//!<Return the interned symbol for `identifier`, or `HASHF` if not present.
  Sexpr_t oblist_intern(Sexpr_t oblist, const char *identifier, Sexpr_t env_exec)	{ return oblist_query(oblist, identifier, true, env_exec); }	//!<Return the interned symbol for `identifier`, creating it if necessary.
  Sexpr_t oblist_analyze(Sexpr_t oblist, LL_int32 verbosity, Sexpr_t env_exec);		//!<Report statistics on the oblist hash table (load factor, chain lengths, etc.) at the given `verbosity` level. Returns NIL.
  //!@}

  /*! \name Hierarchical Dictionary type
    
    LambLisp's high-performance hierarchical dictionary implementation is used internally to represent the runtime environment.
    Dictionaries are also directly usable in the Lisp applications, and the dictionary data type is the basis for the LambLisp Object System (LOBS).
  */
  //!@{
  Sexpr_t dict_new(LL_int32 framesize, Sexpr_t env_exec)				{ return dict_add_empty_frame(NIL, framesize, env_exec); }	//!<Return a new empty dictionary with the given top frame size.
  Sexpr_t dict_new(Sexpr_t env_exec)						{ return dict_add_empty_frame(NIL, 0, env_exec); }		//!<Return a new empty dictionary with alist top frame.

  /*! Prepend a new empty frame to `dict` and return the extended dictionary.
    Frame storage is chosen by `framesize`: < 4 = alist; 4--7 = 2-slot hash table; >= 8 = heap-allocated hash table of `framesize` slots.
  */
  Sexpr_t dict_add_empty_frame(Sexpr_t dict, LL_int32 framesize, Sexpr_t env_exec);
  Sexpr_t dict_add_empty_frame(Sexpr_t dict, Sexpr_t env_exec)			{ return dict_add_empty_frame(dict, 0, env_exec); }	//!<Returns a new dictionary with an empty alist top frame and `dict` as parent.
  
  Sexpr_t dict_add_keyval_frame(Sexpr_t dict, Sexpr_t keys, Sexpr_t vals, Sexpr_t env_exec);						//!<Returns a new dictionary with a new top frame containing the keys bound to the values.
  Sexpr_t dict_add_keyval_frame_argv(Sexpr_t dict, Sexpr_t keys, Sexpr_t *argv, int nargs, Sexpr_t env_exec);	//!< same as dict_add_keyval_frame but values come from argv[] instead of a cons list.
  Sexpr_t dict_add_vector_frame(Sexpr_t parent, Sexpr_t names, Sexpr_t *vals, int ncaps, Sexpr_t env);          //!< compact kv-vec frame (T_SVEC_IMM for ncaps==1); alist fallback for ncaps>1.
  Sexpr_t dict_add_alist_frame(Sexpr_t dict, Sexpr_t alist, Sexpr_t env_exec)	{ return mk_dict(alist, dict, env_exec); }		//!<Returns a new dictionary with the alist bindings added in a new frame on top of the base dictionary.
  void    dict_bind_bang(Sexpr_t dict, Sexpr_t key, Sexpr_t value, Sexpr_t env_exec);       //!<Modify the target dictionary; `value` is re-assigned to `key` wherever first found in chain, else created in the top frame.
  void    dict_bind_local_bang(Sexpr_t dict, Sexpr_t key, Sexpr_t value, Sexpr_t env_exec); //!<Modify only the top frame of dict; update `key` if found there, else create it there. Never walks parent frames. Use for define/define-syntax per R7RS 5.3.2.
  void    dict_rebind_bang(Sexpr_t dict, Sexpr_t key, Sexpr_t value, Sexpr_t env_exec);     //!<Modify the target dictionary; `value` is assigned to `key` wherever first found in env, else error if not found.
  void    dict_bind_alist_bang(Sexpr_t dict, Sexpr_t alist, Sexpr_t env_exec);		//!<Modify the target dictionary; binding keys in the alist to their corresponding values.
  void    dict_rebind_alist_bang(Sexpr_t dict, Sexpr_t alist, Sexpr_t env_exec);	//!<Modify the target dictionary; rebinding keys in the alist to their corresponding values.

  Sexpr_t dict_ref_q(Sexpr_t dict, Sexpr_t key, Sexpr_t env_exec);				//!<Returns (key value) pair, or **false** if key is unbound.
  Sexpr_t dict_ref(Sexpr_t dict, Sexpr_t key, Sexpr_t env_exec);					//!<Returns the value associated with the key in the given dictionary; throws error if key is unbound.

  //!Note that keys and values are guaranteed to return in the corresponding order in dict_keys and dict_values, duplicate keys may occur.
  Sexpr_t dict_keys(Sexpr_t dict, Sexpr_t env_exec);				//!<Return a list of all the keys in this dictionary.  If the dictionary has parents, keys may appear multiple times.
  Sexpr_t dict_values(Sexpr_t dict, Sexpr_t env_exec);				//!<Return a list of all the values in this dictionary.  If the dictionary has parents, values may appear multiple times for each key.
  
  Sexpr_t dict_to_alist(Sexpr_t dict, Sexpr_t env_exec);	//!<Convert the dictionary to an alist, retaining only the top-level `(key . value)` pairs.
  Sexpr_t dict_to_2list(Sexpr_t dict, Sexpr_t env_exec);	//!<Convert the dictionary to a list of 2-element lists, retaining only the top-level `(key value)` sublists.
  Sexpr_t alist_to_dict(Sexpr_t alist, Sexpr_t env_exec);	//!<Convert an alist into a dictionary.  The resulting dictionary has no parent.
  Sexpr_t twolist_to_dict(Sexpr_t twolist, Sexpr_t env_exec);	//!<Convert a list of 2-element lists into a dictionary.  The resulting dictionary has no parent.

  Sexpr_t dict_analyze(Sexpr_t dict, LL_int32 verbosity = 0);	//!<Internal integrity check.
  Sexpr_t integrity_check(Sexpr_t env_exec, LL_int32 verbosity = 1);	//!<GC heap integrity check; callable from mop3.
  //!@}

  //! \name Reading and writing
  //!@{
  Sexpr_t read(LL_Port &src, Sexpr_t env_exec)	{ return read_sexpr(src, env_exec, false); }	//!<Read one S-expression from `src`; returns `OBJ_EOF` at end of input.

  Sexpr_t write_or_display(Sexpr_t sexpr, Bool_t do_write, Sexpr_t env_exec, WriteMode mode = WriteMode::Cyclic);	//!<Write `sexpr` to the current output port. `do_write` true => *write* semantics (strings quoted, chars as `#\\x`); false => *display* (strings/chars as-is). `mode` selects datum-label emission: Cyclic labels nodes on a cycle (default, terminates on cycles), Shared labels all shared nodes, Simple emits no labels. Returns `OBJ_VOID`.
  Sexpr_t write_simple(Sexpr_t sexpr);				//!<Write `sexpr` using *write* semantics without following shared structure. Returns `OBJ_VOID`.

  /*! Format a string from a template and a list of S-expression arguments.
    Format specifiers: `~a` / `~A` inserts the next argument using *display* formatting;
    `~n` or `~%` inserts a newline; `~~` inserts a literal `~`.
    Backslash escapes `\\n` (newline) and `\\\\` (literal backslash) are also recognized.
    Throws if the argument count does not match the format string.
  */
  String  sprintf(Charst_t fmt, Sexpr_t args, Sexpr_t env_exec);

  Sexpr_t printf(Sexpr_t args, LL_Port &outp);	//!<Format and write to `outp`; `args` is `(fmt-string val ...)`. See `sprintf()` for format specifier syntax. Returns `OBJ_VOID`.
  Sexpr_t printf(Sexpr_t args);			//!<Format and write to the current output port; `args` is `(fmt-string val ...)`. See `sprintf()` for format specifier syntax. Returns `OBJ_VOID`.
  //!@}
  
  //! \name Evaluation and function application
  //!@{
  Sexpr_t eval(Sexpr_t sexpr, Sexpr_t env_exec);			//!<Evaluate the S-expression in the environment provided.
  Sexpr_t eval_list(Sexpr_t args, Sexpr_t env_exec);				//!<Evaluate the list of S-expressions in the environment provided, and return a lkist of results.
  Sexpr_t apply_proc_partial(Sexpr_t proc, Sexpr_t sexpr, Sexpr_t env_exec);	//!<Evaluate the function arguments and then apply the function to them.  The result may be a tail requiring further evaluation.
  Sexpr_t map_proc(Sexpr_t proc, Sexpr_t lists, Sexpr_t env_exec);		//!<Apply the procecure to the lists per R5RS.
  //!@}

  //! \name Querying underlying system features defined by Scheme.
  //!@{
  Sexpr_t r5_base_environment()		{ return _r5_base_environment; }
  Sexpr_t r5_interaction_environment()	{ return _r5_interaction_environment; }
  Sexpr_t lamb_oblist()			{ return _lamb_oblist; }
  
  Sexpr_t current_input_port()		{ return (_r5_cur_in_cell  != NIL) ? (Sexpr_t) _r5_cur_in_cell->get_cdr()  : NIL; }
  Sexpr_t current_output_port()		{ return (_r5_cur_out_cell != NIL) ? (Sexpr_t) _r5_cur_out_cell->get_cdr() : NIL; }
  Sexpr_t current_error_port()		{ return (_r5_cur_err_cell != NIL) ? (Sexpr_t) _r5_cur_err_cell->get_cdr() : NIL; }
  void set_current_input_port(Sexpr_t p)  { if (_r5_cur_in_cell  != NIL) set_cdr_bang(_r5_cur_in_cell,  p); }  //!< for with-input-from-file
  void set_current_output_port(Sexpr_t p) { if (_r5_cur_out_cell != NIL) set_cdr_bang(_r5_cur_out_cell, p); }  //!< for with-output-to-file
  void set_current_error_port(Sexpr_t p)  { if (_r5_cur_err_cell != NIL) set_cdr_bang(_r5_cur_err_cell, p); }

  bool reader_fold_case()		{ return _reader_fold_case; }
  void reader_fold_case_set(bool v)	{ _reader_fold_case = v; }
  //!@}
  
  Sexpr_t load(Charst_t name, Sexpr_t env_exec, LL_int32 verbosity = 0, bool in_env = false);	//!<Load and evaluate S-expressions from the named file: in the interaction environment, or in `env_exec` when `in_env` (that is `include`).
  
  //! \name Useful list processing used internally by the LambLisp virtual machine.
  //!@{
  Sexpr_t append(Sexpr_t sexpr, Sexpr_t env_exec);		//!<Concatenate a list of lists per R5RS `append`; the last element may be a non-list, producing an improper list. Returns the concatenated result.
  Sexpr_t append2(Sexpr_t lis, Sexpr_t obj, Sexpr_t env_exec);	//!<Return a new list: a copy of *lis* followed by *obj*, which is shared, not copied.  Allocates one pair per element of *lis*.
  Sexpr_t append_bang(Sexpr_t lis, Sexpr_t obj, Sexpr_t env_exec);	//!<Destructively attach *obj* to the end of *lis* and return *lis* (or *obj* when *lis* is empty).  Allocates nothing; raises when *lis* is improper.  Also joins environment chains.
  //! Copy the elements of the list *args* into *buf*, which holds LL_MOP3_ARGV_STACK.  Returns the
  //! count, or -1 when the list is longer or improper (Lamb::apply_argv handles both).  Allocates
  //! only where `car` boxes an embedded number, and `car` roots that box.
  int argv_fill_stack(Sexpr_t args, Sexpr_t *buf, Sexpr_t env_exec)
  {
    int n = 0;
    for (Sexpr_t p = args; p != NIL; n++) {
      if (n == LL_MOP3_ARGV_STACK || !(p->is_any_pair() && p->cdr_is_ptr())) return -1;
      buf[n] = car(p, env_exec);
      p = p->prechecked_anypair_get_cdr();
    }
    return n;
  }
  Sexpr_t apply_argv(Mop3st_argv_t fn, Sexpr_t args, Sexpr_t env_exec);	//!<Call array-convention function *fn* with the elements of the list *args*.  Up to LL_MOP3_ARGV_STACK arguments go in a stack array; a longer list is copied into a vector.  Raises when *args* is improper.
  Sexpr_t list_copy(Sexpr_t sexpr, Sexpr_t env_exec);		//!<Return a shallow copy of the list: new pair cells with the same elements in the same order.
  /*! Traverse `sexpr` using Floyd's cycle-detection algorithm and return a structural description:
    - proper list of length N → integer N
    - improper list (non-NIL terminator) after N pairs → `(improper . N)`
    - circular structure → `#f`
  */
  Sexpr_t list_analyze(Sexpr_t sexpr, Sexpr_t env_exec);
  Sexpr_t list_to_vector(Sexpr_t l, Sexpr_t env_exec);		//!<Convert a proper list to a heap-allocated S-expression vector (`T_SVEC_HEAP`); list order is preserved.
  Sexpr_t vector_to_list(Sexpr_t v, Sexpr_t env_exec);		//!<Convert an S-expression vector to a proper list; element order is preserved.
  Sexpr_t vector_copy(Sexpr_t from, Sexpr_t env_exec);		//!<Return a shallow copy of the S-expression vector `from`.
  //!@}

  /*! \name Sparse vectors
    The sparse vector representation is a sorted association list, in which the car of each pair is the vector index and the cdr is the vector value at that index.
  */
  //!@{
  Sexpr_t vector_to_sparsevec(Sexpr_t vec, Sexpr_t skip, Sexpr_t env_exec);		//!<Convert `vec` to a sorted `(index . value)` alist, omitting elements equal to `skip`.
  Sexpr_t sparsevec_to_vector(Sexpr_t alist, Sexpr_t fill, Sexpr_t env_exec);		//!<Reconstruct a dense vector from a sparse `(index . value)` alist; positions not present in the alist are initialized to `fill`.
  //!@}

  /*! \name Makers for error types
    
    These functions will sprintf a message into a buffer, and return an error object containing the message.
    They differ in that one (mk_error) creates a new error object, and the other (mk_syserror) avoids use of the memory manager by reusing the system error singleton.
  */
  //!@{
  Sexpr_t mk_error(Sexpr_t env_exec, Sexpr_t irritants, const char *fmt, ...) CHECKPRINTF_pos4;	//!<Allocate a NEW T_ERROR cell with these irritants.  Unlike Cell::mk_error(), which reuses one shared object, several of these can be live at once.  This is the one to raise from a mop3.
  Sexpr_t mk_error(Sexpr_t env_exec, const char *fmt, ...) CHECKPRINTF_pos3;			//!<Allocate a NEW T_ERROR cell.  See the irritants overload above.
  Sexpr_t mk_syserror(const char *fmt, ...) CHECKPRINTF_pos2;					//!<Fill and return the SHARED system error object (OBJ_SYSERROR).  Allocates nothing; only one exists at a time.
  Sexpr_t tag_error(Sexpr_t err, const char *kind);						//!<Tag a fresh T_ERROR with a kind marker in its irritants (e.g. "%file-error"/"%read-error") so file-error?/read-error? can classify it.  Returns err.
  Sexpr_t mk_syserror(Sexpr_t irritants, const char *fmt, ...) CHECKPRINTF_pos3;		//!<As above, with irritants.  Still the shared object.
  //!@}
  
  /*! @name Makers for simple compact types with embedded values, without external storage or dependencies

    These types all have their values embedded in the Cell.
    Note that other types may also hold immediate values, but are "less simple" because they are C++ subtypes that are variations on the *Lisp*-declared types.
  */
  //!@{
  Sexpr_t gensym(Sexpr_t env_exec);		//!<Produce a new unique symbol.
  Sexpr_t mk_bool(Bool_t b, Sexpr_t env_exec)				{ return b? HASHT : HASHF; }												//!<Return `HASHT` or `HASHF`.
  Sexpr_t mk_character(ll_codepoint_t cp, Sexpr_t env_exec) { return tcons(Cell::T_PAIR, (Word_t) 0, (Word_t) 0, env_exec)->set(Cell::T_CHAR, (Word_t)cp, (Word_t)0); }  //!< Allocate a new `T_CHAR` cell holding Unicode codepoint `cp`.
  Sexpr_t mk_integer(LL_int64 i, Sexpr_t env_exec) {
    if (i >= SINT_CACHE_MIN && i <= SINT_CACHE_MAX) return sint_cache_cells + (LL_int32)(i - SINT_CACHE_MIN);
    if (i >= INT32_MIN && i <= INT32_MAX) return tcons(Cell::T_PAIR, (Word_t) 0, (Word_t) 0, env_exec)->set((LL_int32) i);
    return tcons(Cell::T_PAIR, (Word_t) 0, (Word_t) 0, env_exec)->set(i);
  }
  Sexpr_t mk_int32(LL_int32 i, Sexpr_t env_exec) {										//!<T_INT32 cell; returns cached cell for small values.
    if (i >= SINT_CACHE_MIN && i <= SINT_CACHE_MAX) return sint_cache_cells + (i - SINT_CACHE_MIN);
    return tcons(Cell::T_PAIR, (Word_t) 0, (Word_t) 0, env_exec)->set(i);
  }
  Sexpr_t mk_int64(LL_int64 i, Sexpr_t env_exec)			{ return tcons(Cell::T_PAIR, (Word_t) 0, (Word_t) 0, env_exec)->set(i); }					//!<T_INT64 cell (always allocates).
  Sexpr_t mk_float32(LL_float32 r, Sexpr_t env_exec)				{ return tcons(Cell::T_PAIR, (Word_t) 0, (Word_t) 0, env_exec)->set(r); }	//!<T_FLOAT32 cell.
  Sexpr_t mk_float64(LL_float64 d, Sexpr_t env_exec)			{ return tcons(Cell::T_PAIR, (Word_t) 0, (Word_t) 0, env_exec)->set(d); }	//!<T_FLOAT64 cell.
  Sexpr_t mk_complex(LL_float32 r, LL_float32 i, Sexpr_t env_exec)		{ return tcons(Cell::T_PAIR, (Word_t) 0, (Word_t) 0, env_exec)->set(r, i); }					//!<T_COMPLEX cell, both components embedded float32 -- the fast path.
  Sexpr_t mk_complex_parts(Sexpr_t re, Sexpr_t im, Sexpr_t env_exec);		//!< T_COMPLEX from two arbitrary non-complex number cells, each stored at its own width.  @internal [B1166] @endinternal
  void    cpx_store_part(Sexpr_t c, bool is_real, Sexpr_t val);			//!< store one component, embedding an int32/float32 and referencing anything else.  @internal [B1166] @endinternal
  Sexpr_t cpx_part_cell(Sexpr_t z, bool is_real, Sexpr_t env_exec);		//!< one component of a complex as a number cell of its own stored type.  @internal [B1166] @endinternal
  //! Store an int64 exact value into a rational slot: embedded int32 if it fits, else a boxed T_INT64.
  void rat_store_i64(Sexpr_t c, bool is_num, LL_int64 v, Sexpr_t env_exec) {
    if (v >= (LL_int64) INT32_MIN && v <= (LL_int64) INT32_MAX) {
      if (is_num) c->slot_set_car_i32((LL_int32) v); else c->slot_set_cdr_i32((LL_int32) v);
    } else {
      const LL_int32 d0 = rootstack.depth();
      rootstack.push(c);                                       //!< held across the allocation, written after it
      Sexpr_t b = mk_int64(v, env_exec);                       //!< boxed (issued -> survives; stored immediately)
      if (is_num) c->slot_set_car_ptr(b); else c->slot_set_cdr_ptr(b);
      gc_root_setdepth(d0);
    }
  }
  //! Canonical rational from int64 components: GCD-reduces, normalises sign, returns an integer when
  //! den==1, else a T_RATIONAL whose components box to T_INT64 when they overflow int32 (-- no
  //! float64 fallback, so exactness is preserved).
  Sexpr_t mk_rational(LL_int64 num, LL_int64 den, Sexpr_t env_exec) {
    if (den == 0) throw mk_syserror("rational: division by zero");
    if ((num == (-9223372036854775807LL - 1) || den == (-9223372036854775807LL - 1)) && den != 0)   //!<  @internal [B1138] @endinternal
      return mk_rational_minmin(num, den, env_exec);
    if (den < 0) { num = -num; den = -den; }
    LL_int64 a = num < 0 ? -num : num, b = den;
    while (b) { LL_int64 r = a % b; a = b; b = r; }
    if (a > 0) { num /= a; den /= a; }
    if (den == 1) return mk_integer(num, env_exec);
    Sexpr_t c = tcons(Cell::T_PAIR, (Word_t) 0, (Word_t) 0, env_exec);
    c->set((LL_int32) 0, (LL_int32) 1);                        //!< establish T_RATIONAL + an embedded int32 flags
    rat_store_i64(c, true,  num, env_exec);
    rat_store_i64(c, false, den, env_exec);
    return c;
  }
  //! Big-rational support: components may be arbitrary-precision integers.
  Sexpr_t mk_rational_big(Sexpr_t num, Sexpr_t den, Sexpr_t env_exec);   //!< reduce+narrow+store exact-integer components
  Sexpr_t mk_rational_minmin(LL_int64 num, LL_int64 den, Sexpr_t env_exec);  //!< the INT64_MIN pair, via the big path  @internal [B1138] @endinternal
  Sexpr_t rat_num_cell(Sexpr_t x, Sexpr_t env_exec);                     //!< numerator of a rational/integer as a boxed integer cell
  Sexpr_t rat_den_cell(Sexpr_t x, Sexpr_t env_exec);                     //!< denominator (1 for integers) as a boxed integer cell
  void    rat_store_cell(Sexpr_t c, bool is_num, Sexpr_t val);           //!< store a narrowed integer cell into a rational slot
  Sexpr_t rat_big_add2(Sexpr_t a, Sexpr_t b, Sexpr_t env_exec);
  Sexpr_t rat_big_sub2(Sexpr_t a, Sexpr_t b, Sexpr_t env_exec);
  Sexpr_t rat_big_mul2(Sexpr_t a, Sexpr_t b, Sexpr_t env_exec);
  Sexpr_t rat_big_div2(Sexpr_t a, Sexpr_t b, Sexpr_t env_exec);
  int     rat_big_cmp2(Sexpr_t a, Sexpr_t b, Sexpr_t env_exec);         //!< sign of a-b
  Sexpr_t rat_big_floorlike(Sexpr_t x, int mode, Sexpr_t env_exec);     //!< 0=floor 1=ceiling 2=truncate 3=round(half-even) -> integer

  //! Parse `str` as a number: `T_INT32`/`T_INT64`, `T_FLOAT32`/`T_FLOAT64`, `T_RATIONAL`, `T_BIGNUM`
  //! or `T_COMPLEX` as appropriate, or `HASHF` if `str` is not a numeric literal.  A free function,
  //! not a member.
  friend Sexpr_t ll_parse_number(Lamb &lamb, const char *s, int radix, Sexpr_t env_exec);

  Sexpr_t mk_sharp_const(Charst_t name, Sexpr_t env_exec);	//!<Parse a `#`-prefixed constant name (e.g., `"t"`, `"f"`, `"true"`, `"false"`) and return the corresponding singleton; returns `OBJ_UNDEF` if unrecognized.

  //! @internal P54.2 — T_BIGNUM methods
  //! @endinternal
  Sexpr_t mk_bignum(int nlimbs, int sign, Sexpr_t env_exec);
  Sexpr_t bignum_normalize(Sexpr_t x, Sexpr_t env_exec);
  Sexpr_t bignum_add(Sexpr_t a, Sexpr_t b, Sexpr_t env_exec);
  Sexpr_t bignum_sub(Sexpr_t a, Sexpr_t b, Sexpr_t env_exec);
  Sexpr_t bignum_mul(Sexpr_t a, Sexpr_t b, Sexpr_t env_exec);
  Sexpr_t bignum_divmod(Sexpr_t a, Sexpr_t b, Sexpr_t *rem, Sexpr_t env_exec);
  Sexpr_t bignum_gcd(Sexpr_t a, Sexpr_t b, Sexpr_t env_exec);
  Sexpr_t bignum_isqrt(Sexpr_t n, Sexpr_t *rem, Sexpr_t env_exec);   //!< floor sqrt + remainder  @internal [B1173] @endinternal
  int     bignum_cmp(Sexpr_t a, Sexpr_t b);
  int     exact_int_cmp(Sexpr_t a, Sexpr_t b, Sexpr_t env_exec);
  Sexpr_t bignum_shift(Sexpr_t a, int bits, Sexpr_t env_exec);               //!< magnitude shift (trunc toward 0)
  Sexpr_t bignum_ashift(Sexpr_t n, int bits, Sexpr_t env_exec);              //!< arithmetic shift: right floors (int semantics)
  uint64_t bignum_low64(Sexpr_t x);                                         //!< low 64 bits, two's complement (C narrowing)
  Sexpr_t bignum_bitwise(Sexpr_t a, Sexpr_t b, char op, Sexpr_t env_exec);   //!< op: '&' '|' '^' (two's-complement)
  Sexpr_t bignum_modexp_sw(Sexpr_t base, Sexpr_t exp, Sexpr_t mod, Sexpr_t env_exec);
  Sexpr_t bignum_to_string(Sexpr_t x, int radix, Sexpr_t env_exec);
  Sexpr_t bignum_from_string(const char *s, int radix, Sexpr_t env_exec);
  Sexpr_t to_bignum(Sexpr_t x, Sexpr_t env_exec);
  //!@}

  /*! \name Makers for heap storage types

    In principle, these types require space from the system heap.  At GC time, they may also require specialized marking, and also specialized sweeping.

    As an optimization, *LambLisp* also implements **immediate** types.
    When the size required for the object is small, the internal bytes of the Cell can be used to hold the contents, avoiding heap operations.
    Using immediate types in this way has been common practice for integers and real numbers.  LambLisp makes some additional use of immediate types.
    Immediate types are a LambLisp internal optimization,  and they are all subtypes of the main *Lisp* type.

    The types that employ the *immediate* optimization are:
    - strings, providing up to 9 content bytes plus trailing 0 (32 bit word) or 22 content bytes (64 bit).
    - bytevectors a count plus up to 9 or 22 content bytes.
    - vectors of length 0, 1 or 2.

    There are also **EXTERNAL** versions of those data types.
    These data types can be used to access data that should not be garbage collected,
    such as data contained in the application image, or C++ objects provided by another application.

    A variant of the EXTERNAL types is also provided, so that objects created in C++ can be passed to LambLisp,
    along with an optional *deleter function*.
    In C++, the deleter is best implemented as a one-line C++ lambda function accepting 1 argument (a void* pointer to a C++ object).
    The deleter function casts the void* pointer to match the C++ object type, and applies the C++ *delete* or *delete[]* operators to free the object space and any dependent resources.

    By passing the C++ objects to LambLisp, they can be automatically garbage collected when LambLisp has finished with them.
  */
  //!@{
  //! @brief Build a string with PRINTF FORMATTING -- `fmt` is a format, not content.
  Sexpr_t mk_string(Sexpr_t env_exec, const char *fmt, ...) CHECKPRINTF_pos3;
  void *payload_alloc(size_t nbytes, const char *who, Sexpr_t env_exec);

  //! THE ONE TO USE FOR CONTENT: copies exactly `k` bytes from `src`, so embedded zero bytes
  //! survive and nothing in `src` is interpreted.  See the printf overload's warning above.
  Sexpr_t mk_string(LL_int32 k, Charst_t src, Sexpr_t env_exec);
  Sexpr_t mk_string(String s, Sexpr_t env_exec)			{ return mk_string(s.length(), s.c_str(), env_exec); }
  
  Sexpr_t mk_symbol_or_number(Charst_t str, Sexpr_t env_exec);	//!<Try to parse `str` as a number; if that fails, intern it as a symbol. Used by the reader for unquoted tokens.
  Sexpr_t mk_symbol(Charst_t str, Sexpr_t env_exec)		{ return oblist_intern(_lamb_oblist, str, env_exec);  }	//!<Intern `str` in the oblist and return the symbol S-expression. Two calls with identical strings always return the same cell pointer.
  
  Sexpr_t mk_bytevector(LL_int32 k, Sexpr_t env_exec);			//!<Simplest heap allocation with no initialization.
  Sexpr_t mk_bytevector(LL_int32 k, Bytest_t src, Sexpr_t env_exec);	//!<Heap allocation with initialization.
  Sexpr_t mk_bytevector(LL_int32 k, LL_int32 fill, Sexpr_t env_exec);		//!<Heap allocation with initialization.

  //!Injection of externally allocated memory, which will not be freed at GC time.
  Sexpr_t mk_bytevector_ext(LL_int32 k, Bytest_t ext, Sexpr_t env_exec)	{ return tcons(Cell::T_BVEC_EXT, (Word_t) k, (Word_t) ext, env_exec); }  
  //! An array of elem_type and dims whose data is `nbytes` at `ext`, memory LambLisp neither allocates nor frees.
  Sexpr_t mk_array_ext(LL_int32 elem_type, const LL_int32 *dims, int ndim, Bytest_t ext, LL_int32 nbytes, Sexpr_t env_exec);
  Sexpr_t mk_array(LL_int32 elem_type, const LL_int32 *dims, int ndim, Sexpr_t env_exec);	//!<A zero-filled typed array (shape . data); elem_type is T_INT32, T_INT64, T_FLOAT32 or T_FLOAT64.

  //!Note that integer vectors and real vectors are just bytevectors underneath.
  Sexpr_t mk_intvector(LL_int32 k, Sexpr_t env_exec);		//!<Allocates a bytevector from the heap to ensure proper alignment (no IMM type).
  Sexpr_t mk_realvector(LL_int32 k, Sexpr_t env_exec);		//!<Allocates a bytevector from the heap to ensure proper alignment (no IMM type).
  Sexpr_t mk_intvector(LL_int32 k, LL_int32 fill, Sexpr_t env_exec);
  Sexpr_t mk_realvector(LL_int32 k, LL_float32 fill, Sexpr_t env_exec);

  Sexpr_t mk_vector(LL_int32 len, Sexpr_t fill, Sexpr_t env_exec);		//!<Allocate a `T_SVEC_HEAP` vector of `len` elements, all initialized to `fill`.
  Sexpr_t mk_hashtbl(LL_int32 len, Sexpr_t fill, Sexpr_t env_exec);	//!<Allocate a `T_SVEC2N_HEAP` hash-table vector; actual size is rounded up to the next power of 2, minimum `len` slots, all initialized to `fill`.

  Sexpr_t mk_serial_port(Sexpr_t env_exec);					//!<Wrap the platform serial port (Arduino `Serial` or POSIX stdin/stdout) as a LambLisp port object.
#if LL_DUAL
  Sexpr_t mk_link_port(Sexpr_t env_exec);					//!<A port to the Lisp on the other processor.
#endif
  Sexpr_t mk_input_file_port(Charst_t name, Sexpr_t env_exec);			//!<Open the named filesystem file for reading; return a port. Throws if the file cannot be opened.
  Sexpr_t mk_output_file_port(Charst_t name, Sexpr_t env_exec);			//!<Open the named filesystem file for writing; return a port. Throws if the file cannot be opened.

  //!@{
#if LL_NETWORK
  Sexpr_t mk_udp_port(unsigned local_port, Sexpr_t env_exec);	//!<open a UDP datagram socket.
  //! a CONNECTED UDP datagram port: literal IPv4 only, #f if it cannot be opened.  @internal [P333] @endinternal
  Sexpr_t mk_udp_client_port(Charst_t host, unsigned peer_port, unsigned local_port, Sexpr_t env_exec);
  /*! Open a TCP connection to `host:port` and return a bidirectional port.
      Scheme: `(open-tcp-client-port host port [timeout-ms])`.  Returns `#f` on failure; it does
      not throw and does not report.

      `timeout-ms` chooses how long the call may take, which matters because a connect to an
      absent peer is otherwise the longest thing a program can accidentally do:

      - **omitted** -- wait as long as the platform's own connect does.  `host` may be a name.
      - **positive** -- give up after that many milliseconds.
      - **zero** -- do not wait at all.  The port comes back immediately and
        `(port-connect-status port)` answers `connecting`, `connected` or `failed` as the
        connection proceeds, so a cooperative main loop can open a connection without ever
        pausing in it.

      The zero and positive forms require `host` to be a literal IPv4 address such as
      `"192.168.1.10"`, because resolving a name is itself a blocking operation and usually a
      longer one than the connect that follows it. */
  Sexpr_t mk_tcp_client_port(Charst_t host, unsigned port, Sexpr_t env_exec, LL_int32 timeout_ms = -1);
  Sexpr_t mk_tcp_server_port(unsigned port, Sexpr_t env_exec);			//!<Create a TCP listener on `port`; return a server port. Scheme: `(open-tcp-server-port port)`. Use `server_accept_port()` to accept incoming connections.
  Sexpr_t server_accept_port(LL_Port *server, Sexpr_t env_exec);		//!<Accept one pending connection from `server`; returns a bidirectional client port, or `HASHF` (`#f`) if no connection is waiting (non-blocking). Scheme: `(server-accept server-port)`.
#endif
#if LL_TLS
  Sexpr_t mk_tls_client_port(Charst_t host, unsigned port, Charst_t ca_cert_pem, Sexpr_t env_exec,
                             Charst_t cert_pem = nullptr, Charst_t key_pem = nullptr,
                             LL_int32 timeout_ms = -1);	//!<Open a TLS client connection to `host:port`. Pass a PEM CA certificate string in `ca_cert_pem` to verify the server; pass `nullptr` to skip verification (insecure, development only). Pass `cert_pem` and `key_pem` to present a client certificate to a server that requires one. With `timeout_ms` 0 the call returns at once (literal IPv4 address only) and `(port-connect-status port)` advances the connect and then the handshake one step per call, answering `connecting` until the port is usable. Scheme: `(open-tls-client-port host port ca-cert-pem [client-cert-pem client-key-pem] [0])`.
  Sexpr_t mk_tls_server_port(unsigned port, Charst_t cert_pem, Charst_t key_pem, Sexpr_t env_exec,
                             Charst_t client_ca_pem = nullptr);	//!<Create a TLS server on `port` using PEM-encoded certificate `cert_pem` and private key `key_pem`. With `client_ca_pem`, every client must present a currently valid certificate signed by that CA, or its connection is refused. Scheme: `(open-tls-server-port port cert-pem key-pem [client-ca-pem])`.
#endif
  //!@}

  Sexpr_t mk_input_string_port(Charst_t inp, Sexpr_t env_exec);			//!<Wrap the C string `inp` as an input port; reading consumes characters left to right.
  Sexpr_t mk_output_string_port(Sexpr_t env_exec);				//!<Create an output port that accumulates written characters; retrieve the result with Scheme `get-output-string`.
  Sexpr_t mk_input_bytevector_port(ByteVec_t src, LL_int32 n, Sexpr_t env_exec);	//!<Wrap `n` bytes of `src` as a binary input port.
  Sexpr_t mk_output_bytevector_port(Sexpr_t env_exec);				//!<Create a binary output port that accumulates written bytes; retrieve the result with Scheme `get-output-bytevector`.
  //!@}

  //! \name Makers for interface to native procedures and C++ objects.
  //!@{
  Sexpr_t mk_Mop3_procst_t(Mop3st_t f, Sexpr_t env_exec)                            { return tcons(Cell::T_MOP3_PROC,  (Word_t) 0,   (Word_t) f, env_exec); } //!< _car_=0 (no argv variant)
  Sexpr_t mk_Mop3_procst_argv_t(Mop3st_t f, Mop3st_argv_t fa, Sexpr_t env_exec)   { return tcons(Cell::T_MOP3_PROC,  (Word_t) fa,  (Word_t) f, env_exec); } //!< _car_=argv fn, _cdr_=standard fn
  Sexpr_t mk_Mop3_nprocst_t(Mop3st_t f, Sexpr_t env_exec)                          { return tcons(Cell::T_MOP3_NPROC, (Word_t) 0,   (Word_t) f, env_exec); }
  Sexpr_t mk_cppobj(void *obj, CPPDeleterPtr deleter, Sexpr_t env_exec)	{ return tcons(Cell::T_CPP_HEAP,   (Word_t) deleter, (Word_t) obj, env_exec); }
  //!@}

  /*! \name Makers for pair types.

    These **pair** types all have the same structure for construction and garbage collection purposes, but are not *Scheme pair* types.
    *LambLisp*'s scalable type system presents opportunities for efficiency when implementing common operations on lists.
    These are executed by the *LambLisp* virtual machine at C++ speed, rather than at the slower speed of the *Lisp* evaluation loop.
    
    - procedures ... the evaluator must be able to identify these directly.
    - dictionaries ... often containing cycles when used as environments, so a depth limit is imposed when traversing.
    - thunks ... used in combination with the trampoline technique to implement tail recursion.
    
    Note that there is no need for mk_pair(), it is just cons().
  */
  //!@{
  Sexpr_t mk_macro(Sexpr_t nlam, Sexpr_t env_nlam, Sexpr_t env_exec)				{ return tcons(Cell::T_MACRO, nlam, env_nlam, env_exec); }			//!<Allocate a `T_MACRO` cell: `nlam` is the nlambda transformer, `env_nlam` is its definition environment. At expansion time the transformer receives the unevaluated argument list; its result is evaluated in the call-site environment.
  Sexpr_t mk_procedure(Sexpr_t formals, Sexpr_t body, Sexpr_t env_proc, Sexpr_t env_exec)	{ return tcons(Cell::T_PROC, cons(formals, body, env_proc), env_proc, env_exec); }	//!<Allocate a `T_PROC` closure: `formals` is the parameter list, `body` is the list of body expressions, `env_proc` is the captured lexical environment.
  Sexpr_t mk_nprocedure(Sexpr_t formals, Sexpr_t body, Sexpr_t env_nproc, Sexpr_t env_exec)	{ return tcons(Cell::T_NPROC, cons(formals, body, env_nproc), env_nproc, env_exec); }	//!<As `mk_procedure()` but returns a `T_NPROC` cell; arguments are passed unevaluated at call time.
  Sexpr_t mk_thunk_sexpr(Sexpr_t sexpr, Sexpr_t env_thunk, Sexpr_t env_exec)	{ return tcons(Cell::T_THUNK_SEXPR, sexpr, env_thunk, env_exec); }	//!<Allocate a `T_THUNK_SEXPR` trampoline cell: `sexpr` will be evaluated in `env_thunk` on the next trampoline iteration.
  Sexpr_t mk_thunk_body(Sexpr_t body, Sexpr_t env_thunk, Sexpr_t env_exec)	{ return tcons(Cell::T_THUNK_BODY, body, env_thunk, env_exec); }	//!<Allocate a `T_THUNK_BODY` trampoline cell: `body` is a list of expressions evaluated in sequence in `env_thunk`; the last expression's value is the result.
  Sexpr_t mk_dict(Sexpr_t frame, Sexpr_t base, Sexpr_t env_exec)		{ return tcons(Cell::T_DICT, frame, base, env_exec); }
  Sexpr_t mk_dict(LL_int32 framesize, Sexpr_t env_exec);
  //!@}

  /*! \name Macro support

    These macro primitives behave as described in Steele's *Common Lisp*.
  */
  //!@{
  Sexpr_t macroexpand(Sexpr_t form, Sexpr_t env_exec);				//!<Fully expand all macros in `form`, applying transformers repeatedly until no further expansion is possible. Returns the fully expanded form.
  Sexpr_t macroexpand1(Sexpr_t form, Sexpr_t env_exec);				//!<Apply at most one macro expansion step to `form`. Returns the expansion if `form` is a macro call, otherwise returns `form` unchanged.

  Sexpr_t macroexpand(Sexpr_t proc, Sexpr_t args, Sexpr_t env_exec);		//!<Fully expand the macro `proc` applied to `args`.
  Sexpr_t macroexpand1(Sexpr_t proc, Sexpr_t args, Sexpr_t env_exec);		//!<Apply one expansion step of macro `proc` to `args`.
  //!@}

  //! \name Native Code Generator (NCG)
  //!@{
  void    ncg_mark_frames();                                                           //!< Push all NCG live-frame values onto GC markstack; called from start_marking().
  Sexpr_t ncg_eval(Sexpr_t bc, Sexpr_t args, Sexpr_t env_exec);                       //!< Execute a T_BYTECODE cell that has been NCG-compiled.
  Sexpr_t ncg_compile(Sexpr_t bc, Sexpr_t env_exec, Sexpr_t captured_names = nullptr); //!< Compile a T_BYTECODE cell to native code, and record it in the procedure's own native-code slot. (The slot table is internal: it is declared in ll_vm_ncg.h, which is not part of the customer package, so this comment describes the effect rather than naming a constant the reader cannot see.)
  //!@}

  //! \name native-recursion guard (catch C-stack overflow before it SIGSEGVs)
//!@{
  const char *eval_stack_base_   = nullptr;                  //!< highest stack address seen at a recursion entry (== outermost frame)
  size_t      eval_stack_budget_ = LL_EVAL_STACK_BUDGET;     //!< trip threshold: bytes of C-stack growth below base; tunable at runtime
  LL_int32    eval_root_depth_max_ = LL_EVAL_ROOT_DEPTH_MAX; //!< trip threshold: rootstack depth (cap is 65536); tunable at runtime
  LL_int32    equal_limit_ = 1000000;                      //!< `equal?` raises after taking this many pending comparisons; `(equal-limit)`

  void eval_recursion_overflow(const char *where);          //!< cold path: throws the catchable "recursion too deep" error
  [[gnu::always_inline]] inline void eval_recursion_check(const char *where) {     //!< hot path: cheap C-stack + root-stack depth check at a recursion entry
    char _probe;
    const char *_sp = &_probe;
    if ((eval_stack_base_ == nullptr) || (_sp > eval_stack_base_)) eval_stack_base_ = _sp;  // track outermost (highest)
    if ((size_t) (eval_stack_base_ - _sp) > eval_stack_budget_) eval_recursion_overflow(where);  // C-stack guard page
    if (rootstack.depth() > eval_root_depth_max_) eval_recursion_overflow(where);                  // rootstack OOB write
  }
  //!@}

  //! NOT `#if LL_ESP32`: the report is platform-independent now; a host answers "HEAP".
  void diag_memory_report();  //!< dump GC-buffer / cell-block placement (INTERNAL vs PSRAM) + sizes.

  /*\latexonly \newpage \endlatexonly */

private:

  friend struct LambNcgOps;
  void *ncg_state_[4] = {};  //!< the native code generator's per-VM state; its layout is private to the VM
  LambMemoryManager *mem;

  bool _debug_in_progress;
  bool _reader_fold_case;    //!< when true, mk_symbol_or_number lowercases tokens (include-ci, #!fold-case)
  LL_int32 _verbosity;
  LL_float32 ema_loop_ms   = 4.0f;  //!< EMA of main-loop elapsed time (ms), seeded at 4 ms
  int   ema_alpha_inv = 8;     //!< EMA smoothing: new-sample weight = 1/ema_alpha_inv
  
  //Symbols and bindings
  static const LL_int32 _lamb_oblist_size		= 2048;
  static const LL_int32 _r5_base_frame_size        = 1024;
  static const LL_int32 _r5_interaction_frame_size = 512;

  Sexpr_t _lamb_oblist;
  Sexpr_t _r5_base_environment;
  Sexpr_t _r5_interaction_environment;

  //! Cached `(%current-input-port . port)` binding pair in the base env.  The port is traced through
  //! that binding -- which is enough for a port the collector is the only consumer of, and NOT
  //! enough for one a C pointer is held to: `Lamb::load()` caches a raw `LL_Port *` for a whole
  //! file and roots `port_sx` itself for exactly that reason.  @internal [B1043] @endinternal
  Sexpr_t _r5_cur_in_cell;
  Sexpr_t _r5_cur_out_cell;   //!< cached (%current-output-port . port) binding pair.
  Sexpr_t _r5_cur_err_cell;   //!< cached (%current-error-port . port) binding pair.
  
  //Reader
  const char *DELIMITERS = "()\";\f\t\v\n\r ";
  
  enum {
    TOK_EOF,
    TOK_LPAREN,
    TOK_RPAREN,
    TOK_DOT,
    TOK_ATOM,
    TOK_SQUOTE,
    TOK_DQUOTE,
    TOK_BQUOTE,
    TOK_COMMA,
    TOK_COMMA_AT,
    TOK_SHARP,
    TOK_SHARP_CONST,
    TOK_VECTOR,
    TOK_BVECTOR,   //!< #u8( bytevector literal
    TOK_DCOLON,
    Ntokens
  };

  void report();
  
  LL_int32 produce_token(LL_Port &src, Sexpr_t &env_exec);  //!< env_exec: #; must READ and discard a datum
  Sexpr_t consume_token(LL_int32 tok, LL_Port &src, Sexpr_t env_exec, bool quoted);

  //Tokens that the reader recognizes and converts directly to symbols.
  Sexpr_t sym_squote;		//single quote '
  Sexpr_t sym_qquote;		//backquote `
  Sexpr_t sym_unquote;		//comma ,
  Sexpr_t sym_uqsplice;		//comma-at ,@

  //Symbols inserted into the reader output to complete multi-step operations
  //e.g., a quoted vector '#(a b c) becomes (apply vector (quote (a b c)))
  Sexpr_t sym_apply;
  Sexpr_t sym_vector;

  //Magic reader tokens that turn into magic symbols.
  Sexpr_t sym_colon_hook;	//LL_float64 colon ::
  Sexpr_t sym_sharp_hook;	//sharp # (not constant or vector)

  Sexpr_t sym_ellipsis;		//three dot ellipsis ...
  Sexpr_t sym_fatarrow;		//aka "feed through" =>
  
  //Loop-based control
  Sexpr_t sym_loop;
  Sexpr_t sym_loop_deadline_ms;	//!< `loop-deadline-ms` -- the frame ceiling the idle-GC donation gates on
  Sexpr_t sym_gc_idle_strategy;	//!< `gc-idle-strategy` -- which idle-GC pacing strategy to use
  Sexpr_t sym_gcis_auto;	//!< 'auto     -- deadline when a target is declared, else jitter
  Sexpr_t sym_gcis_deadline;	//!< 'deadline -- budget = loop-deadline-ms - elapsed (feeds on headroom)
  Sexpr_t sym_gcis_jitter;	//!< 'jitter   -- budget = ema - elapsed             (regulates frame length)
  Sexpr_t sym_gcis_off;		//!< 'off      -- no idle collection at all (diagnostic)
  
  Sexpr_t vector_eqv_q(Sexpr_t obj1, Sexpr_t obj2);
  Sexpr_t hashtbl_eqv_q(Sexpr_t obj1, Sexpr_t obj2);
  Sexpr_t bytevector_eqv_q(Sexpr_t obj1, Sexpr_t obj2);
  
  //Bindings: Symbols, Variables and Environments
  Sexpr_t dump_frame(Sexpr_t frame);
  Sexpr_t dump_env_stack(Sexpr_t env_stack);

  //!The reader
  const char *token2name(LL_int32 tok);

  LL_int32 *rd_lab_ids;        //!<Label id per registered datum label; grown on demand.
  Sexpr_t  *rd_lab_cells;      //!<the (rooted) cell each label id resolves to
  LL_int32  rd_lab_cap;        //!<allocated capacity of the two arrays
  LL_int32  rd_lab_n;          //!<number of registered labels this top-level read
  LL_int32  rd_lab_depth;      //!<read_sexpr nesting depth (0 at a fresh top-level read)
  LL_int32  rd_lab_root_base;  //!<rootstack.depth() captured at the outermost read (for cleanup)
  void    rd_label_register(LL_int32 id, Sexpr_t cell);   //!<record id->cell (appends; latest wins)
  Sexpr_t rd_label_lookup(LL_int32 id);                   //!<most-recent cell for id, or 0 if none
  Sexpr_t ncg_compile_in_frame(Sexpr_t bc, Sexpr_t env_exec, Sexpr_t captured_names);   //!<the body of ncg_compile(), which owns its GC frame

  Sexpr_t read_sexpr(LL_Port &src, Sexpr_t &env_exec, bool quoted);
  Sexpr_t read_atom(LL_Port &src, Sexpr_t &env_exec);

  Sexpr_t read_any_quote(Sexpr_t symbol, LL_Port &src, Sexpr_t &env_exec);
  Sexpr_t read_squote(LL_Port &src, Sexpr_t env_exec)	{ return read_any_quote(sym_squote, src, env_exec); }
  Sexpr_t read_qquote(LL_Port &src, Sexpr_t env_exec)	{ return read_any_quote(sym_qquote, src, env_exec); }
  Sexpr_t read_unquote(LL_Port &src, Sexpr_t env_exec)	{ return read_any_quote(sym_unquote, src, env_exec); }
  Sexpr_t read_uqsplice(LL_Port &src, Sexpr_t env_exec)	{ return read_any_quote(sym_uqsplice, src, env_exec); }

  Sexpr_t read_sharp_const(LL_Port &src, Sexpr_t &env_exec);
  Sexpr_t read_sharp(LL_Port &src, Sexpr_t &env_exec);
  Sexpr_t read_vector(LL_Port &src, Sexpr_t &env_exec);
  Sexpr_t read_bvector(LL_Port &src, Sexpr_t &env_exec);
  Sexpr_t read_quotedvector(LL_Port &src, Sexpr_t &env_exec);
  Sexpr_t read_list(LL_Port &src, Sexpr_t &env_exec, bool quoted);
  Sexpr_t read_string(LL_Port &src, Sexpr_t &env_exec);  
  Sexpr_t read_bar_symbol(LL_Port &src, Sexpr_t &env_exec);   //!< R7RS |...| verbatim symbol

};

#ifdef LL_GC_POISON
void ll_poison_check_read(Sexpr_t c, const char *where);
#define LL_POISON_READ(c)  ll_poison_check_read((c), me)
int  ll_poison_check_list(Sexpr_t head, const char *what, const char *where);
#define LL_POISON_ARG(x)   ll_poison_check_list((x), #x, me)
#define LL_POISON_AT(x, lbl)  ll_poison_check_list((x), #x, (lbl))
#else
#define LL_POISON_READ(c)  ((void) 0)
#endif

inline Sexpr_t Lamb::materialized(Sexpr_t box)
{
  rootstack.push(box);
  return box;
}

inline Sexpr_t Lamb::car_view(Sexpr_t c, Cell &v)
{
  ME("Lamb::car_view()");
  if (c->type() < Cell::T_PAIR) throw mk_syserror("%s Bad type %s", me, c->dump().c_str());
  if (c->car_is_int())   return v.flags_clear()->set(c->car_int32());
  if (c->car_is_float()) return v.flags_clear()->set(c->car_float32());
  return c->prechecked_anypair_get_car();
}

inline Sexpr_t Lamb::cdr_view(Sexpr_t c, Cell &v)
{
  ME("Lamb::cdr_view()");
  if (c->type() < Cell::T_PAIR) throw mk_syserror("%s Bad type %s", me, c->dump().c_str());
  if (c->cdr_is_int())   return v.flags_clear()->set(c->cdr_int32());
  if (c->cdr_is_float()) return v.flags_clear()->set(c->cdr_float32());
  return c->prechecked_anypair_get_cdr();
}

inline Sexpr_t Lamb::car(Sexpr_t c, Sexpr_t env_exec)	{
  ME("Lamb::car()");
  LL_POISON_READ(c);
  if (c->type() >= Cell::T_PAIR) {
    if (c->car_is_embedded()) {
      if (c->car_is_int())   return materialized(mk_int32(c->car_int32(), env_exec));
      if (c->car_is_float()) return materialized(mk_float32(c->car_float32(), env_exec));
    }
    return c->prechecked_anypair_get_car();
  }
  embedded_debug_catcher();
  throw mk_syserror("%s Bad type %s", me, c->dump().c_str());
}

inline Sexpr_t Lamb::prechecked_anypair_get_car(Sexpr_t c, Sexpr_t env_exec)	{
  if (c->car_is_embedded()) {
    if (c->car_is_int())   return materialized(mk_int32(c->car_int32(), env_exec));
    if (c->car_is_float()) return materialized(mk_float32(c->car_float32(), env_exec));
  }
  return c->prechecked_anypair_get_car();
}

inline Sexpr_t Lamb::prechecked_anypair_get_cdr(Sexpr_t c, Sexpr_t env_exec)	{
  if (c->cdr_is_embedded()) {
    if (c->cdr_is_int())   return materialized(mk_int32(c->cdr_int32(), env_exec));
    if (c->cdr_is_float()) return materialized(mk_float32(c->cdr_float32(), env_exec));
  }
  return c->prechecked_anypair_get_cdr();
}

inline Sexpr_t Lamb::cdr(Sexpr_t c, Sexpr_t env_exec)	{
  ME("Lamb::cdr()");
  LL_POISON_READ(c);
  if (c->type() >= Cell::T_PAIR) {
    if (c->cdr_is_embedded()) {
      if (c->cdr_is_int())   return materialized(mk_int32(c->cdr_int32(), env_exec));
      if (c->cdr_is_float()) return materialized(mk_float32(c->cdr_float32(), env_exec));
    }
    return c->prechecked_anypair_get_cdr();
  }
  embedded_debug_catcher();
  throw mk_syserror("%s Bad type %s", me, c->dump().c_str());
}


/*! @name Rootstack-depth frames for MOP3 functions.
 *
 *  A frame records the rootstack depth on entry and restores it on exit, so the body may push as
 *  many roots as it needs and none has to be popped by hand.  Variadic, so a top-level comma in
 *  the body is fine; it must sit inside `mop3_try`/`mop3_catch`.
 *
 *  A `return`, `break` or `goto` out of the body is BOUNDED and acceptable: it skips the restore
 *  ONCE, leaving the depth above its entry value, and the next enclosing frame chops it back -- so
 *  the cost is later collection, not correctness.  Do not rewrite control flow to hoist one out.
 *  What is NOT bounded is a loop INSIDE the body that pushes a root per iteration with no frame of
 *  its own: the depth then grows with the iteration count, against a rootstack of
 *  LL_ROOTSTACK_MAX entries.  Put a frame around the LOOP BODY.  `continue` belongs to that family
 *  rather than the bounded one, because it skips the restore on every iteration it is taken.
 *
 *  The three families differ only in how the call site reaches the Lamb -- `ll_gc_frame` via
 *  `mem->` (ll_vm_mem.h), `mop3_gc_frame` via `lamb.`, `lambp_gc_frame` via `lamb->`.
 *  @{ */
#define mop3_gc_frame(...) {				\
    LL_int32 __mop3_frame_top__ = rootstack.depth();	\
    __VA_ARGS__;					\
    lamb.gc_root_setdepth(__mop3_frame_top__);		\
  }							\
  //
//

#define mop3_gcroot_Sexpr_t(_id_, ...)		\
  Sexpr_t _id_ = __VA_ARGS__;			\
  rootstack.push(_id_)

// GC protection macros for NCG shim functions (Lamb *lamb pointer form).
// Mirror the `lamb.` forms but use -> instead of dot.
/*! Rootstack-depth frame for code holding the Lamb BY POINTER (`Lamb *lamb`).  Named `lambp_` for
  the POINTER, not for a subsystem.  Same contract as `mop3_gc_frame` above, with `->` in place  of `.`.
 */
#define lambp_gc_frame(...)				\
  { LL_int32 __lambp_frame_top__ = rootstack.depth();	\
    __VA_ARGS__;                                        \
    lamb->gc_root_setdepth(__lambp_frame_top__); }	\
  //

/*! Declare, assign and root in one statement -- the NCG (`Lamb *lamb`) form.
  `lambp_gcroot_Sexpr_t(x, V)` is exactly `Sexpr_t x = V; rootstack.push(x);`, so it needs no
  matching pop: the enclosing `lambp_gc_frame` restores the depth.  Variadic in the VALUE so a
  top-level comma in it cannot split the macro.
  It completes the family: `ll_gcroot_Sexpr_t` and `mop3_gcroot_Sexpr_t` are the same form. */
#define lambp_gcroot_Sexpr_t(_id_, ...)		\
  Sexpr_t _id_ = __VA_ARGS__;			\
  rootstack.push(_id_)
//
//!@}


//! mop3_try/mop3_catch: mop3-specific variants that save/restore GC root depth automatically.
//! Use these instead of ll_try/ll_catch in mop3 functions (which have 'lamb' in scope).
#define mop3_try				\
  LL_int32 __gc_depth__ = rootstack.depth();	\
  try						\
    //
//

#define mop3_catch(__code_before_rethrow__)				\
  catch (Sexpr_t __err__) {						\
    if (__err__->type() != Cell::T_ERROR) throw NIL->mk_error("mop3_catch() BUG in %s bad type %s", me, __err__->dump().c_str()); \
    lamb.gc_root_setdepth(__gc_depth__);				\
    if (!LL_ERR_IS_USER_RAISE(__err__))	/* a user raise is control flow, not a fault */	\
      global_printf("\r[%d] %s mop3_catch(): %s\n", millis(), me, __err__->error_get_chars()); \
    ll_debug_catcher;							\
    __code_before_rethrow__;						\
    throw __err__;							\
  }									\
  //
//

#endif
