// Copyright 2026 by Frobenius Norm LLC 2026-11-25
#include "LambLisp.h"

#if LL_CUDA
#include "cuda_runtime.h"
#include <cublas_v2.h>
#include <dlfcn.h>
#include <cstddef>
//! @defgroup xmop3_cuda CUDA GPU
//! @ingroup xmop3
//! @brief LambLisp CUDA GPU builtins.
//! @{

/*!
  Extract a raw buffer pointer from either a T_CPP_HEAP device/pinned pointer or a
  bytevector.  Returns the pointer; sets nbytes to the buffer size in bytes, or -1
  if the size is not known (device / pinned pointers have no Scheme-level size).
*/
static void *cuda_buf_ptr(Sexpr_t sx, LL_int32 &nbytes)
{
  if (sx->type() == Cell::T_CPP_HEAP) {
    nbytes = -1;   //!< size unknown for device/pinned pointers
    return sx->mustbe_cppobj_t()->prechecked_cppobj_get_ptr();
  }
  ByteVec_t bytes;
  sx->any_bvec_get_info(nbytes, bytes);
  return (void *) bytes;
}

void cudaDevicePtrDestroyer(Ptr_t p) { cudaFree(p); }    //!< GC destructor for device memory
void cudaHostPtrDestroyer(Ptr_t p)   { cudaFreeHost(p); } //!< GC destructor for pinned host memory

/*! Lazily-created, process-wide cuBLAS handle (destroyed at process exit by the OS). */
static cublasHandle_t ll_cublas_handle = 0;
static cublasHandle_t ll_cublas_get(void)
{
  if (!ll_cublas_handle) cublasCreate(&ll_cublas_handle);
  return ll_cublas_handle;
}

static bool ll_gpu_owns(const void *p, size_t n);
static bool ll_gpu_device(const void *p);
static LL_int64 ll_mm_copies = 0;   //!< host<->device copies made by array-matmul!, counted in cuda-copy-count

//! array-matmul! sizes (m*k*n) at or above which it runs on the GPU; -1 = never.  Set by
//! (%cuda-matmul-min host gpu); "gpu" applies when all three arrays are GPU arrays.
static LL_int64 ll_mm_min_host = 1000000, ll_mm_min_gpu = 1000000;
static LL_int64 ll_mm_gpu_runs = 0;   //!< array-matmul! calls run on the GPU, in cuda-dispatch-count

/*! True when array-matmul! should run on the GPU for these buffers and this many multiply-adds. */
extern "C" int array_matmul_gpu_wanted(const void *A, const void *B, const void *C,
                                       size_t szA, size_t szB, size_t szC, LL_int64 work)
{
  if (ll_gpu_device(A) || ll_gpu_device(B) || ll_gpu_device(C)) return 1;   //!< no CPU route for device memory  @internal [B1261] @endinternal
  bool g = ll_gpu_owns(A, szA) && ll_gpu_owns(B, szB) && ll_gpu_owns(C, szC);
  LL_int64 t = g ? ll_mm_min_gpu : ll_mm_min_host;
  return t >= 0 && work >= t;
}

//! How float32 array-matmul! multiplies on the GPU (cuda-matmul-mode!): CUBLAS_COMPUTE_32F is full
//! float precision; the _FAST_ types permit the tensor cores, which cuBLAS takes for a large product,
//! rounding the inputs to that narrower type and accumulating in float32.
static cublasComputeType_t ll_mm_compute = CUBLAS_COMPUTE_32F;
static inline cublasStatus_t ll_gemm(int m, int k, int n, const LL_float32 *A, const LL_float32 *B, LL_float32 *C)
{
  const LL_float32 one = 1.0f, zero = 0.0f;
  if (ll_mm_compute == CUBLAS_COMPUTE_32F)
    return cublasSgemm(ll_cublas_get(), CUBLAS_OP_N, CUBLAS_OP_N, n, m, k, &one, B, n, A, k, &zero, C, n);
  return cublasGemmEx(ll_cublas_get(), CUBLAS_OP_N, CUBLAS_OP_N, n, m, k, &one, B, CUDA_R_32F, n, A, CUDA_R_32F, k,
                      &zero, C, CUDA_R_32F, n, ll_mm_compute, CUBLAS_GEMM_DEFAULT);
}
static inline cublasStatus_t ll_gemm(int m, int k, int n, const LL_float64 *A, const LL_float64 *B, LL_float64 *C)
{
  const LL_float64 one = 1.0, zero = 0.0;
  return cublasDgemm(ll_cublas_get(), CUBLAS_OP_N, CUBLAS_OP_N, n, m, k, &one, B, n, A, k, &zero, C, n);
}
//! 16-bit inputs, as stored, with float32 accumulation and output.
template <cublasDataType_t IN> struct LLHalf { uint16_t bits; };
template <cublasDataType_t IN>
static inline cublasStatus_t ll_gemm(int m, int k, int n, const LLHalf<IN> *A, const LLHalf<IN> *B, LL_float32 *C)
{
  const LL_float32 one = 1.0f, zero = 0.0f;
  return cublasGemmEx(ll_cublas_get(), CUBLAS_OP_N, CUBLAS_OP_N, n, m, k, &one, B, IN, n, A, IN, k,
                      &zero, C, CUDA_R_32F, n, CUBLAS_COMPUTE_32F, CUBLAS_GEMM_DEFAULT);
}

static bool ll_mm_map(const void *p, size_t n, bool heap, void **d);   //!< after ll_cu_map, below
struct LLMmBuf { void *d = nullptr; bool own = false; };
//! Where gemm reads or writes one buffer: a GPU array in place, a large heap array mapped in place,
//! otherwise a device copy.  Nonzero on failure.
static int ll_mm_place(LLMmBuf &b, const void *h, size_t sz, bool heap, bool copy_in)
{
  if (ll_gpu_owns(h, sz)) { b.d = (void *) h; return 0; }
  if (ll_mm_map(h, sz, heap, &b.d)) return 0;
  if (cudaMalloc(&b.d, sz) != cudaSuccess) { b.d = nullptr; return 1; }
  b.own = true;
  if (copy_in) { ll_mm_copies++; if (cudaMemcpy(b.d, h, sz, cudaMemcpyHostToDevice) != cudaSuccess) return 1; }
  return 0;
}

/*! Row-major C(m x n) = A(m x k) * B(k x n) via cuBLAS.  heap: bit 0/1/2 set when A/B/C is a heap
    payload, which may be mapped in place (see ll_cu_map).

    cuBLAS is COLUMN-major but our buffers are ROW-major.  Rather than copy/transpose,
    use the identity (A*B)^T = B^T * A^T.  A row-major (m x k) buffer, reinterpreted
    column-major, already IS A^T (k x m).  So computing, in cuBLAS column-major terms,
    Ct(n x m) = B^T(n x k) * A^T(k x m) — i.e. sgemm(N,N, n, m, k, dB, n, dA, k, dC, n) —
    writes exactly our desired row-major C(m x n) into dC with no transposes.
    Returns 0 on success, nonzero on any CUDA/cuBLAS error. */
static void ll_mm_settle();   //!< finish queued kernels and raise their errors; below
template <typename TI, typename T>
static int ll_mm_run(const TI *A, const TI *B, T *C, int m, int k, int n, unsigned heap)
{
  ll_mm_settle();
  size_t szA = (size_t) m * k * sizeof(TI), szB = (size_t) k * n * sizeof(TI), szC = (size_t) m * n * sizeof(T);
  LLMmBuf a, b, c;
  int bad = ll_mm_place(a, A, szA, heap & 1, true) || ll_mm_place(b, B, szB, heap & 2, true)
         || ll_mm_place(c, C, szC, heap & 4, false);
  if (!bad) bad = ll_gemm(m, k, n, (const TI *) a.d, (const TI *) b.d, (T *) c.d) != CUBLAS_STATUS_SUCCESS;
  if (cudaDeviceSynchronize() != cudaSuccess) bad = 1;
  if (!bad && c.own) { ll_mm_copies++; if (cudaMemcpy(C, c.d, szC, cudaMemcpyDeviceToHost) != cudaSuccess) bad = 1; }
  if (a.own) cudaFree(a.d);
  if (b.own) cudaFree(b.d);
  if (c.own) cudaFree(c.d);
  ll_mm_gpu_runs++;
  return bad;
}
extern "C" int array_matmul_cublas_f32(const LL_float32 *A, const LL_float32 *B, LL_float32 *C,
                                       int m, int k, int n, unsigned heap)
{ return ll_mm_run(A, B, C, m, k, n, heap); }
extern "C" int array_matmul_cublas_f64(const LL_float64 *A, const LL_float64 *B, LL_float64 *C,
                                       int m, int k, int n, unsigned heap)
{ return ll_mm_run(A, B, C, m, k, n, heap); }
extern "C" int array_matmul_cublas_half(const uint16_t *A, const uint16_t *B, LL_float32 *C,
                                        int m, int k, int n, unsigned heap, int bfloat)
{
  typedef LLHalf<CUDA_R_16F> F16;
  typedef LLHalf<CUDA_R_16BF> BF16;
  return bfloat ? ll_mm_run((const BF16 *) A, (const BF16 *) B, C, m, k, n, heap)
                : ll_mm_run((const F16 *) A, (const F16 *) B, C, m, k, n, heap);
}

//! Allocate n bytes of device memory; returns a T_CPP_HEAP object with cudaFree destructor.
LL_MOP3_ARGV(cudaMalloc)
{
  ME("mop3_cudaMalloc()"); LL_ARGV_ARITY(1, 1);
  ll_try {
    LL_int32 n = argv[0]->mustbe_int32();
    void *devicePtr = 0;
    cudaError_t err = cudaMalloc(&devicePtr, n);
    if (err != cudaSuccess) throw NIL->mk_error("%s error %d\n", me, err);
    CPPDeleterPtr deleter = &cudaDevicePtrDestroyer;
    return lamb.tcons(Cell::T_CPP_HEAP, (Word_t) deleter, (Word_t) devicePtr, env_exec);
  }
  ll_catch();
}

//! Allocate n bytes of page-locked host memory; returns a T_CPP_HEAP object with cudaFreeHost destructor.
LL_MOP3_ARGV(cudaMallocHost)
{
  ME("mop3_cudaMallocHost()"); LL_ARGV_ARITY(1, 1);
  ll_try {
    LL_int32 n = argv[0]->mustbe_int32();
    void *hostPtr = 0;
    cudaError_t err = cudaMallocHost(&hostPtr, n);
    if (err != cudaSuccess) throw NIL->mk_error("%s error %d\n", me, err);
    CPPDeleterPtr deleter = &cudaHostPtrDestroyer;
    return lamb.tcons(Cell::T_CPP_HEAP, (Word_t) deleter, (Word_t) hostPtr, env_exec);
  }
  ll_catch();
}

//! Free one or more device memory objects returned by cudaMalloc.
LL_MOP3_ARGV(cudaFree)
{
  ME("mop3_cudaFree()"); LL_ARGV_ARITY(0, INT32_MAX);
  ll_try {
    for (int i = 0; i < nargs; i++) {
      Sexpr_t bv      = argv[i];
      void *devPtr    = bv->mustbe_cppobj_t()->prechecked_cppobj_get_ptr();
      cudaError_t err = cudaFree(devPtr);
      if (err != cudaSuccess) throw NIL->mk_error("%s error %d\n", me, err);
      //! DISARM THE CELL ONCE THE MEMORY IS RELEASED: clear its destructor and its pointer.  Left
      //! armed, the collector frees the same address again when it sweeps the cell -- by then
      //! possibly a NEW allocation's buffer, freed under its owner.  A cleared pointer also makes a
      //! second explicit free a no-op and turns any later use of the handle into a NULL-pointer
      //! error from the driver rather than an access to memory someone else now owns.
      bv->rplaca((Word_t) 0);
      bv->rplacd((Word_t) 0);
    }
    return OBJ_UNDEF;
  }
  ll_catch();
}

//! Combines cudaMemcpy() and cudaMemcpyAsync().  If the stream argument is provided then the asynchronous copy will be used.
//! count is in bytes.  dst and src may be device pointers (cudaMalloc), pinned host pointers (cudaMallocHost), or bytevectors.
LL_MOP3_ARGV(cudaMemcpy)
{
  ME("mop3_cudaMemcpy()"); LL_ARGV_ARITY(4, 5);
  ll_try {
    // mk_symbol allocates; protect each symbol before creating the next.
    Sexpr_t sym_h2d = lamb.mk_symbol("cudaMemcpyHostToDevice",   env_exec);
    Sexpr_t sym_d2h = NIL, sym_d2d = NIL;
    mop3_gc_frame({ rootstack.push(sym_h2d);
        sym_d2h = lamb.mk_symbol("cudaMemcpyDeviceToHost", env_exec);
    });
    mop3_gc_frame({ rootstack.push(sym_h2d); rootstack.push(sym_d2h);
        sym_d2d = lamb.mk_symbol("cudaMemcpyDeviceToDevice", env_exec);
    });

    LL_int32 dlen, slen;
    void *dst = cuda_buf_ptr(argv[0], dlen);
    void *src = cuda_buf_ptr(argv[1], slen);

    LL_int32 count = argv[2]->mustbe_int32();
    if (count < 0 || (dlen >= 0 && dlen < count) || (slen >= 0 && slen < count)
        || (count > 0 && (dst == nullptr || src == nullptr)))
      throw NIL->mk_error("%s Bad count %s\n", me, ascii.dec(count));

    Sexpr_t dir = argv[3];
    cudaMemcpyKind idir;
    if      (dir == sym_h2d) idir = cudaMemcpyHostToDevice;
    else if (dir == sym_d2h) idir = cudaMemcpyDeviceToHost;
    else if (dir == sym_d2d) idir = cudaMemcpyDeviceToDevice;
    else throw NIL->mk_error("%s unrecognized direction symbol\n", me);

    cudaStream_t *cppstream = 0;
    if (nargs > 4) {
      Sexpr_t item = argv[4];
      if (item != NIL) cppstream = (cudaStream_t *) item->mustbe_cppobj_t()->prechecked_cppobj_get_ptr();
    }

    cudaError_t err = cppstream
      ? cudaMemcpyAsync(dst, src, count, idir, *cppstream)
      : cudaMemcpy(dst, src, count, idir);
    if (err != cudaSuccess) throw NIL->mk_error("%s error %d\n", me, err);

    return OBJ_UNDEF;
  }
  ll_catch();
}

//! Fill count bytes of device memory with a byte value: (cudaMemset ptr val count).
LL_MOP3_ARGV(cudaMemset)
{
  ME("mop3_cudaMemset()"); LL_ARGV_ARITY(3, 3);
  ll_try {
    LL_int32 nbytes;
    void *devPtr = cuda_buf_ptr(argv[0], nbytes);
    LL_int32 val    = argv[1]->mustbe_int32();
    LL_int32 count  = argv[2]->mustbe_int32();
    if (count < 0 || (nbytes >= 0 && nbytes < count) || (count > 0 && devPtr == nullptr))
      throw NIL->mk_error("%s Bad count %s\n", me, ascii.dec(count));
    cudaError_t err = cudaMemset(devPtr, val, count);
    if (err != cudaSuccess) throw NIL->mk_error("%s error %d\n", me, err);
    return OBJ_UNDEF;
  }
  ll_catch();
}

void cudaStreamDestroyer(Ptr_t p) { cudaStream_t *s = (cudaStream_t *) p;  cudaStreamDestroy(*s);  delete s; }

//! Create a CUDA stream; returns a T_CPP_HEAP object with cudaStreamDestroy destructor.
LL_MOP3_ARGV(cudaStreamCreate)
{
  ME("mop3_cudaStreamCreate()"); LL_ARGV_ARITY(0, 0);
  ll_try {
    cudaStream_t *s = new cudaStream_t;
    cudaError_t err = cudaStreamCreate(s);
    if (err != cudaSuccess) { delete s;  throw NIL->mk_error("%s error %d\n", me, err); }
    CPPDeleterPtr deleter = &cudaStreamDestroyer;
    return lamb.tcons(Cell::T_CPP_HEAP, (Word_t) deleter, (Word_t) s, env_exec);
  }
  ll_catch();
}

//! Block until all operations in the given CUDA stream have completed.
LL_MOP3_ARGV(cudaStreamSynchronize)
{
  ME("mop3_cudaStreamSynchronize()"); LL_ARGV_ARITY(1, 1);
  ll_try {
    cudaStream_t *s = (cudaStream_t *) argv[0]->mustbe_cppobj_t()->prechecked_cppobj_get_ptr();
    cudaError_t err = cudaStreamSynchronize(*s);
    if (err != cudaSuccess) throw NIL->mk_error("%s error %d\n", me, err);
    return OBJ_UNDEF;
  }
  ll_catch();
}

//! Block until all CUDA work on the current device has completed.
LL_MOP3_ARGV(cudaDeviceSynchronize)
{
  ME("mop3_cudaDeviceSynchronize()"); LL_ARGV_ARITY(0, 0);
  ll_try {
    cudaError_t err = cudaDeviceSynchronize();
    if (err != cudaSuccess) throw NIL->mk_error("%s error %d\n", me, err);
    return OBJ_UNDEF;
  }
  ll_catch();
}

//! Return the number of CUDA-capable devices available on the host.
LL_MOP3_ARGV(cudaGetDeviceCount)
{
  ME("mop3_cudaGetDeviceCount()"); LL_ARGV_ARITY(0, 0);
  ll_try {
    int n = -1;
    cudaError_t err = cudaGetDeviceCount(&n);
    if (err != cudaSuccess) throw NIL->mk_error("%s cuda returned %d\n", me, err);
    return lamb.mk_integer(n, env_exec);
  }
  ll_catch();
}

//! Return an association list of device properties for the given device index (default 0).
LL_MOP3_ARGV(cudaGetDeviceProp)
{
  ME("mop3_cudaGetDeviceProp()"); LL_ARGV_ARITY(0, 1);
  ll_try {
    LL_int32 dev = 0;
    if (nargs > 0) dev = argv[0]->mustbe_int32();

    cudaDeviceProp prop;
    cudaError_t err = cudaGetDeviceProperties(&prop, dev);
    if (err != cudaSuccess) throw NIL->mk_error("%s cuda returned %d\n", me, err);

    Sexpr_t alist = NIL;

    Sexpr_t sym = NIL;
    mop3_gc_frame({ rootstack.push(alist);
        sym = lamb.mk_symbol("name", env_exec);
    });
    Sexpr_t vec = NIL, pair = NIL;
    mop3_gc_frame({ rootstack.push(alist); rootstack.push(sym);
        vec  = lamb.mk_string(sizeof(prop.name), prop.name, env_exec);
        pair = lamb.cons(sym, vec, env_exec);
        alist = lamb.cons(pair, alist, env_exec);
    });
    mop3_gc_frame({ rootstack.push(alist);
        sym = lamb.mk_symbol("uuid", env_exec);
    });
    mop3_gc_frame({ rootstack.push(alist); rootstack.push(sym);
        vec  = lamb.mk_bytevector(sizeof(prop.uuid), (Bytest_t) &prop.uuid, env_exec);
        pair = lamb.cons(sym, vec, env_exec);
        alist = lamb.cons(pair, alist, env_exec);
    });

#define mk_int_field(__name) {                                       \
      Sexpr_t _sym = NIL;                                            \
      mop3_gc_frame({ rootstack.push(alist);                                           \
          _sym = lamb.mk_symbol(#__name, env_exec);                  \
      });                                                             \
      mop3_gc_frame({ rootstack.push(alist); rootstack.push(_sym);                                       \
          Sexpr_t _ival = lamb.mk_integer(prop.__name, env_exec);    \
          Sexpr_t _pair = lamb.cons(_sym, _ival, env_exec);          \
          alist = lamb.cons(_pair, alist, env_exec);                  \
      });                                                             \
    }                                                                 \
    //

#define mk_int2_field(__name) {                                                              \
      Sexpr_t _sym = NIL;                                                                    \
      mop3_gc_frame({ rootstack.push(alist);                                                                  \
          _sym = lamb.mk_symbol(#__name, env_exec);                                          \
      });                                                                                     \
      mop3_gc_frame({ rootstack.push(alist); rootstack.push(_sym);                                                              \
          Sexpr_t _vec  = lamb.mk_bytevector(2 * sizeof(int), (Bytest_t) prop.__name, env_exec); \
          Sexpr_t _pair = lamb.cons(_sym, _vec, env_exec);                                   \
          alist = lamb.cons(_pair, alist, env_exec);                                          \
      });                                                                                     \
    }                                                                                         \
    //

#define mk_int3_field(__name) {                                                              \
      Sexpr_t _sym = NIL;                                                                    \
      mop3_gc_frame({ rootstack.push(alist);                                                                  \
          _sym = lamb.mk_symbol(#__name, env_exec);                                          \
      });                                                                                     \
      mop3_gc_frame({ rootstack.push(alist); rootstack.push(_sym);                                                              \
          Sexpr_t _vec  = lamb.mk_bytevector(3 * sizeof(int), (Bytest_t) prop.__name, env_exec); \
          Sexpr_t _pair = lamb.cons(_sym, _vec, env_exec);                                   \
          alist = lamb.cons(_pair, alist, env_exec);                                          \
      });                                                                                     \
    }                                                                                         \
    //

    mk_int_field(totalGlobalMem);
    mk_int_field(sharedMemPerBlock);
    mk_int_field(regsPerBlock);
    mk_int_field(warpSize);
    mk_int_field(memPitch);
    mk_int_field(maxThreadsPerBlock);
    mk_int3_field(maxThreadsDim);
    mk_int3_field(maxGridSize);

#if CUDART_VERSION < 13000
    mk_int_field(clockRate);
#endif
    mk_int_field(totalConstMem);
    mk_int_field(major);
    mk_int_field(minor);
    mk_int_field(textureAlignment);
    mk_int_field(texturePitchAlignment);
#if CUDART_VERSION < 13000
    mk_int_field(deviceOverlap);
#endif
    mk_int_field(multiProcessorCount);
#if CUDART_VERSION < 13000
    mk_int_field(kernelExecTimeoutEnabled);
#endif
    mk_int_field(integrated);
    mk_int_field(canMapHostMemory);
#if CUDART_VERSION < 13000
    mk_int_field(computeMode);
#endif
    mk_int_field(maxTexture1D);
    mk_int_field(maxTexture1DMipmap);
#if CUDART_VERSION < 13000
    mk_int_field(maxTexture1DLinear);
#endif
    mk_int2_field(maxTexture2D);
    mk_int2_field(maxTexture2DMipmap);
    mk_int3_field(maxTexture2DLinear);
    mk_int2_field(maxTexture2DGather);
    mk_int3_field(maxTexture3D);
    mk_int3_field(maxTexture3DAlt);

    mk_int_field(maxTextureCubemap);
    mk_int2_field(maxTexture1DLayered);
    mk_int3_field(maxTexture2DLayered);
    mk_int2_field(maxTextureCubemapLayered);
    mk_int_field(maxSurface1D);
    mk_int2_field(maxSurface2D);
    mk_int3_field(maxSurface3D);
    mk_int2_field(maxSurface1DLayered);
    mk_int3_field(maxSurface2DLayered);

    mk_int_field(maxSurfaceCubemap);
    mk_int2_field(maxSurfaceCubemapLayered);

    mk_int_field(surfaceAlignment);
    mk_int_field(concurrentKernels);
    mk_int_field(ECCEnabled);
    mk_int_field(pciBusID);
    mk_int_field(pciDeviceID);
    mk_int_field(pciDomainID);
    mk_int_field(tccDriver);
    mk_int_field(asyncEngineCount);
    mk_int_field(unifiedAddressing);
#if CUDART_VERSION < 13000
    mk_int_field(memoryClockRate);
#endif
    mk_int_field(memoryBusWidth);
    mk_int_field(l2CacheSize);
    mk_int_field(persistingL2CacheMaxSize);
    mk_int_field(maxThreadsPerMultiProcessor);
    mk_int_field(streamPrioritiesSupported);
    mk_int_field(globalL1CacheSupported);
    mk_int_field(localL1CacheSupported);
    mk_int_field(sharedMemPerMultiprocessor);
    mk_int_field(regsPerMultiprocessor);
    mk_int_field(managedMemory);
    mk_int_field(isMultiGpuBoard);
    mk_int_field(multiGpuBoardGroupID);
#if CUDART_VERSION < 13000
    mk_int_field(singleToDoublePrecisionPerfRatio);
#endif
    mk_int_field(pageableMemoryAccess);
    mk_int_field(concurrentManagedAccess);
    mk_int_field(computePreemptionSupported);
    mk_int_field(canUseHostPointerForRegisteredMem);
    mk_int_field(cooperativeLaunch);
#if CUDART_VERSION < 13000
    mk_int_field(cooperativeMultiDeviceLaunch);
#endif
    mk_int_field(pageableMemoryAccessUsesHostPageTables);
    mk_int_field(directManagedMemAccessFromHost);
    mk_int_field(accessPolicyMaxWindowSize);

#undef mk_int_field
#undef mk_int2_field
#undef mk_int3_field

    return alist;
  }
  ll_catch();
}


// =============================================================================================
// [P90] GPU KERNELS MADE AT RUN TIME FROM SCHEME -- the driver-side half.
//
// The PTX comes from ll_vm_ncg_nvptx.cpp.  Here: the driver context, module load (the driver's
// own JIT turns PTX into machine code for the GPU present), the kernel object, the three launch
// paths, and the release of kernels through the collector.
//
// RELEASE (P90 5.5).  A kernel is a T_CPP_HEAP whose destructor runs INSIDE the sweep, where no
// driver call may run (unbounded, and it synchronises the device).  So the destructor only links
// the object onto `ll_reap_head`; `ll_cuda_drain()` unloads.  It runs fully at the start of every
// CUDA operation that can allocate (the demand drain), and time-bounded from `cuda-drain!`, which
// Cuda.scm chains into `loop`.  An allocation that fails for memory drains, then runs `gc!`
// (finish the cycle in flight AND a fresh one -- a snapshot collector keeps anything dropped during
// the cycle in flight), drains again and retries before it raises.
// =============================================================================================
#include <cuda.h>
#include <unordered_map>
#include <unordered_set>
#include <time.h>
#include "ll_vm_ncg_nvptx.h"

static bool       ll_cu_ready = false;
static bool       ll_cu_tried = false;
static CUdevice   ll_cu_dev;
static CUcontext  ll_cu_ctx;
static int        ll_cu_ccmaj = 0, ll_cu_ccmin = 0, ll_cu_drv = 0;

static const char *ll_cu_err(CUresult r)
{
  const char *s = nullptr;
  cuGetErrorName(r, &s);
  return s ? s : "CUDA_ERROR_?";
}

//! Bring up the driver API on the device's PRIMARY context, the one the runtime API (cudaMalloc,
//! cuBLAS) uses, so buffers from either API are valid kernel arguments.  False if no device.
static bool ll_cu_init()
{
  if (ll_cu_ready) { cuCtxSetCurrent(ll_cu_ctx); return true; }
  if (ll_cu_tried) return false;
  ll_cu_tried = true;
  int n = 0;
  if (cuInit(0) != CUDA_SUCCESS) return false;
  if (cuDeviceGetCount(&n) != CUDA_SUCCESS || n < 1) return false;
  if (cuDeviceGet(&ll_cu_dev, 0) != CUDA_SUCCESS) return false;
  if (cuDevicePrimaryCtxRetain(&ll_cu_ctx, ll_cu_dev) != CUDA_SUCCESS) return false;
  cuCtxSetCurrent(ll_cu_ctx);
  cuDeviceGetAttribute(&ll_cu_ccmaj, CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR, ll_cu_dev);
  cuDeviceGetAttribute(&ll_cu_ccmin, CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MINOR, ll_cu_dev);
  cuDriverGetVersion(&ll_cu_drv);
  ll_cu_ready = true;
  return true;
}

//! PTX `.target` and `.version` for the device and driver present (defaults when there is none,
//! so PTX can still be emitted and inspected on a host without a GPU).
static void ll_cu_target(std::string &target, std::string &version)
{
  char b[16];
  if (ll_cu_ready) { snprintf(b, sizeof b, "sm_%d%d", ll_cu_ccmaj, ll_cu_ccmin); target = b; }
  else target = "sm_87";
  if (!ll_cu_ready || ll_cu_drv >= 12000) version = "8.0";
  else if (ll_cu_drv >= 11040) version = "7.4";
  else version = "7.0";
}

struct LLCudaKernel {
  CUmodule   mod = 0;
  CUfunction f1 = 0, f2 = 0;
  int kind = LLPX_ELEMENTWISE;
  std::vector<int> in_types, out_types;
  std::vector<LLPtxArg> args;
  std::vector<int> nidx, writes;
  int ndims = 1, red_type = LLPX_F32;
  std::string ptx;
  float jit_ms = 0.0f;
  long launches = 0;
  std::vector<std::vector<char>> const_last;   //!< per CONST argument: the bytes last copied in
  LLCudaKernel *reap_next = nullptr;
};

static LLCudaKernel *ll_reap_head = nullptr;
static long          ll_live_kernels = 0;

static long ll_cu_copies = 0;           //!< array transfers between host and device, ever

//! GPU MEMORY: blocks the CPU and the GPU both address (CUDA managed memory), so an array whose data
//! is one is passed to a kernel as it stands and copied neither way.  LambLisp sees a block as a
//! T_BVEC_EXT: it is allocated and freed only by explicit calls, never by the collector.  Every
//! live block is listed, so a launch can tell this memory from any other external bytevector.
static std::unordered_map<uintptr_t, size_t> ll_gpu_blocks;
//! The blocks of ll_gpu_blocks that are DEVICE memory (cuMemAlloc): kernels use them in place, the
//! CPU cannot address them, so every CPU read of one raises (ll_gpu_ext_hook).
static std::unordered_set<uintptr_t> ll_dev_blocks;
//! The blocks of ll_gpu_blocks that are pinned HOST memory (cuMemHostAlloc, mapped): the CPU and the
//! GPU both address them at the same pointer, as cudaHostAlloc's mapped memory in C.
static std::unordered_set<uintptr_t> ll_host_blocks;
static bool ll_gpu_device(const void *p) { return !ll_dev_blocks.empty() && ll_dev_blocks.count((uintptr_t) p) != 0; }

static bool ll_gpu_owns(const void *p, size_t n)
{
  auto it = ll_gpu_blocks.find((uintptr_t) p);
  return it != ll_gpu_blocks.end() && n <= it->second;
}

//! LAUNCHES THAT DO NOT WAIT.  A launch whose arrays are all GPU arrays returns once its kernel is
//! queued, and ll_gpu_pending says kernels may still be running.  While it is set ll_bvec_ext_hook
//! is ll_gpu_settle_hook, so the CPU's next read of GPU array data first waits for them (the CPU may
//! not touch shared memory while the GPU runs).  Kernels record a bounds error in one flag, the
//! first error winning; it is cleared only after it has been read, so queued launches share it.
static bool ll_gpu_pending = false;
static CUdeviceptr ll_err_dev = 0;
//! The error words' host view.  They live in pinned, mapped host memory, so a wait reads them with
//! plain loads -- a 16-byte cuMemcpyDtoH after every wait cost more than the launch and wait together.
static volatile LL_int32 *ll_err_host = nullptr;
//! HOW THE CPU WAITS FOR THE GPU.  0 sleeps in the driver (cuCtxSynchronize), freeing the core.
//! N > 0 first polls the queue for up to N microseconds, holding the core busy but returning sooner
//! when the work is short, then sleeps for whatever is left.  Set by (cuda-wait-mode!).
static LL_int32 ll_wait_spin_us = 0;
static LL_int64 ll_mono_ns() { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (LL_int64) t.tv_sec * 1000000000LL + t.tv_nsec; }
//! STREAMS.  Every launch and cuda-copy-async! goes to the current stream: the default stream unless
//! (cuda-with-stream s thunk) names another.  Streams made here are blocking streams, so work put on
//! the default stream still waits for them; and every wait for "the GPU" waits for all of them.
struct LLCuStream { CUstream s = 0; LLCuStream *reap_next = nullptr; };
static CUstream ll_cur_stream = 0;
static std::vector<CUstream> ll_streams;     //!< live streams, which a spinning wait polls
static LLCuStream *ll_stream_reap = nullptr;
//! GC destructor: runs in the sweep, so it only queues; ll_cuda_drain destroys.
static void ll_cu_stream_destroyer(Ptr_t p) { LLCuStream *st = (LLCuStream *) p; st->reap_next = ll_stream_reap; ll_stream_reap = st; }

//! Set while VPI work is queued: VPI hands a submit to its own worker, which issues the CUDA work
//! later, so a context wait alone can return before that work exists.  Cleared by the hook itself.
static void (*ll_vpi_drain)() = nullptr;
//! Wait until every queued kernel has finished, by the current wait mode.
static CUresult ll_gpu_sync(LL_int32 spin_us)
{
  if (ll_vpi_drain) ll_vpi_drain();
  if (spin_us > 0) {
    LL_int64 end = ll_mono_ns() + (LL_int64) spin_us * 1000;
    do {
      CUresult q = cuStreamQuery(0);
      for (size_t i = 0; q == CUDA_SUCCESS && i < ll_streams.size(); i++) q = cuStreamQuery(ll_streams[i]);
      if (q != CUDA_ERROR_NOT_READY) return q;
    } while (ll_mono_ns() < end);
  }
  return cuCtxSynchronize();
}
static CUresult ll_gpu_sync() { return ll_gpu_sync(ll_wait_spin_us); }
static void ll_gpu_ext_hook(const void *p);
//! The hook is set while kernels may be running or any device block exists, and only then.
static void ll_gpu_hook_update() { ll_bvec_ext_hook = (ll_gpu_pending || !ll_dev_blocks.empty()) ? ll_gpu_ext_hook : nullptr; }
static void ll_gpu_mark_pending() { ll_gpu_pending = true; ll_gpu_hook_update(); }
//! Wait for queued kernels; `ew` receives the error flag, which is then cleared.
static CUresult ll_gpu_wait(LL_int32 ew[5], LL_int32 spin_us = ll_wait_spin_us)
{
  ew[0] = ew[1] = ew[2] = ew[3] = ew[4] = 0;
  ll_gpu_pending = false;
  ll_gpu_hook_update();
  CUresult r = ll_gpu_sync(spin_us);
  if (r == CUDA_SUCCESS && ll_err_host) {
    for (int i = 0; i < 5; i++) ew[i] = ll_err_host[i];
    if (ew[0]) ll_err_host[0] = 0;
  }
  return r;
}
//! ew: code, argument, index position, index; code 2 puts bits 32..63 of the index in ew[4].
static void ll_gpu_raise(CUresult r, const LL_int32 ew[5], const char *me)
{
  if (r != CUDA_SUCCESS) throw NIL->mk_error("%s: a kernel failed (CUDA error %d)", me, (int) r);
  if (ew[0]) {
    LL_int64 ix = (ew[0] == 2) ? (LL_int64) (((uint64_t) (uint32_t) ew[4] << 32) | (uint32_t) ew[3]) : (LL_int64) ew[3];
    throw NIL->mk_error("%s: index %s out of range for argument %s (index position %s)", me, AC().dec(ix), AC().dec(ew[1]), AC().dec(ew[2]));
  }
}
//! Finish queued kernels and raise any error they recorded.
static void ll_gpu_settle(const char *me, LL_int32 spin_us = ll_wait_spin_us)
{
  if (!ll_gpu_pending) return;
  LL_int32 ew[5];
  CUresult r = ll_gpu_wait(ew, spin_us);
  ll_gpu_raise(r, ew, me);
}
static void ll_mm_settle() { ll_gpu_settle("array-matmul!: a kernel launched earlier"); }
//! Before the CPU reads a T_BVEC_EXT's data: finish queued kernels, and refuse device memory.
static void ll_gpu_ext_hook(const void *p)
{
  ll_gpu_settle("cuda: a kernel launched earlier");
  if (ll_gpu_device(p))
    throw NIL->mk_error("cuda: a device GPU array cannot be read or written by the CPU -- copy it to a host array with cuda-copy-async! or cuda-array->array");
}

static void ll_cuda_drain_all(void);
//! A zeroed block of `n` bytes, or the driver's error.  kind 0: managed memory; 1: device memory;
//! 2: pinned host memory mapped for the GPU at the same address.  Out of memory drains and retries,
//! then collects.
static CUresult ll_gpu_alloc(Lamb &lamb, void **out, size_t n, int kind, Sexpr_t env_exec)
{
  if (n == 0) n = 4;
  CUdeviceptr d = 0;
  auto get = [&]() {
    if (kind == 1) return cuMemAlloc(&d, n);
    if (kind == 0) return cuMemAllocManaged(&d, n, CU_MEM_ATTACH_GLOBAL);
    void *h = nullptr;
    CUresult r = cuMemHostAlloc(&h, n, CU_MEMHOSTALLOC_DEVICEMAP);
    if (r != CUDA_SUCCESS) return r;
    r = cuMemHostGetDevicePointer(&d, h, 0);
    //! one pointer serves the CPU and the kernels, so the GPU must see the block where the CPU does
    if (r == CUDA_SUCCESS && d != (CUdeviceptr) h) r = CUDA_ERROR_NOT_SUPPORTED;
    if (r != CUDA_SUCCESS) { cuMemFreeHost(h); d = 0; }
    return r;
  };
  CUresult r = get();
  if (r == CUDA_ERROR_OUT_OF_MEMORY) { ll_cuda_drain_all(); r = get(); }
  if (r == CUDA_ERROR_OUT_OF_MEMORY) { lamb.gc_collect(env_exec); ll_cuda_drain_all(); r = get(); }
  if (r == CUDA_SUCCESS && kind == 1) {
    r = cuMemsetD8(d, 0, n);
    if (r != CUDA_SUCCESS) { cuMemFree(d); return r; }
    ll_dev_blocks.insert((uintptr_t) d);
    ll_gpu_hook_update();
  }
  else if (r == CUDA_SUCCESS && kind == 2) {
    memset((void *) d, 0, n);
    ll_host_blocks.insert((uintptr_t) d);
  }
  else if (r == CUDA_SUCCESS) {
    //! Zeroed by the GPU, never the CPU: on a Jetson a CPU first touch slows every later GPU pass
    //! over the block about 2.5x.  Queued kernels settle first, so the wait is the memset's.
    if (ll_gpu_pending) ll_gpu_sync();
    r = cuMemsetD8(d, 0, n);
    if (r == CUDA_SUCCESS) r = cuStreamSynchronize(0);
    if (r != CUDA_SUCCESS) { cuMemFree(d); return r; }
  }
  if (r == CUDA_SUCCESS) { ll_gpu_blocks[(uintptr_t) d] = n; *out = (void *) d; }
  return r;
}

//! Free a block this file allocated.  false: `p` is not one (never ours, or already freed).
//! Waits for all GPU work first, so a copy still in flight on a stream finishes before the
//! memory it targets is returned.
static bool ll_gpu_free(void *p)
{
  auto it = ll_gpu_blocks.find((uintptr_t) p);
  if (it == ll_gpu_blocks.end()) return false;
  bool hostmem = ll_host_blocks.erase((uintptr_t) p) != 0;
  if (ll_cu_ready) { ll_gpu_sync();  if (hostmem) cuMemFreeHost(p); else cuMemFree((CUdeviceptr) p); }
  ll_gpu_blocks.erase(it);
  ll_dev_blocks.erase((uintptr_t) p);
  ll_gpu_hook_update();
  return true;
}

//! GC destructor: runs in the sweep, so it only queues (no allocation, no driver call).
static void ll_cuda_kernel_destroyer(Ptr_t p)
{
  LLCudaKernel *k = (LLCudaKernel *) p;
  k->reap_next = ll_reap_head;
  ll_reap_head = k;
}

//! Unload queued kernels.  budget_us < 0: drain everything (the demand drain).  Returns the count.
static long ll_cuda_drain(long budget_us)
{
  long n = 0;
  unsigned long t0 = micros();
  if (ll_reap_head && ll_gpu_pending) ll_gpu_sync();   //!< never unload a module a queued kernel uses
  if (ll_stream_reap) {
    if (ll_cu_ready) ll_gpu_sync();
    while (ll_stream_reap) {
      LLCuStream *st = ll_stream_reap;
      ll_stream_reap = st->reap_next;
      for (size_t i = 0; i < ll_streams.size(); i++) if (ll_streams[i] == st->s) { ll_streams.erase(ll_streams.begin() + (long) i); break; }
      if (ll_cur_stream == st->s) ll_cur_stream = 0;
      if (ll_cu_ready && st->s) cuStreamDestroy(st->s);
      delete st;
    }
  }
  while (ll_reap_head) {
    if (budget_us >= 0 && n > 0 && (long) (micros() - t0) >= budget_us) break;
    LLCudaKernel *k = ll_reap_head;
    ll_reap_head = k->reap_next;
    if (k->mod) { if (ll_cu_ready) cuModuleUnload(k->mod); ll_live_kernels--; }
    delete k;
    n++;
  }
  return n;
}
static void ll_cuda_drain_all(void) { ll_cuda_drain(-1); }

//! Device allocation with an out-of-memory path: drain and retry, then `gc!`, drain, retry.  @internal [P90] 5.5 @endinternal
static CUresult ll_cu_alloc(Lamb &lamb, CUdeviceptr *p, size_t n, Sexpr_t env_exec)
{
  if (n == 0) n = 4;
  CUresult r = cuMemAlloc(p, n);
  if (r == CUDA_ERROR_OUT_OF_MEMORY) { ll_cuda_drain(-1); r = cuMemAlloc(p, n); }
  if (r == CUDA_ERROR_OUT_OF_MEMORY) { lamb.gc_collect(env_exec); ll_cuda_drain(-1); r = cuMemAlloc(p, n); }
  return r;
}

static CUresult ll_cu_load(Lamb &lamb, LLCudaKernel *k, std::string &log, Sexpr_t env_exec)
{
  char errlog[4096]; errlog[0] = 0;
  float wall = 0.0f;
  CUjit_option opt[3] = { CU_JIT_ERROR_LOG_BUFFER, CU_JIT_ERROR_LOG_BUFFER_SIZE_BYTES, CU_JIT_WALL_TIME };
  void *val[3] = { (void *) errlog, (void *) (uintptr_t) sizeof errlog, nullptr };
  CUresult r = cuModuleLoadDataEx(&k->mod, k->ptx.c_str(), 3, opt, val);
  if (r == CUDA_ERROR_OUT_OF_MEMORY) {
    ll_cuda_drain(-1); r = cuModuleLoadDataEx(&k->mod, k->ptx.c_str(), 3, opt, val);
    if (r == CUDA_ERROR_OUT_OF_MEMORY) { lamb.gc_collect(env_exec); ll_cuda_drain(-1); r = cuModuleLoadDataEx(&k->mod, k->ptx.c_str(), 3, opt, val); }
  }
  memcpy(&wall, &val[2], sizeof wall);          //!< CU_JIT_WALL_TIME is returned IN the value slot, as a float
  k->jit_ms = wall;
  log = errlog;
  return r;
}

// --- small helpers for typed arrays ((shape-bvec . data-bvec)) -------------------------------
struct LLCuArr { int elem = -1; int rank = 0; LL_int32 dims[3] = {1, 1, 1}; LL_int32 nbytes = 0; ByteVec_t data = nullptr; LL_int64 nelem = 0;
                 bool gpu = false;      //!< gpu: `data` is a GPU memory block, used in place
                 bool dev = false;      //!< dev: that block is device memory, which the CPU cannot address
                 bool heap = false; };  //!< heap: `data` is a payload of its own (T_BVEC_HEAP)

static bool ll_cu_array(Lamb &lamb, Sexpr_t a, LLCuArr &out)
{
  if (!a->is_pair()) return false;
  Cell shape_num, data_num;
  Sexpr_t shape = lamb.car_view(a, shape_num), data = lamb.cdr_view(a, data_num);
  if (!shape->is_any_bvec_atom() || !data->is_any_bvec_atom()) return false;
  out.elem = ll_ptx_elem_of_tag(shape->bvec_elem_type());
  if (out.elem < 0) return false;
  LL_int32 slen; ByteVec_t sdata;
  shape->any_bvec_get_info(slen, sdata);
  const LL_int32 *dp; int nd;
  if (shape->type() == Cell::T_BVEC_IMM) { nd = (slen - 1) / 4; dp = (const LL_int32 *) (sdata + 1); }
  else { nd = slen / 4; dp = (const LL_int32 *) sdata; }
  out.rank = nd;
  out.nelem = 1;
  for (int i = 0; i < nd; i++) out.nelem *= dp[i];
  if (nd <= 3) for (int i = 0; i < nd; i++) out.dims[3 - nd + i] = dp[i];
  if (data->type() == Cell::T_BVEC_EXT) { out.nbytes = data->as_int32(); out.data = data->as_ByteVec_t(); }  //!< no hook: a launch must not wait
  else data->any_bvec_get_info(out.nbytes, out.data);
  if (data->type() == Cell::T_BVEC_EXT && !out.data) throw lamb.mk_syserror("cuda: the GPU array has been freed");
  if ((LL_int64) out.nbytes != out.nelem * ll_ptx_elem_size(out.elem)) throw lamb.mk_syserror("cuda: the array's data does not match its shape");
  out.gpu = data->type() == Cell::T_BVEC_EXT && ll_gpu_owns(out.data, (size_t) out.nbytes);
  out.dev = out.gpu && ll_gpu_device(out.data);
  out.heap = data->type() == Cell::T_BVEC_HEAP;
  return true;
}

static Sexpr_t ll_cu_number(Lamb &lamb, int elem, const void *p, Sexpr_t env_exec)
{
  switch (elem) {
  case LLPX_I32: { LL_int32 v; memcpy(&v, p, 4); return lamb.mk_integer((LL_int64) v, env_exec); }
  case LLPX_I64: { LL_int64 v; memcpy(&v, p, 8); return lamb.mk_integer(v, env_exec); }
  case LLPX_F32: { LL_float32 v; memcpy(&v, p, 4); return lamb.mk_float32(v, env_exec); }
  case LLPX_U8:  return lamb.mk_integer((LL_int64) *(const uint8_t *) p, env_exec);
  default:       { LL_float64 v; memcpy(&v, p, 8); return lamb.mk_float64(v, env_exec); }
  }
}

static std::vector<int> ll_cu_intlist(Lamb &lamb, Sexpr_t l, Sexpr_t env_exec)
{
  std::vector<int> v;
  for (; l != NIL; l = lamb.cdr(l, env_exec)) v.push_back((int) lamb.car_mustbe_int32(l));
  return v;
}

static LLCudaKernel *ll_cu_kernel_of(Lamb &lamb, Sexpr_t cell, const char *me)
{
  if (cell->type() != Cell::T_CPP_HEAP) throw lamb.mk_syserror("%s: not a CUDA kernel", me);
  //! cuda-release! disarms the cell (destructor and pointer both cleared), so that state is "released".
  if (!cell->prechecked_cppobj_get_deleter() && !cell->prechecked_cppobj_get_ptr())
    throw lamb.mk_syserror("%s: the kernel has been released", me);
  if (cell->prechecked_cppobj_get_deleter() != &ll_cuda_kernel_destroyer) throw lamb.mk_syserror("%s: not a CUDA kernel", me);
  LLCudaKernel *k = (LLCudaKernel *) cell->prechecked_cppobj_get_ptr();
  if (!k || !k->mod) throw lamb.mk_syserror("%s: the kernel has been released", me);
  return k;
}

static void ll_cu_check(Lamb &lamb, CUresult r, const char *me, const char *what);

//! The staging area for small host arrays: one device buffer kept for the life of the process, carved
//! up afresh by each launch, so a launch on small host arrays allocates and frees nothing.  When the
//! last staged array of a launch is released the device is synchronized, as freeing a buffer would.
static CUdeviceptr ll_stg_base = 0;
static size_t ll_stg_cap = 0, ll_stg_used = 0, ll_stg_want = 0;
static int ll_stg_live = 0;

//! A staged device copy of one array, released when the launch ends.
struct LLCuStage {
  CUdeviceptr d = 0;
  bool own = true;                                  //!< false: a GPU array's memory, not ours to free
  bool mapped = false;                              //!< the host array itself, mapped: nothing to copy back
  bool area = false;                                //!< counted in the staging area (own: it did not fit)
  LLCuStage() = default;
  LLCuStage(const LLCuStage &) = delete;            //!< owns `d`; a copy would free it twice
  LLCuStage &operator=(const LLCuStage &) = delete;
  ~LLCuStage()
  {
    if (d && own) cuMemFree(d);
    if (area && --ll_stg_live == 0) { cuCtxSynchronize(); ll_stg_used = 0; }
  }
};

//! A device buffer kept for the life of the process, one per use, grown when a call needs more:
//! the launch paths reuse it rather than allocate and free one on every call.
enum { LL_SCR_PART, LL_SCR_OUT, LL_SCR_N };
static CUdeviceptr ll_cu_scratch(Lamb &lamb, int slot, size_t n, const char *me, Sexpr_t env_exec)
{
  static CUdeviceptr buf[LL_SCR_N];
  static size_t cap[LL_SCR_N];
  if (n > cap[slot]) {
    if (buf[slot]) { cuMemFree(buf[slot]); buf[slot] = 0; cap[slot] = 0; }
    ll_cu_check(lamb, ll_cu_alloc(lamb, &buf[slot], n, env_exec), me, "cuMemAlloc");
    cap[slot] = n;
  }
  return buf[slot];
}

//! Make `s` hold array `x` on the device: a GPU array is used in place; a host array is staged,
//! and copied in when `copy_in`.
//! HOST ARRAYS WITHOUT COPIES.  The CPU and GPU share one memory, so a large host array is registered
//! with the driver the first time a kernel uses it and the kernel then works on the array's own
//! memory: no device buffer, no copy in, no copy out.  The registration is kept until the payload is
//! freed (ll_payload_free_hook).  A refused registration (pages already registered by a neighbour,
//! say) falls back to copying.  Below LL_CU_MAP_MIN the copy is as cheap, and such arrays share
//! pages.  (cuda-zero-copy! #f) turns it off.
static const LL_int32 LL_CU_MAP_MIN = 65536;
static bool ll_cu_map_on = true;
struct LLCuMapped { size_t n; CUdeviceptr d; };
static std::unordered_map<uintptr_t, LLCuMapped> ll_cu_maps;
static LL_int64 ll_cu_map_count = 0;               //!< registrations made, for tests
static void ll_cu_map_free_hook(void *p)
{
  auto it = ll_cu_maps.find((uintptr_t) p);
  if (it == ll_cu_maps.end()) return;
  cuMemHostUnregister(p);
  ll_cu_maps.erase(it);
}
static bool ll_cu_map(const LLCuArr &x, CUdeviceptr *out)
{
  auto it = ll_cu_maps.find((uintptr_t) x.data);
  if (it != ll_cu_maps.end() && it->second.n >= (size_t) x.nbytes) { *out = it->second.d; return true; }
  if (it != ll_cu_maps.end()) { cuMemHostUnregister(x.data); ll_cu_maps.erase(it); }
  if (cuMemHostRegister(x.data, (size_t) x.nbytes, CU_MEMHOSTREGISTER_DEVICEMAP) != CUDA_SUCCESS) return false;
  CUdeviceptr d = 0;
  if (cuMemHostGetDevicePointer(&d, x.data, 0) != CUDA_SUCCESS) { cuMemHostUnregister(x.data); return false; }
  ll_cu_maps[(uintptr_t) x.data] = LLCuMapped{ (size_t) x.nbytes, d };
  ll_cu_map_count++;
  ll_payload_free_hook = ll_cu_map_free_hook;
  *out = d;
  return true;
}

static bool ll_mm_map(const void *p, size_t n, bool heap, void **d)
{
  if (!(ll_cu_map_on && heap && n >= (size_t) LL_CU_MAP_MIN && n <= 0x7fffffff && ll_cu_init())) return false;
  LLCuArr x;  x.data = (ByteVec_t) p;  x.nbytes = (LL_int32) n;  x.heap = true;
  CUdeviceptr dp = 0;
  if (!ll_cu_map(x, &dp)) return false;
  *d = (void *) dp;
  return true;
}

static void ll_cu_stage(Lamb &lamb, LLCuStage &s, const LLCuArr &x, bool copy_in, const char *me, Sexpr_t env_exec)
{
  if (x.gpu) { s.d = (CUdeviceptr) x.data; s.own = false; return; }
  if (ll_cu_map_on && x.heap && x.nbytes >= LL_CU_MAP_MIN && ll_cu_map(x, &s.d)) { s.own = false; s.mapped = true; return; }
  size_t n = (size_t) x.nbytes, off = (ll_stg_used + 255) & ~(size_t) 255;
  if (x.nbytes < LL_CU_MAP_MIN) {
    if (ll_stg_live == 0 && ll_stg_want > ll_stg_cap) {   //!< grow between launches, never during one
      if (ll_stg_base) { cuMemFree(ll_stg_base); ll_stg_base = 0; ll_stg_cap = 0; }
      ll_cu_check(lamb, ll_cu_alloc(lamb, &ll_stg_base, ll_stg_want, env_exec), me, "cuMemAlloc");
      ll_stg_cap = ll_stg_want;
      off = 0;
    }
    s.area = true;  ll_stg_live++;  ll_stg_used = off + n;
    if (ll_stg_used <= ll_stg_cap) { s.d = ll_stg_base + off; s.own = false; }
    else if (ll_stg_used > ll_stg_want) ll_stg_want = ll_stg_used;   //!< too small this time: allocate, grow next time
  }
  if (!s.d) ll_cu_check(lamb, ll_cu_alloc(lamb, &s.d, n, env_exec), me, "cuMemAlloc");
  if (copy_in) { ll_cu_check(lamb, cuMemcpyHtoD(s.d, x.data, (size_t) x.nbytes), me, "cuMemcpyHtoD"); ll_cu_copies++; }
}
//! Copy a staged host array back; a GPU array is already where the kernel wrote it.
static void ll_cu_unstage(Lamb &lamb, LLCuStage &s, const LLCuArr &x, const char *me)
{
  if (x.gpu || s.mapped) return;
  ll_cu_check(lamb, cuMemcpyDtoH(x.data, s.d, (size_t) x.nbytes), me, "cuMemcpyDtoH");
  ll_cu_copies++;
}

// --- (%cuda-build kind load? bc in-types out-types args ndims op-bc red-type identity) -------
//!   kind: 0 element-wise, 1 indexed, 2 reduce, 3 block.  args: list of (kind elem dim ...).
//!   load? #f -> (ptx-string . deps), no device needed;  #t -> (kernel . deps).
//!   deps: list of (symbol . object), the globals the PTX was built from; a variable of the procedure
//!   that made the kernel's procedure is ((symbol . environment) . object).
LL_MOP3_ARGV(cuda_build)
{
  ME("%cuda-build"); LL_ARGV_ARITY(10, 10);
  Sexpr_t res = NIL;
  ll_try {
    mop3_gc_frame({
      ll_cuda_drain(-1);                                   //!< the demand drain
      LLPtxSpec spec;
      spec.kind = (int) argv[0]->mustbe_int32();
      bool load = (argv[1] != HASHF);
      Sexpr_t bc = argv[2];
      spec.bc = (bc == HASHF) ? NIL : bc;
      spec.in_types  = ll_cu_intlist(lamb, argv[3], env_exec);
      spec.out_types = ll_cu_intlist(lamb, argv[4], env_exec);
      for (Sexpr_t l = argv[5]; l != NIL; l = lamb.cdr(l, env_exec)) {
        //! (kind elem [d0 [d1 [d2]]]): kind 0 scalar, 1 array, 2 shared array, 3 constant array
        std::vector<int> d = ll_cu_intlist(lamb, lamb.car(l, env_exec), env_exec);
        if (d.size() < 2 || d[0] < 0 || d[0] > 3 || d.size() > 5) throw lamb.mk_syserror("%s: bad argument kind", me);
        LLPtxArg ag; ag.is_array = (d[0] != 0); ag.elem = d[1];
        ag.space = d[0] == 2 ? LLPS_SHARED : d[0] == 3 ? LLPS_CONST : LLPS_PARAM;
        ag.rank = (int) d.size() - 2;
        for (int i = 0; i < ag.rank; i++) ag.dims[3 - ag.rank + i] = d[(size_t) i + 2];
        spec.args.push_back(ag);
      }
      spec.ndims = (int) argv[6]->mustbe_int32();
      Sexpr_t ob = argv[7];
      spec.op_bc = (ob == HASHF) ? NIL : ob;
      spec.red_type = (int) argv[8]->mustbe_int32();
      spec.identity = argv[9];
      if (load && !ll_cu_init()) throw lamb.mk_syserror("cuda: no device");
      ll_cu_target(spec.target, spec.version);
      LLPtxResult pr;
      if (!ll_ptx_emit(lamb, spec, pr, env_exec)) throw lamb.mk_syserror("cuda-compile: %s", pr.why.c_str());
      Sexpr_t first = NIL;
      if (!load) first = lamb.mk_string(pr.ptx.length(), pr.ptx.c_str(), env_exec);
      else {
        LLCudaKernel *k = new LLCudaKernel;
        k->kind = spec.kind; k->in_types = spec.in_types; k->out_types = spec.out_types; k->args = spec.args;
        k->nidx = pr.nidx; k->writes = pr.writes; k->ndims = (spec.kind == LLPX_INDEXED) ? pr.nouts : spec.ndims; k->red_type = spec.red_type; k->ptx = pr.ptx;
        std::string log;
        CUresult r = ll_cu_load(lamb, k, log, env_exec);
        if (r != CUDA_SUCCESS) {
          std::string msg = log;
          delete k;
          throw lamb.mk_syserror("cuda-compile: the driver rejected the PTX (%s): %s", ll_cu_err(r), msg.c_str());
        }
        cuModuleGetFunction(&k->f1, k->mod, pr.entry.c_str());
        if (!pr.entry2.empty()) cuModuleGetFunction(&k->f2, k->mod, pr.entry2.c_str());
        ll_live_kernels++;
        CPPDeleterPtr del = &ll_cuda_kernel_destroyer;
        first = lamb.tcons(Cell::T_CPP_HEAP, (Word_t) del, (Word_t) k, env_exec);
      }
      rootstack.push(first);
      Sexpr_t deps = NIL;
      for (size_t i = 0; i < pr.dep_syms.size(); i++) {
        mop3_gc_frame({ rootstack.push(deps);
          Sexpr_t key = pr.dep_syms[i];
          if (pr.dep_envs[i] != NIL) key = lamb.cons(key, pr.dep_envs[i], env_exec);
          Sexpr_t pair = lamb.cons(key, pr.dep_vals[i], env_exec);
          deps = lamb.cons(pair, deps, env_exec);
        });
      }
      res = lamb.cons(first, deps, env_exec);
    });
    return res;
  }
  ll_catch();
}

static bool ll_vec4_on = true;             //!< (cuda-vector-loads! on?)
static LL_int64 ll_vec4_launches = 0;        //!< element-wise launches made four-wide, for tests

//! Launch geometry for a 1-D grid-stride kernel.
static unsigned ll_cu_grid1(LL_int64 n) { LL_int64 g = (n + 255) / 256; if (g < 1) g = 1; if (g > 4096) g = 4096; return (unsigned) g; }

static void ll_cu_check(Lamb &lamb, CUresult r, const char *me, const char *what)
{
  if (r != CUDA_SUCCESS) throw lamb.mk_syserror("%s: %s failed: %s", me, what, ll_cu_err(r));
}

// --- (%cuda-launch kernel outs ins) -- element-wise ------------------------------------------
LL_MOP3_ARGV(cuda_launch)
{
  ME("cuda-launch!"); LL_ARGV_ARITY(3, 3);
  ll_try {
    mop3_gc_frame({
      ll_cuda_drain(-1);
      LLCudaKernel *k = ll_cu_kernel_of(lamb, argv[0], me);
      if (k->kind != LLPX_ELEMENTWISE) throw lamb.mk_syserror("%s: not an element-wise kernel", me);
      std::vector<LLCuArr> outs, ins;
      for (Sexpr_t l = argv[1]; l != NIL; l = lamb.cdr(l, env_exec)) { LLCuArr x; if (!ll_cu_array(lamb, lamb.car(l, env_exec), x)) throw lamb.mk_syserror("%s: an output is not a typed array", me); outs.push_back(x); }
      for (Sexpr_t l = argv[2]; l != NIL; l = lamb.cdr(l, env_exec)) { LLCuArr x; if (!ll_cu_array(lamb, lamb.car(l, env_exec), x)) throw lamb.mk_syserror("%s: an input is not a typed array", me); ins.push_back(x); }
      if (outs.size() != k->out_types.size()) throw lamb.mk_syserror("%s: the kernel has %d output(s), given %d", me, (int) k->out_types.size(), (int) outs.size());
      if (ins.size() != k->in_types.size())   throw lamb.mk_syserror("%s: the kernel has %d input(s), given %d", me, (int) k->in_types.size(), (int) ins.size());
      LL_int64 n = outs[0].nelem;
      //! SAME SHAPE, not merely the same length: (480 640) and (640 480) have equal lengths.
      auto same_shape = [&](const LLCuArr &x) { if (x.rank != outs[0].rank || x.nelem != n) return false;
                                                for (int i = 0; i < 3; i++) if (x.dims[i] != outs[0].dims[i]) return false; return true; };
      for (size_t i = 0; i < outs.size(); i++) {
        if (outs[i].elem != k->out_types[i]) throw lamb.mk_syserror("%s: output %d has the wrong element type", me, (int) i + 1);
        if (!same_shape(outs[i])) throw lamb.mk_syserror("%s: output %d differs in shape from output 1", me, (int) i + 1);
      }
      for (size_t i = 0; i < ins.size(); i++) {
        if (ins[i].elem != k->in_types[i]) throw lamb.mk_syserror("%s: input %d has the wrong element type", me, (int) i + 1);
        if (!same_shape(ins[i])) throw lamb.mk_syserror("%s: input %d differs in shape from the output", me, (int) i + 1);
      }
      std::vector<LLCuStage> so(outs.size()), si(ins.size());
      std::vector<void *> params;
      for (size_t i = 0; i < outs.size(); i++) ll_cu_stage(lamb, so[i], outs[i], false, me, env_exec);
      for (size_t i = 0; i < ins.size(); i++)  ll_cu_stage(lamb, si[i], ins[i], true, me, env_exec);
      unsigned nn = (unsigned) n;
      for (size_t i = 0; i < outs.size(); i++) params.push_back(&so[i].d);
      for (size_t i = 0; i < ins.size(); i++)  params.push_back(&si[i].d);
      params.push_back(&nn);
      //! Four elements per thread when the kernel has the entry and every array is 16-byte aligned.
      bool v4 = k->f2 && ll_vec4_on && n >= 4;
      for (size_t i = 0; v4 && i < outs.size(); i++) if (so[i].d & 15) v4 = false;
      for (size_t i = 0; v4 && i < ins.size(); i++)  if (si[i].d & 15) v4 = false;
      if (v4) ll_vec4_launches++;
      ll_cu_check(lamb, cuLaunchKernel(v4 ? k->f2 : k->f1, ll_cu_grid1(v4 ? (n + 3) / 4 : n), 1, 1, 256, 1, 1, 0, ll_cur_stream, params.data(), nullptr), me, "cuLaunchKernel");
      k->launches++;
      bool staged = false;
      for (const auto &x : outs) if (!x.gpu) staged = true;
      for (const auto &x : ins)  if (!x.gpu) staged = true;
      if (!staged) ll_gpu_mark_pending();             //!< all GPU arrays: return without waiting
      else {
        ll_cu_check(lamb, ll_gpu_sync(), me, "the kernel");
        for (size_t i = 0; i < outs.size(); i++) ll_cu_unstage(lamb, so[i], outs[i], me);
      }
    });
    return OBJ_VOID;
  }
  ll_catch();
}

// --- the arguments of an indexed or block launch ----------------------------------------------
struct LLCuArgs {
  std::vector<LLCuArr> arrs;
  std::vector<LLCuStage> st;
  std::vector<unsigned> dims;
  std::vector<LL_int64> sbuf;                       //!< scalar storage, 8 bytes each
  std::vector<void *> params;
  CUdeviceptr errd = 0;
  explicit LLCuArgs(size_t na) : arrs(na), st(na), dims(na * 3), sbuf(na) {}
};

//! Stage every argument and append its parameters.  `av` holds the arguments given: one for each
//! declared argument except a SHARED array, which the kernel owns.  A CONST array is copied into
//! the module's constant memory, and only when its bytes differ from the last copy.
static void ll_cu_marshal(Lamb &lamb, LLCudaKernel *k, const std::vector<Sexpr_t> &av, LLCuArgs &L, const char *me, Sexpr_t env_exec)
{
  size_t na = k->args.size(), given = 0;
  for (const auto &ag : k->args) if (!(ag.is_array && ag.space == LLPS_SHARED)) given++;
  if (av.size() != given) throw lamb.mk_syserror("%s: the kernel takes %d argument(s), given %d", me, (int) given, (int) av.size());
  if (!ll_err_dev) {
    void *h = nullptr;
    CUdeviceptr e = 0;
    ll_cu_check(lamb, cuMemHostAlloc(&h, 32, CU_MEMHOSTALLOC_DEVICEMAP), me, "cuMemHostAlloc");
    ll_cu_check(lamb, cuMemHostGetDevicePointer(&e, h, 0), me, "cuMemHostGetDevicePointer");
    memset(h, 0, 32);
    ll_err_host = (volatile LL_int32 *) h;
    ll_err_dev = e;
  }
  L.errd = ll_err_dev;
  if (k->const_last.size() != na) k->const_last.assign(na, std::vector<char>());
  size_t ai = 0;
  for (size_t j = 0; j < na; j++) {
    const LLPtxArg &ag = k->args[j];
    if (ag.is_array && ag.space == LLPS_SHARED) continue;
    Sexpr_t v = av[ai++];
    int pos = (int) ai;
    if (ag.is_array) {
      LLCuArr &x = L.arrs[j];
      if (!ll_cu_array(lamb, v, x)) throw lamb.mk_syserror("%s: argument %d is not a typed array", me, pos);
      if (x.elem != ag.elem) throw lamb.mk_syserror("%s: argument %d has the wrong element type, %s", me, pos, ll_ptx_elem_name(x.elem));
      if (ag.space == LLPS_CONST) {
        bool same = (x.rank == ag.rank);
        for (int e = 0; same && e < 3; e++) if (x.dims[e] != ag.dims[e]) same = false;
        if (!same) throw lamb.mk_syserror("%s: argument %d does not have the shape the constant array was declared with", me, pos);
        if (x.gpu && ll_gpu_pending) ll_gpu_settle(me);
        std::vector<char> &last = k->const_last[j];
        if (x.dev) {                                   //!< not readable here: copy on the device, every launch
          char sym[16]; snprintf(sym, sizeof sym, "ll_c%d", (int) j);
          CUdeviceptr dp = 0; size_t sz = 0;
          ll_cu_check(lamb, cuModuleGetGlobal(&dp, &sz, k->mod, sym), me, "cuModuleGetGlobal");
          if (sz != (size_t) x.nbytes) throw lamb.mk_syserror("%s: argument %d: constant array size mismatch", me, pos);
          ll_cu_check(lamb, cuMemcpyDtoD(dp, (CUdeviceptr) x.data, sz), me, "cuMemcpyDtoD");
          last.clear();
        }
        else if (last.size() != (size_t) x.nbytes || memcmp(last.data(), x.data, (size_t) x.nbytes) != 0) {
          char sym[16]; snprintf(sym, sizeof sym, "ll_c%d", (int) j);
          CUdeviceptr dp = 0; size_t sz = 0;
          ll_cu_check(lamb, cuModuleGetGlobal(&dp, &sz, k->mod, sym), me, "cuModuleGetGlobal");
          if (sz != (size_t) x.nbytes) throw lamb.mk_syserror("%s: argument %d: constant array size mismatch", me, pos);
          ll_cu_check(lamb, cuMemcpyHtoD(dp, x.data, sz), me, "cuMemcpyHtoD");
          last.assign((const char *) x.data, (const char *) x.data + sz);
        }
        continue;
      }
      if (k->nidx[j] != 0 && x.rank != k->nidx[j])
        throw lamb.mk_syserror("%s: argument %d is indexed with %d indices but has rank %d", me, pos, k->nidx[j], x.rank);
      if (x.rank > 3) throw lamb.mk_syserror("%s: argument %d has rank %d (1 to 3 are supported)", me, pos, x.rank);
      ll_cu_stage(lamb, L.st[j], x, true, me, env_exec);
      for (int e = 0; e < 3; e++) L.dims[j * 3 + (size_t) e] = (unsigned) x.dims[e];
      L.params.push_back(&L.st[j].d);
      for (int e = 0; e < 3; e++) L.params.push_back(&L.dims[j * 3 + (size_t) e]);
    }
    else {
      if (!(v->is_any_int() || v->is_any_real())) throw lamb.mk_syserror("%s: argument %d must be a number", me, pos);
      void *p = &L.sbuf[j];
      switch (ag.elem) {
      case LLPX_I32: { LL_int32 x = (LL_int32) v->coerce_int64(); memcpy(p, &x, 4); break; }
      case LLPX_I64: { LL_int64 x = v->coerce_int64(); memcpy(p, &x, 8); break; }
      case LLPX_F32: { LL_float32 x = v->coerce_float32(); memcpy(p, &x, 4); break; }
      default:       { LL_float64 x = v->coerce_float64(); memcpy(p, &x, 8); break; }
      }
      L.params.push_back(p);
    }
  }
}

//! After the launch: return at once when every array argument is a GPU array, else wait, copy the
//! written host arrays back, and raise an index error the kernel recorded.
static void ll_cu_finish(Lamb &lamb, LLCudaKernel *k, LLCuArgs &L, const char *me)
{
  size_t na = k->args.size();
  bool staged = false;
  for (size_t j = 0; j < na; j++) if (k->args[j].is_array && k->args[j].space == LLPS_PARAM && !L.arrs[j].gpu) staged = true;
  if (!staged) { ll_gpu_mark_pending(); return; }
  LL_int32 ew[5];
  CUresult r = ll_gpu_wait(ew);
  if (r == CUDA_SUCCESS)
    for (size_t j = 0; j < na; j++)
      if (k->args[j].is_array && k->args[j].space == LLPS_PARAM && k->writes[j]) ll_cu_unstage(lamb, L.st[j], L.arrs[j], me);
  ll_gpu_raise(r, ew, me);
}

// --- (%cuda-launch-indexed kernel dims args) -------------------------------------------------
LL_MOP3_ARGV(cuda_launch_indexed)
{
  ME("cuda-launch-indexed!"); LL_ARGV_ARITY(3, 3);
  ll_try {
    mop3_gc_frame({
      ll_cuda_drain(-1);
      LLCudaKernel *k = ll_cu_kernel_of(lamb, argv[0], me);
      if (k->kind != LLPX_INDEXED) throw lamb.mk_syserror("%s: not an indexed kernel", me);
      std::vector<int> dl = ll_cu_intlist(lamb, argv[1], env_exec);
      if ((int) dl.size() != k->ndims) throw lamb.mk_syserror("%s: the kernel was compiled for %d dimension(s), launched with %d", me, k->ndims, (int) dl.size());
      unsigned ext[3] = {1, 1, 1};
      for (int i = 0; i < k->ndims; i++) { if (dl[(size_t) i] < 0) throw lamb.mk_syserror("%s: negative extent", me); ext[3 - k->ndims + i] = (unsigned) dl[(size_t) i]; }
      std::vector<Sexpr_t> av;
      for (Sexpr_t l = argv[2]; l != NIL; l = lamb.cdr(l, env_exec)) av.push_back(lamb.car(l, env_exec));
      LLCuArgs L(k->args.size());
      L.params.push_back(&L.errd);
      for (int e = 0; e < 3; e++) L.params.push_back(&ext[e]);
      ll_cu_marshal(lamb, k, av, L, me, env_exec);
      std::vector<void *> &params = L.params;
      //! Block shape: the LAST launch index runs along x.
      unsigned bx = 256, by = 1, bz = 1;
      if (k->ndims == 2) {
        //! 32x8, narrowed to a small inner extent and widened over a small outer one, so no warp lane idles
        auto p2 = [](unsigned e, unsigned cap) { unsigned v = 1; while (v < e && v < cap) v <<= 1; return v; };
        bx = p2(ext[2], 32); by = p2(ext[1], 256 / bx);
        if (bx * by < 256) bx = p2(ext[2], 256 / by);
      }
      if (k->ndims == 3) { bx = 8; by = 8; bz = 4; }
      auto g = [](unsigned e, unsigned b, unsigned cap) { unsigned v = (e + b - 1) / b; if (v < 1) v = 1; if (v > cap) v = cap; return v; };
      ll_cu_check(lamb, cuLaunchKernel(k->f1, g(ext[2], bx, 4096), g(ext[1], by, 1024), g(ext[0], bz, 64), bx, by, bz, 0, ll_cur_stream, params.data(), nullptr), me, "cuLaunchKernel");
      k->launches++;
      ll_cu_finish(lamb, k, L, me);
    });
    return OBJ_VOID;
  }
  ll_catch();
}

// --- (%cuda-launch-block kernel blocks threads args) ------------------------------------------
LL_MOP3_ARGV(cuda_launch_block)
{
  ME("cuda-launch-block!"); LL_ARGV_ARITY(4, 4);
  ll_try {
    mop3_gc_frame({
      ll_cuda_drain(-1);
      LLCudaKernel *k = ll_cu_kernel_of(lamb, argv[0], me);
      if (k->kind != LLPX_BLOCK) throw lamb.mk_syserror("%s: not a block kernel", me);
      LL_int64 nb = argv[1]->coerce_int64(), nt = argv[2]->coerce_int64();
      if (nb < 1 || nb > 0x7fffffff) throw lamb.mk_syserror("%s: blocks must be 1 to 2^31-1", me);
      if (nt < 1 || nt > 1024) throw lamb.mk_syserror("%s: threads per block must be 1 to 1024", me);
      std::vector<Sexpr_t> av;
      for (Sexpr_t l = argv[3]; l != NIL; l = lamb.cdr(l, env_exec)) av.push_back(lamb.car(l, env_exec));
      LLCuArgs L(k->args.size());
      L.params.push_back(&L.errd);
      ll_cu_marshal(lamb, k, av, L, me, env_exec);
      ll_cu_check(lamb, cuLaunchKernel(k->f1, (unsigned) nb, 1, 1, (unsigned) nt, 1, 1, 0, ll_cur_stream, L.params.data(), nullptr), me, "cuLaunchKernel");
      k->launches++;
      ll_cu_finish(lamb, k, L, me);
    });
    return OBJ_VOID;
  }
  ll_catch();
}

// --- (%cuda-reduce kernel ins) -> number -----------------------------------------------------
LL_MOP3_ARGV(cuda_reduce)
{
  ME("cuda-reduce"); LL_ARGV_ARITY(2, 2);
  Sexpr_t res = OBJ_VOID;
  ll_try {
    mop3_gc_frame({
      ll_cuda_drain(-1);
      LLCudaKernel *k = ll_cu_kernel_of(lamb, argv[0], me);
      if (k->kind != LLPX_REDUCE) throw lamb.mk_syserror("%s: not a reduction", me);
      std::vector<LLCuArr> ins;
      for (Sexpr_t l = argv[1]; l != NIL; l = lamb.cdr(l, env_exec)) { LLCuArr x; if (!ll_cu_array(lamb, lamb.car(l, env_exec), x)) throw lamb.mk_syserror("%s: an input is not a typed array", me); ins.push_back(x); }
      size_t nin = k->in_types.empty() ? 1 : k->in_types.size();
      if (ins.size() != nin) throw lamb.mk_syserror("%s: the reduction takes %d input(s), given %d", me, (int) nin, (int) ins.size());
      LL_int64 n = ins[0].nelem;
      for (size_t i = 0; i < ins.size(); i++) {
        int want = k->in_types.empty() ? k->red_type : k->in_types[i];
        if (ins[i].elem != want) throw lamb.mk_syserror("%s: input %d has the wrong element type", me, (int) i + 1);
        if (ins[i].nelem != n) throw lamb.mk_syserror("%s: input %d differs in length from input 1", me, (int) i + 1);
      }
      int esz = ll_ptx_elem_size(k->red_type);
      unsigned nb = ll_cu_grid1(n); if (nb > 1024) nb = 1024;
      std::vector<LLCuStage> si(ins.size());
      for (size_t i = 0; i < ins.size(); i++) ll_cu_stage(lamb, si[i], ins[i], true, me, env_exec);
      CUdeviceptr partd = ll_cu_scratch(lamb, LL_SCR_PART, (size_t) nb * esz, me, env_exec);
      CUdeviceptr outd  = ll_cu_scratch(lamb, LL_SCR_OUT, (size_t) esz, me, env_exec);
      unsigned nn = (unsigned) n;
      std::vector<void *> p1;
      for (size_t i = 0; i < ins.size(); i++) p1.push_back(&si[i].d);
      p1.push_back(&nn); p1.push_back(&partd);
      ll_cu_check(lamb, cuLaunchKernel(k->f1, nb, 1, 1, 256, 1, 1, 0, ll_cur_stream, p1.data(), nullptr), me, "cuLaunchKernel");
      void *p2[3] = { &partd, &nb, &outd };
      ll_cu_check(lamb, cuLaunchKernel(k->f2, 1, 1, 1, 256, 1, 1, 0, ll_cur_stream, p2, nullptr), me, "cuLaunchKernel");
      ll_cu_check(lamb, ll_gpu_sync(), me, "the kernel");
      LL_int64 buf = 0;
      ll_cu_check(lamb, cuMemcpyDtoH(&buf, outd, (size_t) esz), me, "cuMemcpyDtoH");
      k->launches++;
      res = ll_cu_number(lamb, k->red_type, &buf, env_exec);
    });
    return res;
  }
  ll_catch();
}

// --- small procedures -----------------------------------------------------------------------
LL_MOP3_ARGV(cuda_kernel_ptx)
{
  ME("cuda-kernel-ptx"); LL_ARGV_ARITY(1, 1);
  ll_try {
    LLCudaKernel *k = ll_cu_kernel_of(lamb, argv[0], me);
    return lamb.mk_string(k->ptx.length(), k->ptx.c_str(), env_exec);
  }
  ll_catch();
}

LL_MOP3_ARGV(cuda_kernel_info)
{
  ME("cuda-kernel-info"); LL_ARGV_ARITY(1, 1);
  Sexpr_t res = NIL;
  ll_try {
    mop3_gc_frame({
      LLCudaKernel *k = ll_cu_kernel_of(lamb, argv[0], me);
      int regs = 0, lmem = 0, smem = 0, cmem = 0, mtpb = 0;
      cuFuncGetAttribute(&regs, CU_FUNC_ATTRIBUTE_NUM_REGS, k->f1);
      cuFuncGetAttribute(&lmem, CU_FUNC_ATTRIBUTE_LOCAL_SIZE_BYTES, k->f1);
      cuFuncGetAttribute(&smem, CU_FUNC_ATTRIBUTE_SHARED_SIZE_BYTES, k->f1);
      cuFuncGetAttribute(&cmem, CU_FUNC_ATTRIBUTE_CONST_SIZE_BYTES, k->f1);
      cuFuncGetAttribute(&mtpb, CU_FUNC_ATTRIBUTE_MAX_THREADS_PER_BLOCK, k->f1);
      int occ = 0;
      cuOccupancyMaxActiveBlocksPerMultiprocessor(&occ, k->f1, k->kind == LLPX_INDEXED && k->ndims > 1 ? 256 : 256, 0);
      const struct { const char *key; LL_int64 v; } ints[] = {
        {"registers", regs}, {"local-bytes", lmem}, {"shared-bytes", smem}, {"const-bytes", cmem},
        {"max-threads-per-block", mtpb}, {"occupancy", occ}, {"ptx-bytes", (LL_int64) k->ptx.length()},
        {"launches", k->launches},
      };
      for (const auto &e : ints) {
        mop3_gc_frame({ rootstack.push(res);
          Sexpr_t sym = lamb.mk_symbol(e.key, env_exec);
          rootstack.push(sym);
          Sexpr_t val = lamb.mk_integer(e.v, env_exec);
          rootstack.push(val);
          Sexpr_t pr = lamb.cons(sym, val, env_exec);
          res = lamb.cons(pr, res, env_exec);
        });
      }
      mop3_gc_frame({ rootstack.push(res);
        Sexpr_t sym = lamb.mk_symbol("jit-ms", env_exec);
        rootstack.push(sym);
        Sexpr_t val = lamb.mk_float32(k->jit_ms, env_exec);
        rootstack.push(val);
        Sexpr_t pr = lamb.cons(sym, val, env_exec);
        res = lamb.cons(pr, res, env_exec);
      });
    });
    return res;
  }
  ll_catch();
}

//! (cuda-release! k): unload now and disarm the cell, so the collector finds nothing to do.
LL_MOP3_ARGV(cuda_release)
{
  ME("cuda-release!"); LL_ARGV_ARITY(1, 1);
  ll_try {
    Sexpr_t cell = argv[0];
    if (cell->type() != Cell::T_CPP_HEAP) throw lamb.mk_syserror("%s: not a CUDA kernel", me);
    if (cell->prechecked_cppobj_get_deleter() == &ll_cuda_kernel_destroyer) {
      LLCudaKernel *k = (LLCudaKernel *) cell->prechecked_cppobj_get_ptr();
      cell->rplaca((Word_t) 0);
      cell->rplacd((Word_t) 0);
      if (k) { if (k->mod && ll_cu_ready) { cuModuleUnload(k->mod); ll_live_kernels--; } delete k; }
    }
    else if (cell->prechecked_cppobj_get_ptr() != nullptr) throw lamb.mk_syserror("%s: not a CUDA kernel", me);
    return OBJ_VOID;
  }
  ll_catch();
}

LL_MOP3_ARGV(cuda_kernel_count)
{ ME("::mop3_cuda_kernel_count()"); LL_ARGV_ARITY(0, 0);return lamb.mk_integer(ll_live_kernels, env_exec); }

//! A new GPU array of `elem` and `dims`: zeroed, or a copy of `host` when given.
static Sexpr_t ll_gpu_array_make(Lamb &lamb, int elem, const std::vector<LL_int32> &dims, const LLCuArr *host,
                                 int kind, const char *me, Sexpr_t env_exec)
{
  if (!ll_cu_init()) throw lamb.mk_syserror("%s: no CUDA device", me);
  LL_int64 nelem = 1;
  for (LL_int32 e : dims) { if (e < 0) throw lamb.mk_syserror("%s: negative extent", me); nelem *= e; }
  LL_int64 nbytes = nelem * ll_ptx_elem_size(elem);
  if (nbytes > 0x7fffffff) throw lamb.mk_syserror("%s: larger than 2 GB", me);
  void *p = nullptr;
  ll_cu_check(lamb, ll_gpu_alloc(lamb, &p, (size_t) nbytes, kind, env_exec), me,
              kind == 1 ? "cuMemAlloc" : kind == 2 ? "cuMemHostAlloc" : "cuMemAllocManaged");
  if (host && (kind == 1 || host->dev)) {
    CUresult r = cuMemcpy((CUdeviceptr) p, (CUdeviceptr) host->data, (size_t) nbytes);   //!< unified addressing picks the direction
    if (r != CUDA_SUCCESS) { ll_gpu_free(p); ll_cu_check(lamb, r, me, "cuMemcpy"); }
    ll_cu_copies++;
  }
  else if (host) memcpy(p, host->data, (size_t) nbytes);
  Sexpr_t res = NIL;
  try { res = lamb.mk_array_ext(ll_ptx_tag_of_elem(elem), dims.data(), (int) dims.size(), (Bytest_t) p, (LL_int32) nbytes, env_exec); }
  catch (...) { ll_gpu_free(p); throw; }
  return res;
}

//! The memory kind argument of %cuda-alloc / %cuda-array: absent or #f managed (0), #t device (1),
//! or the integer itself (2: pinned, mapped host memory).
static int ll_gpu_kind_arg(Lamb &lamb, Sexpr_t *argv, int nargs, int at, const char *me)
{
  if (nargs <= at) return 0;
  Sexpr_t k = argv[at];
  int kind = k == HASHF ? 0 : k == HASHT ? 1 : (int) k->mustbe_int32();
  if (kind < 0 || kind > 2) throw lamb.mk_syserror("%s: unknown memory kind", me);
  return kind;
}

//! (%cuda-alloc elem shape-list [kind]) -> a zeroed GPU array of the memory kind (ll_gpu_kind_arg).
LL_MOP3_ARGV(cuda_alloc)
{
  ME("make-cuda-array"); LL_ARGV_ARITY(2, 3);
  ll_try {
    int elem = (int) argv[0]->mustbe_int32();
    if (ll_ptx_tag_of_elem(elem) < 0) throw lamb.mk_syserror("%s: unknown element type", me);
    std::vector<int> v = ll_cu_intlist(lamb, argv[1], env_exec);
    if (v.empty() || v.size() > 8) throw lamb.mk_syserror("%s: rank must be 1 to 8", me);
    int kind = ll_gpu_kind_arg(lamb, argv, nargs, 2, me);
    return ll_gpu_array_make(lamb, elem, std::vector<LL_int32>(v.begin(), v.end()), nullptr, kind, me, env_exec);
  }
  ll_catch();
}

//! (%cuda-array array [kind]) -> a GPU array holding a copy of it, of the memory kind (ll_gpu_kind_arg).
LL_MOP3_ARGV(cuda_array)
{
  ME("cuda-array"); LL_ARGV_ARITY(1, 2);
  ll_try {
    ll_gpu_settle(me);                                //!< the copy reads the source on the CPU
    Sexpr_t h = argv[0];
    LLCuArr x;
    if (!ll_cu_array(lamb, h, x)) throw lamb.mk_syserror("%s: not a typed array", me);
    Sexpr_t shape = lamb.car(h, env_exec);
    LL_int32 slen; ByteVec_t sdata;
    shape->any_bvec_get_info(slen, sdata);
    const LL_int32 *dp; int nd;
    if (shape->type() == Cell::T_BVEC_IMM) { nd = (slen - 1) / 4; dp = (const LL_int32 *) (sdata + 1); }
    else { nd = slen / 4; dp = (const LL_int32 *) sdata; }
    int kind = ll_gpu_kind_arg(lamb, argv, nargs, 1, me);
    return ll_gpu_array_make(lamb, x.elem, std::vector<LL_int32>(dp, dp + nd), &x, kind, me, env_exec);
  }
  ll_catch();
}

//! (%cuda-free a): free a GPU array's memory now.  The data bytevector is emptied, so a later launch
//! on it raises; the CPU must not read it, since nothing yet stops array-ref from doing so.
LL_MOP3_ARGV(cuda_free)
{
  ME("cuda-free!"); LL_ARGV_ARITY(1, 1);
  (void) env_exec;
  ll_try {
    Sexpr_t a = argv[0];
    Sexpr_t data = a->is_pair() ? lamb.cdr(a, env_exec) : NIL;
    if (data == NIL || data->type() != Cell::T_BVEC_EXT) throw lamb.mk_syserror("%s: not a GPU array", me);
    LL_int32 n = data->as_int32(); ByteVec_t p = data->as_ByteVec_t();   //!< ll_gpu_free waits for the GPU
    (void) n;
    if (!p) throw lamb.mk_syserror("%s: already freed", me);
    if (!ll_gpu_free((void *) p)) throw lamb.mk_syserror("%s: not a GPU array", me);
    data->rplaca((Word_t) 0);
    data->rplacd((Word_t) 0);
    return OBJ_VOID;
  }
  ll_catch();
}

// ---- [P90 T4] library bindings: cuBLAS geam, NPP, VPI ----------------------------------------
//! NPP and VPI are opened on first use (dlopen) from declarations written here, so a build needs
//! neither their headers nor their libraries; where one is absent its procedures raise.  Every
//! binding takes GPU arrays, because the libraries take device pointers.
static void ll_lib_gpu(Lamb &lamb, Sexpr_t a, LLCuArr &x, int elem, int rank, const char *me, const char *what)
{
  ll_gpu_settle(me);                                  //!< libraries may run on their own streams
  if (!ll_cu_array(lamb, a, x)) throw lamb.mk_syserror("%s: %s is not an array", me, what);
  if (!x.gpu) throw lamb.mk_syserror("%s: %s must be a GPU array (make-cuda-array or cuda-array)", me, what);
  if (elem >= 0 && x.elem != elem) throw lamb.mk_syserror("%s: %s has the wrong element type, %s", me, what, ll_ptx_elem_name(x.elem));
  if (x.rank != rank) throw lamb.mk_syserror("%s: %s has the wrong rank", me, what);
}

static void *ll_lib_sym(Lamb &lamb, const char *const *libs, const char *sym, const char *me)
{
  static std::unordered_map<std::string, void *> handles;
  void *h = nullptr;
  for (const char *const *l = libs; *l && !h; l++) {
    auto it = handles.find(*l);
    if (it != handles.end()) h = it->second;
    else if ((h = dlopen(*l, RTLD_NOW | RTLD_LOCAL)) != nullptr) handles[*l] = h;
  }
  if (!h) throw lamb.mk_syserror("%s: %s is not installed on this system", me, libs[0]);
  void *f = dlsym(h, sym);
  if (!f) throw lamb.mk_syserror("%s: %s has no %s", me, libs[0], sym);
  return f;
}

//! cuRAND's host API, opened on first use.  A generator is a C++ object whose destructor destroys it.
static const char *const ll_curand_lib[] = { "libcurand.so.10", "libcurand.so", nullptr };
typedef int (*ll_curand_destroy_t)(void *);
static ll_curand_destroy_t ll_curand_destroy = nullptr;
struct LLRng { uint32_t magic; void *g; };
static const uint32_t LL_RNG_MAGIC = 0x52414e44;
static void ll_rng_destroyer(Ptr_t p) { LLRng *r = (LLRng *) p;  if (r->g && ll_curand_destroy) ll_curand_destroy(r->g);  delete r; }

//! (%cuda-rng-new kind arg): a cuRAND generator of curandRngType kind.  arg seeds a pseudo-random
//! generator, or gives a quasi-random generator's dimensions (kind 200 and up).
LL_MOP3_ARGV(cuda_rng_new)
{
  ME("make-cuda-rng"); LL_ARGV_ARITY(2, 2);
  ll_try {
    typedef int (*create_t)(void **, int);
    typedef int (*seed_t)(void *, unsigned long long);
    typedef int (*dims_t)(void *, unsigned int);
    static create_t create = nullptr;
    static seed_t seed = nullptr;
    static dims_t dims = nullptr;
    if (!create) {
      ll_curand_destroy = (ll_curand_destroy_t) ll_lib_sym(lamb, ll_curand_lib, "curandDestroyGenerator", me);
      seed = (seed_t) ll_lib_sym(lamb, ll_curand_lib, "curandSetPseudoRandomGeneratorSeed", me);
      dims = (dims_t) ll_lib_sym(lamb, ll_curand_lib, "curandSetQuasiRandomGeneratorDimensions", me);
      create = (create_t) ll_lib_sym(lamb, ll_curand_lib, "curandCreateGenerator", me);
    }
    if (!ll_cu_init()) throw lamb.mk_syserror("%s: no CUDA device", me);
    LL_int32 kind = argv[0]->mustbe_int32(), arg = argv[1]->mustbe_int32();
    if (arg < 0) throw lamb.mk_syserror("%s: the seed or dimension count is negative", me);
    void *g = nullptr;
    int st = create(&g, (int) kind);
    if (st != 0) throw lamb.mk_syserror("%s: curandCreateGenerator returned %s", me, AC().dec((LL_int32) st));
    st = kind >= 200 ? dims(g, (unsigned int) arg) : seed(g, (unsigned long long) arg);
    if (st != 0) { ll_curand_destroy(g);  throw lamb.mk_syserror("%s: setting the seed or dimensions returned %s", me, AC().dec((LL_int32) st)); }
    LLRng *r = new LLRng{ LL_RNG_MAGIC, g };
    CPPDeleterPtr deleter = &ll_rng_destroyer;
    return lamb.tcons(Cell::T_CPP_HEAP, (Word_t) deleter, (Word_t) r, env_exec);
  }
  ll_catch();
}

//! (%cuda-rng-fill g a normal? mean sd): fill float32 GPU array a from generator g, on the current
//! stream: uniform on (0, 1], or normal with the given mean and standard deviation.
LL_MOP3_ARGV(cuda_rng_fill)
{
  ME("cuda-random!"); LL_ARGV_ARITY(3, 5);
  (void) env_exec;
  ll_try {
    typedef int (*stream_t)(void *, CUstream);
    typedef int (*unif_t)(void *, float *, size_t);
    typedef int (*norm_t)(void *, float *, size_t, float, float);
    static stream_t set_stream = nullptr;
    static unif_t unif = nullptr;
    static norm_t norm = nullptr;
    if (!set_stream) {
      unif = (unif_t) ll_lib_sym(lamb, ll_curand_lib, "curandGenerateUniform", me);
      norm = (norm_t) ll_lib_sym(lamb, ll_curand_lib, "curandGenerateNormal", me);
      set_stream = (stream_t) ll_lib_sym(lamb, ll_curand_lib, "curandSetStream", me);
    }
    Sexpr_t gc = argv[0];
    if (gc->type() != Cell::T_CPP_HEAP) throw lamb.mk_syserror("%s: not a cuRAND generator", me);
    LLRng *r = (LLRng *) gc->mustbe_cppobj_t()->prechecked_cppobj_get_ptr();
    if (!r || r->magic != LL_RNG_MAGIC) throw lamb.mk_syserror("%s: not a cuRAND generator", me);
    LLCuArr a;
    if (!ll_cu_array(lamb, argv[1], a) || !a.gpu || a.elem != LLPX_F32)
      throw lamb.mk_syserror("%s: the destination must be a float32 GPU array", me);
    bool normal = argv[2] != HASHF;
    int st = set_stream(r->g, ll_cur_stream);
    if (st == 0 && normal) {
      if (nargs < 5) throw lamb.mk_syserror("%s: a normal sample needs a mean and a standard deviation", me);
      float mean = (float) argv[3]->coerce_float64(), sd = (float) argv[4]->coerce_float64();
      if (a.nelem % 2 != 0) throw lamb.mk_syserror("%s: a normal sample needs an even element count", me);
      st = norm(r->g, (float *) a.data, (size_t) a.nelem, mean, sd);
    }
    else if (st == 0) st = unif(r->g, (float *) a.data, (size_t) a.nelem);
    if (st != 0) throw lamb.mk_syserror("%s: cuRAND returned %s", me, AC().dec((LL_int32) st));
    ll_gpu_mark_pending();
    return OBJ_VOID;
  }
  ll_catch();
}

//! cuFFT, opened on first use.  A complex array is float32 with a last axis of 2 (re, im), the
//! cufftComplex layout.  Plans are made once a shape and kept.
static const char *const ll_cufft_lib[] = { "libcufft.so.12", "libcufft.so.11", "libcufft.so", nullptr };

//! (%cuda-fft out in kind dir): kind 0 complex to complex (dir -1 forward, 1 inverse), 1 real to
//! complex, 2 complex to real; 1-D or 2-D, unnormalized, on the current stream.
LL_MOP3_ARGV(cuda_fft)
{
  ME("cuda-fft!"); LL_ARGV_ARITY(4, 4);
  (void) env_exec;
  ll_try {
    typedef int (*plan1_t)(int *, int, int, int);
    typedef int (*plan2_t)(int *, int, int, int);
    typedef int (*stream_t)(int, CUstream);
    typedef int (*c2c_t)(int, void *, void *, int);
    typedef int (*rc_t)(int, void *, void *);
    static plan1_t plan1 = nullptr;
    static plan2_t plan2 = nullptr;
    static stream_t set_stream = nullptr;
    static c2c_t c2c = nullptr;
    static rc_t r2c = nullptr, c2r = nullptr;
    static std::unordered_map<LL_int64, int> plans;
    if (!set_stream) {
      plan1 = (plan1_t) ll_lib_sym(lamb, ll_cufft_lib, "cufftPlan1d", me);
      plan2 = (plan2_t) ll_lib_sym(lamb, ll_cufft_lib, "cufftPlan2d", me);
      c2c = (c2c_t) ll_lib_sym(lamb, ll_cufft_lib, "cufftExecC2C", me);
      r2c = (rc_t) ll_lib_sym(lamb, ll_cufft_lib, "cufftExecR2C", me);
      c2r = (rc_t) ll_lib_sym(lamb, ll_cufft_lib, "cufftExecC2R", me);
      set_stream = (stream_t) ll_lib_sym(lamb, ll_cufft_lib, "cufftSetStream", me);
    }
    LLCuArr o, a;
    if (!ll_cu_array(lamb, argv[0], o) || !o.gpu || o.elem != LLPX_F32) throw lamb.mk_syserror("%s: out must be a float32 GPU array", me);
    if (!ll_cu_array(lamb, argv[1], a) || !a.gpu || a.elem != LLPX_F32) throw lamb.mk_syserror("%s: the input must be a float32 GPU array", me);
    LL_int32 kind = argv[2]->mustbe_int32(), dir = argv[3]->mustbe_int32();
    if (kind < 0 || kind > 2 || (dir != -1 && dir != 1)) throw lamb.mk_syserror("%s: bad transform kind or direction", me);
    const LLCuArr &cx = kind == 2 ? a : o;           //!< the complex side (both sides for kind 0)
    const LLCuArr &re = kind == 2 ? o : a;           //!< the real side (kind 1 and 2)
    if (cx.rank < 2 || cx.dims[2] != 2) throw lamb.mk_syserror("%s: a complex array needs a last axis of 2", me);
    int nd = kind == 0 ? cx.rank - 1 : re.rank;
    if (nd < 1 || nd > 2) throw lamb.mk_syserror("%s: only 1-D and 2-D transforms", me);
    LL_int32 n0, n1 = 0;                             //!< the transform's (real) extents, slowest first
    if (kind == 0) { n0 = nd == 2 ? cx.dims[0] : cx.dims[1];  n1 = nd == 2 ? cx.dims[1] : 0; }
    else           { n0 = nd == 2 ? re.dims[1] : re.dims[2];  n1 = nd == 2 ? re.dims[2] : 0; }
    LL_int32 c0 = n0, c1 = n1;                       //!< the complex side's extents
    if (kind != 0) { if (nd == 2) c1 = n1 / 2 + 1; else c0 = n0 / 2 + 1; }
    bool ok = cx.rank == nd + 1 && (nd == 2 ? (cx.dims[0] == c0 && cx.dims[1] == c1) : cx.dims[1] == c0);
    if (kind == 0) ok = ok && o.rank == a.rank && o.dims[0] == a.dims[0] && o.dims[1] == a.dims[1] && o.dims[2] == a.dims[2];
    if (!ok || n0 < 1 || (nd == 2 && n1 < 1)) throw lamb.mk_syserror("%s: the arrays' shapes do not match the transform", me);
    int type = kind == 0 ? 0x29 : kind == 1 ? 0x2a : 0x2c;   //!< CUFFT_C2C, CUFFT_R2C, CUFFT_C2R
    LL_int64 key = ((LL_int64) type << 56) | ((LL_int64) n0 << 28) | (LL_int64) n1;
    auto it = plans.find(key);
    int plan = 0, st = 0;
    if (it != plans.end()) plan = it->second;
    else {
      st = nd == 2 ? plan2(&plan, (int) n0, (int) n1, type) : plan1(&plan, (int) n0, type, 1);
      if (st != 0) throw lamb.mk_syserror("%s: making the cuFFT plan returned %s", me, AC().dec((LL_int32) st));
      plans[key] = plan;
    }
    st = set_stream(plan, ll_cur_stream);
    if (st == 0) st = kind == 0 ? c2c(plan, a.data, o.data, dir) : kind == 1 ? r2c(plan, a.data, o.data) : c2r(plan, a.data, o.data);
    if (st != 0) throw lamb.mk_syserror("%s: cuFFT returned %s", me, AC().dec((LL_int32) st));
    ll_gpu_mark_pending();
    return OBJ_VOID;
  }
  ll_catch();
}

//! cuSOLVER's dense API, opened on first use.
static const char *const ll_cusolver_lib[] = { "libcusolver.so.11", "libcusolver.so.12", "libcusolver.so", nullptr };

//! A device scratch block kept between calls and grown as needed.
static void *ll_lib_scratch(Lamb &lamb, void **p, size_t *cap, size_t want, const char *me)
{
  if (want > *cap) {
    if (*p) cudaFree(*p);
    *p = nullptr;  *cap = 0;
    if (cudaMalloc(p, want) != cudaSuccess) { *p = nullptr;  throw lamb.mk_syserror("%s: cudaMalloc failed", me); }
    *cap = want;
  }
  return *p;
}

//! (%cuda-lu-solve a b): solve a x = b by LU with partial pivoting (getrf, then getrs); a is
//! overwritten by its factors and b by x.  a (n n) and b (n), float32 or float64, row-major.
LL_MOP3_ARGV(cuda_lu_solve)
{
  ME("cuda-lu-solve!"); LL_ARGV_ARITY(2, 2);
  (void) env_exec;
  ll_try {
    typedef int (*create_t)(void **);
    typedef int (*stream_t)(void *, CUstream);
    typedef int (*bufsz_t)(void *, int, int, void *, int, int *);
    typedef int (*getrf_t)(void *, int, int, void *, int, void *, int *, int *);
    typedef int (*getrs_t)(void *, int, int, int, const void *, int, const int *, void *, int, int *);
    static void *h = nullptr;
    static stream_t set_stream = nullptr;
    static bufsz_t bs[2] = { nullptr, nullptr };
    static getrf_t rf[2] = { nullptr, nullptr };
    static getrs_t rs[2] = { nullptr, nullptr };
    static void *work = nullptr, *piv = nullptr;
    static size_t work_cap = 0, piv_cap = 0;
    if (!h) {
      create_t create = (create_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverDnCreate", me);
      set_stream = (stream_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverDnSetStream", me);
      bs[0] = (bufsz_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverDnSgetrf_bufferSize", me);
      bs[1] = (bufsz_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverDnDgetrf_bufferSize", me);
      rf[0] = (getrf_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverDnSgetrf", me);
      rf[1] = (getrf_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverDnDgetrf", me);
      rs[0] = (getrs_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverDnSgetrs", me);
      rs[1] = (getrs_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverDnDgetrs", me);
      if (!ll_cu_init()) throw lamb.mk_syserror("%s: no CUDA device", me);
      void *hh = nullptr;
      if (create(&hh) != 0) throw lamb.mk_syserror("%s: cusolverDnCreate failed", me);
      h = hh;
    }
    LLCuArr a, b;
    if (!ll_cu_array(lamb, argv[0], a) || !a.gpu || (a.elem != LLPX_F32 && a.elem != LLPX_F64) || a.rank != 2 || a.dims[1] != a.dims[2])
      throw lamb.mk_syserror("%s: a must be a square float32 or float64 GPU array", me);
    if (!ll_cu_array(lamb, argv[1], b) || !b.gpu || b.elem != a.elem || b.rank != 1 || b.dims[2] != a.dims[1])
      throw lamb.mk_syserror("%s: b must be a GPU array of a's element type and its row count", me);
    int n = (int) a.dims[1], w = a.elem == LLPX_F64 ? 1 : 0, lw = 0, info = 0;
    int st = set_stream(h, ll_cur_stream);
    if (st == 0) st = bs[w](h, n, n, a.data, n, &lw);
    if (st != 0) throw lamb.mk_syserror("%s: cuSOLVER returned %s", me, AC().dec((LL_int32) st));
    char *wk = (char *) ll_lib_scratch(lamb, &work, &work_cap, (size_t) lw * (w ? 8 : 4) + 16, me);
    int *pv = (int *) ll_lib_scratch(lamb, &piv, &piv_cap, (size_t) n * 4 + 16, me);
    int *dinfo = (int *) (wk + (size_t) lw * (w ? 8 : 4));
    //! row-major a is column-major a^T: factor a^T, then solve with the transposed op (CUBLAS_OP_T)
    st = rf[w](h, n, n, a.data, n, wk, pv, dinfo);
    if (st == 0) st = rs[w](h, 1, n, 1, a.data, n, pv, b.data, n, dinfo + 1);   //!< its own slot: getrf's status is the one read
    if (st != 0) throw lamb.mk_syserror("%s: cuSOLVER returned %s", me, AC().dec((LL_int32) st));
    ll_cu_check(lamb, cuMemcpyDtoHAsync(&info, (CUdeviceptr) dinfo, 4, ll_cur_stream), me, "cuMemcpyDtoHAsync");
    ll_cu_check(lamb, cuStreamSynchronize(ll_cur_stream), me, "cuStreamSynchronize");
    if (info != 0) throw lamb.mk_syserror("%s: the matrix is singular (getrf info %s)", me, AC().dec((LL_int32) info));
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%cuda-lu-batched a piv info): LU with partial pivoting of every matrix of a (batch n n), float32,
//! each stored column by column (cuBLAS's layout: a[k j i] is row i, column j), by
//! cublasSgetrfBatched.  piv (batch n) and info (batch) are int32 GPU arrays: 1-based pivots, and 0 or
//! the first zero pivot's index.
LL_MOP3_ARGV(cuda_lu_batched)
{
  ME("cuda-lu-batched!"); LL_ARGV_ARITY(3, 3);
  (void) env_exec;
  ll_try {
    static void *ptrs = nullptr;
    static size_t ptrs_cap = 0;
    static ByteVec_t last_data = nullptr;
    static LL_int32 last_nb = 0, last_n = 0;
    LLCuArr a, p, f;
    if (!ll_cu_array(lamb, argv[0], a) || !a.gpu || a.elem != LLPX_F32 || a.rank != 3 || a.dims[1] != a.dims[2])
      throw lamb.mk_syserror("%s: a must be a float32 GPU array of square matrices (batch n n)", me);
    LL_int32 nb = a.dims[0], n = a.dims[1];
    if (!ll_cu_array(lamb, argv[1], p) || !p.gpu || p.elem != LLPX_I32 || p.nelem != (LL_int64) nb * n)
      throw lamb.mk_syserror("%s: piv must be an int32 GPU array of batch x n elements", me);
    if (!ll_cu_array(lamb, argv[2], f) || !f.gpu || f.elem != LLPX_I32 || f.nelem != nb)
      throw lamb.mk_syserror("%s: info must be an int32 GPU array of batch elements", me);
    float **dp = (float **) ll_lib_scratch(lamb, &ptrs, &ptrs_cap, (size_t) nb * sizeof(float *), me);
    if (a.data != last_data || nb != last_nb || n != last_n) {
      std::vector<float *> hp((size_t) nb);
      for (LL_int32 k = 0; k < nb; k++) hp[(size_t) k] = (float *) a.data + (size_t) k * n * n;
      ll_cu_check(lamb, cuMemcpyHtoD((CUdeviceptr) dp, hp.data(), (size_t) nb * sizeof(float *)), me, "cuMemcpyHtoD");
      last_data = a.data;  last_nb = nb;  last_n = n;
    }
    cublasHandle_t h = ll_cublas_get();
    cublasSetStream(h, (cudaStream_t) ll_cur_stream);
    cublasStatus_t st = cublasSgetrfBatched(h, (int) n, dp, (int) n, (int *) p.data, (int *) f.data, (int) nb);
    cublasSetStream(h, 0);
    if (st != CUBLAS_STATUS_SUCCESS) throw lamb.mk_syserror("%s: cublasSgetrfBatched returned %s", me, AC().dec((LL_int32) st));
    ll_gpu_mark_pending();
    return OBJ_VOID;
  }
  ll_catch();
}

static const char *const ll_cusparse_lib[] = { "libcusparse.so.12", "libcusparse.so.11", "libcusparse.so", nullptr };

//! (%cuda-sparse-solve rowptr colind vals b x chol?): solve A x = b for the n x n CSR matrix A (int32
//! rowptr (n+1) and colind (nnz), float64 vals (nnz), zero-based) by cuSOLVER's sparse QR, or its
//! sparse Cholesky when chol? (A symmetric positive definite).  b and x float64 (n).  Raises on a
//! singular matrix.
LL_MOP3_ARGV(cuda_sparse_solve)
{
  ME("cuda-sparse-solve!"); LL_ARGV_ARITY(6, 6);
  (void) env_exec;
  ll_try {
    typedef int (*create_t)(void **);
    typedef int (*stream_t)(void *, CUstream);
    typedef int (*lsv_t)(void *, int, int, void *, const double *, const int *, const int *, const double *, double, int, double *, int *);
    static void *h = nullptr, *descr = nullptr;
    static stream_t set_stream = nullptr;
    static lsv_t qr = nullptr, chol = nullptr;
    if (!h) {
      create_t create = (create_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpCreate", me);
      set_stream = (stream_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpSetStream", me);
      qr = (lsv_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpDcsrlsvqr", me);
      chol = (lsv_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpDcsrlsvchol", me);
      create_t mkdescr = (create_t) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseCreateMatDescr", me);   //!< general, zero-based
      if (!ll_cu_init()) throw lamb.mk_syserror("%s: no CUDA device", me);
      void *hh = nullptr, *dd = nullptr;
      if (create(&hh) != 0 || mkdescr(&dd) != 0) throw lamb.mk_syserror("%s: cuSOLVER or cuSPARSE did not start", me);
      h = hh;  descr = dd;
    }
    LLCuArr rp, ci, v, b, x;
    bool ok = ll_cu_array(lamb, argv[0], rp) && rp.gpu && rp.elem == LLPX_I32 && rp.rank == 1;
    ok = ok && ll_cu_array(lamb, argv[1], ci) && ci.gpu && ci.elem == LLPX_I32 && ci.rank == 1;
    ok = ok && ll_cu_array(lamb, argv[2], v) && v.gpu && v.elem == LLPX_F64 && v.nelem == ci.nelem;
    ok = ok && ll_cu_array(lamb, argv[3], b) && b.gpu && b.elem == LLPX_F64 && b.nelem == rp.nelem - 1;
    ok = ok && ll_cu_array(lamb, argv[4], x) && x.gpu && x.elem == LLPX_F64 && x.nelem == b.nelem;
    if (!ok) throw lamb.mk_syserror("%s: expected GPU arrays int32 rowptr (n+1), int32 colind and float64 vals (nnz), float64 b and x (n)", me);
    bool use_chol = argv[5] != HASHF;
    int bad = -1, st = set_stream(h, ll_cur_stream);
    if (st == 0) st = (use_chol ? chol : qr)(h, (int) b.nelem, (int) v.nelem, descr, (const double *) v.data, (const int *) rp.data,
                                             (const int *) ci.data, (const double *) b.data, 1e-12, 0, (double *) x.data, &bad);
    if (st != 0) throw lamb.mk_syserror("%s: cuSOLVER returned %s", me, AC().dec((LL_int32) st));
    if (bad >= 0) throw lamb.mk_syserror("%s: the matrix is singular (row %s)", me, AC().dec((LL_int32) bad));
    ll_gpu_mark_pending();
    return OBJ_VOID;
  }
  ll_catch();
}

//! A low-level sparse factorization (cuSOLVER csrchol or csrqr): the pattern's analysis, kept with its
//! work buffer; a C++ object whose destructor releases both.
struct LLSpFactor { uint32_t magic; bool qr; int n, nnz; void *info, *buf; };
static const uint32_t LL_SPF_MAGIC = 0x53504641;
static int (*ll_spf_destroy[2])(void *) = { nullptr, nullptr };
static void ll_spf_destroyer(Ptr_t p)
{
  LLSpFactor *f = (LLSpFactor *) p;
  if (f->info && ll_spf_destroy[f->qr]) ll_spf_destroy[f->qr](f->info);
  if (f->buf) cudaFree(f->buf);
  delete f;
}
static void *ll_sp_handle(Lamb &lamb, const char *me, void **descr)
{
  typedef int (*create_t)(void **);
  static void *h = nullptr, *d = nullptr;
  if (!h) {
    create_t create = (create_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpCreate", me);
    create_t mkdescr = (create_t) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseCreateMatDescr", me);
    if (!ll_cu_init()) throw lamb.mk_syserror("%s: no CUDA device", me);
    void *hh = nullptr, *dd = nullptr;
    if (create(&hh) != 0 || mkdescr(&dd) != 0) throw lamb.mk_syserror("%s: cuSOLVER or cuSPARSE did not start", me);
    h = hh;  d = dd;
  }
  typedef int (*stream_t)(void *, CUstream);
  static stream_t set_stream = nullptr;
  if (!set_stream) set_stream = (stream_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpSetStream", me);
  set_stream(h, ll_cur_stream);
  *descr = d;
  return h;
}
//! the CSR arrays (n+1, nnz, nnz): int32, int32, float64 GPU arrays; false if any is not
static bool ll_sp_csr(Lamb &lamb, Sexpr_t *r, LLCuArr &rp, LLCuArr &ci, LLCuArr &v)
{
  bool ok = ll_cu_array(lamb, r[0], rp) && rp.gpu && rp.elem == LLPX_I32 && rp.rank == 1;
  ok = ok && ll_cu_array(lamb, r[1], ci) && ci.gpu && ci.elem == LLPX_I32 && ci.rank == 1;
  return ok && ll_cu_array(lamb, r[2], v) && v.gpu && v.elem == LLPX_F64 && v.nelem == ci.nelem;
}
//! the CSR arrays with float32 or float64 vals
static bool ll_sp_csr_any(Lamb &lamb, Sexpr_t *r, LLCuArr &rp, LLCuArr &ci, LLCuArr &v)
{
  bool ok = ll_cu_array(lamb, r[0], rp) && rp.gpu && rp.elem == LLPX_I32 && rp.rank == 1 && rp.nelem >= 2;
  ok = ok && ll_cu_array(lamb, r[1], ci) && ci.gpu && ci.elem == LLPX_I32 && ci.rank == 1;
  return ok && ll_cu_array(lamb, r[2], v) && v.gpu && (v.elem == LLPX_F32 || v.elem == LLPX_F64) && v.nelem == ci.nelem;
}
static LLSpFactor *ll_spf_of(Lamb &lamb, Sexpr_t c, const char *me)
{
  LLSpFactor *f = c->type() == Cell::T_CPP_HEAP ? (LLSpFactor *) c->mustbe_cppobj_t()->prechecked_cppobj_get_ptr() : nullptr;
  if (!f || f->magic != LL_SPF_MAGIC) throw lamb.mk_syserror("%s: not a sparse factorization", me);
  return f;
}

//! (%cuda-sparse-factor-new rowptr colind vals qr?): analyse the pattern of the n x n CSR matrix for a
//! Cholesky (or, qr?, a QR) factorization, and size its work buffer.
LL_MOP3_ARGV(cuda_sparse_factor_new)
{
  ME("make-cuda-sparse-factor"); LL_ARGV_ARITY(4, 4);
  ll_try {
    typedef int (*mkinfo_t)(void **);
    typedef int (*chan_t)(void *, int, int, void *, const int *, const int *, void *);
    typedef int (*qran_t)(void *, int, int, int, void *, const int *, const int *, void *);
    typedef int (*chbi_t)(void *, int, int, void *, const double *, const int *, const int *, void *, size_t *, size_t *);
    typedef int (*qrbi_t)(void *, int, int, int, void *, const double *, const int *, const int *, void *, size_t *, size_t *);
    LLCuArr rp, ci, v;
    if (!ll_sp_csr(lamb, argv, rp, ci, v)) throw lamb.mk_syserror("%s: expected GPU arrays int32 rowptr (n+1), int32 colind and float64 vals (nnz)", me);
    bool qr = argv[3] != HASHF;
    void *descr = nullptr, *h = ll_sp_handle(lamb, me, &descr);
    if (!ll_spf_destroy[0]) {
      ll_spf_destroy[0] = (int (*)(void *)) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpDestroyCsrcholInfo", me);
      ll_spf_destroy[1] = (int (*)(void *)) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpDestroyCsrqrInfo", me);
    }
    int n = (int) rp.nelem - 1, nnz = (int) v.nelem, st;
    void *info = nullptr;
    size_t internal = 0, ws = 0;
    mkinfo_t mk = (mkinfo_t) ll_lib_sym(lamb, ll_cusolver_lib, qr ? "cusolverSpCreateCsrqrInfo" : "cusolverSpCreateCsrcholInfo", me);
    if (mk(&info) != 0) throw lamb.mk_syserror("%s: could not create the factorization", me);
    LLSpFactor *f = new LLSpFactor{ LL_SPF_MAGIC, qr, n, nnz, info, nullptr };
    CPPDeleterPtr deleter = &ll_spf_destroyer;
    Sexpr_t res = lamb.tcons(Cell::T_CPP_HEAP, (Word_t) deleter, (Word_t) f, env_exec);   //!< owns info from here
    if (qr) {
      st = ((qran_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpXcsrqrAnalysis", me))(h, n, n, nnz, descr, (const int *) rp.data, (const int *) ci.data, info);
      if (st == 0) st = ((qrbi_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpDcsrqrBufferInfo", me))
                   (h, n, n, nnz, descr, (const double *) v.data, (const int *) rp.data, (const int *) ci.data, info, &internal, &ws);
    }
    else {
      st = ((chan_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpXcsrcholAnalysis", me))(h, n, nnz, descr, (const int *) rp.data, (const int *) ci.data, info);
      if (st == 0) st = ((chbi_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpDcsrcholBufferInfo", me))
                   (h, n, nnz, descr, (const double *) v.data, (const int *) rp.data, (const int *) ci.data, info, &internal, &ws);
    }
    if (st != 0) throw lamb.mk_syserror("%s: the analysis returned %s", me, AC().dec((LL_int32) st));
    if (cudaMalloc(&f->buf, ws ? ws : 1) != cudaSuccess) { f->buf = nullptr;  throw lamb.mk_syserror("%s: cudaMalloc failed", me); }
    return res;
  }
  ll_catch();
}

//! (%cuda-sparse-factor f rowptr colind vals): factor the matrix with these values on f's pattern.
LL_MOP3_ARGV(cuda_sparse_factor)
{
  ME("cuda-sparse-factor!"); LL_ARGV_ARITY(4, 4);
  (void) env_exec;
  ll_try {
    typedef int (*chf_t)(void *, int, int, void *, const double *, const int *, const int *, void *, void *);
    typedef int (*qrs_t)(void *, int, int, int, void *, const double *, const int *, const int *, double, void *);
    typedef int (*qrf_t)(void *, int, int, int, double *, double *, void *, void *);
    static chf_t chf = nullptr;
    static qrs_t qrs = nullptr;
    static qrf_t qrf = nullptr;
    LLSpFactor *f = ll_spf_of(lamb, argv[0], me);
    LLCuArr rp, ci, v;
    if (!ll_sp_csr(lamb, argv + 1, rp, ci, v) || rp.nelem != f->n + 1 || v.nelem != f->nnz)
      throw lamb.mk_syserror("%s: the CSR arrays do not match the factorization's pattern", me);
    void *descr = nullptr, *h = ll_sp_handle(lamb, me, &descr);
    if (!chf) {
      chf = (chf_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpDcsrcholFactor", me);
      qrs = (qrs_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpDcsrqrSetup", me);
      qrf = (qrf_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpDcsrqrFactor", me);
    }
    int st;
    if (f->qr) {
      st = qrs(h, f->n, f->n, f->nnz, descr, (const double *) v.data, (const int *) rp.data, (const int *) ci.data, 0.0, f->info);
      if (st == 0) st = qrf(h, f->n, f->n, f->nnz, nullptr, nullptr, f->info, f->buf);
    }
    else st = chf(h, f->n, f->nnz, descr, (const double *) v.data, (const int *) rp.data, (const int *) ci.data, f->info, f->buf);
    if (st != 0) throw lamb.mk_syserror("%s: cuSOLVER returned %s", me, AC().dec((LL_int32) st));
    ll_gpu_mark_pending();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%cuda-sparse-factor-solve f b x): x = A^-1 b by f's last factorization.  A QR solve overwrites b.
LL_MOP3_ARGV(cuda_sparse_factor_solve)
{
  ME("cuda-sparse-factor-solve!"); LL_ARGV_ARITY(3, 3);
  (void) env_exec;
  ll_try {
    typedef int (*chs_t)(void *, int, const double *, double *, void *, void *);
    typedef int (*qrv_t)(void *, int, int, double *, double *, void *, void *);
    static chs_t chs = nullptr;
    static qrv_t qrv = nullptr;
    LLSpFactor *f = ll_spf_of(lamb, argv[0], me);
    LLCuArr b, x;
    if (!ll_cu_array(lamb, argv[1], b) || !b.gpu || b.elem != LLPX_F64 || b.nelem != f->n
        || !ll_cu_array(lamb, argv[2], x) || !x.gpu || x.elem != LLPX_F64 || x.nelem != f->n)
      throw lamb.mk_syserror("%s: b and x must be float64 GPU arrays of n elements", me);
    void *descr = nullptr, *h = ll_sp_handle(lamb, me, &descr);
    if (!chs) {
      chs = (chs_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpDcsrcholSolve", me);
      qrv = (qrv_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpDcsrqrSolve", me);
    }
    int st = f->qr ? qrv(h, f->n, f->n, (double *) b.data, (double *) x.data, f->info, f->buf)
                   : chs(h, f->n, (const double *) b.data, (double *) x.data, f->info, f->buf);
    if (st != 0) throw lamb.mk_syserror("%s: cuSOLVER returned %s", me, AC().dec((LL_int32) st));
    ll_gpu_mark_pending();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%cuda-sparse-factor-zero-pivot f tol): the first row whose pivot is at most tol, or -1.
LL_MOP3_ARGV(cuda_sparse_factor_zero_pivot)
{
  ME("cuda-sparse-factor-zero-pivot"); LL_ARGV_ARITY(2, 2);
  ll_try {
    typedef int (*zp_t)(void *, void *, double, int *);
    LLSpFactor *f = ll_spf_of(lamb, argv[0], me);
    double tol = argv[1]->coerce_float64();
    void *descr = nullptr, *h = ll_sp_handle(lamb, me, &descr);
    zp_t zp = (zp_t) ll_lib_sym(lamb, ll_cusolver_lib, f->qr ? "cusolverSpDcsrqrZeroPivot" : "cusolverSpDcsrcholZeroPivot", me);
    int pos = -1, st = zp(h, f->info, tol, &pos);
    if (st != 0 && pos < 0) throw lamb.mk_syserror("%s: cuSOLVER returned %s", me, AC().dec((LL_int32) st));   //!< a zero pivot may come with a status
    return lamb.mk_integer((LL_int64) pos, env_exec);
  }
  ll_catch();
}

//! A cusolverRf refactorization: the handle, set up from a host LU of the first matrix, and its
//! permutations and work vector on the device; a C++ object whose destructor releases them.
struct LLRefactor { uint32_t magic; int n, nnz; void *rf; int *dP, *dQ; double *dt; };
static const uint32_t LL_RF_MAGIC = 0x52464143;
static int (*ll_rf_destroy)(void *) = nullptr;
static void ll_rf_destroyer(Ptr_t p)
{
  LLRefactor *f = (LLRefactor *) p;
  if (f->rf && ll_rf_destroy) ll_rf_destroy(f->rf);
  if (f->dP) cudaFree(f->dP);
  if (f->dQ) cudaFree(f->dQ);
  if (f->dt) cudaFree(f->dt);
  delete f;
}
static LLRefactor *ll_rf_of(Lamb &lamb, Sexpr_t c, const char *me)
{
  LLRefactor *f = c->type() == Cell::T_CPP_HEAP ? (LLRefactor *) c->mustbe_cppobj_t()->prechecked_cppobj_get_ptr() : nullptr;
  if (!f || f->magic != LL_RF_MAGIC) throw lamb.mk_syserror("%s: not a refactorization", me);
  return f;
}

//! (%cuda-refactor-new rowptr colind vals): LU-factor the n x n CSR matrix on the host (pivot
//! threshold 1) and set cusolverRf up from it for repeated refactorization on the device.  The arrays
//! are host int32, int32 and float64.
LL_MOP3_ARGV(cuda_refactor_new)
{
  ME("make-cuda-refactor"); LL_ARGV_ARITY(3, 3);
  ll_try {
    typedef int (*mk_t)(void **);
    typedef int (*an_t)(void *, int, int, void *, const int *, const int *, void *);
    typedef int (*bi_t)(void *, int, int, void *, const double *, const int *, const int *, void *, size_t *, size_t *);
    typedef int (*fa_t)(void *, int, int, void *, const double *, const int *, const int *, void *, double, void *);
    typedef int (*zp_t)(void *, void *, double, int *);
    typedef int (*nz_t)(void *, int *, int *, void *);
    typedef int (*ex_t)(void *, int *, int *, void *, double *, int *, int *, void *, double *, int *, int *, void *, void *);
    typedef int (*fmt_t)(void *, int, int);
    typedef int (*fast_t)(void *, int);
    typedef int (*setup_t)(int, int, int *, int *, double *, int, int *, int *, double *, int, int *, int *, double *, int *, int *, void *);
    typedef int (*one_t)(void *);
    LLCuArr rp, ci, v;
    bool ok = ll_cu_array(lamb, argv[0], rp) && !rp.dev && rp.elem == LLPX_I32 && rp.rank == 1;
    ok = ok && ll_cu_array(lamb, argv[1], ci) && !ci.dev && ci.elem == LLPX_I32 && ci.rank == 1;
    ok = ok && ll_cu_array(lamb, argv[2], v) && !v.dev && v.elem == LLPX_F64 && v.nelem == ci.nelem && rp.nelem >= 2;
    if (!ok) throw lamb.mk_syserror("%s: expected host arrays int32 rowptr (n+1), int32 colind and float64 vals (nnz)", me);
    int n = (int) rp.nelem - 1, nnz = (int) v.nelem, bad = -1, nl = 0, nu = 0;
    int *hrp = (int *) rp.data, *hci = (int *) ci.data;
    double *hv = (double *) v.data;
    void *descr = nullptr, *h = ll_sp_handle(lamb, me, &descr);
    if (!ll_rf_destroy) ll_rf_destroy = (one_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverRfDestroy", me);
    //! the host LU, its info freed on every path
    void *li = nullptr;
    if (((mk_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpCreateCsrluInfoHost", me))(&li) != 0) throw lamb.mk_syserror("%s: could not create the host LU", me);
    struct Li { one_t d; void *p; ~Li() { if (p) d(p); } } li_guard{ (one_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpDestroyCsrluInfoHost", me), li };
    size_t internal = 0, ws = 0;
    int st = ((an_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpXcsrluAnalysisHost", me))(h, n, nnz, descr, hrp, hci, li);
    if (st == 0) st = ((bi_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpDcsrluBufferInfoHost", me))(h, n, nnz, descr, hv, hrp, hci, li, &internal, &ws);
    std::vector<char> hbuf(ws ? ws : 1);
    if (st == 0) st = ((fa_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpDcsrluFactorHost", me))(h, n, nnz, descr, hv, hrp, hci, li, 1.0, hbuf.data());
    if (st != 0) throw lamb.mk_syserror("%s: the host LU returned %s", me, AC().dec((LL_int32) st));
    ((zp_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpDcsrluZeroPivotHost", me))(h, li, 1e-14, &bad);
    if (bad >= 0) throw lamb.mk_syserror("%s: singular -- a zero pivot at row %s", me, AC().dec((LL_int32) bad));
    ((nz_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpXcsrluNnzHost", me))(h, &nl, &nu, li);
    std::vector<int> P(n), Q(n), rl(n + 1), cl(nl), ru(n + 1), cu(nu);
    std::vector<double> vl(nl), vu(nu);
    st = ((ex_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverSpDcsrluExtractHost", me))
         (h, P.data(), Q.data(), descr, vl.data(), rl.data(), cl.data(), descr, vu.data(), ru.data(), cu.data(), li, hbuf.data());
    if (st != 0) throw lamb.mk_syserror("%s: extracting the LU returned %s", me, AC().dec((LL_int32) st));
    //! cusolverRf, set up from it
    LLRefactor *f = new LLRefactor{ LL_RF_MAGIC, n, nnz, nullptr, nullptr, nullptr, nullptr };
    CPPDeleterPtr deleter = &ll_rf_destroyer;
    Sexpr_t res = lamb.tcons(Cell::T_CPP_HEAP, (Word_t) deleter, (Word_t) f, env_exec);   //!< owns the handle from here
    if (((mk_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverRfCreate", me))(&f->rf) != 0) { f->rf = nullptr;  throw lamb.mk_syserror("%s: cusolverRfCreate failed", me); }
    ((fmt_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverRfSetMatrixFormat", me))(f->rf, 0 /* CSR */, 2 /* unit diagonal assumed in L */);
    ((fast_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverRfSetResetValuesFastMode", me))(f->rf, 1);
    st = ((setup_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverRfSetupHost", me))
         (n, nnz, hrp, hci, hv, nl, rl.data(), cl.data(), vl.data(), nu, ru.data(), cu.data(), vu.data(), P.data(), Q.data(), f->rf);
    if (st == 0) st = ((one_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverRfAnalyze", me))(f->rf);
    if (st != 0) throw lamb.mk_syserror("%s: cusolverRf setup returned %s", me, AC().dec((LL_int32) st));
    if (cudaMalloc((void **) &f->dP, n * sizeof(int)) != cudaSuccess || cudaMalloc((void **) &f->dQ, n * sizeof(int)) != cudaSuccess
        || cudaMalloc((void **) &f->dt, n * sizeof(double)) != cudaSuccess)
      throw lamb.mk_syserror("%s: cudaMalloc failed", me);
    if (cudaMemcpy(f->dP, P.data(), n * sizeof(int), cudaMemcpyHostToDevice) != cudaSuccess
        || cudaMemcpy(f->dQ, Q.data(), n * sizeof(int), cudaMemcpyHostToDevice) != cudaSuccess)
      throw lamb.mk_syserror("%s: copying the permutations failed", me);
    return res;
  }
  ll_catch();
}

//! (%cuda-refactor f rowptr colind vals): refactor with new values on the first matrix's pattern;
//! the arrays are GPU arrays.
LL_MOP3_ARGV(cuda_refactor)
{
  ME("cuda-refactor!"); LL_ARGV_ARITY(4, 4);
  (void) env_exec;
  ll_try {
    typedef int (*rv_t)(int, int, int *, int *, double *, int *, int *, void *);
    typedef int (*one_t)(void *);
    static rv_t rv = nullptr;
    static one_t rf = nullptr;
    if (!rv) { rv = (rv_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverRfResetValues", me);
               rf = (one_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverRfRefactor", me); }
    LLRefactor *f = ll_rf_of(lamb, argv[0], me);
    LLCuArr rp, ci, v;
    if (!ll_sp_csr(lamb, argv + 1, rp, ci, v) || rp.nelem != f->n + 1 || v.nelem != f->nnz)
      throw lamb.mk_syserror("%s: the CSR arrays do not match the refactorization's pattern", me);
    int st = rv(f->n, f->nnz, (int *) rp.data, (int *) ci.data, (double *) v.data, f->dP, f->dQ, f->rf);
    if (st == 0) st = rf(f->rf);
    if (st != 0) throw lamb.mk_syserror("%s: cusolverRf returned %s", me, AC().dec((LL_int32) st));
    ll_gpu_mark_pending();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%cuda-refactor-solve f x): x = A^-1 x by f's last refactorization, in place; x float64 GPU, n.
LL_MOP3_ARGV(cuda_refactor_solve)
{
  ME("cuda-refactor-solve!"); LL_ARGV_ARITY(2, 2);
  (void) env_exec;
  ll_try {
    typedef int (*sv_t)(void *, int *, int *, int, double *, int, double *, int);
    static sv_t sv = nullptr;
    if (!sv) sv = (sv_t) ll_lib_sym(lamb, ll_cusolver_lib, "cusolverRfSolve", me);
    LLRefactor *f = ll_rf_of(lamb, argv[0], me);
    LLCuArr x;
    if (!ll_cu_array(lamb, argv[1], x) || !x.gpu || x.elem != LLPX_F64 || x.nelem != f->n)
      throw lamb.mk_syserror("%s: x must be a float64 GPU array of n elements", me);
    int st = sv(f->rf, f->dP, f->dQ, 1, f->dt, f->n, (double *) x.data, f->n);
    if (st != 0) throw lamb.mk_syserror("%s: cusolverRf returned %s", me, AC().dec((LL_int32) st));
    ll_gpu_mark_pending();
    return OBJ_VOID;
  }
  ll_catch();
}

//! cuSPARSE's generic API, opened on first use: one handle, on the current stream at every call.
struct LLSparseApi {
  int (*create_csr)(void **, int64_t, int64_t, int64_t, void *, void *, void *, int, int, int, int);
  int (*destroy_mat)(void *);
  int (*create_vec)(void **, int64_t, void *, int);
  int (*set_vec)(void *, void *);
  int (*destroy_vec)(void *);
  int (*set_attr)(void *, int, void *, size_t);
  int (*spmv_bs)(void *, int, const void *, void *, void *, const void *, void *, int, int, size_t *);
  int (*spmv)(void *, int, const void *, void *, void *, const void *, void *, int, int, void *);
  int (*spsv_new)(void **);
  int (*spsv_del)(void *);
  int (*spsv_bs)(void *, int, const void *, void *, void *, void *, int, int, void *, size_t *);
  int (*spsv_an)(void *, int, const void *, void *, void *, void *, int, int, void *, void *);
  int (*spsv)(void *, int, const void *, void *, void *, void *, int, int, void *);
};
static LLSparseApi ll_spa;
static void *ll_sparse_handle(Lamb &lamb, const char *me)
{
  static void *h = nullptr;
  static int (*set_stream)(void *, CUstream) = nullptr;
  if (!h) {
    LLSparseApi a;
    a.create_csr = (decltype(a.create_csr)) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseCreateCsr", me);
    a.destroy_mat = (decltype(a.destroy_mat)) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseDestroySpMat", me);
    a.create_vec = (decltype(a.create_vec)) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseCreateDnVec", me);
    a.set_vec = (decltype(a.set_vec)) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseDnVecSetValues", me);
    a.destroy_vec = (decltype(a.destroy_vec)) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseDestroyDnVec", me);
    a.set_attr = (decltype(a.set_attr)) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseSpMatSetAttribute", me);
    a.spmv_bs = (decltype(a.spmv_bs)) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseSpMV_bufferSize", me);
    a.spmv = (decltype(a.spmv)) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseSpMV", me);
    a.spsv_new = (decltype(a.spsv_new)) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseSpSV_createDescr", me);
    a.spsv_del = (decltype(a.spsv_del)) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseSpSV_destroyDescr", me);
    a.spsv_bs = (decltype(a.spsv_bs)) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseSpSV_bufferSize", me);
    a.spsv_an = (decltype(a.spsv_an)) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseSpSV_analysis", me);
    a.spsv = (decltype(a.spsv)) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseSpSV_solve", me);
    int (*create)(void **) = (int (*)(void **)) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseCreate", me);
    set_stream = (int (*)(void *, CUstream)) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseSetStream", me);
    if (!ll_cu_init()) throw lamb.mk_syserror("%s: no CUDA device", me);
    void *hh = nullptr;
    if (create(&hh) != 0) throw lamb.mk_syserror("%s: cuSPARSE did not start", me);
    ll_spa = a;  h = hh;
  }
  set_stream(h, ll_cur_stream);
  return h;
}

//! A CSR matrix for cuSPARSE: its descriptor over the caller's arrays, two vector descriptors and
//! the SpMV buffer.  The arrays must outlive it.
struct LLCsr { uint32_t magic; int n, nnz, elem, dtype; void *A, *vx, *vy, *buf; size_t cap; };
static const uint32_t LL_CSR_MAGIC = 0x43535231;
static void ll_csr_destroyer(Ptr_t p)
{
  LLCsr *c = (LLCsr *) p;
  if (c->A) ll_spa.destroy_mat(c->A);
  if (c->vx) ll_spa.destroy_vec(c->vx);
  if (c->vy) ll_spa.destroy_vec(c->vy);
  if (c->buf) cudaFree(c->buf);
  delete c;
}
static LLCsr *ll_csr_of(Lamb &lamb, Sexpr_t c, const char *me)
{
  LLCsr *m = c->type() == Cell::T_CPP_HEAP ? (LLCsr *) c->mustbe_cppobj_t()->prechecked_cppobj_get_ptr() : nullptr;
  if (!m || m->magic != LL_CSR_MAGIC) throw lamb.mk_syserror("%s: not a cuda CSR matrix", me);
  return m;
}
//! a float GPU vector of the matrix's element type and length n
static void *ll_csr_vec(Lamb &lamb, Sexpr_t a, const LLCsr *m, const char *me, const char *what)
{
  LLCuArr x;
  if (!ll_cu_array(lamb, a, x) || !x.gpu || x.elem != m->elem || x.nelem != m->n)
    throw lamb.mk_syserror("%s: %s must be a GPU array of the matrix's element type and n elements", me, what);
  return x.data;
}

//! (%cuda-csr-new rowptr colind vals): an n x n CSR matrix over GPU arrays int32, int32 and float32
//! or float64.
LL_MOP3_ARGV(cuda_csr_new)
{
  ME("make-cuda-csr"); LL_ARGV_ARITY(3, 3);
  ll_try {
    LLCuArr rp, ci, v;
    bool ok = ll_cu_array(lamb, argv[0], rp) && rp.gpu && rp.elem == LLPX_I32 && rp.rank == 1 && rp.nelem >= 2;
    ok = ok && ll_cu_array(lamb, argv[1], ci) && ci.gpu && ci.elem == LLPX_I32 && ci.rank == 1;
    ok = ok && ll_cu_array(lamb, argv[2], v) && v.gpu && (v.elem == LLPX_F32 || v.elem == LLPX_F64) && v.nelem == ci.nelem;
    if (!ok) throw lamb.mk_syserror("%s: expected GPU arrays int32 rowptr (n+1), int32 colind and float32 or float64 vals (nnz)", me);
    ll_sparse_handle(lamb, me);
    int n = (int) rp.nelem - 1, dt = v.elem == LLPX_F32 ? 0 /* CUDA_R_32F */ : 1 /* CUDA_R_64F */;
    LLCsr *m = new LLCsr{ LL_CSR_MAGIC, n, (int) v.nelem, v.elem, dt, nullptr, nullptr, nullptr, nullptr, 0 };
    CPPDeleterPtr deleter = &ll_csr_destroyer;
    Sexpr_t res = lamb.tcons(Cell::T_CPP_HEAP, (Word_t) deleter, (Word_t) m, env_exec);
    if (ll_spa.create_csr(&m->A, n, n, m->nnz, rp.data, ci.data, v.data, 2, 2, 0, dt) != 0
        || ll_spa.create_vec(&m->vx, n, v.data, dt) != 0 || ll_spa.create_vec(&m->vy, n, v.data, dt) != 0)
      throw lamb.mk_syserror("%s: cuSPARSE refused the matrix", me);
    return res;
  }
  ll_catch();
}

//! (%cuda-spmv y m x): y = m x.
LL_MOP3_ARGV(cuda_spmv)
{
  ME("cuda-spmv!"); LL_ARGV_ARITY(3, 3);
  (void) env_exec;
  ll_try {
    LLCsr *m = ll_csr_of(lamb, argv[1], me);
    void *y = ll_csr_vec(lamb, argv[0], m, me, "y"), *x = ll_csr_vec(lamb, argv[2], m, me, "x");
    void *h = ll_sparse_handle(lamb, me);
    ll_spa.set_vec(m->vx, x);  ll_spa.set_vec(m->vy, y);
    float f1 = 1, f0 = 0;
    double d1 = 1, d0 = 0;
    const void *one = m->dtype ? (const void *) &d1 : (const void *) &f1, *zero = m->dtype ? (const void *) &d0 : (const void *) &f0;
    size_t want = 0;
    int st = ll_spa.spmv_bs(h, 0, one, m->A, m->vx, zero, m->vy, m->dtype, 0, &want);
    if (st == 0) ll_lib_scratch(lamb, &m->buf, &m->cap, want ? want : 1, me);
    if (st == 0) st = ll_spa.spmv(h, 0, one, m->A, m->vx, zero, m->vy, m->dtype, 0, m->buf);
    if (st != 0) throw lamb.mk_syserror("%s: cuSPARSE returned %s", me, AC().dec((LL_int32) st));
    ll_gpu_mark_pending();
    return OBJ_VOID;
  }
  ll_catch();
}

//! An ILU(0) preconditioner: its own copy of the values factored in place, L (unit lower) and U
//! (upper) over them, the two triangular-solve plans and a work vector.
struct LLIlu0 { uint32_t magic; int n; void *lu, *t, *L, *U, *sl, *su, *bl, *bu, *vr, *vt, *vz; };
static const uint32_t LL_ILU_MAGIC = 0x494c5530;
static void ll_ilu_destroyer(Ptr_t p)
{
  LLIlu0 *m = (LLIlu0 *) p;
  for (void *d : { m->L, m->U }) if (d) ll_spa.destroy_mat(d);
  for (void *d : { m->sl, m->su }) if (d) ll_spa.spsv_del(d);
  for (void *d : { m->vr, m->vt, m->vz }) if (d) ll_spa.destroy_vec(d);
  for (void *d : { m->lu, m->t, m->bl, m->bu }) if (d) cudaFree(d);
  delete m;
}

//! (%cuda-ilu0-new rowptr colind vals): the ILU(0) factors of a float32 CSR matrix (GPU arrays),
//! by cusparseScsrilu02, made ready for z = (LU)^-1 r.  The index arrays must outlive it.
LL_MOP3_ARGV(cuda_ilu0_new)
{
  ME("make-cuda-ilu0"); LL_ARGV_ARITY(3, 3);
  ll_try {
    typedef int (*mk_t)(void **);
    typedef int (*ibs_t)(void *, int, int, void *, float *, const int *, const int *, void *, int *);
    typedef int (*ian_t)(void *, int, int, void *, const float *, const int *, const int *, void *, int, void *);
    typedef int (*ifa_t)(void *, int, int, void *, float *, const int *, const int *, void *, int, void *);
    typedef int (*izp_t)(void *, void *, int *);
    typedef int (*one_t)(void *);
    LLCuArr rp, ci, v;
    if (!ll_sp_csr_any(lamb, argv, rp, ci, v) || v.elem != LLPX_F32)
      throw lamb.mk_syserror("%s: expected GPU arrays int32 rowptr (n+1), int32 colind and float32 vals (nnz)", me);
    void *h = ll_sparse_handle(lamb, me);
    int n = (int) rp.nelem - 1, nnz = (int) v.nelem;
    LLIlu0 *m = new LLIlu0{ LL_ILU_MAGIC, n, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };
    CPPDeleterPtr deleter = &ll_ilu_destroyer;
    Sexpr_t res = lamb.tcons(Cell::T_CPP_HEAP, (Word_t) deleter, (Word_t) m, env_exec);
    if (cudaMalloc(&m->lu, (size_t) nnz * 4) != cudaSuccess || cudaMalloc(&m->t, (size_t) n * 4) != cudaSuccess)
      throw lamb.mk_syserror("%s: cudaMalloc failed", me);
    if (cudaMemcpyAsync(m->lu, v.data, (size_t) nnz * 4, cudaMemcpyDeviceToDevice, (cudaStream_t) ll_cur_stream) != cudaSuccess)
      throw lamb.mk_syserror("%s: copying the values failed", me);
    //! the factorization, its descriptor, info and buffer freed on every path
    void *md = nullptr, *info = nullptr, *ib = nullptr;
    ((mk_t) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseCreateMatDescr", me))(&md);
    ((mk_t) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseCreateCsrilu02Info", me))(&info);
    struct G { one_t dm, di; void *md, *info, *ib; ~G() { if (md) dm(md); if (info) di(info); if (ib) cudaFree(ib); } }
      g{ (one_t) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseDestroyMatDescr", me), (one_t) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseDestroyCsrilu02Info", me), md, info, nullptr };
    int bs = 0, zp = -1;
    int st = ((ibs_t) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseScsrilu02_bufferSize", me))(h, n, nnz, md, (float *) m->lu, (const int *) rp.data, (const int *) ci.data, info, &bs);
    if (st == 0 && cudaMalloc(&ib, bs ? bs : 1) != cudaSuccess) throw lamb.mk_syserror("%s: cudaMalloc failed", me);
    g.ib = ib;
    if (st == 0) st = ((ian_t) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseScsrilu02_analysis", me))(h, n, nnz, md, (const float *) m->lu, (const int *) rp.data, (const int *) ci.data, info, 1, ib);
    if (st == 0) st = ((ifa_t) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseScsrilu02", me))(h, n, nnz, md, (float *) m->lu, (const int *) rp.data, (const int *) ci.data, info, 1, ib);
    if (st != 0) throw lamb.mk_syserror("%s: the factorization returned %s", me, AC().dec((LL_int32) st));
    if (((izp_t) ll_lib_sym(lamb, ll_cusparse_lib, "cusparseXcsrilu02_zeroPivot", me))(h, info, &zp) != 0 && zp >= 0)
      throw lamb.mk_syserror("%s: singular -- a zero pivot at row %s", me, AC().dec((LL_int32) zp));
    //! L and U over the factors, and the triangular-solve plans
    int lo = 0, up = 1, unit = 1, nonunit = 0;
    float one = 1;
    if (ll_spa.create_csr(&m->L, n, n, nnz, rp.data, ci.data, m->lu, 2, 2, 0, 0) != 0 || ll_spa.create_csr(&m->U, n, n, nnz, rp.data, ci.data, m->lu, 2, 2, 0, 0) != 0
        || ll_spa.set_attr(m->L, 0 /* fill mode */, &lo, sizeof lo) != 0 || ll_spa.set_attr(m->L, 1 /* diag type */, &unit, sizeof unit) != 0
        || ll_spa.set_attr(m->U, 0, &up, sizeof up) != 0 || ll_spa.set_attr(m->U, 1, &nonunit, sizeof nonunit) != 0
        || ll_spa.create_vec(&m->vr, n, m->t, 0) != 0 || ll_spa.create_vec(&m->vt, n, m->t, 0) != 0 || ll_spa.create_vec(&m->vz, n, m->t, 0) != 0
        || ll_spa.spsv_new(&m->sl) != 0 || ll_spa.spsv_new(&m->su) != 0)
      throw lamb.mk_syserror("%s: cuSPARSE refused the factors", me);
    size_t bl = 0, bu = 0;
    st = ll_spa.spsv_bs(h, 0, &one, m->L, m->vr, m->vt, 0, 0, m->sl, &bl);
    if (st == 0) st = ll_spa.spsv_bs(h, 0, &one, m->U, m->vt, m->vz, 0, 0, m->su, &bu);
    if (st == 0 && (cudaMalloc(&m->bl, bl ? bl : 1) != cudaSuccess || cudaMalloc(&m->bu, bu ? bu : 1) != cudaSuccess))
      throw lamb.mk_syserror("%s: cudaMalloc failed", me);
    if (st == 0) st = ll_spa.spsv_an(h, 0, &one, m->L, m->vr, m->vt, 0, 0, m->sl, m->bl);
    if (st == 0) st = ll_spa.spsv_an(h, 0, &one, m->U, m->vt, m->vz, 0, 0, m->su, m->bu);
    if (st != 0) throw lamb.mk_syserror("%s: the triangular-solve analysis returned %s", me, AC().dec((LL_int32) st));
    ll_gpu_mark_pending();
    return res;
  }
  ll_catch();
}

//! (%cuda-ilu0-solve m r z): z = (LU)^-1 r, float32 GPU vectors of n elements.
LL_MOP3_ARGV(cuda_ilu0_solve)
{
  ME("cuda-ilu0-solve!"); LL_ARGV_ARITY(3, 3);
  (void) env_exec;
  ll_try {
    Sexpr_t mc = argv[0];
    LLIlu0 *m = mc->type() == Cell::T_CPP_HEAP ? (LLIlu0 *) mc->mustbe_cppobj_t()->prechecked_cppobj_get_ptr() : nullptr;
    if (!m || m->magic != LL_ILU_MAGIC) throw lamb.mk_syserror("%s: not an ILU(0) preconditioner", me);
    LLCuArr r, z;
    if (!ll_cu_array(lamb, argv[1], r) || !r.gpu || r.elem != LLPX_F32 || r.nelem != m->n
        || !ll_cu_array(lamb, argv[2], z) || !z.gpu || z.elem != LLPX_F32 || z.nelem != m->n)
      throw lamb.mk_syserror("%s: r and z must be float32 GPU arrays of n elements", me);
    void *h = ll_sparse_handle(lamb, me);
    float one = 1;
    ll_spa.set_vec(m->vr, r.data);  ll_spa.set_vec(m->vz, z.data);
    int st = ll_spa.spsv(h, 0, &one, m->L, m->vr, m->vt, 0, 0, m->sl);
    if (st == 0) st = ll_spa.spsv(h, 0, &one, m->U, m->vt, m->vz, 0, 0, m->su);
    if (st != 0) throw lamb.mk_syserror("%s: cuSPARSE returned %s", me, AC().dec((LL_int32) st));
    ll_gpu_mark_pending();
    return OBJ_VOID;
  }
  ll_catch();
}

//! nvJPEG, opened on first use.
static const char *const ll_nvjpeg_lib[] = { "libnvjpeg.so.13", "libnvjpeg.so.12", "libnvjpeg.so", nullptr };
struct LLJpegImage { unsigned char *channel[4]; size_t pitch[4]; };
//! A JPEG codec: the nvJPEG handle, an encoder state and parameters, and a decoder state; a C++
//! object whose destructor releases them.
struct LLJpeg { uint32_t magic; void *h, *es, *ep, *js; };
static const uint32_t LL_JPG_MAGIC = 0x4a504547;
static int (*ll_jpg_del[4])(void *) = { nullptr, nullptr, nullptr, nullptr };
static void ll_jpg_destroyer(Ptr_t p)
{
  LLJpeg *j = (LLJpeg *) p;
  if (j->js) ll_jpg_del[0](j->js);
  if (j->ep) ll_jpg_del[1](j->ep);
  if (j->es) ll_jpg_del[2](j->es);
  if (j->h) ll_jpg_del[3](j->h);
  delete j;
}
static LLJpeg *ll_jpg_of(Lamb &lamb, Sexpr_t c, const char *me)
{
  LLJpeg *j = c->type() == Cell::T_CPP_HEAP ? (LLJpeg *) c->mustbe_cppobj_t()->prechecked_cppobj_get_ptr() : nullptr;
  if (!j || j->magic != LL_JPG_MAGIC) throw lamb.mk_syserror("%s: not a JPEG codec", me);
  return j;
}
//! an interleaved-RGB image: a uint8 (h w 3) GPU array
static void ll_jpg_rgb(Lamb &lamb, Sexpr_t a, LLCuArr &x, const char *me)
{
  if (!ll_cu_array(lamb, a, x) || !x.gpu || x.elem != LLPX_U8 || x.rank != 3 || x.dims[2] != 3)
    throw lamb.mk_syserror("%s: the image must be a uint8 (h w 3) GPU array, interleaved RGB", me);
}

//! (%cuda-jpeg-new quality): a codec that encodes at this quality (1..100) with 4:2:0 chroma.
LL_MOP3_ARGV(cuda_jpeg_new)
{
  ME("make-cuda-jpeg"); LL_ARGV_ARITY(1, 1);
  ll_try {
    typedef int (*mk_t)(void **);
    typedef int (*mk2_t)(void *, void **, CUstream);
    typedef int (*mk3_t)(void *, void **);
    typedef int (*set_t)(void *, int, CUstream);
    LL_int32 q = argv[0]->mustbe_int32();
    if (q < 1 || q > 100) throw lamb.mk_syserror("%s: quality must be 1..100", me);
    if (!ll_jpg_del[0]) {
      ll_jpg_del[0] = (int (*)(void *)) ll_lib_sym(lamb, ll_nvjpeg_lib, "nvjpegJpegStateDestroy", me);
      ll_jpg_del[1] = (int (*)(void *)) ll_lib_sym(lamb, ll_nvjpeg_lib, "nvjpegEncoderParamsDestroy", me);
      ll_jpg_del[2] = (int (*)(void *)) ll_lib_sym(lamb, ll_nvjpeg_lib, "nvjpegEncoderStateDestroy", me);
      ll_jpg_del[3] = (int (*)(void *)) ll_lib_sym(lamb, ll_nvjpeg_lib, "nvjpegDestroy", me);
    }
    if (!ll_cu_init()) throw lamb.mk_syserror("%s: no CUDA device", me);
    LLJpeg *j = new LLJpeg{ LL_JPG_MAGIC, nullptr, nullptr, nullptr, nullptr };
    CPPDeleterPtr deleter = &ll_jpg_destroyer;
    Sexpr_t res = lamb.tcons(Cell::T_CPP_HEAP, (Word_t) deleter, (Word_t) j, env_exec);
    int st = ((mk_t) ll_lib_sym(lamb, ll_nvjpeg_lib, "nvjpegCreateSimple", me))(&j->h);
    if (st == 0) st = ((mk2_t) ll_lib_sym(lamb, ll_nvjpeg_lib, "nvjpegEncoderStateCreate", me))(j->h, &j->es, ll_cur_stream);
    if (st == 0) st = ((mk2_t) ll_lib_sym(lamb, ll_nvjpeg_lib, "nvjpegEncoderParamsCreate", me))(j->h, &j->ep, ll_cur_stream);
    if (st == 0) st = ((set_t) ll_lib_sym(lamb, ll_nvjpeg_lib, "nvjpegEncoderParamsSetQuality", me))(j->ep, (int) q, ll_cur_stream);
    if (st == 0) st = ((set_t) ll_lib_sym(lamb, ll_nvjpeg_lib, "nvjpegEncoderParamsSetSamplingFactors", me))(j->ep, 2 /* 4:2:0 */, ll_cur_stream);
    if (st == 0) st = ((mk3_t) ll_lib_sym(lamb, ll_nvjpeg_lib, "nvjpegJpegStateCreate", me))(j->h, &j->js);
    if (st != 0) throw lamb.mk_syserror("%s: nvJPEG returned %s", me, AC().dec((LL_int32) st));
    return res;
  }
  ll_catch();
}

//! (%cuda-jpeg-encode j img out) -> the JPEG of the image: a new bytevector when out is #f; otherwise
//! written into the bytevector out, if it is long enough, and its length returned.
LL_MOP3_ARGV(cuda_jpeg_encode)
{
  ME("cuda-jpeg-encode"); LL_ARGV_ARITY(3, 3);
  ll_try {
    typedef int (*enc_t)(void *, void *, void *, const LLJpegImage *, int, int, int, CUstream);
    typedef int (*get_t)(void *, void *, unsigned char *, size_t *, CUstream);
    static enc_t enc = nullptr;
    static get_t get = nullptr;
    if (!enc) { enc = (enc_t) ll_lib_sym(lamb, ll_nvjpeg_lib, "nvjpegEncodeImage", me);
                get = (get_t) ll_lib_sym(lamb, ll_nvjpeg_lib, "nvjpegEncodeRetrieveBitstream", me); }
    LLJpeg *j = ll_jpg_of(lamb, argv[0], me);
    LLCuArr a;
    ll_jpg_rgb(lamb, argv[1], a, me);
    int w = (int) a.dims[1], h = (int) a.dims[0];
    LLJpegImage im = {};
    im.channel[0] = (unsigned char *) a.data;  im.pitch[0] = (size_t) w * 3;
    size_t len = 0;
    int st = enc(j->h, j->es, j->ep, &im, 5 /* NVJPEG_INPUT_RGBI */, w, h, ll_cur_stream);
    if (st == 0) st = get(j->h, j->es, nullptr, &len, ll_cur_stream);
    if (st != 0 || len > 0x7fffffff) throw lamb.mk_syserror("%s: nvJPEG returned %s", me, AC().dec((LL_int32) st));
    Sexpr_t out = argv[2], res;
    LL_int32 nb = 0;
    ByteVec_t bytes = nullptr;
    if (out == HASHF) { res = lamb.mk_bytevector((LL_int32) len, env_exec);  res->any_bvec_get_info(nb, bytes); }
    else {
      if (!out->is_any_bvec_atom() || out->is_rdonly()) throw lamb.mk_syserror("%s: out must be a writable bytevector", me);
      out->any_bvec_get_info(nb, bytes);
      if ((size_t) nb < len) throw lamb.mk_syserror("%s: out holds %s bytes, the JPEG needs %s", me, AC().dec(nb), AC().dec((LL_int32) len));
      res = lamb.mk_integer((LL_int64) len, env_exec);
    }
    st = get(j->h, j->es, (unsigned char *) bytes, &len, ll_cur_stream);
    if (st == 0 && cuStreamSynchronize(ll_cur_stream) != CUDA_SUCCESS) st = -1;
    if (st != 0) throw lamb.mk_syserror("%s: nvJPEG returned %s", me, AC().dec((LL_int32) st));
    return res;
  }
  ll_catch();
}

//! (%cuda-jpeg-decode j bytes len img): decode the JPEG in the first len bytes of the bytevector (all of
//! them when len is #f) into the image, which must have its size.
LL_MOP3_ARGV(cuda_jpeg_decode)
{
  ME("cuda-jpeg-decode!"); LL_ARGV_ARITY(4, 4);
  (void) env_exec;
  ll_try {
    typedef int (*dec_t)(void *, void *, const unsigned char *, size_t, int, LLJpegImage *, CUstream);
    typedef int (*info_t)(void *, const unsigned char *, size_t, int *, int *, int *, int *);
    static dec_t dec = nullptr;
    static info_t info = nullptr;
    if (!dec) { dec = (dec_t) ll_lib_sym(lamb, ll_nvjpeg_lib, "nvjpegDecode", me);
                info = (info_t) ll_lib_sym(lamb, ll_nvjpeg_lib, "nvjpegGetImageInfo", me); }
    LLJpeg *j = ll_jpg_of(lamb, argv[0], me);
    Sexpr_t bv = argv[1];
    if (!bv->is_any_bvec_atom()) throw lamb.mk_syserror("%s: the JPEG must be a bytevector", me);
    LL_int32 nb = 0;
    ByteVec_t bytes = nullptr;
    bv->any_bvec_get_info(nb, bytes);
    Sexpr_t ln = argv[2];
    if (ln != HASHF) {
      LL_int32 k = argv[2]->mustbe_int32();
      if (k < 0 || k > nb) throw lamb.mk_syserror("%s: len is outside the bytevector", me);
      nb = k;
    }
    LLCuArr a;
    ll_jpg_rgb(lamb, argv[3], a, me);
    int nc = 0, ss = 0, ws[4] = {}, hs[4] = {};
    if (info(j->h, (const unsigned char *) bytes, (size_t) nb, &nc, &ss, ws, hs) != 0) throw lamb.mk_syserror("%s: not a JPEG nvJPEG can read", me);
    if (ws[0] != (int) a.dims[1] || hs[0] != (int) a.dims[0]) throw lamb.mk_syserror("%s: the image is not the JPEG's size", me);
    LLJpegImage im = {};
    im.channel[0] = (unsigned char *) a.data;  im.pitch[0] = (size_t) ws[0] * 3;
    int st = dec(j->h, j->js, (const unsigned char *) bytes, (size_t) nb, 5 /* NVJPEG_OUTPUT_RGBI */, &im, ll_cur_stream);
    if (st != 0) throw lamb.mk_syserror("%s: nvJPEG returned %s", me, AC().dec((LL_int32) st));
    ll_gpu_mark_pending();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%cuda-blas-transpose out a): out = a transposed, by cublas<t>geam; float32 or float64.
LL_MOP3_ARGV(cuda_blas_transpose)
{
  ME("cuda-blas-transpose!"); LL_ARGV_ARITY(2, 2);
  (void) env_exec;
  ll_try {
    LLCuArr o, a;
    ll_lib_gpu(lamb, argv[0], o, -1, 2, me, "out");
    ll_lib_gpu(lamb, argv[1], a, o.elem, 2, me, "the input");
    int h = (int) a.dims[1], w = (int) a.dims[2];
    if (o.dims[1] != w || o.dims[2] != h) throw lamb.mk_syserror("%s: out must have the transpose's shape", me);
    //! Row-major a (h x w) is column-major (w x h), ld w; row-major out (w x h) is column-major (h x w), ld h.
    cublasStatus_t st;
    if (a.elem == LLPX_F32) {
      const float one = 1.0f, zero = 0.0f;
      st = cublasSgeam(ll_cublas_get(), CUBLAS_OP_T, CUBLAS_OP_N, h, w, &one, (const float *) a.data, w,
                       &zero, (const float *) o.data, h, (float *) o.data, h);
    }
    else if (a.elem == LLPX_F64) {
      const double one = 1.0, zero = 0.0;
      st = cublasDgeam(ll_cublas_get(), CUBLAS_OP_T, CUBLAS_OP_N, h, w, &one, (const double *) a.data, w,
                       &zero, (const double *) o.data, h, (double *) o.data, h);
    }
    else throw lamb.mk_syserror("%s: needs float32 or float64", me);
    if (st != CUBLAS_STATUS_SUCCESS || cudaDeviceSynchronize() != cudaSuccess) throw lamb.mk_syserror("%s: cublas geam failed", me);
    return OBJ_UNDEF;
  }
  ll_catch();
}

//! (%cuda-matmul-batched out a b): out[k] = a[k] b[k] for every k of the batch, in one cuBLAS
//! strided-batched GEMM.  a is (batch m kk), out (batch m n); b is (kk n), used by every product,
//! or (batch kk n).  float32 or float64 GPU arrays, all three of one type.
LL_MOP3_ARGV(cuda_matmul_batched)
{
  ME("cuda-matmul-batched!"); LL_ARGV_ARITY(3, 3);
  (void) env_exec;
  ll_try {
    LLCuArr o, a, b;
    ll_lib_gpu(lamb, argv[0], o, -1, 3, me, "out");
    ll_lib_gpu(lamb, argv[1], a, o.elem, 3, me, "a");
    if (!ll_cu_array(lamb, argv[2], b) || !b.gpu || b.elem != o.elem || (b.rank != 2 && b.rank != 3))
      throw lamb.mk_syserror("%s: b must be a rank-2 or rank-3 GPU array of out's type", me);
    int nb = (int) o.dims[0], m = (int) o.dims[1], n = (int) o.dims[2], kk = (int) a.dims[2];
    if (a.dims[0] != nb || a.dims[1] != m) throw lamb.mk_syserror("%s: a must be (batch m k) for out (batch m n)", me);
    if (b.dims[1] != kk || b.dims[2] != n || (b.rank == 3 && b.dims[0] != nb))
      throw lamb.mk_syserror("%s: b must be (k n) or (batch k n) for a (batch m k) and out (batch m n)", me);
    //! Row-major (m x kk)(kk x n) is column-major out^T = b^T a^T: the operands swap, no transposes.
    long long sa = (long long) m * kk, sb = b.rank == 3 ? (long long) kk * n : 0, so = (long long) m * n;
    cublasStatus_t st;
    if (o.elem == LLPX_F32) {
      const float one = 1.0f, zero = 0.0f;
      st = cublasSgemmStridedBatched(ll_cublas_get(), CUBLAS_OP_N, CUBLAS_OP_N, n, m, kk, &one, (const float *) b.data, n, sb,
                                     (const float *) a.data, kk, sa, &zero, (float *) o.data, n, so, nb);
    }
    else if (o.elem == LLPX_F64) {
      const double one = 1.0, zero = 0.0;
      st = cublasDgemmStridedBatched(ll_cublas_get(), CUBLAS_OP_N, CUBLAS_OP_N, n, m, kk, &one, (const double *) b.data, n, sb,
                                     (const double *) a.data, kk, sa, &zero, (double *) o.data, n, so, nb);
    }
    else throw lamb.mk_syserror("%s: needs float32 or float64", me);
    if (st != CUBLAS_STATUS_SUCCESS || cudaDeviceSynchronize() != cudaSuccess) throw lamb.mk_syserror("%s: cublas gemm failed", me);
    return OBJ_UNDEF;
  }
  ll_catch();
}

//! NVIDIA CUB's one-sweep radix sort.  Its kernels are precompiled PTX in ll_cuda_sort_kernels.h, one
//! module a (key type, value size, direction), loaded on first use.  @internal [P338] @endinternal
#include "ll_cuda_sort_kernels.h"
struct LLSort { CUmodule mod = 0; CUfunction hist = 0, sum = 0, sweep = 0; int hist_threads = 0, sweep_threads = 0, tile = 0, hist_blocks = 0; };
static LLSort      ll_sorts[4][3][2];
static CUdeviceptr ll_sort_mem = 0;             //!< scratch, kept between calls; grows as needed
static size_t      ll_sort_cap = 0;
static CUstream    ll_sort_stream = 0;          //!< the stream the scratch was last used on

static void ll_sort_free() { if (ll_sort_mem) { ll_gpu_sync(); cuMemFree(ll_sort_mem); }  ll_sort_mem = 0;  ll_sort_cap = 0; }

static LLSort &ll_sort_get(Lamb &lamb, int key, int val, int desc, const char *me)
{
  LLSort &s = ll_sorts[key][val][desc];
  if (s.mod) return s;
  LLSort t;
  ll_cu_check(lamb, cuModuleLoadData(&t.mod, ll_sort_images[key][val][desc]), me, "loading the sort kernels");
  CUdeviceptr g = 0; size_t gn = 0; int shape[3] = {}, sms = 0, occ = 0; CUdevice dev;
  CUresult r = cuModuleGetFunction(&t.hist, t.mod, "ll_sort_hist");
  if (r == CUDA_SUCCESS) r = cuModuleGetFunction(&t.sum, t.mod, "ll_sort_sum");
  if (r == CUDA_SUCCESS) r = cuModuleGetFunction(&t.sweep, t.mod, "ll_sort_sweep");
  if (r == CUDA_SUCCESS) r = cuModuleGetGlobal(&g, &gn, t.mod, "ll_sort_shape");
  if (r == CUDA_SUCCESS) r = gn == sizeof shape ? cuMemcpyDtoH(shape, g, sizeof shape) : CUDA_ERROR_INVALID_IMAGE;
  if (r == CUDA_SUCCESS) r = cuCtxGetDevice(&dev);
  if (r == CUDA_SUCCESS) r = cuDeviceGetAttribute(&sms, CU_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, dev);
  if (r == CUDA_SUCCESS) r = cuOccupancyMaxActiveBlocksPerMultiprocessor(&occ, t.hist, shape[0], 0);
  if (r != CUDA_SUCCESS) { cuModuleUnload(t.mod);  ll_cu_check(lamb, r, me, "preparing the sort kernels"); }
  t.hist_threads = shape[0];  t.sweep_threads = shape[1];  t.tile = shape[2];  t.hist_blocks = occ * sms;
  s = t;
  return s;
}

//! (%cuda-sort kout kin vout vin descending?): kout = the keys of kin in order, and vout = the values of
//! vin moved with them (vout and vin #f for keys alone).  Stable.  Rank-1 GPU arrays; an output may be its
//! own input.  Queued on the current stream, not waited for.
LL_MOP3_ARGV(cuda_sort)
{
  ME("cuda-sort!"); LL_ARGV_ARITY(5, 5);
  ll_try {
    LLCuArr ko, ki, vo, vi;
    auto get = [&](Sexpr_t a, LLCuArr &x, const char *what) {
      if (!ll_cu_array(lamb, a, x)) throw lamb.mk_syserror("%s: %s is not an array", me, what);
      if (!x.gpu) throw lamb.mk_syserror("%s: %s must be a GPU array (make-cuda-array or cuda-array)", me, what);
      if (x.rank != 1) throw lamb.mk_syserror("%s: %s must have one dimension", me, what);
    };
    get(argv[0], ko, "the sorted keys");
    get(argv[1], ki, "the keys");
    bool pairs = argv[3] != HASHF;
    if (pairs) { get(argv[2], vo, "the sorted values");  get(argv[3], vi, "the values"); }
    int key = ki.elem == LLPX_I32 ? 0 : ki.elem == LLPX_I64 ? 1 : ki.elem == LLPX_F32 ? 2 : ki.elem == LLPX_F64 ? 3 : -1;
    if (key < 0) throw lamb.mk_syserror("%s: keys must be int32, int64, float32 or float64", me);
    if (ko.elem != ki.elem) throw lamb.mk_syserror("%s: the sorted keys must have the keys' element type", me);
    if (ko.nelem != ki.nelem) throw lamb.mk_syserror("%s: the sorted keys must have the keys' length", me);
    size_t kb = (size_t) ll_ptx_elem_size(ki.elem), vb = 0;
    if (pairs) {
      vb = (size_t) ll_ptx_elem_size(vi.elem);
      if (vb != 4 && vb != 8) throw lamb.mk_syserror("%s: values must be 4 or 8 bytes each", me);
      if (vo.elem != vi.elem) throw lamb.mk_syserror("%s: the sorted values must have the values' element type", me);
      if (vi.nelem != ki.nelem || vo.nelem != ki.nelem) throw lamb.mk_syserror("%s: there must be one value for each key", me);
      if (vo.data == ko.data) throw lamb.mk_syserror("%s: the sorted keys and the sorted values are one array", me);
    }
    if (ki.nelem >= (1 << 28)) throw lamb.mk_syserror("%s: at most 268435455 keys", me);   //!< the sweep's counters hold 2 flag bits and the sign
    int n = (int) ki.nelem;
    if (n == 0) return OBJ_VOID;
    ll_cuda_drain(-1);
    LLSort &s = ll_sort_get(lamb, key, pairs ? (vb == 4 ? 1 : 2) : 0, argv[4] != HASHF, me);
    //! Scratch: keys, values, per-block digit counts, per-pass digit starts, per-pass block counters.
    int passes = (int) kb, nb = (n + s.tile - 1) / s.tile;       //!< 4 or 8 passes: an even count ends in the output
    auto al = [](size_t x) { return (x + 255) & ~(size_t) 255; };
    size_t ok = 0, ov = al((size_t) n * kb), ol = ov + al((size_t) n * vb), ob = ol + (size_t) nb * 1024, oc = ob + (size_t) passes * 1024, need = oc + 256;
    if (need > ll_sort_cap) {
      ll_sort_free();
      ll_cu_check(lamb, ll_cu_alloc(lamb, &ll_sort_mem, need, env_exec), me, "allocating scratch memory");
      ll_sort_cap = need;
    }
    else if (ll_sort_stream != ll_cur_stream) ll_gpu_settle(me);  //!< an earlier sort on another stream may still use it
    ll_sort_stream = ll_cur_stream;
    CUdeviceptr tk = ll_sort_mem + ok, tv = ll_sort_mem + ov, look = ll_sort_mem + ol, bins = ll_sort_mem + ob, ctrs = ll_sort_mem + oc;
    CUdeviceptr sk = (CUdeviceptr) ki.data, sv = (CUdeviceptr) vi.data;
    ll_gpu_mark_pending();
    ll_cu_check(lamb, cuMemsetD32Async(bins, 0, (size_t) passes * 256 + 64, ll_cur_stream), me, "clearing the counters");
    { void *p[] = { &bins, &sk, &n };
      ll_cu_check(lamb, cuLaunchKernel(s.hist, (unsigned) s.hist_blocks, 1, 1, (unsigned) s.hist_threads, 1, 1, 0, ll_cur_stream, p, nullptr), me, "the histogram"); }
    { void *p[] = { &bins };
      ll_cu_check(lamb, cuLaunchKernel(s.sum, (unsigned) passes, 1, 1, 256, 1, 1, 0, ll_cur_stream, p, nullptr), me, "the digit sums"); }
    for (int i = 0; i < passes; i++) {
      CUdeviceptr dk = i & 1 ? (CUdeviceptr) ko.data : tk, dv = i & 1 ? (CUdeviceptr) vo.data : tv, b = bins + (size_t) i * 1024, c = ctrs + (size_t) i * 4;
      int bit = 8 * i;
      void *p[] = { &look, &c, &b, &dk, &sk, &dv, &sv, &n, &bit };
      ll_cu_check(lamb, cuMemsetD32Async(look, 0, (size_t) nb * 256, ll_cur_stream), me, "clearing the block counts");
      ll_cu_check(lamb, cuLaunchKernel(s.sweep, (unsigned) nb, 1, 1, (unsigned) s.sweep_threads, 1, 1, 0, ll_cur_stream, p, nullptr), me, "a sort pass");
      sk = dk;  sv = dv;
    }
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%cuda-sort-release): free the scratch memory sorting keeps between calls.
LL_MOP3_ARGV(cuda_sort_release)
{
  ME("cuda-release-scratch!"); LL_ARGV_ARITY(0, 0);
  (void) argv; (void) env_exec;
  ll_try { ll_sort_free();  return OBJ_VOID; }
  ll_catch();
}

struct LLNppiSize  { int width, height; };
struct LLNppiPoint { int x, y; };
static const char *const ll_npp_if[] = { "libnppif.so.13", "libnppif.so.12", "libnppif.so", nullptr };
static const char *const ll_npp_st[] = { "libnppist.so.13", "libnppist.so.12", "libnppist.so", nullptr };
enum { LL_NPP_BORDER_REPLICATE = 2 };

//! NppStreamContext, declared from nppdefs.h (identical in NPP 12 and 13).  NPP 13 has only the
//! `_Ctx` entry points, which NPP 12 also has, so one binding serves both.  @internal [P332] @endinternal
struct LLNppStreamContext {
  void *hStream; int nCudaDeviceId, nMultiProcessorCount, nMaxThreadsPerMultiProcessor, nMaxThreadsPerBlock;
  size_t nSharedMemPerBlock; int nCudaDevAttrComputeCapabilityMajor, nCudaDevAttrComputeCapabilityMinor;
  unsigned int nStreamFlags; int nReserved0;
};
static_assert(sizeof(LLNppStreamContext) == 48 && offsetof(LLNppStreamContext, nSharedMemPerBlock) == 24,
              "NppStreamContext layout");

//! The default stream's context, filled once from the current device.
static const LLNppStreamContext &ll_npp_ctx(Lamb &lamb, const char *me)
{
  static LLNppStreamContext c;
  static bool ready = false;
  if (!ready) {
    cudaDeviceProp prop;
    int dev = 0;
    if (cudaGetDevice(&dev) != cudaSuccess || cudaGetDeviceProperties(&prop, dev) != cudaSuccess)
      throw lamb.mk_syserror("%s: no CUDA device for the NPP stream context", me);
    c = LLNppStreamContext{ nullptr, dev, prop.multiProcessorCount, prop.maxThreadsPerMultiProcessor,
                            prop.maxThreadsPerBlock, prop.sharedMemPerBlock, prop.major, prop.minor, 0, 0 };
    ready = true;
  }
  return c;
}

//! A device copy of w's elements in REVERSED order (NPP filters convolve).  One buffer is kept and
//! grown as needed, and copied to only when the weights differ from the last call's.
static float *ll_npp_kernel(Lamb &lamb, const LLCuArr &w, const char *me)
{
  static float *d = nullptr;
  static size_t cap = 0;
  static std::vector<float> last;
  if (w.dev) throw lamb.mk_syserror("%s: the weights must be a host or managed array, not device memory", me);
  std::vector<float> rev((size_t) w.nelem);
  const float *src = (const float *) w.data;
  for (LL_int64 i = 0; i < w.nelem; i++) rev[(size_t) i] = src[w.nelem - 1 - i];
  if (rev.size() > cap) {
    if (d) { cudaFree(d); d = nullptr; cap = 0; last.clear(); }
    if (cudaMalloc(&d, rev.size() * sizeof(float)) != cudaSuccess) { d = nullptr; throw lamb.mk_syserror("%s: cudaMalloc failed", me); }
    cap = rev.size();
  }
  if (rev != last) {
    last.clear();
    if (cudaMemcpy(d, rev.data(), rev.size() * sizeof(float), cudaMemcpyHostToDevice) != cudaSuccess) throw lamb.mk_syserror("%s: cudaMemcpy failed", me);
    last = rev;
  }
  return d;
}

//! (%cuda-npp-filter out a w): out[i j] = sum w[di dj] * a[i+di-ri j+dj-rj], edges replicated
//! (cuda-stencil2d!'s clamp).  float32 images by nppiFilterBorder_32f_C1R; uint8 images, the sum
//! rounded and saturated to 0..255, by nppiFilterBorder32f_8u_C1R.  The weights are float32 either way.
LL_MOP3_ARGV(cuda_npp_filter)
{
  ME("cuda-npp-filter!"); LL_ARGV_ARITY(3, 3);
  (void) env_exec;
  ll_try {
    typedef int (*fn_t)(const void *, int, LLNppiSize, LLNppiPoint, void *, int, LLNppiSize,
                        const float *, LLNppiSize, LLNppiPoint, int, LLNppStreamContext);
    static fn_t fn32 = nullptr, fn8 = nullptr;
    LLCuArr o, a, w;
    bool u8 = ll_cu_array(lamb, argv[1], a) && a.elem == LLPX_U8;
    int px = u8 ? LLPX_U8 : LLPX_F32;
    ll_lib_gpu(lamb, argv[0], o, px, 2, me, "out");
    ll_lib_gpu(lamb, argv[1], a, px, 2, me, "the input");
    if (!ll_cu_array(lamb, argv[2], w) || w.elem != LLPX_F32 || w.rank != 2)
      throw lamb.mk_syserror("%s: the weights must be a rank-2 float32 array", me);
    int h = (int) a.dims[1], wd = (int) a.dims[2], kh = (int) w.dims[1], kw = (int) w.dims[2];
    if (o.dims[1] != h || o.dims[2] != wd) throw lamb.mk_syserror("%s: out must have the input's shape", me);
    if (kh % 2 == 0 || kw % 2 == 0) throw lamb.mk_syserror("%s: the weights need odd extents", me);
    fn_t &fn = u8 ? fn8 : fn32;
    if (!fn) fn = (fn_t) ll_lib_sym(lamb, ll_npp_if, u8 ? "nppiFilterBorder32f_8u_C1R_Ctx" : "nppiFilterBorder_32f_C1R_Ctx", me);
    float *dk = ll_npp_kernel(lamb, w, me);
    int step = u8 ? wd : wd * 4;
    LLNppiSize sz = { wd, h }, ks = { kw, kh };
    LLNppiPoint org = { 0, 0 }, anchor = { kw / 2, kh / 2 };
    int st = fn(a.data, step, sz, org, o.data, step, sz, dk, ks, anchor, LL_NPP_BORDER_REPLICATE,
                ll_npp_ctx(lamb, me));
    cudaError_t ce = cudaDeviceSynchronize();
    if (st != 0 || ce != cudaSuccess) throw lamb.mk_syserror("%s: NPP status %d", me, st);
    return OBJ_UNDEF;
  }
  ll_catch();
}

//! (%cuda-npp-box out a kh kw): out[i j] = the mean of the kh x kw pixels of a centred on [i j],
//! edges replicated, rounded to 0..255, by nppiFilterBoxBorder_8u_C1R.  out and a: uint8 (h w)
//! GPU images; kh and kw odd.
LL_MOP3_ARGV(cuda_npp_box)
{
  ME("cuda-npp-box!"); LL_ARGV_ARITY(4, 4);
  (void) env_exec;
  ll_try {
    typedef int (*fn_t)(const void *, int, LLNppiSize, LLNppiPoint, void *, int, LLNppiSize,
                        LLNppiSize, LLNppiPoint, int, LLNppStreamContext);
    static fn_t fn = nullptr;
    if (!fn) fn = (fn_t) ll_lib_sym(lamb, ll_npp_if, "nppiFilterBoxBorder_8u_C1R_Ctx", me);
    LLCuArr o, a;
    ll_lib_gpu(lamb, argv[0], o, LLPX_U8, 2, me, "out");
    ll_lib_gpu(lamb, argv[1], a, LLPX_U8, 2, me, "the input");
    int kh = (int) argv[2]->mustbe_int32(), kw = (int) argv[3]->mustbe_int32();
    int h = (int) a.dims[1], wd = (int) a.dims[2];
    if (o.dims[1] != h || o.dims[2] != wd) throw lamb.mk_syserror("%s: out must have the input's shape", me);
    if (kh < 1 || kw < 1 || kh % 2 == 0 || kw % 2 == 0) throw lamb.mk_syserror("%s: the box needs odd extents", me);
    LLNppiSize sz = { wd, h }, ks = { kw, kh };
    LLNppiPoint org = { 0, 0 }, anchor = { kw / 2, kh / 2 };
    int st = fn(a.data, wd, sz, org, o.data, wd, sz, ks, anchor, LL_NPP_BORDER_REPLICATE, ll_npp_ctx(lamb, me));
    cudaError_t ce = cudaDeviceSynchronize();
    if (st != 0 || ce != cudaSuccess) throw lamb.mk_syserror("%s: NPP status %d", me, st);
    return OBJ_UNDEF;
  }
  ll_catch();
}

static const char *const ll_npp_cc[] = { "libnppicc.so.13", "libnppicc.so.12", "libnppicc.so", nullptr };
//! the NPP context on the current stream
static LLNppStreamContext ll_npp_ctx_cur(Lamb &lamb, const char *me) { LLNppStreamContext c = ll_npp_ctx(lamb, me);  c.hStream = (void *) ll_cur_stream;  return c; }
//! a uint8 (h w) GPU image; NPP's step is its width, the rows being contiguous
static void ll_npp_u8(Lamb &lamb, Sexpr_t a, LLCuArr &x, const char *me, const char *what)
{
  if (!ll_cu_array(lamb, a, x) || !x.gpu || x.elem != LLPX_U8 || x.rank != 2) throw lamb.mk_syserror("%s: %s must be a uint8 (h w) GPU array", me, what);
}
//! an NPP scratch buffer kept per binding and grown as needed
static unsigned char *ll_npp_buf(Lamb &lamb, unsigned char **buf, size_t *cap, size_t want, const char *me)
{
  return (unsigned char *) ll_lib_scratch(lamb, (void **) buf, cap, want ? want : 1, me);
}

//! (%cuda-npp-histogram a hist lo hi): hist[k] = count of a's pixels in [lo + k (hi - lo)/nbins, ...),
//! nbins = hist's length, by nppiHistogramEven_8u_C1R.  a uint8 (h w), hist int32, GPU arrays.
LL_MOP3_ARGV(cuda_npp_histogram)
{
  ME("cuda-npp-histogram!"); LL_ARGV_ARITY(4, 4);
  (void) env_exec;
  ll_try {
    typedef int (*bs_t)(LLNppiSize, int, size_t *, LLNppStreamContext);
    typedef int (*fn_t)(const unsigned char *, int, LLNppiSize, int *, int, int, int, unsigned char *, LLNppStreamContext);
    static bs_t bs = nullptr;
    static fn_t fn = nullptr;
    static unsigned char *buf = nullptr;
    static size_t cap = 0;
    if (!fn) { bs = (bs_t) ll_lib_sym(lamb, ll_npp_st, "nppiHistogramEvenGetBufferSize_8u_C1R_Ctx", me);
               fn = (fn_t) ll_lib_sym(lamb, ll_npp_st, "nppiHistogramEven_8u_C1R_Ctx", me); }
    LLCuArr a, h;
    ll_npp_u8(lamb, argv[0], a, me, "the image");
    if (!ll_cu_array(lamb, argv[1], h) || !h.gpu || h.elem != LLPX_I32 || h.rank != 1 || h.nelem < 1)
      throw lamb.mk_syserror("%s: hist must be an int32 rank-1 GPU array", me);
    LL_int32 lo = argv[2]->mustbe_int32(), hi = argv[3]->mustbe_int32();
    LLNppiSize sz = { (int) a.dims[2], (int) a.dims[1] };
    LLNppStreamContext c = ll_npp_ctx_cur(lamb, me);
    static size_t nb = 0;
    static LLNppiSize last = { 0, 0 };
    static int last_levels = 0;
    int levels = (int) h.nelem + 1;
    if (sz.width != last.width || sz.height != last.height || levels != last_levels) {      //!< sized once per shape
      if (bs(sz, levels, &nb, c) != 0) throw lamb.mk_syserror("%s: NPP buffer size failed", me);
      last = sz;  last_levels = levels;
    }
    unsigned char *b = ll_npp_buf(lamb, &buf, &cap, nb, me);
    int st = fn((const unsigned char *) a.data, sz.width, sz, (int *) h.data, levels, (int) lo, (int) hi, b, c);
    if (st != 0) throw lamb.mk_syserror("%s: NPP status %s", me, AC().dec((LL_int32) st));
    ll_gpu_mark_pending();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%cuda-npp-lut out a values levels): out = a mapped by the lookup table, by nppiLUT_8u_C1R
//! (pixels in [levels[k], levels[k+1]) take values[k]).  out, a uint8 (h w); values, levels int32.
LL_MOP3_ARGV(cuda_npp_lut)
{
  ME("cuda-npp-lut!"); LL_ARGV_ARITY(4, 4);
  (void) env_exec;
  ll_try {
    typedef int (*fn_t)(const unsigned char *, int, unsigned char *, int, LLNppiSize, const int *, const int *, int, LLNppStreamContext);
    static fn_t fn = nullptr;
    if (!fn) fn = (fn_t) ll_lib_sym(lamb, ll_npp_cc, "nppiLUT_8u_C1R_Ctx", me);
    LLCuArr o, a, v, l;
    ll_npp_u8(lamb, argv[0], o, me, "out");
    ll_npp_u8(lamb, argv[1], a, me, "the image");
    if (o.dims[1] != a.dims[1] || o.dims[2] != a.dims[2]) throw lamb.mk_syserror("%s: out must have the image's shape", me);
    if (!ll_cu_array(lamb, argv[2], v) || !v.gpu || v.elem != LLPX_I32 || v.rank != 1
        || !ll_cu_array(lamb, argv[3], l) || !l.gpu || l.elem != LLPX_I32 || l.rank != 1 || l.nelem != v.nelem || v.nelem < 2)
      throw lamb.mk_syserror("%s: values and levels must be int32 GPU arrays of one length, at least 2", me);
    LLNppiSize sz = { (int) a.dims[2], (int) a.dims[1] };
    int st = fn((const unsigned char *) a.data, sz.width, (unsigned char *) o.data, sz.width, sz, (const int *) v.data, (const int *) l.data, (int) v.nelem, ll_npp_ctx_cur(lamb, me));
    if (st != 0) throw lamb.mk_syserror("%s: NPP status %s", me, AC().dec((LL_int32) st));
    ll_gpu_mark_pending();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%cuda-npp-canny out a low high): Canny edges of a (255 on an edge, else 0), Sobel 3 x 3, L2 norm,
//! replicated borders, by nppiFilterCannyBorder_8u_C1R.  out, a uint8 (h w).
LL_MOP3_ARGV(cuda_npp_canny)
{
  ME("cuda-npp-canny!"); LL_ARGV_ARITY(4, 4);
  (void) env_exec;
  ll_try {
    typedef int (*bs_t)(LLNppiSize, int *);
    typedef int (*fn_t)(const unsigned char *, int, LLNppiSize, LLNppiPoint, unsigned char *, int, LLNppiSize, int, int, short, short, int, int, unsigned char *, LLNppStreamContext);
    static bs_t bs = nullptr;
    static fn_t fn = nullptr;
    static unsigned char *buf = nullptr;
    static size_t cap = 0;
    if (!fn) { bs = (bs_t) ll_lib_sym(lamb, ll_npp_if, "nppiFilterCannyBorderGetBufferSize", me);
               fn = (fn_t) ll_lib_sym(lamb, ll_npp_if, "nppiFilterCannyBorder_8u_C1R_Ctx", me); }
    LLCuArr o, a;
    ll_npp_u8(lamb, argv[0], o, me, "out");
    ll_npp_u8(lamb, argv[1], a, me, "the image");
    if (o.dims[1] != a.dims[1] || o.dims[2] != a.dims[2]) throw lamb.mk_syserror("%s: out must have the image's shape", me);
    LL_int32 lo = argv[2]->mustbe_int32(), hi = argv[3]->mustbe_int32();
    LLNppiSize sz = { (int) a.dims[2], (int) a.dims[1] };
    static int nb = 0;
    static LLNppiSize last = { 0, 0 };
    if (sz.width != last.width || sz.height != last.height) {                                //!< sized once per shape
      if (bs(sz, &nb) != 0) throw lamb.mk_syserror("%s: NPP buffer size failed", me);
      last = sz;
    }
    unsigned char *b = ll_npp_buf(lamb, &buf, &cap, (size_t) nb, me);
    int st = fn((const unsigned char *) a.data, sz.width, sz, LLNppiPoint{ 0, 0 }, (unsigned char *) o.data, sz.width, sz,
                0 /* NPP_FILTER_SOBEL */, 200 /* NPP_MASK_SIZE_3_X_3 */, (short) lo, (short) hi, 2 /* nppiNormL2 */,
                2 /* NPP_BORDER_REPLICATE */, b, ll_npp_ctx_cur(lamb, me));
    if (st != 0) throw lamb.mk_syserror("%s: NPP status %s", me, AC().dec((LL_int32) st));
    ll_gpu_mark_pending();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%cuda-npp-watershed a labels): watershed segmentation of a in place, 8-way connectivity, no
//! boundaries drawn, by nppiSegmentWatershed_8u_C1IR; labels (int32, a's shape) gets the marker labels.
LL_MOP3_ARGV(cuda_npp_watershed)
{
  ME("cuda-npp-watershed!"); LL_ARGV_ARITY(2, 2);
  (void) env_exec;
  ll_try {
    typedef int (*bs_t)(LLNppiSize, size_t *);
    typedef int (*fn_t)(unsigned char *, int, unsigned int *, int, int, int, LLNppiSize, unsigned char *, LLNppStreamContext);
    static bs_t bs = nullptr;
    static fn_t fn = nullptr;
    static unsigned char *buf = nullptr;
    static size_t cap = 0;
    if (!fn) { bs = (bs_t) ll_lib_sym(lamb, ll_npp_if, "nppiSegmentWatershedGetBufferSize_8u_C1R", me);
               fn = (fn_t) ll_lib_sym(lamb, ll_npp_if, "nppiSegmentWatershed_8u_C1IR_Ctx", me); }
    LLCuArr a, l;
    ll_npp_u8(lamb, argv[0], a, me, "the image");
    if (!ll_cu_array(lamb, argv[1], l) || !l.gpu || l.elem != LLPX_I32 || l.rank != 2 || l.dims[1] != a.dims[1] || l.dims[2] != a.dims[2])
      throw lamb.mk_syserror("%s: labels must be an int32 GPU array of the image's shape", me);
    LLNppiSize sz = { (int) a.dims[2], (int) a.dims[1] };
    static size_t nb = 0;
    static LLNppiSize last = { 0, 0 };
    if (sz.width != last.width || sz.height != last.height) {                                //!< sized once per shape
      if (bs(sz, &nb) != 0) throw lamb.mk_syserror("%s: NPP buffer size failed", me);
      last = sz;
    }
    unsigned char *b = ll_npp_buf(lamb, &buf, &cap, nb, me);
    int st = fn((unsigned char *) a.data, sz.width, (unsigned int *) l.data, sz.width * 4, 0 /* nppiNormInf: 8-way */,
                0 /* NPP_WATERSHED_SEGMENT_BOUNDARIES_NONE */, sz, b, ll_npp_ctx_cur(lamb, me));
    if (st != 0) throw lamb.mk_syserror("%s: NPP status %s", me, AC().dec((LL_int32) st));
    ll_gpu_mark_pending();
    return OBJ_VOID;
  }
  ll_catch();
}

//! A batch for NPP's union-find labelling: the device lists of image and buffer descriptors, the
//! per-image compression buffers, and the shape; a C++ object whose destructor frees them.
struct LLNppImgDesc { void *pData; int nStep; LLNppiSize oSize; };
struct LLNppBufDesc { void *pData; int nBufferSize; };
struct LLNppLabelBatch { uint32_t magic; int nb, w, h, bufsize; LLNppImgDesc *dsrc, *ddst; LLNppBufDesc *dbuf; std::vector<void *> bufs; };
static const uint32_t LL_NLB_MAGIC = 0x4e4c4242;
static void ll_nlb_destroyer(Ptr_t p)
{
  LLNppLabelBatch *b = (LLNppLabelBatch *) p;
  for (void *q : b->bufs) if (q) cudaFree(q);
  if (b->dsrc) cudaFree(b->dsrc);
  if (b->ddst) cudaFree(b->ddst);
  if (b->dbuf) cudaFree(b->dbuf);
  delete b;
}

//! (%cuda-npp-label-batch-new images labels): a batch over the uint8 (h w) GPU images and the int32
//! GPU label arrays of the same shape, one for each.
LL_MOP3_ARGV(cuda_npp_label_batch_new)
{
  ME("make-cuda-npp-label-batch"); LL_ARGV_ARITY(2, 2);
  ll_try {
    typedef int (*bs_t)(int, int *);
    Sexpr_t is = argv[0], ls = argv[1];
    std::vector<LLNppImgDesc> src, dst;
    int w = 0, h = 0;
    for (; is != NIL && ls != NIL; is = lamb.cdr(is, env_exec), ls = lamb.cdr(ls, env_exec)) {
      LLCuArr a, l;
      ll_npp_u8(lamb, lamb.car(is, env_exec), a, me, "each image");
      if (!ll_cu_array(lamb, lamb.car(ls, env_exec), l) || !l.gpu || l.elem != LLPX_I32 || l.rank != 2 || l.dims[1] != a.dims[1] || l.dims[2] != a.dims[2])
        throw lamb.mk_syserror("%s: each label array must be an int32 GPU array of its image's shape", me);
      if (src.empty()) { w = (int) a.dims[2];  h = (int) a.dims[1]; }
      else if (w != (int) a.dims[2] || h != (int) a.dims[1]) throw lamb.mk_syserror("%s: the images must have one shape", me);
      src.push_back(LLNppImgDesc{ a.data, w, LLNppiSize{ w, h } });
      dst.push_back(LLNppImgDesc{ l.data, w * 4, LLNppiSize{ w, h } });
    }
    if (is != NIL || ls != NIL || src.empty()) throw lamb.mk_syserror("%s: as many label arrays as images, at least one", me);
    int nb = (int) src.size(), bufsize = 0;
    if (((bs_t) ll_lib_sym(lamb, ll_npp_if, "nppiCompressMarkerLabelsGetBufferSize_32u_C1R", me))(w * h, &bufsize) != 0)
      throw lamb.mk_syserror("%s: NPP buffer size failed", me);
    LLNppLabelBatch *b = new LLNppLabelBatch{ LL_NLB_MAGIC, nb, w, h, bufsize, nullptr, nullptr, nullptr, std::vector<void *>(nb, nullptr) };
    CPPDeleterPtr deleter = &ll_nlb_destroyer;
    Sexpr_t res = lamb.tcons(Cell::T_CPP_HEAP, (Word_t) deleter, (Word_t) b, env_exec);   //!< owns the buffers from here
    std::vector<LLNppBufDesc> bd(nb);
    for (int i = 0; i < nb; i++) {
      if (cudaMalloc(&b->bufs[i], bufsize ? bufsize : 1) != cudaSuccess) { b->bufs[i] = nullptr;  throw lamb.mk_syserror("%s: cudaMalloc failed", me); }
      bd[i] = LLNppBufDesc{ b->bufs[i], bufsize };
    }
    if (cudaMalloc((void **) &b->dsrc, nb * sizeof(LLNppImgDesc)) != cudaSuccess) { b->dsrc = nullptr;  throw lamb.mk_syserror("%s: cudaMalloc failed", me); }
    if (cudaMalloc((void **) &b->ddst, nb * sizeof(LLNppImgDesc)) != cudaSuccess) { b->ddst = nullptr;  throw lamb.mk_syserror("%s: cudaMalloc failed", me); }
    if (cudaMalloc((void **) &b->dbuf, nb * sizeof(LLNppBufDesc)) != cudaSuccess) { b->dbuf = nullptr;  throw lamb.mk_syserror("%s: cudaMalloc failed", me); }
    if (cudaMemcpy(b->dsrc, src.data(), nb * sizeof(LLNppImgDesc), cudaMemcpyHostToDevice) != cudaSuccess
        || cudaMemcpy(b->ddst, dst.data(), nb * sizeof(LLNppImgDesc), cudaMemcpyHostToDevice) != cudaSuccess
        || cudaMemcpy(b->dbuf, bd.data(), nb * sizeof(LLNppBufDesc), cudaMemcpyHostToDevice) != cudaSuccess)
      throw lamb.mk_syserror("%s: copying the descriptors failed", me);
    return res;
  }
  ll_catch();
}

//! (%cuda-npp-label-batch b maxes): label each image's nonzero 8-way components (union-find), then
//! compress each image's labels to 1..count; maxes, an int32 GPU array of one per image, gets the counts.
LL_MOP3_ARGV(cuda_npp_label_batch)
{
  ME("cuda-npp-label-batch!"); LL_ARGV_ARITY(2, 2);
  (void) env_exec;
  ll_try {
    typedef int (*lab_t)(const LLNppImgDesc *, LLNppImgDesc *, int, LLNppiSize, int, LLNppStreamContext);
    typedef int (*cmp_t)(LLNppImgDesc *, LLNppBufDesc *, unsigned int *, int, LLNppiSize, int, LLNppStreamContext);
    static lab_t lab = nullptr;
    static cmp_t cmp = nullptr;
    if (!lab) { lab = (lab_t) ll_lib_sym(lamb, ll_npp_if, "nppiLabelMarkersUFBatch_8u32u_C1R_Advanced_Ctx", me);
                cmp = (cmp_t) ll_lib_sym(lamb, ll_npp_if, "nppiCompressMarkerLabelsUFBatch_32u_C1IR_Advanced_Ctx", me); }
    Sexpr_t bc = argv[0];
    LLNppLabelBatch *b = bc->type() == Cell::T_CPP_HEAP ? (LLNppLabelBatch *) bc->mustbe_cppobj_t()->prechecked_cppobj_get_ptr() : nullptr;
    if (!b || b->magic != LL_NLB_MAGIC) throw lamb.mk_syserror("%s: not an NPP label batch", me);
    LLCuArr m;
    if (!ll_cu_array(lamb, argv[1], m) || !m.gpu || m.elem != LLPX_I32 || m.nelem != b->nb)
      throw lamb.mk_syserror("%s: maxes must be an int32 GPU array of one element per image", me);
    LLNppiSize sz = { b->w, b->h };
    LLNppStreamContext c = ll_npp_ctx_cur(lamb, me);
    int st = lab(b->dsrc, b->ddst, b->nb, sz, 0 /* nppiNormInf: 8-way */, c);
    if (st == 0) st = cmp(b->ddst, b->dbuf, (unsigned int *) m.data, b->nb, sz, b->bufsize, c);
    if (st != 0) throw lamb.mk_syserror("%s: NPP status %s", me, AC().dec((LL_int32) st));
    ll_gpu_mark_pending();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%cuda-npp-argmax a) -> the index of a largest element of a rank-1 float32 GPU array, by
//! nppiMaxIndx_32f_C1R.
LL_MOP3_ARGV(cuda_npp_argmax)
{
  ME("cuda-npp-argmax"); LL_ARGV_ARITY(1, 1);
  ll_try {
    typedef int (*buf_t)(LLNppiSize, size_t *, LLNppStreamContext);
    typedef int (*fn_t)(const float *, int, LLNppiSize, unsigned char *, float *, int *, int *, LLNppStreamContext);
    static buf_t bfn = nullptr;
    static fn_t fn = nullptr;
    if (!fn) { bfn = (buf_t) ll_lib_sym(lamb, ll_npp_st, "nppiMaxIndxGetBufferHostSize_32f_C1R_Ctx", me);
               fn  = (fn_t)  ll_lib_sym(lamb, ll_npp_st, "nppiMaxIndx_32f_C1R_Ctx", me); }
    LLCuArr a;
    ll_lib_gpu(lamb, argv[0], a, LLPX_F32, 1, me, "the input");
    int n = (int) a.nelem;
    if (n < 1) throw lamb.mk_syserror("%s: empty array", me);
    LLNppiSize sz = { n, 1 };
    size_t nb = 0;
    if (bfn(sz, &nb, ll_npp_ctx(lamb, me)) != 0) throw lamb.mk_syserror("%s: NPP buffer size failed", me);
    static unsigned char *buf = nullptr;              //!< kept between calls, grown as needed
    static size_t cap = 0;
    if (nb + 16 > cap) {
      if (buf) { cudaFree(buf); buf = nullptr; cap = 0; }
      if (cudaMalloc(&buf, nb + 16) != cudaSuccess) { buf = nullptr; throw lamb.mk_syserror("%s: cudaMalloc failed", me); }
      cap = nb + 16;
    }
    float *dmax = (float *) (buf + ((nb + 3) & ~(size_t) 3));
    int *dx = (int *) (dmax + 1), *dy = dx + 1;
    int st = fn((const float *) a.data, n * 4, sz, buf, dmax, dx, dy, ll_npp_ctx(lamb, me));
    int hx[2] = { -1, -1 };
    cudaError_t ce = cudaDeviceSynchronize();
    if (ce == cudaSuccess) ce = cudaMemcpy(hx, dx, sizeof hx, cudaMemcpyDeviceToHost);
    if (st != 0 || ce != cudaSuccess) throw lamb.mk_syserror("%s: NPP status %d", me, st);
    return lamb.mk_integer((LL_int64) hx[0], env_exec);
  }
  ll_catch();
}

//! VPIImageData, pitch-linear, declared from vpi/Image.h for each major version; the sizes are
//! checked against each header's layout.  Only the plane differs: VPI 4 replaced `data` with
//! `offsetBytes` + `pBase`.  @internal [P332] @endinternal
struct LLVpi3Plane { uint64_t pixelType; int32_t width, height, pitchBytes, pad_; void *data; };
struct LLVpi3Pitch { uint64_t format; int32_t numPlanes, pad_; LLVpi3Plane planes[6]; };
struct LLVpi3ImageData { int32_t bufferType, pad_; union { LLVpi3Pitch pitch; void *p; } buffer; };
static_assert(sizeof(LLVpi3ImageData) == 216 && offsetof(LLVpi3Plane, data) == 24 && offsetof(LLVpi3Pitch, planes) == 16,
              "VPI 3 VPIImageData layout");
struct LLVpi4Plane { uint64_t pixelType; int32_t width, height, pitchBytes, pad_; int64_t offsetBytes; void *pBase; };
struct LLVpi4Pitch { uint64_t format; int32_t numPlanes, pad_; LLVpi4Plane planes[6]; };
struct LLVpi4ImageData { int32_t bufferType, pad_; union { LLVpi4Pitch pitch; void *p; } buffer; };
static_assert(sizeof(LLVpi4ImageData) == 264 && offsetof(LLVpi4Plane, offsetBytes) == 24 && offsetof(LLVpi4Plane, pBase) == 32
              && offsetof(LLVpi4Pitch, planes) == 16, "VPI 4 VPIImageData layout");
static const char *const ll_vpi4_lib[] = { "libnvvpi.so.4", "/opt/nvidia/vpi4/lib/aarch64-linux-gnu/libnvvpi.so.4", nullptr };
static const char *const ll_vpi3_lib[] = { "libnvvpi.so.3", "/opt/nvidia/vpi3/lib/aarch64-linux-gnu/libnvvpi.so.3", nullptr };

//! The installed VPI's library list, newest major first; *major says which layout it takes.
static const char *const *ll_vpi_lib(int *major)
{
  static int found = 0;
  if (!found) {
    for (const char *const *l = ll_vpi4_lib; *l && !found; l++) if (dlopen(*l, RTLD_NOW | RTLD_LOCAL)) found = 4;
    if (!found) found = 3;                     //!< absent too: ll_lib_sym then names VPI 3 in its error
  }
  *major = found;
  return found == 4 ? ll_vpi4_lib : ll_vpi3_lib;
}
static const uint64_t LL_VPI_F32 = 0x60000307ffff1001ULL, LL_VPI_CUDA = 1ULL << 1;
enum { LL_VPI_CUDA_PITCH_LINEAR = 2 };

//! (%cuda-vpi-convolve out a w border): out[i j] = sum w[di dj] * a[i+di-ri j+dj-rj], off the edge
//! zero (border 0) or the edge repeated (border 1), by vpiSubmitConvolution on the CUDA backend.
LL_MOP3_ARGV(cuda_vpi_convolve)
{
  ME("cuda-vpi-convolve!"); LL_ARGV_ARITY(4, 4);
  (void) env_exec;
  ll_try {
    typedef int (*wrap_t)(const void *, const void *, uint64_t, void **);
    typedef void (*destroy_t)(void *);
    typedef int (*screate_t)(uint64_t, void **);
    typedef int (*sync_t)(void *);
    typedef int (*conv_t)(void *, uint64_t, void *, void *, const float *, int32_t, int32_t, int);
    static wrap_t wrap = nullptr; static destroy_t idestroy = nullptr; static sync_t ssync = nullptr; static conv_t conv = nullptr;
    static void *stream = nullptr;
    int vmajor = 0;
    const char *const *ll_vpi_libs = ll_vpi_lib(&vmajor);
    if (!conv) {
      wrap     = (wrap_t)    ll_lib_sym(lamb, ll_vpi_libs, "vpiImageCreateWrapper", me);
      idestroy = (destroy_t) ll_lib_sym(lamb, ll_vpi_libs, "vpiImageDestroy", me);
      ssync    = (sync_t)    ll_lib_sym(lamb, ll_vpi_libs, "vpiStreamSync", me);
      screate_t sc = (screate_t) ll_lib_sym(lamb, ll_vpi_libs, "vpiStreamCreate", me);
      conv_t c = (conv_t) ll_lib_sym(lamb, ll_vpi_libs, "vpiSubmitConvolution", me);
      if (sc(LL_VPI_CUDA, &stream) != 0) throw lamb.mk_syserror("%s: vpiStreamCreate failed", me);
      conv = c;
    }
    LLCuArr o, a, w;
    ll_lib_gpu(lamb, argv[0], o, LLPX_F32, 2, me, "out");
    ll_lib_gpu(lamb, argv[1], a, LLPX_F32, 2, me, "the input");
    if (!ll_cu_array(lamb, argv[2], w) || w.elem != LLPX_F32 || w.rank != 2)
      throw lamb.mk_syserror("%s: the weights must be a rank-2 float32 array", me);
    int border = (int) argv[3]->mustbe_int32();
    int h = (int) a.dims[1], wd = (int) a.dims[2], kh = (int) w.dims[1], kw = (int) w.dims[2];
    if (o.dims[1] != h || o.dims[2] != wd) throw lamb.mk_syserror("%s: out must have the input's shape", me);
    if (kh % 2 == 0 || kw % 2 == 0 || kh > 11 || kw > 11) throw lamb.mk_syserror("%s: the weights need odd extents up to 11", me);
    //! Image wrappers are kept, keyed by (data, width, height), the last LL_VPI_NWRAP of them: a
    //! wrapper describes only that memory, so it is valid whenever an array has that address and shape.
    enum { LL_VPI_NWRAP = 8 };
    static struct { void *data; int w, h; void *img; } wc[LL_VPI_NWRAP];
    static int wnext = 0;
    auto image = [&](void *data, void **img) {
      for (auto &e : wc) if (e.img && e.data == data && e.w == wd && e.h == h) { *img = e.img; return 0; }
      LLVpi3ImageData d3; memset(&d3, 0, sizeof d3);
      LLVpi4ImageData d4; memset(&d4, 0, sizeof d4);
      d3.bufferType = d4.bufferType = LL_VPI_CUDA_PITCH_LINEAR;
      d3.buffer.pitch.format = d4.buffer.pitch.format = LL_VPI_F32;
      d3.buffer.pitch.numPlanes = d4.buffer.pitch.numPlanes = 1;
      d3.buffer.pitch.planes[0].width = d4.buffer.pitch.planes[0].width = wd;
      d3.buffer.pitch.planes[0].height = d4.buffer.pitch.planes[0].height = h;
      d3.buffer.pitch.planes[0].pitchBytes = d4.buffer.pitch.planes[0].pitchBytes = wd * 4;
      d3.buffer.pitch.planes[0].data = data;
      d4.buffer.pitch.planes[0].pBase = data;
      int r = wrap(vmajor == 4 ? (const void *) &d4 : (const void *) &d3, nullptr, LL_VPI_CUDA, img);
      if (r == 0) {
        auto &e = wc[wnext]; wnext = (wnext + 1) % LL_VPI_NWRAP;
        if (e.img) idestroy(e.img);
        e.data = data; e.w = wd; e.h = h; e.img = *img;
      }
      return r;
    };
    void *vin = nullptr, *vout = nullptr;
    int st = image(a.data, &vin);
    if (st == 0) st = image(o.data, &vout);
    if (w.dev) throw lamb.mk_syserror("%s: the weights must be a host or managed array, not device memory", me);
    static std::vector<float> rev;                       //!< VPI convolves: reverse w, as for NPP
    rev.resize((size_t) w.nelem);
    for (LL_int64 i = 0; i < w.nelem; i++) rev[(size_t) i] = ((const float *) w.data)[w.nelem - 1 - i];
    if (st == 0) st = conv(stream, LL_VPI_CUDA, vin, vout, rev.data(), kw, kh, border);
    if (st == 0) st = ssync(stream);
    if (st != 0) throw lamb.mk_syserror("%s: VPI status %d", me, st);
    return OBJ_UNDEF;
  }
  ll_catch();
}

//! The image-object VPI bindings below take VPI's declarations from its headers, so they build only
//! where VPI 4's headers are installed; `%cuda-vpi-convolve` above needs no headers.  @internal [P338] @endinternal
#if __has_include(<vpi/VersionDef.h>)
#include <vpi/VersionDef.h>
#endif
#if defined(NV_VPI_VERSION_MAJOR) && NV_VPI_VERSION_MAJOR == 4
#define LL_HAS_VPI 1
#include <vpi/Image.h>
#include <vpi/Stream.h>
#include <vpi/CUDAInterop.h>
#include <vpi/algo/GaussianFilter.h>
#include <vpi/algo/Convolution.h>
#include <vpi/algo/Rescale.h>
#include <vpi/algo/PerspectiveWarp.h>
#include <vpi/algo/Remap.h>
#include <vpi/algo/FFT.h>
#include <vpi/algo/TemplateMatching.h>
#include <vpi/LensDistortionModels.h>
#include <vpi/WarpMap.h>
#include <vpi/Array.h>
#include <vpi/algo/HarrisCorners.h>
#include <vpi/algo/StereoDisparity.h>
#include <vpi/algo/TemporalNoiseReduction.h>
#include <vpi/algo/BackgroundSubtractor.h>
#include <vpi/Pyramid.h>
#include <vpi/algo/GaussianPyramid.h>
#include <vpi/algo/OpticalFlowPyrLK.h>
#include <vpi/algo/ORB.h>
#include <vpi/algo/KLTFeatureTracker.h>
#include <vpi/algo/CropScaler.h>
#include <vpi/algo/DCFTracker.h>
#include <vpi/algo/ConvertImageFormat.h>
#include <vpi/algo/OpticalFlowDense.h>
#else
#define LL_HAS_VPI 0
#endif

#if LL_HAS_VPI
//! VPI, opened on first use; its declarations come from its headers, its code from libnvvpi.
#define LL_VPI(fn) static decltype(&fn) p_##fn = nullptr;  if (!p_##fn) p_##fn = (decltype(&fn)) ll_lib_sym(lamb, ll_vpi4_lib, #fn, me)

//! a VPI status as an error naming VPI's own message
static void ll_vpi_ok(Lamb &lamb, VPIStatus st, const char *me)
{
  if (st == VPI_SUCCESS) return;
  typedef VPIStatus (*msg_t)(char *, int32_t);
  msg_t msg = (msg_t) ll_lib_sym(lamb, ll_vpi4_lib, "vpiGetLastStatusMessage", me);
  char m[VPI_MAX_STATUS_MESSAGE_LENGTH] = "";
  msg(m, sizeof m);
  throw lamb.mk_syserror("%s: VPI: %s", me, m);
}

//! the VPI stream last submitted to, and the drain that waits for it
static VPIStream ll_vpi_cur = nullptr;
static VPIStatus (*ll_vpi_sync)(VPIStream) = nullptr;
static void ll_vpi_drain_now() { ll_vpi_drain = nullptr;  if (ll_vpi_cur && ll_vpi_sync) ll_vpi_sync(ll_vpi_cur); }

//! the VPI stream over the current CUDA stream, made the first time each CUDA stream is used
static VPIStream ll_vpi_stream(Lamb &lamb, const char *me)
{
  LL_VPI(vpiStreamSync);
  ll_vpi_sync = p_vpiStreamSync;
  static CUstream last = (CUstream) -1;
  static VPIStream s = nullptr;
  if (ll_cur_stream != last || !s) {
    if (s && ll_vpi_drain) ll_vpi_drain();      //!< the old stream's work first
    LL_VPI(vpiStreamCreateWrapperCUDA);
    if (!ll_cu_init()) throw lamb.mk_syserror("%s: no CUDA device", me);
    VPIStream ns = nullptr;
    ll_vpi_ok(lamb, p_vpiStreamCreateWrapperCUDA(ll_cur_stream, VPI_BACKEND_CUDA, &ns), me);
    s = ns;  last = ll_cur_stream;       //!< one per stream used; a few at most, kept for the process
  }
  ll_vpi_cur = s;
  return s;
}

//! after a submit: the next wait for the GPU drains VPI first
static void ll_vpi_queued() { ll_vpi_drain = &ll_vpi_drain_now;  ll_gpu_mark_pending(); }

//! A VPI image over a GPU array, which must outlive it.
struct LLVpiImage { uint32_t magic; VPIImage img; int w, h; };
static const uint32_t LL_VPI_MAGIC = 0x56504931;
static void (*ll_vpi_img_destroy)(VPIImage) = nullptr;
static void ll_vpi_img_destroyer(Ptr_t p)
{
  LLVpiImage *v = (LLVpiImage *) p;
  if (v->img && ll_vpi_img_destroy) ll_vpi_img_destroy(v->img);
  delete v;
}
static VPIImage ll_vpi_img(Lamb &lamb, Sexpr_t c, const char *me)
{
  LLVpiImage *v = c->type() == Cell::T_CPP_HEAP ? (LLVpiImage *) c->mustbe_cppobj_t()->prechecked_cppobj_get_ptr() : nullptr;
  if (!v || v->magic != LL_VPI_MAGIC) throw lamb.mk_syserror("%s: not a VPI image", me);
  return v->img;
}

//! (%vpi-image arr [fmt]): a VPI image over a GPU array: uint8 (h w) is U8, (h w 3) RGB8, (h w 4) RGBA8;
//! float32 (h w) is F32, (h w 2) 2F32; int32 (h w) is S32.  fmt 1: a uint8 (h w 2) or (h 2w) array is
//! S16, low byte first; 2: a uint8 (3h/2 w) array is NV12_ER, Y then interleaved UV; 3: a uint8 (h w 3)
//! or (h 3w) array is BGR8; 4: a uint8 (h w 4) or (h 4w) array is RGBA8.
LL_MOP3_ARGV(vpi_image)
{
  ME("make-vpi-image"); LL_ARGV_ARITY(1, 2);
  ll_try {
    LL_VPI(vpiImageCreateWrapper);
    LL_VPI(vpiImageDestroy);
    ll_vpi_img_destroy = p_vpiImageDestroy;
    LLCuArr a;
    if (!ll_cu_array(lamb, argv[0], a) || !a.gpu || a.rank < 2) throw lamb.mk_syserror("%s: expected a GPU array (h w) or (h w c)", me);
    int h = a.rank == 2 ? (int) a.dims[1] : (int) a.dims[0], w = a.rank == 2 ? (int) a.dims[2] : (int) a.dims[1], c = a.rank == 2 ? 1 : (int) a.dims[2];
    LL_int32 code = nargs > 1 ? argv[1]->mustbe_int32() : 0;   //!< 1 S16, 2 NV12_ER, 3 BGR8, 4 RGBA8
    VPIImageFormat fmt = VPI_IMAGE_FORMAT_INVALID;
    int bpp = 0, planes = 1;
    if (code == 1) {
      if (a.elem != LLPX_U8 || !(c == 2 || (c == 1 && w % 2 == 0))) throw lamb.mk_syserror("%s: a signed 16-bit image is a uint8 (h w 2) or (h 2w) array", me);
      if (c == 1) w /= 2;
      fmt = VPI_IMAGE_FORMAT_S16;  bpp = 2;
    }
    else if (code == 2) {
      if (a.elem != LLPX_U8 || c != 1 || h % 3 != 0 || w % 2 != 0) throw lamb.mk_syserror("%s: an NV12 image is a uint8 (3h/2 w) array, w and h even", me);
      h = h * 2 / 3;
      if (h % 2 != 0) throw lamb.mk_syserror("%s: an NV12 image is a uint8 (3h/2 w) array, w and h even", me);
      fmt = VPI_IMAGE_FORMAT_NV12_ER;  bpp = 1;  planes = 2;
    }
    else if (code == 3) {
      if (a.elem != LLPX_U8 || !(c == 3 || (c == 1 && w % 3 == 0))) throw lamb.mk_syserror("%s: a BGR8 image is a uint8 (h w 3) or (h 3w) array", me);
      if (c == 1) w /= 3;
      fmt = VPI_IMAGE_FORMAT_BGR8;  bpp = 3;
    }
    else if (code == 4) {
      if (a.elem != LLPX_U8 || !(c == 4 || (c == 1 && w % 4 == 0))) throw lamb.mk_syserror("%s: an RGBA8 image is a uint8 (h w 4) or (h 4w) array", me);
      if (c == 1) w /= 4;
      fmt = VPI_IMAGE_FORMAT_RGBA8;  bpp = 4;
    }
    else if (a.elem == LLPX_U8 && c == 1) { fmt = VPI_IMAGE_FORMAT_U8;    bpp = 1; }
    else if (a.elem == LLPX_U8 && c == 3) { fmt = VPI_IMAGE_FORMAT_RGB8;  bpp = 3; }
    else if (a.elem == LLPX_U8 && c == 4) { fmt = VPI_IMAGE_FORMAT_RGBA8; bpp = 4; }
    else if (a.elem == LLPX_F32 && c == 1) { fmt = VPI_IMAGE_FORMAT_F32;  bpp = 4; }
    else if (a.elem == LLPX_F32 && c == 2) { fmt = VPI_IMAGE_FORMAT_2F32; bpp = 8; }
    else if (a.elem == LLPX_I32 && c == 1) { fmt = VPI_IMAGE_FORMAT_S32;  bpp = 4; }
    else throw lamb.mk_syserror("%s: no VPI format for this element type and channel count", me);
    VPIImageData d = {};
    d.bufferType = VPI_IMAGE_BUFFER_CUDA_PITCH_LINEAR;
    d.buffer.pitch.format = fmt;
    d.buffer.pitch.numPlanes = 1;
    VPIImagePlanePitchLinear &pl = d.buffer.pitch.planes[0];
    pl.pixelType = VPI_PIXEL_TYPE_DEFAULT;
    pl.width = w;  pl.height = h;  pl.pitchBytes = w * bpp;  pl.offsetBytes = 0;
    pl.pBase = (VPIByte *) a.data;
    if (planes == 2) {                                   //!< NV12: the interleaved UV plane follows Y
      d.buffer.pitch.numPlanes = 2;
      VPIImagePlanePitchLinear &uv = d.buffer.pitch.planes[1];
      uv.pixelType = VPI_PIXEL_TYPE_DEFAULT;
      uv.width = w / 2;  uv.height = h / 2;  uv.pitchBytes = w;  uv.offsetBytes = 0;
      uv.pBase = (VPIByte *) a.data + (size_t) w * h;
    }
    LLVpiImage *v = new LLVpiImage{ LL_VPI_MAGIC, nullptr, w, h };
    CPPDeleterPtr deleter = &ll_vpi_img_destroyer;
    Sexpr_t res = lamb.tcons(Cell::T_CPP_HEAP, (Word_t) deleter, (Word_t) v, env_exec);
    ll_vpi_ok(lamb, p_vpiImageCreateWrapper(&d, nullptr, VPI_BACKEND_CUDA, &v->img), me);
    return res;
  }
  ll_catch();
}

//! (%vpi-gaussian out in kw kh sx sy clamp?): a kw x kh Gaussian filter, sigmas sx and sy, borders
//! clamped or zero.
LL_MOP3_ARGV(vpi_gaussian)
{
  ME("vpi-gaussian!"); LL_ARGV_ARITY(7, 7);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiSubmitGaussianFilter);
    VPIImage out = ll_vpi_img(lamb, argv[0], me), in = ll_vpi_img(lamb, argv[1], me);
    LL_int32 kw = argv[2]->mustbe_int32(), kh = argv[3]->mustbe_int32();
    double sx = argv[4]->coerce_float64(), sy = argv[5]->coerce_float64();
    bool clamp = argv[6] != HASHF;
    ll_vpi_ok(lamb, p_vpiSubmitGaussianFilter(ll_vpi_stream(lamb, me), VPI_BACKEND_CUDA, in, out, kw, kh, (float) sx, (float) sy,
                                              clamp ? VPI_BORDER_CLAMP : VPI_BORDER_ZERO), me);
    ll_vpi_queued();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%vpi-convolve out in k clamp?): out[i j] = sum k[di dj] * in[i+di-ri j+dj-rj], k a float32 (kh kw)
//! host array, as `%cuda-vpi-convolve` reads its weights.
LL_MOP3_ARGV(vpi_convolve)
{
  ME("vpi-convolve!"); LL_ARGV_ARITY(4, 4);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiSubmitConvolution);
    VPIImage out = ll_vpi_img(lamb, argv[0], me), in = ll_vpi_img(lamb, argv[1], me);
    LLCuArr k;
    if (!ll_cu_array(lamb, argv[2], k) || k.dev || k.elem != LLPX_F32 || k.rank != 2)
      throw lamb.mk_syserror("%s: the kernel must be a float32 (h w) host array", me);
    bool clamp = argv[3] != HASHF;
    static std::vector<float> rev;                       //!< VPI convolves: reverse k
    rev.resize((size_t) k.nelem);
    for (LL_int64 i = 0; i < k.nelem; i++) rev[(size_t) i] = ((const float *) k.data)[k.nelem - 1 - i];
    ll_vpi_ok(lamb, p_vpiSubmitConvolution(ll_vpi_stream(lamb, me), VPI_BACKEND_CUDA, in, out, rev.data(), (int32_t) k.dims[2],
                                           (int32_t) k.dims[1], clamp ? VPI_BORDER_CLAMP : VPI_BORDER_ZERO), me);
    ll_vpi_queued();
    return OBJ_VOID;
  }
  ll_catch();
}

//! A VPI payload: an algorithm's state, made for one size.  `kind` names the algorithm it serves.
struct LLVpiPayload { uint32_t magic; int kind; VPIPayload p; int w, h; VPIArray a1 = nullptr, a2 = nullptr, a3 = nullptr;
                     VPIPyramid y1 = nullptr, y2 = nullptr;  VPIArray a4 = nullptr;  VPIPayload p2 = nullptr;
                     VPIImage im[6] = {};  VPIStream s = nullptr;  int n = 0, ps = 0; };
static const uint32_t LL_VPIP_MAGIC = 0x56504950;
enum { LL_VPIP_REMAP = 1, LL_VPIP_FFT, LL_VPIP_TM, LL_VPIP_HARRIS, LL_VPIP_STEREO, LL_VPIP_TNR, LL_VPIP_BGSUB, LL_VPIP_LK, LL_VPIP_ORB, LL_VPIP_KLT, LL_VPIP_DCF, LL_VPIP_OFD };
static void (*ll_vpi_pyramid_destroy)(VPIPyramid) = nullptr;
static void (*ll_vpi_payload_destroy)(VPIPayload) = nullptr;
static void (*ll_vpi_array_destroy)(VPIArray) = nullptr;
static void (*ll_vpi_stream_destroy)(VPIStream) = nullptr;
static void ll_vpi_payload_destroyer(Ptr_t p)
{
  LLVpiPayload *v = (LLVpiPayload *) p;
  if (v->p && ll_vpi_payload_destroy) ll_vpi_payload_destroy(v->p);
  if (v->p2 && ll_vpi_payload_destroy) ll_vpi_payload_destroy(v->p2);
  if (v->a4 && ll_vpi_array_destroy) ll_vpi_array_destroy(v->a4);
  for (VPIImage i : v->im) if (i && ll_vpi_img_destroy) ll_vpi_img_destroy(i);
  if (v->s && ll_vpi_stream_destroy) ll_vpi_stream_destroy(v->s);
  if (ll_vpi_array_destroy) { if (v->a1) ll_vpi_array_destroy(v->a1);  if (v->a2) ll_vpi_array_destroy(v->a2);  if (v->a3) ll_vpi_array_destroy(v->a3); }
  if (ll_vpi_pyramid_destroy) { if (v->y1) ll_vpi_pyramid_destroy(v->y1);  if (v->y2) ll_vpi_pyramid_destroy(v->y2); }
  delete v;
}
static Sexpr_t ll_vpi_payload_cell(Lamb &lamb, int kind, int w, int h, LLVpiPayload **out, Sexpr_t env_exec, const char *me)
{
  LL_VPI(vpiPayloadDestroy);
  ll_vpi_payload_destroy = p_vpiPayloadDestroy;
  LLVpiPayload *v = new LLVpiPayload{ LL_VPIP_MAGIC, kind, nullptr, w, h };
  CPPDeleterPtr deleter = &ll_vpi_payload_destroyer;
  *out = v;
  return lamb.tcons(Cell::T_CPP_HEAP, (Word_t) deleter, (Word_t) v, env_exec);
}
static LLVpiPayload *ll_vpi_payload(Lamb &lamb, Sexpr_t c, int kind, const char *me)
{
  LLVpiPayload *v = c->type() == Cell::T_CPP_HEAP ? (LLVpiPayload *) c->mustbe_cppobj_t()->prechecked_cppobj_get_ptr() : nullptr;
  if (!v || v->magic != LL_VPIP_MAGIC || v->kind != kind) throw lamb.mk_syserror("%s: not the VPI payload this takes", me);
  return v;
}
static VPIInterpolationType ll_vpi_interp(Sexpr_t c) { return c != HASHF ? VPI_INTERP_LINEAR : VPI_INTERP_NEAREST; }
static VPIBorderExtension ll_vpi_border(Sexpr_t c) { return c != HASHF ? VPI_BORDER_CLAMP : VPI_BORDER_ZERO; }

//! (%vpi-rescale out in linear? clamp?): resize in to out's size.
LL_MOP3_ARGV(vpi_rescale)
{
  ME("vpi-rescale!"); LL_ARGV_ARITY(4, 4);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiSubmitRescale);
    VPIImage out = ll_vpi_img(lamb, argv[0], me), in = ll_vpi_img(lamb, argv[1], me);
    ll_vpi_ok(lamb, p_vpiSubmitRescale(ll_vpi_stream(lamb, me), VPI_BACKEND_CUDA, in, out, ll_vpi_interp(argv[2]),
                                       ll_vpi_border(argv[3]), 0), me);
    ll_vpi_queued();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%vpi-perspective-warp out in h linear? clamp?): out(x) = in(H^-1 x), h the 9 entries of H by rows.
LL_MOP3_ARGV(vpi_perspwarp)
{
  ME("vpi-perspective-warp!"); LL_ARGV_ARITY(5, 5);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiSubmitPerspectiveWarp);
    VPIImage out = ll_vpi_img(lamb, argv[0], me), in = ll_vpi_img(lamb, argv[1], me);
    VPIPerspectiveTransform xf;
    Sexpr_t l = argv[2];
    for (int i = 0; i < 9; i++, l = lamb.cdr(l, env_exec)) {
      if (l == NIL) throw lamb.mk_syserror("%s: the transform needs 9 numbers", me);
      xf[i / 3][i % 3] = (float) lamb.car_coerce_float64(l);
    }
    ll_vpi_ok(lamb, p_vpiSubmitPerspectiveWarp(ll_vpi_stream(lamb, me), VPI_BACKEND_CUDA, in, xf, out, nullptr, ll_vpi_interp(argv[3]),
                                               ll_vpi_border(argv[4]), 0), me);
    ll_vpi_queued();
    return OBJ_VOID;
  }
  ll_catch();
}

//! a float32 (h w 2) host array, the shape of a dense warp map
static void ll_vpi_map_arr(Lamb &lamb, Sexpr_t c, LLCuArr &m, const char *me)
{
  if (!ll_cu_array(lamb, c, m) || m.dev || m.elem != LLPX_F32 || m.rank != 3 || m.dims[2] != 2)
    throw lamb.mk_syserror("%s: the map must be a float32 (h w 2) host array", me);
}
//! a dense VPI warp map, one point per pixel, its points allocated
static void ll_vpi_dense_map(Lamb &lamb, VPIWarpMap &map, int w, int h, const char *me)
{
  LL_VPI(vpiWarpMapAllocData);
  map = {};
  map.grid.numHorizRegions = 1;  map.grid.numVertRegions = 1;
  map.grid.regionWidth[0] = (int16_t) w;  map.grid.regionHeight[0] = (int16_t) h;
  map.grid.horizInterval[0] = 1;  map.grid.vertInterval[0] = 1;
  ll_vpi_ok(lamb, p_vpiWarpMapAllocData(&map), me);
  if (map.numHorizPoints < w || map.numVertPoints < h) throw lamb.mk_syserror("%s: VPI made a warp map smaller than the image", me);
}

//! (%vpi-fisheye-map map f-in f-out): fill map, a float32 (h w 2) host array, with the source
//! position of each pixel of a pinhole view (focal length f-out, centred) of an equidistant fisheye
//! image (focal length f-in, centred, no distortion terms), as vpiWarpMapGenerateFromFisheyeLensDistortionModel.
LL_MOP3_ARGV(vpi_fisheye_map)
{
  ME("vpi-fisheye-map!"); LL_ARGV_ARITY(3, 3);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiWarpMapGenerateFromFisheyeLensDistortionModel);
    LL_VPI(vpiWarpMapFreeData);
    LLCuArr m;
    ll_vpi_map_arr(lamb, argv[0], m, me);
    int h = (int) m.dims[0], w = (int) m.dims[1];
    float fi = (float) argv[1]->coerce_float64(), fo = (float) argv[2]->coerce_float64();
    VPIWarpMap map;
    ll_vpi_dense_map(lamb, map, w, h, me);
    VPICameraIntrinsic kin = { { fi, 0, w / 2.0f }, { 0, fi, h / 2.0f } };
    VPICameraIntrinsic kout = { { fo, 0, w / 2.0f }, { 0, fo, h / 2.0f } };
    VPICameraExtrinsic X = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 } };
    VPIFisheyeLensDistortionModel dm = {};
    dm.mapping = VPI_FISHEYE_EQUIDISTANT;
    VPIStatus st = p_vpiWarpMapGenerateFromFisheyeLensDistortionModel(kin, X, kout, &dm, &map);
    if (st == VPI_SUCCESS)
      for (int y = 0; y < h; y++) memcpy((float *) m.data + (size_t) y * w * 2, (const char *) map.keypoints + (size_t) y * map.pitchBytes, (size_t) w * 8);
    p_vpiWarpMapFreeData(&map);
    ll_vpi_ok(lamb, st, me);
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%vpi-remap-make map): a remap payload from map, a float32 (h w 2) host array of source positions.
LL_MOP3_ARGV(vpi_remap_make)
{
  ME("make-vpi-remap"); LL_ARGV_ARITY(1, 1);
  ll_try {
    LL_VPI(vpiCreateRemap);
    LL_VPI(vpiWarpMapFreeData);
    LLCuArr m;
    ll_vpi_map_arr(lamb, argv[0], m, me);
    int h = (int) m.dims[0], w = (int) m.dims[1];
    LLVpiPayload *v;
    Sexpr_t res = ll_vpi_payload_cell(lamb, LL_VPIP_REMAP, w, h, &v, env_exec, me);
    VPIWarpMap map;
    ll_vpi_dense_map(lamb, map, w, h, me);
    for (int y = 0; y < h; y++) memcpy((char *) map.keypoints + (size_t) y * map.pitchBytes, (const float *) m.data + (size_t) y * w * 2, (size_t) w * 8);
    VPIStatus st = p_vpiCreateRemap(VPI_BACKEND_CUDA, &map, &v->p);
    p_vpiWarpMapFreeData(&map);
    ll_vpi_ok(lamb, st, me);
    return res;
  }
  ll_catch();
}

//! (%vpi-remap out in payload linear? clamp?): out(x) = in(map(x)).
LL_MOP3_ARGV(vpi_remap)
{
  ME("vpi-remap!"); LL_ARGV_ARITY(5, 5);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiSubmitRemap);
    VPIImage out = ll_vpi_img(lamb, argv[0], me), in = ll_vpi_img(lamb, argv[1], me);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[2], LL_VPIP_REMAP, me);
    ll_vpi_ok(lamb, p_vpiSubmitRemap(ll_vpi_stream(lamb, me), VPI_BACKEND_CUDA, v->p, in, out, ll_vpi_interp(argv[3]), ll_vpi_border(argv[4]), 0), me);
    ll_vpi_queued();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%vpi-fft-make w h): a payload for the forward FFT of a float32 w x h image to its (w/2+1) x h
//! complex (2F32) spectrum.
LL_MOP3_ARGV(vpi_fft_make)
{
  ME("make-vpi-fft"); LL_ARGV_ARITY(2, 2);
  ll_try {
    LL_VPI(vpiCreateFFT);
    LL_int32 w = argv[0]->mustbe_int32(), h = argv[1]->mustbe_int32();
    LLVpiPayload *v;
    Sexpr_t res = ll_vpi_payload_cell(lamb, LL_VPIP_FFT, w, h, &v, env_exec, me);
    ll_vpi_ok(lamb, p_vpiCreateFFT(VPI_BACKEND_CUDA, w, h, VPI_IMAGE_FORMAT_F32, VPI_IMAGE_FORMAT_2F32, &v->p), me);
    return res;
  }
  ll_catch();
}

//! (%vpi-fft out in payload)
LL_MOP3_ARGV(vpi_fft)
{
  ME("vpi-fft!"); LL_ARGV_ARITY(3, 3);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiSubmitFFT);
    VPIImage out = ll_vpi_img(lamb, argv[0], me), in = ll_vpi_img(lamb, argv[1], me);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[2], LL_VPIP_FFT, me);
    ll_vpi_ok(lamb, p_vpiSubmitFFT(ll_vpi_stream(lamb, me), VPI_BACKEND_CUDA, v->p, in, out, 0), me);
    ll_vpi_queued();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%vpi-tm-make w h templ): a template-matching payload for a w x h uint8 source, its template the
//! uint8 VPI image templ.
LL_MOP3_ARGV(vpi_tm_make)
{
  ME("make-vpi-template-matching"); LL_ARGV_ARITY(3, 3);
  ll_try {
    LL_VPI(vpiCreateTemplateMatching);
    LL_VPI(vpiTemplateMatchingSetTemplateImage);
    LL_int32 w = argv[0]->mustbe_int32(), h = argv[1]->mustbe_int32();
    VPIImage t = ll_vpi_img(lamb, argv[2], me);
    LLVpiPayload *v;
    Sexpr_t res = ll_vpi_payload_cell(lamb, LL_VPIP_TM, w, h, &v, env_exec, me);
    ll_vpi_ok(lamb, p_vpiCreateTemplateMatching(VPI_BACKEND_CUDA, w, h, &v->p), me);
    ll_vpi_ok(lamb, p_vpiTemplateMatchingSetTemplateImage(ll_vpi_stream(lamb, me), VPI_BACKEND_CUDA, v->p, t, nullptr), me);
    ll_vpi_queued();
    return res;
  }
  ll_catch();
}

//! (%vpi-tm out in payload): out = the normalized cross-correlation of the template at each position
//! of in, a float32 (h-th+1 w-tw+1) image.
LL_MOP3_ARGV(vpi_tm)
{
  ME("vpi-template-match!"); LL_ARGV_ARITY(3, 3);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiTemplateMatchingSetSourceImage);
    LL_VPI(vpiSubmitTemplateMatching);
    VPIImage out = ll_vpi_img(lamb, argv[0], me), in = ll_vpi_img(lamb, argv[1], me);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[2], LL_VPIP_TM, me);
    VPIStream s = ll_vpi_stream(lamb, me);
    ll_vpi_ok(lamb, p_vpiTemplateMatchingSetSourceImage(s, VPI_BACKEND_CUDA, v->p, in), me);
    ll_vpi_ok(lamb, p_vpiSubmitTemplateMatching(s, VPI_BACKEND_CUDA, v->p, out, VPI_TEMPLATE_MATCHING_NCC), me);
    ll_vpi_queued();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%vpi-harris-make w h capacity): a Harris corner detector for a w x h S16 image, keeping up to
//! capacity corners.
LL_MOP3_ARGV(vpi_harris_make)
{
  ME("make-vpi-harris"); LL_ARGV_ARITY(3, 3);
  ll_try {
    LL_VPI(vpiCreateHarrisCornerDetector);
    LL_VPI(vpiArrayCreate);
    LL_VPI(vpiArrayDestroy);
    ll_vpi_array_destroy = p_vpiArrayDestroy;
    LL_int32 w = argv[0]->mustbe_int32(), h = argv[1]->mustbe_int32(), cap = argv[2]->mustbe_int32();
    if (cap < 1) throw lamb.mk_syserror("%s: the capacity must be positive", me);
    LLVpiPayload *v;
    Sexpr_t res = ll_vpi_payload_cell(lamb, LL_VPIP_HARRIS, w, h, &v, env_exec, me);
    ll_vpi_ok(lamb, p_vpiArrayCreate(cap, VPI_ARRAY_TYPE_KEYPOINT_F32, 0, &v->a1), me);
    ll_vpi_ok(lamb, p_vpiArrayCreate(cap, VPI_ARRAY_TYPE_U32, 0, &v->a2), me);
    ll_vpi_ok(lamb, p_vpiCreateHarrisCornerDetector(VPI_BACKEND_CUDA, w, h, &v->p), me);
    return res;
  }
  ll_catch();
}

//! (%vpi-harris d in strength sensitivity nms-distance gradient block): find corners of in.
LL_MOP3_ARGV(vpi_harris)
{
  ME("vpi-harris!"); LL_ARGV_ARITY(7, 7);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiSubmitHarrisCornerDetector);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[0], LL_VPIP_HARRIS, me);
    VPIImage in = ll_vpi_img(lamb, argv[1], me);
    VPIHarrisCornerDetectorParams prm;
    prm.strengthThresh = (float) argv[2]->coerce_float64();
    prm.sensitivity = (float) argv[3]->coerce_float64();
    prm.minNMSDistance = (float) argv[4]->coerce_float64();
    prm.gradientSize = argv[5]->mustbe_int32();
    prm.blockSize = argv[6]->mustbe_int32();
    ll_vpi_ok(lamb, p_vpiSubmitHarrisCornerDetector(ll_vpi_stream(lamb, me), VPI_BACKEND_CUDA, v->p, in, v->a1, v->a2, &prm), me);
    ll_vpi_queued();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%vpi-harris-corners d out): the corners the last vpi-harris! found, as (x, y) rows of out, a
//! float32 (k 2) host array; returns how many were found, which may exceed k.
LL_MOP3_ARGV(vpi_harris_corners)
{
  ME("vpi-harris-corners!"); LL_ARGV_ARITY(2, 2);
  ll_try {
    LL_VPI(vpiArrayLockData);
    LL_VPI(vpiArrayUnlock);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[0], LL_VPIP_HARRIS, me);
    LLCuArr o;
    if (!ll_cu_array(lamb, argv[1], o) || o.dev || o.elem != LLPX_F32 || o.rank != 2 || o.dims[2] != 2)
      throw lamb.mk_syserror("%s: out must be a float32 (k 2) host array", me);
    if (ll_vpi_drain) ll_vpi_drain();
    VPIArrayData d;
    ll_vpi_ok(lamb, p_vpiArrayLockData(v->a1, VPI_LOCK_READ, VPI_ARRAY_BUFFER_HOST_AOS, &d), me);
    int n = *d.buffer.aos.sizePointer, k = (int) o.dims[1];
    for (int i = 0; i < n && i < k; i++) {
      const VPIKeypointF32 *q = (const VPIKeypointF32 *) ((const char *) d.buffer.aos.data + (size_t) i * d.buffer.aos.strideBytes);
      ((float *) o.data)[2 * i] = q->x;  ((float *) o.data)[2 * i + 1] = q->y;
    }
    p_vpiArrayUnlock(v->a1);
    return lamb.mk_integer((LL_int64) n, env_exec);
  }
  ll_catch();
}

//! (%vpi-stereo-make w h max-disparity): a semi-global stereo estimator for w x h U8 pairs.
LL_MOP3_ARGV(vpi_stereo_make)
{
  ME("make-vpi-stereo"); LL_ARGV_ARITY(3, 3);
  ll_try {
    LL_VPI(vpiInitStereoDisparityEstimatorCreationParams);
    LL_VPI(vpiCreateStereoDisparityEstimator);
    LL_int32 w = argv[0]->mustbe_int32(), h = argv[1]->mustbe_int32(), md = argv[2]->mustbe_int32();
    LLVpiPayload *v;
    Sexpr_t res = ll_vpi_payload_cell(lamb, LL_VPIP_STEREO, w, h, &v, env_exec, me);
    VPIStereoDisparityEstimatorCreationParams cp;
    ll_vpi_ok(lamb, p_vpiInitStereoDisparityEstimatorCreationParams(&cp), me);
    cp.maxDisparity = md;
    ll_vpi_ok(lamb, p_vpiCreateStereoDisparityEstimator(VPI_BACKEND_CUDA, w, h, VPI_IMAGE_FORMAT_U8, &cp, &v->p), me);
    return res;
  }
  ll_catch();
}

//! (%vpi-stereo e left right disparity max-disparity): disparity, an S16 image, in Q10.5 pixels.
LL_MOP3_ARGV(vpi_stereo)
{
  ME("vpi-stereo-disparity!"); LL_ARGV_ARITY(5, 5);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiInitStereoDisparityEstimatorParams);
    LL_VPI(vpiSubmitStereoDisparityEstimator);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[0], LL_VPIP_STEREO, me);
    VPIImage l = ll_vpi_img(lamb, argv[1], me), r = ll_vpi_img(lamb, argv[2], me);
    VPIImage d = ll_vpi_img(lamb, argv[3], me);
    VPIStereoDisparityEstimatorParams sp;
    ll_vpi_ok(lamb, p_vpiInitStereoDisparityEstimatorParams(&sp), me);
    sp.maxDisparity = argv[4]->mustbe_int32();
    ll_vpi_ok(lamb, p_vpiSubmitStereoDisparityEstimator(ll_vpi_stream(lamb, me), VPI_BACKEND_CUDA, v->p, l, r, d, nullptr, &sp), me);
    ll_vpi_queued();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%vpi-tnr-make w h): temporal noise reduction of w x h NV12 frames, VPI's default version.
LL_MOP3_ARGV(vpi_tnr_make)
{
  ME("make-vpi-tnr"); LL_ARGV_ARITY(2, 2);
  ll_try {
    LL_VPI(vpiCreateTemporalNoiseReduction);
    LL_int32 w = argv[0]->mustbe_int32(), h = argv[1]->mustbe_int32();
    LLVpiPayload *v;
    Sexpr_t res = ll_vpi_payload_cell(lamb, LL_VPIP_TNR, w, h, &v, env_exec, me);
    ll_vpi_ok(lamb, p_vpiCreateTemporalNoiseReduction(VPI_BACKEND_CUDA, w, h, VPI_IMAGE_FORMAT_NV12_ER, VPI_TNR_DEFAULT, &v->p), me);
    return res;
  }
  ll_catch();
}

//! (%vpi-tnr t prev in out): out = in denoised against prev, the previous output (#f for the first).
LL_MOP3_ARGV(vpi_tnr)
{
  ME("vpi-tnr!"); LL_ARGV_ARITY(4, 4);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiInitTemporalNoiseReductionParams);
    LL_VPI(vpiSubmitTemporalNoiseReduction);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[0], LL_VPIP_TNR, me);
    Sexpr_t pc = argv[1];
    VPIImage prev = pc == HASHF ? nullptr : ll_vpi_img(lamb, pc, me);
    VPIImage in = ll_vpi_img(lamb, argv[2], me), out = ll_vpi_img(lamb, argv[3], me);
    static VPITNRParams prm;
    static bool init = false;
    if (!init) { ll_vpi_ok(lamb, p_vpiInitTemporalNoiseReductionParams(&prm), me);  init = true; }
    ll_vpi_ok(lamb, p_vpiSubmitTemporalNoiseReduction(ll_vpi_stream(lamb, me), VPI_BACKEND_CUDA, v->p, prev, in, out, &prm), me);
    ll_vpi_queued();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%vpi-bgsub-make w h): a background subtractor for w x h BGR8 frames.
LL_MOP3_ARGV(vpi_bgsub_make)
{
  ME("make-vpi-background-subtractor"); LL_ARGV_ARITY(2, 2);
  ll_try {
    LL_VPI(vpiCreateBackgroundSubtractor);
    LL_int32 w = argv[0]->mustbe_int32(), h = argv[1]->mustbe_int32();
    LLVpiPayload *v;
    Sexpr_t res = ll_vpi_payload_cell(lamb, LL_VPIP_BGSUB, w, h, &v, env_exec, me);
    ll_vpi_ok(lamb, p_vpiCreateBackgroundSubtractor(VPI_BACKEND_CUDA, w, h, VPI_IMAGE_FORMAT_BGR8, &v->p), me);
    return res;
  }
  ll_catch();
}

//! (%vpi-bgsub b in mask bg): learn from in; mask (U8) is its foreground, bg (BGR8) the background.
LL_MOP3_ARGV(vpi_bgsub)
{
  ME("vpi-background-subtract!"); LL_ARGV_ARITY(4, 4);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiInitBackgroundSubtractorParams);
    LL_VPI(vpiSubmitBackgroundSubtractor);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[0], LL_VPIP_BGSUB, me);
    VPIImage in = ll_vpi_img(lamb, argv[1], me), m = ll_vpi_img(lamb, argv[2], me), bg = ll_vpi_img(lamb, argv[3], me);
    static VPIBackgroundSubtractorParams prm;
    static bool init = false;
    if (!init) { ll_vpi_ok(lamb, p_vpiInitBackgroundSubtractorParams(&prm), me);  init = true; }
    ll_vpi_ok(lamb, p_vpiSubmitBackgroundSubtractor(ll_vpi_stream(lamb, me), VPI_BACKEND_CUDA, v->p, in, m, bg, &prm), me);
    ll_vpi_queued();
    return OBJ_VOID;
  }
  ll_catch();
}

//! the destroyers a payload holding arrays and pyramids needs, found once
static void ll_vpi_holders(Lamb &lamb, const char *me)
{
  LL_VPI(vpiArrayDestroy);
  LL_VPI(vpiPyramidDestroy);
  ll_vpi_array_destroy = p_vpiArrayDestroy;
  ll_vpi_pyramid_destroy = p_vpiPyramidDestroy;
}

//! (%vpi-lk-make w h levels npoints): pyramidal Lucas-Kanade tracking of up to npoints points between
//! w x h U8 frames, Gaussian pyramids of the given levels, scale 0.5.
LL_MOP3_ARGV(vpi_lk_make)
{
  ME("make-vpi-optflow-lk"); LL_ARGV_ARITY(4, 4);
  ll_try {
    LL_VPI(vpiCreateOpticalFlowPyrLK);
    LL_VPI(vpiPyramidCreate);
    LL_VPI(vpiArrayCreate);
    ll_vpi_holders(lamb, me);
    LL_int32 w = argv[0]->mustbe_int32(), h = argv[1]->mustbe_int32(), lv = argv[2]->mustbe_int32();
    LL_int32 np = argv[3]->mustbe_int32();
    LLVpiPayload *v;
    Sexpr_t res = ll_vpi_payload_cell(lamb, LL_VPIP_LK, w, h, &v, env_exec, me);
    ll_vpi_ok(lamb, p_vpiPyramidCreate(w, h, VPI_IMAGE_FORMAT_U8, lv, 0.5f, 0, &v->y1), me);
    ll_vpi_ok(lamb, p_vpiPyramidCreate(w, h, VPI_IMAGE_FORMAT_U8, lv, 0.5f, 0, &v->y2), me);
    ll_vpi_ok(lamb, p_vpiArrayCreate(np, VPI_ARRAY_TYPE_KEYPOINT_F32, 0, &v->a1), me);
    ll_vpi_ok(lamb, p_vpiArrayCreate(np, VPI_ARRAY_TYPE_KEYPOINT_F32, 0, &v->a2), me);
    ll_vpi_ok(lamb, p_vpiArrayCreate(np, VPI_ARRAY_TYPE_U8, 0, &v->a3), me);
    ll_vpi_ok(lamb, p_vpiCreateOpticalFlowPyrLK(VPI_BACKEND_CUDA, w, h, VPI_IMAGE_FORMAT_U8, lv, 0.5f, &v->p), me);
    return res;
  }
  ll_catch();
}

//! (%vpi-lk-points lk pts): the points to track, the (x y) rows of pts, a float32 (k 2) host array.
LL_MOP3_ARGV(vpi_lk_points)
{
  ME("vpi-optflow-lk-points!"); LL_ARGV_ARITY(2, 2);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiArrayLockData);
    LL_VPI(vpiArrayUnlock);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[0], LL_VPIP_LK, me);
    LLCuArr a;
    if (!ll_cu_array(lamb, argv[1], a) || a.dev || a.elem != LLPX_F32 || a.rank != 2 || a.dims[2] != 2)
      throw lamb.mk_syserror("%s: the points must be a float32 (k 2) host array", me);
    if (ll_vpi_drain) ll_vpi_drain();
    VPIArrayData d;
    ll_vpi_ok(lamb, p_vpiArrayLockData(v->a1, VPI_LOCK_WRITE, VPI_ARRAY_BUFFER_HOST_AOS, &d), me);
    int k = (int) a.dims[1];
    if (k > d.buffer.aos.capacity) { p_vpiArrayUnlock(v->a1);  throw lamb.mk_syserror("%s: more points than the tracker was made for", me); }
    for (int i = 0; i < k; i++) {
      VPIKeypointF32 *q = (VPIKeypointF32 *) ((char *) d.buffer.aos.data + (size_t) i * d.buffer.aos.strideBytes);
      q->x = ((const float *) a.data)[2 * i];  q->y = ((const float *) a.data)[2 * i + 1];
    }
    *d.buffer.aos.sizePointer = k;
    p_vpiArrayUnlock(v->a1);
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%vpi-lk-frame lk img prev?): img's Gaussian pyramid becomes the previous frame's (prev?), or the
//! current frame's, after which the points are tracked from the previous frame into it.
LL_MOP3_ARGV(vpi_lk_frame)
{
  ME("vpi-optflow-lk!"); LL_ARGV_ARITY(3, 3);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiSubmitGaussianPyramidGenerator);
    LL_VPI(vpiSubmitOpticalFlowPyrLK);
    LL_VPI(vpiInitOpticalFlowPyrLKParams);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[0], LL_VPIP_LK, me);
    VPIImage img = ll_vpi_img(lamb, argv[1], me);
    bool prev = argv[2] != HASHF;
    VPIStream s = ll_vpi_stream(lamb, me);
    static VPIOpticalFlowPyrLKParams prm;
    static bool init = false;
    if (!init) { ll_vpi_ok(lamb, p_vpiInitOpticalFlowPyrLKParams(VPI_BACKEND_CUDA, &prm), me);  init = true; }
    ll_vpi_ok(lamb, p_vpiSubmitGaussianPyramidGenerator(s, VPI_BACKEND_CUDA, img, prev ? v->y1 : v->y2, VPI_BORDER_CLAMP), me);
    if (!prev) ll_vpi_ok(lamb, p_vpiSubmitOpticalFlowPyrLK(s, VPI_BACKEND_CUDA, v->p, v->y1, v->y2, v->a1, v->a2, v->a3, &prm), me);
    ll_vpi_queued();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%vpi-lk-result lk out status): the tracked points into out, a float32 (k 2) host array, and their
//! status into status, a uint8 (k) host array (0 tracked); returns how many points there are.
LL_MOP3_ARGV(vpi_lk_result)
{
  ME("vpi-optflow-lk-result!"); LL_ARGV_ARITY(3, 3);
  ll_try {
    LL_VPI(vpiArrayLockData);
    LL_VPI(vpiArrayUnlock);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[0], LL_VPIP_LK, me);
    LLCuArr o, st;
    if (!ll_cu_array(lamb, argv[1], o) || o.dev || o.elem != LLPX_F32 || o.rank != 2 || o.dims[2] != 2)
      throw lamb.mk_syserror("%s: out must be a float32 (k 2) host array", me);
    if (!ll_cu_array(lamb, argv[2], st) || st.dev || st.elem != LLPX_U8 || st.rank != 1)
      throw lamb.mk_syserror("%s: status must be a uint8 (k) host array", me);
    if (ll_vpi_drain) ll_vpi_drain();
    VPIArrayData d;
    ll_vpi_ok(lamb, p_vpiArrayLockData(v->a2, VPI_LOCK_READ, VPI_ARRAY_BUFFER_HOST_AOS, &d), me);
    int n = *d.buffer.aos.sizePointer;
    for (int i = 0; i < n && i < (int) o.dims[1]; i++) {
      const VPIKeypointF32 *q = (const VPIKeypointF32 *) ((const char *) d.buffer.aos.data + (size_t) i * d.buffer.aos.strideBytes);
      ((float *) o.data)[2 * i] = q->x;  ((float *) o.data)[2 * i + 1] = q->y;
    }
    p_vpiArrayUnlock(v->a2);
    ll_vpi_ok(lamb, p_vpiArrayLockData(v->a3, VPI_LOCK_READ, VPI_ARRAY_BUFFER_HOST_AOS, &d), me);
    for (int i = 0; i < n && i < (int) st.dims[2]; i++) ((uint8_t *) st.data)[i] = ((const uint8_t *) d.buffer.aos.data)[(size_t) i * d.buffer.aos.strideBytes];
    p_vpiArrayUnlock(v->a3);
    return lamb.mk_integer((LL_int64) n, env_exec);
  }
  ll_catch();
}

//! (%vpi-orb-make w h): an ORB detector for w x h U8 images, VPI's default parameters, its Gaussian
//! pyramid of as many levels as those name.
LL_MOP3_ARGV(vpi_orb_make)
{
  ME("make-vpi-orb"); LL_ARGV_ARITY(2, 2);
  ll_try {
    LL_VPI(vpiInitORBParams);
    LL_VPI(vpiCreateORBFeatureDetector);
    LL_VPI(vpiPyramidCreate);
    LL_VPI(vpiArrayCreate);
    ll_vpi_holders(lamb, me);
    LL_int32 w = argv[0]->mustbe_int32(), h = argv[1]->mustbe_int32();
    VPIORBParams prm;
    ll_vpi_ok(lamb, p_vpiInitORBParams(&prm), me);
    int cap = prm.maxFeaturesPerLevel * prm.maxPyramidLevels;
    LLVpiPayload *v;
    Sexpr_t res = ll_vpi_payload_cell(lamb, LL_VPIP_ORB, w, h, &v, env_exec, me);
    ll_vpi_ok(lamb, p_vpiPyramidCreate(w, h, VPI_IMAGE_FORMAT_U8, prm.maxPyramidLevels, 0.5f, 0, &v->y1), me);
    ll_vpi_ok(lamb, p_vpiArrayCreate(cap, VPI_ARRAY_TYPE_PYRAMIDAL_KEYPOINT_F32, 0, &v->a1), me);
    ll_vpi_ok(lamb, p_vpiArrayCreate(cap, VPI_ARRAY_TYPE_BRIEF_DESCRIPTOR, 0, &v->a2), me);
    ll_vpi_ok(lamb, p_vpiCreateORBFeatureDetector(VPI_BACKEND_CUDA, cap, &v->p), me);
    return res;
  }
  ll_catch();
}

//! (%vpi-orb o img): img's Gaussian pyramid, then ORB features (FAST corners, Harris score) on it.
LL_MOP3_ARGV(vpi_orb)
{
  ME("vpi-orb!"); LL_ARGV_ARITY(2, 2);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiInitORBParams);
    LL_VPI(vpiSubmitGaussianPyramidGenerator);
    LL_VPI(vpiSubmitORBFeatureDetector);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[0], LL_VPIP_ORB, me);
    VPIImage img = ll_vpi_img(lamb, argv[1], me);
    static VPIORBParams prm;
    static bool init = false;
    if (!init) { ll_vpi_ok(lamb, p_vpiInitORBParams(&prm), me);  init = true; }
    VPIStream s = ll_vpi_stream(lamb, me);
    ll_vpi_ok(lamb, p_vpiSubmitGaussianPyramidGenerator(s, VPI_BACKEND_CUDA, img, v->y1, VPI_BORDER_CLAMP), me);
    ll_vpi_ok(lamb, p_vpiSubmitORBFeatureDetector(s, VPI_BACKEND_CUDA, v->p, v->y1, v->a1, v->a2, &prm, VPI_BORDER_LIMITED), me);
    ll_vpi_queued();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%vpi-orb-keypoints o out): the features found, as (x y level) rows of out, a float32 (k 3) host
//! array, x and y in their level's coordinates; returns how many were found.
LL_MOP3_ARGV(vpi_orb_keypoints)
{
  ME("vpi-orb-keypoints!"); LL_ARGV_ARITY(2, 2);
  ll_try {
    LL_VPI(vpiArrayLockData);
    LL_VPI(vpiArrayUnlock);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[0], LL_VPIP_ORB, me);
    LLCuArr o;
    if (!ll_cu_array(lamb, argv[1], o) || o.dev || o.elem != LLPX_F32 || o.rank != 2 || o.dims[2] != 3)
      throw lamb.mk_syserror("%s: out must be a float32 (k 3) host array", me);
    if (ll_vpi_drain) ll_vpi_drain();
    VPIArrayData d;
    ll_vpi_ok(lamb, p_vpiArrayLockData(v->a1, VPI_LOCK_READ, VPI_ARRAY_BUFFER_HOST_AOS, &d), me);
    int n = *d.buffer.aos.sizePointer;
    for (int i = 0; i < n && i < (int) o.dims[1]; i++) {
      const VPIPyramidalKeypointF32 *q = (const VPIPyramidalKeypointF32 *) ((const char *) d.buffer.aos.data + (size_t) i * d.buffer.aos.strideBytes);
      float *r = (float *) o.data + 3 * i;
      r[0] = q->x;  r[1] = q->y;  r[2] = q->octave;
    }
    p_vpiArrayUnlock(v->a1);
    return lamb.mk_integer((LL_int64) n, env_exec);
  }
  ll_catch();
}

//! a float32 (k cols) host array, or an error naming what it must be
static LLCuArr ll_vpi_rows(Lamb &lamb, Sexpr_t c, int cols, const char *what, const char *me)
{
  LLCuArr a;
  if (!ll_cu_array(lamb, c, a) || a.dev || a.elem != LLPX_F32 || a.rank != 2 || a.dims[2] != cols)
    throw lamb.mk_syserror("%s: %s must be a float32 (k %d) host array", me, what, cols);
  return a;
}

//! (%vpi-klt-make w h boxes): a KLT tracker of the (x y width height) rows of boxes, a float32 (k 4)
//! host array, in w x h U8 frames; each box starts with an identity prediction and a template to make.
LL_MOP3_ARGV(vpi_klt_make)
{
  ME("make-vpi-klt-tracker"); LL_ARGV_ARITY(3, 3);
  ll_try {
    LL_VPI(vpiCreateKLTFeatureTracker);
    LL_VPI(vpiInitKLTFeatureTrackerCreationParams);
    LL_VPI(vpiArrayCreate);
    LL_VPI(vpiArrayLockData);
    LL_VPI(vpiArrayUnlock);
    ll_vpi_holders(lamb, me);
    LL_int32 w = argv[0]->mustbe_int32(), h = argv[1]->mustbe_int32();
    LLCuArr b = ll_vpi_rows(lamb, argv[2], 4, "boxes", me);
    int k = (int) b.dims[1];
    LLVpiPayload *v;
    Sexpr_t res = ll_vpi_payload_cell(lamb, LL_VPIP_KLT, w, h, &v, env_exec, me);
    v->n = k;
    ll_vpi_ok(lamb, p_vpiArrayCreate(k, VPI_ARRAY_TYPE_KLT_TRACKED_BOUNDING_BOX, 0, &v->a1), me);
    ll_vpi_ok(lamb, p_vpiArrayCreate(k, VPI_ARRAY_TYPE_HOMOGRAPHY_TRANSFORM_2D, 0, &v->a2), me);
    ll_vpi_ok(lamb, p_vpiArrayCreate(k, VPI_ARRAY_TYPE_KLT_TRACKED_BOUNDING_BOX, 0, &v->a3), me);
    ll_vpi_ok(lamb, p_vpiArrayCreate(k, VPI_ARRAY_TYPE_HOMOGRAPHY_TRANSFORM_2D, 0, &v->a4), me);
    VPIArrayData d;
    ll_vpi_ok(lamb, p_vpiArrayLockData(v->a1, VPI_LOCK_WRITE, VPI_ARRAY_BUFFER_HOST_AOS, &d), me);
    for (int i = 0; i < k; i++) {
      VPIKLTTrackedBoundingBox &q = ((VPIKLTTrackedBoundingBox *) d.buffer.aos.data)[i];
      const float *r = (const float *) b.data + 4 * i;
      memset(&q, 0, sizeof q);
      q.bbox.xform.mat3[0][0] = q.bbox.xform.mat3[1][1] = q.bbox.xform.mat3[2][2] = 1;
      q.bbox.xform.mat3[0][2] = r[0];  q.bbox.xform.mat3[1][2] = r[1];
      q.bbox.width = r[2];  q.bbox.height = r[3];
      q.trackingStatus = 0;  q.templateStatus = 1;
    }
    *d.buffer.aos.sizePointer = k;
    p_vpiArrayUnlock(v->a1);
    ll_vpi_ok(lamb, p_vpiArrayLockData(v->a2, VPI_LOCK_WRITE, VPI_ARRAY_BUFFER_HOST_AOS, &d), me);
    for (int i = 0; i < k; i++) {
      VPIHomographyTransform2D &q = ((VPIHomographyTransform2D *) d.buffer.aos.data)[i];
      memset(&q, 0, sizeof q);
      q.mat3[0][0] = q.mat3[1][1] = q.mat3[2][2] = 1;
    }
    *d.buffer.aos.sizePointer = k;
    p_vpiArrayUnlock(v->a2);
    VPIKLTFeatureTrackerCreationParams cp;
    ll_vpi_ok(lamb, p_vpiInitKLTFeatureTrackerCreationParams(&cp), me);
    ll_vpi_ok(lamb, p_vpiCreateKLTFeatureTracker(VPI_BACKEND_CUDA, w, h, VPI_IMAGE_FORMAT_U8, &cp, &v->p), me);
    return res;
  }
  ll_catch();
}

//! (%vpi-klt k tmpl ref): track the boxes from the template frame tmpl into the reference frame ref.
LL_MOP3_ARGV(vpi_klt)
{
  ME("vpi-klt-track!"); LL_ARGV_ARITY(3, 3);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiSubmitKLTFeatureTracker);
    LL_VPI(vpiInitKLTFeatureTrackerParams);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[0], LL_VPIP_KLT, me);
    VPIImage t = ll_vpi_img(lamb, argv[1], me), r = ll_vpi_img(lamb, argv[2], me);
    static VPIKLTFeatureTrackerParams prm;
    static bool init = false;
    if (!init) { ll_vpi_ok(lamb, p_vpiInitKLTFeatureTrackerParams(&prm), me);  init = true; }
    VPIStream s = ll_vpi_stream(lamb, me);
    ll_vpi_ok(lamb, p_vpiSubmitKLTFeatureTracker(s, VPI_BACKEND_CUDA, v->p, t, v->a1, v->a2, r, v->a3, v->a4, &prm), me);
    ll_vpi_queued();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%vpi-klt-result k out): the tracked boxes as (x y status) rows of out, a float32 (k 3) host array,
//! status 0 tracked; returns how many boxes there are.
LL_MOP3_ARGV(vpi_klt_result)
{
  ME("vpi-klt-result!"); LL_ARGV_ARITY(2, 2);
  ll_try {
    LL_VPI(vpiArrayLockData);
    LL_VPI(vpiArrayUnlock);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[0], LL_VPIP_KLT, me);
    LLCuArr o = ll_vpi_rows(lamb, argv[1], 3, "out", me);
    if (ll_vpi_drain) ll_vpi_drain();
    VPIArrayData d;
    ll_vpi_ok(lamb, p_vpiArrayLockData(v->a3, VPI_LOCK_READ, VPI_ARRAY_BUFFER_HOST_AOS, &d), me);
    int n = *d.buffer.aos.sizePointer;
    for (int i = 0; i < n && i < (int) o.dims[1]; i++) {
      const VPIKLTTrackedBoundingBox &q = ((const VPIKLTTrackedBoundingBox *) d.buffer.aos.data)[i];
      float *r = (float *) o.data + 3 * i;
      r[0] = q.bbox.xform.mat3[0][2];  r[1] = q.bbox.xform.mat3[1][2];  r[2] = q.trackingStatus;
    }
    p_vpiArrayUnlock(v->a3);
    return lamb.mk_integer((LL_int64) n, env_exec);
  }
  ll_catch();
}

//! (%vpi-dcf-make w h boxes): a DCF tracker of the (left top width height) rows of boxes, a float32
//! (k 4) host array, in w x h RGBA8 frames, VPI's default parameters, with its crop scaler.
LL_MOP3_ARGV(vpi_dcf_make)
{
  ME("make-vpi-dcf-tracker"); LL_ARGV_ARITY(3, 3);
  ll_try {
    LL_VPI(vpiInitDCFTrackerCreationParams);
    LL_VPI(vpiCreateDCFTracker);
    LL_VPI(vpiCreateCropScaler);
    LL_VPI(vpiArrayCreate);
    LL_VPI(vpiArrayLockData);
    LL_VPI(vpiArrayUnlock);
    LL_VPI(vpiImageCreate);
    LL_VPI(vpiImageDestroy);
    ll_vpi_img_destroy = p_vpiImageDestroy;
    ll_vpi_holders(lamb, me);
    LL_int32 w = argv[0]->mustbe_int32(), h = argv[1]->mustbe_int32();
    LLCuArr b = ll_vpi_rows(lamb, argv[2], 4, "boxes", me);
    int k = (int) b.dims[1];
    VPIDCFTrackerCreationParams cp;
    ll_vpi_ok(lamb, p_vpiInitDCFTrackerCreationParams(&cp), me);
    LLVpiPayload *v;
    Sexpr_t res = ll_vpi_payload_cell(lamb, LL_VPIP_DCF, w, h, &v, env_exec, me);
    v->n = k;  v->ps = cp.featurePatchSize * cp.hogCellSize;
    ll_vpi_ok(lamb, p_vpiArrayCreate(k, VPI_ARRAY_TYPE_DCF_TRACKED_BOUNDING_BOX, 0, &v->a1), me);
    ll_vpi_ok(lamb, p_vpiArrayCreate(k, VPI_ARRAY_TYPE_DCF_TRACKED_BOUNDING_BOX, 0, &v->a2), me);
    ll_vpi_ok(lamb, p_vpiImageCreate(v->ps, v->ps * k, VPI_IMAGE_FORMAT_RGBA8, VPI_BACKEND_CUDA, &v->im[0]), me);
    VPIArrayData d;
    ll_vpi_ok(lamb, p_vpiArrayLockData(v->a1, VPI_LOCK_WRITE, VPI_ARRAY_BUFFER_HOST_AOS, &d), me);
    for (int i = 0; i < k; i++) {
      VPIDCFTrackedBoundingBox &q = ((VPIDCFTrackedBoundingBox *) d.buffer.aos.data)[i];
      const float *r = (const float *) b.data + 4 * i;
      memset(&q, 0, sizeof q);
      q.bbox.left = r[0];  q.bbox.top = r[1];  q.bbox.width = r[2];  q.bbox.height = r[3];
      q.state = VPI_TRACKING_STATE_NEW;  q.seqIndex = 0;
      q.filterLR = 0.075f;  q.filterChannelWeightsLR = 0.1f;
    }
    *d.buffer.aos.sizePointer = k;
    p_vpiArrayUnlock(v->a1);
    ll_vpi_ok(lamb, p_vpiCreateCropScaler(VPI_BACKEND_CUDA, 1, k, &v->p2), me);
    ll_vpi_ok(lamb, p_vpiCreateDCFTracker(VPI_BACKEND_CUDA, 1, k, &cp, &v->p), me);
    return res;
  }
  ll_catch();
}

//! (%vpi-dcf d frame first?): first?: start every target's filter from frame at its box.  Otherwise
//! locate the targets in frame from their starting boxes, then update their filters at the new boxes.
LL_MOP3_ARGV(vpi_dcf)
{
  ME("vpi-dcf-track!"); LL_ARGV_ARITY(3, 3);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiSubmitCropScalerBatch);
    LL_VPI(vpiSubmitDCFTrackerLocalizeBatch);
    LL_VPI(vpiSubmitDCFTrackerUpdateBatch);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[0], LL_VPIP_DCF, me);
    VPIImage f = ll_vpi_img(lamb, argv[1], me);
    bool first = argv[2] != HASHF;
    VPIStream s = ll_vpi_stream(lamb, me);
    VPIArray at = first ? v->a1 : v->a2;
    if (!first) {
      ll_vpi_ok(lamb, p_vpiSubmitCropScalerBatch(s, VPI_BACKEND_CUDA, v->p2, &f, 1, v->a1, v->ps, v->ps, v->im[0]), me);
      ll_vpi_ok(lamb, p_vpiSubmitDCFTrackerLocalizeBatch(s, VPI_BACKEND_CUDA, v->p, nullptr, 0, nullptr, v->im[0], v->a1, v->a2,
                                                         nullptr, nullptr, nullptr), me);
    }
    ll_vpi_ok(lamb, p_vpiSubmitCropScalerBatch(s, VPI_BACKEND_CUDA, v->p2, &f, 1, at, v->ps, v->ps, v->im[0]), me);
    ll_vpi_ok(lamb, p_vpiSubmitDCFTrackerUpdateBatch(s, VPI_BACKEND_CUDA, v->p, nullptr, 0, nullptr, nullptr, v->im[0], at, nullptr), me);
    ll_vpi_queued();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%vpi-dcf-result d out): the located boxes as (left top width height) rows of out, a float32 (k 4)
//! host array; returns how many there are.
LL_MOP3_ARGV(vpi_dcf_result)
{
  ME("vpi-dcf-result!"); LL_ARGV_ARITY(2, 2);
  ll_try {
    LL_VPI(vpiArrayLockData);
    LL_VPI(vpiArrayUnlock);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[0], LL_VPIP_DCF, me);
    LLCuArr o = ll_vpi_rows(lamb, argv[1], 4, "out", me);
    if (ll_vpi_drain) ll_vpi_drain();
    VPIArrayData d;
    ll_vpi_ok(lamb, p_vpiArrayLockData(v->a2, VPI_LOCK_READ, VPI_ARRAY_BUFFER_HOST_AOS, &d), me);
    int n = *d.buffer.aos.sizePointer;
    for (int i = 0; i < n && i < (int) o.dims[1]; i++) {
      const VPIDCFTrackedBoundingBox &q = ((const VPIDCFTrackedBoundingBox *) d.buffer.aos.data)[i];
      float *r = (float *) o.data + 4 * i;
      r[0] = q.bbox.left;  r[1] = q.bbox.top;  r[2] = q.bbox.width;  r[3] = q.bbox.height;
    }
    p_vpiArrayUnlock(v->a2);
    return lamb.mk_integer((LL_int64) n, env_exec);
  }
  ll_catch();
}

//! (%vpi-ofd-make w h grid): dense optical flow between w x h frames on the optical flow accelerator,
//! one motion vector per grid x grid block, one level, medium quality.  The accelerator reads only
//! block-linear images, so the tracker holds its own: frames are converted into them by the video
//! image compositor, and runs on a VPI stream of its own.
LL_MOP3_ARGV(vpi_ofd_make)
{
  ME("make-vpi-optflow-dense"); LL_ARGV_ARITY(3, 3);
  ll_try {
    LL_VPI(vpiCreateOpticalFlowDense);
    LL_VPI(vpiImageCreate);
    LL_VPI(vpiImageDestroy);
    LL_VPI(vpiStreamCreate);
    LL_VPI(vpiStreamDestroy);
    ll_vpi_img_destroy = p_vpiImageDestroy;
    ll_vpi_stream_destroy = p_vpiStreamDestroy;
    LL_int32 w = argv[0]->mustbe_int32(), h = argv[1]->mustbe_int32(), g = argv[2]->mustbe_int32();
    if (g < 1 || w % g || h % g) throw lamb.mk_syserror("%s: the grid must divide w and h", me);
    LLVpiPayload *v;
    Sexpr_t res = ll_vpi_payload_cell(lamb, LL_VPIP_OFD, w, h, &v, env_exec, me);
    v->ps = g;
    ll_vpi_ok(lamb, p_vpiStreamCreate(VPI_BACKEND_CUDA | VPI_BACKEND_VIC | VPI_BACKEND_OFA, &v->s), me);
    ll_vpi_ok(lamb, p_vpiImageCreate(w, h, VPI_IMAGE_FORMAT_Y8_ER, 0, &v->im[0]), me);
    ll_vpi_ok(lamb, p_vpiImageCreate(w, h, VPI_IMAGE_FORMAT_Y8_ER, 0, &v->im[1]), me);
    ll_vpi_ok(lamb, p_vpiImageCreate(w, h, VPI_IMAGE_FORMAT_Y8_ER_BL, 0, &v->im[2]), me);
    ll_vpi_ok(lamb, p_vpiImageCreate(w, h, VPI_IMAGE_FORMAT_Y8_ER_BL, 0, &v->im[3]), me);
    ll_vpi_ok(lamb, p_vpiImageCreate(w / g, h / g, VPI_IMAGE_FORMAT_2S16_BL, 0, &v->im[4]), me);
    ll_vpi_ok(lamb, p_vpiImageCreate(w / g, h / g, VPI_IMAGE_FORMAT_2S16, 0, &v->im[5]), me);
    int grid = g;
    ll_vpi_ok(lamb, p_vpiCreateOpticalFlowDense(VPI_BACKEND_OFA, w, h, VPI_IMAGE_FORMAT_Y8_ER_BL, &grid, 1,
                                                VPI_OPTICAL_FLOW_QUALITY_MEDIUM, &v->p), me);
    return res;
  }
  ll_catch();
}

//! (%vpi-ofd-frames d prev cur): the previous and current frames, U8 images, copied into the tracker.
LL_MOP3_ARGV(vpi_ofd_frames)
{
  ME("vpi-optflow-dense-frames!"); LL_ARGV_ARITY(3, 3);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiSubmitConvertImageFormat);
    LL_VPI(vpiStreamSync);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[0], LL_VPIP_OFD, me);
    VPIImage a = ll_vpi_img(lamb, argv[1], me), b = ll_vpi_img(lamb, argv[2], me);
    ll_gpu_sync();
    ll_vpi_ok(lamb, p_vpiSubmitConvertImageFormat(v->s, VPI_BACKEND_CUDA, a, v->im[0], nullptr), me);
    ll_vpi_ok(lamb, p_vpiSubmitConvertImageFormat(v->s, VPI_BACKEND_CUDA, b, v->im[1], nullptr), me);
    ll_vpi_ok(lamb, p_vpiSubmitConvertImageFormat(v->s, VPI_BACKEND_VIC, v->im[0], v->im[2], nullptr), me);
    ll_vpi_ok(lamb, p_vpiSubmitConvertImageFormat(v->s, VPI_BACKEND_VIC, v->im[1], v->im[3], nullptr), me);
    ll_vpi_ok(lamb, p_vpiStreamSync(v->s), me);
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%vpi-ofd d): the motion vectors from the previous frame to the current one; waits for them.
LL_MOP3_ARGV(vpi_ofd)
{
  ME("vpi-optflow-dense!"); LL_ARGV_ARITY(1, 1);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiSubmitOpticalFlowDense);
    LL_VPI(vpiStreamSync);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[0], LL_VPIP_OFD, me);
    ll_vpi_ok(lamb, p_vpiSubmitOpticalFlowDense(v->s, VPI_BACKEND_OFA, v->p, v->im[2], v->im[3], v->im[4]), me);
    ll_vpi_ok(lamb, p_vpiStreamSync(v->s), me);
    return OBJ_VOID;
  }
  ll_catch();
}

//! (%vpi-ofd-vectors d out): the motion vectors, in pixels, into out, a float32 (h/grid w/grid 2) host
//! array.
LL_MOP3_ARGV(vpi_ofd_vectors)
{
  ME("vpi-optflow-dense-vectors!"); LL_ARGV_ARITY(2, 2);
  (void) env_exec;
  ll_try {
    LL_VPI(vpiSubmitConvertImageFormat);
    LL_VPI(vpiStreamSync);
    LL_VPI(vpiImageLockData);
    LL_VPI(vpiImageUnlock);
    LLVpiPayload *v = ll_vpi_payload(lamb, argv[0], LL_VPIP_OFD, me);
    int gw = v->w / v->ps, gh = v->h / v->ps;
    LLCuArr o;
    if (!ll_cu_array(lamb, argv[1], o) || o.dev || o.elem != LLPX_F32 || o.rank != 3 || o.dims[0] != gh || o.dims[1] != gw || o.dims[2] != 2)
      throw lamb.mk_syserror("%s: out must be a float32 (h/grid w/grid 2) host array", me);
    ll_vpi_ok(lamb, p_vpiSubmitConvertImageFormat(v->s, VPI_BACKEND_VIC, v->im[4], v->im[5], nullptr), me);
    ll_vpi_ok(lamb, p_vpiStreamSync(v->s), me);
    VPIImageData d;
    ll_vpi_ok(lamb, p_vpiImageLockData(v->im[5], VPI_LOCK_READ, VPI_IMAGE_BUFFER_HOST_PITCH_LINEAR, &d), me);
    const VPIImagePlanePitchLinear &pl = d.buffer.pitch.planes[0];
    for (int y = 0; y < gh; y++) {
      const int16_t *row = (const int16_t *) ((const char *) pl.pBase + (size_t) y * pl.pitchBytes);
      for (int x = 0; x < 2 * gw; x++) ((float *) o.data)[(size_t) y * 2 * gw + x] = row[x] / 32.0f;
    }
    p_vpiImageUnlock(v->im[5]);
    return OBJ_VOID;
  }
  ll_catch();
}
#endif  // LL_HAS_VPI


//! (%cuda-array? x) -> #t for an array whose data is a live GPU block.
LL_MOP3_ARGV(cuda_array_q)
{ ME("::mop3_cuda_array_q()"); LL_ARGV_ARITY(1, 1);
  (void) env_exec;
  Sexpr_t a = argv[0];
  bool yes = false;
  if (a->is_pair()) {
    Sexpr_t data = lamb.cdr(a, env_exec);
    if (data->type() == Cell::T_BVEC_EXT) { LL_int32 n = data->as_int32(); ByteVec_t p = data->as_ByteVec_t(); yes = p && ll_gpu_owns(p, (size_t) n); }
  }
  return yes ? HASHT : HASHF;
}

//! (%cuda-device? x): #t for a GPU array of device memory, not yet freed.
LL_MOP3_ARGV(cuda_device_q)
{ ME("::mop3_cuda_device_q()"); LL_ARGV_ARITY(1, 1);
  (void) env_exec;
  Sexpr_t a = argv[0];
  bool yes = false;
  if (a->is_pair()) {
    Sexpr_t data = lamb.cdr(a, env_exec);
    if (data->type() == Cell::T_BVEC_EXT) { ByteVec_t p = data->as_ByteVec_t(); yes = p && ll_gpu_device(p); }
  }
  return yes ? HASHT : HASHF;
}

//! (%cuda-to-host a): a new host array holding a copy of GPU array a, of either memory kind.
LL_MOP3_ARGV(cuda_to_host)
{
  ME("cuda-array->array"); LL_ARGV_ARITY(1, 1);
  ll_try {
    Sexpr_t a = argv[0];
    LLCuArr x;
    if (!ll_cu_array(lamb, a, x) || !x.gpu) throw lamb.mk_syserror("%s: not a GPU array", me);
    LL_int32 slen; ByteVec_t sdata;
    lamb.car(a, env_exec)->any_bvec_get_info(slen, sdata);
    const LL_int32 *dp; int nd;
    if (lamb.car(a, env_exec)->type() == Cell::T_BVEC_IMM) { nd = (slen - 1) / 4; dp = (const LL_int32 *) (sdata + 1); }
    else { nd = slen / 4; dp = (const LL_int32 *) sdata; }
    std::vector<LL_int32> dims(dp, dp + nd);
    Sexpr_t res = lamb.mk_array(ll_ptx_tag_of_elem(x.elem), dims.data(), nd, env_exec);
    LLCuArr h;
    if (!ll_cu_array(lamb, res, h) || h.nbytes != x.nbytes) throw lamb.mk_syserror("%s: host array of the wrong size", me);
    ll_gpu_settle(me);
    ll_cu_check(lamb, cuMemcpyDtoH(h.data, (CUdeviceptr) x.data, (size_t) x.nbytes), me, "cuMemcpyDtoH");
    ll_cu_copies++;
    return res;
  }
  ll_catch();
}

//! The launch descriptor of kernel object `k` -- the vector (cuda-kernel desc deps build) Cuda.scm
//! makes -- once every dependency still has the value it was compiled against.  The common case,
//! nothing changed, is decided here; anything else (not a kernel, a changed or unbound dependency)
//! goes to Cuda.scm's cuda--check, which raises or rebuilds, and the descriptor is read after it.
static Sexpr_t ll_cu_kernel_desc(Lamb &lamb, Sexpr_t k, const char *who, Sexpr_t env_exec)
{
  auto desc = [&](bool &ok) -> Sexpr_t {
    ok = false;
    if (!k->is_any_svec_atom()) return NIL;
    LL_int32 n = 0; Sexpr_t *el = nullptr;
    k->any_svec_get_info(n, el);
    if (n != 4 || el[0] != lamb.mk_symbol("cuda-kernel", env_exec)) return NIL;
    for (Sexpr_t ds = el[2]; ds != NIL; ds = lamb.cdr(ds, env_exec)) {
      Sexpr_t d = lamb.car(ds, env_exec);
      Sexpr_t key = lamb.car(d, env_exec);
      Sexpr_t b = key->is_pair() ? lamb.dict_ref_q(lamb.cdr(key, env_exec), lamb.car(key, env_exec), env_exec)
                                 : lamb.dict_ref_q(lamb.r5_interaction_environment(), key, env_exec);
      if (b == HASHF || lamb.eqv_q(lamb.cdr(b, env_exec), lamb.cdr(d, env_exec)) == HASHF) return NIL;
    }
    ok = true;
    return el[1];
  };
  bool ok;
  Sexpr_t r = desc(ok);
  if (!ok) {
    mop3_gc_frame({
      Sexpr_t qk = lamb.cons(lamb.mk_symbol("quote", env_exec), lamb.cons(k, NIL, env_exec), env_exec);   //!< k as a value
      rootstack.push(qk);                       //!< held across the allocations below
      lamb.eval(lamb.cons(lamb.mk_symbol("cuda--check", env_exec),
                          lamb.cons(qk, lamb.cons(lamb.mk_string(env_exec, "%s", who), NIL, env_exec), env_exec), env_exec),
                env_exec);
      r = desc(ok);
    });
    if (!ok) throw lamb.mk_syserror("%s: not a CUDA kernel", who);
  }
  return r;
}

//! (cuda-launch! k out in ...) -- out is one array or a list of them.  Cuda.scm binds the name.
Sexpr_t mop3_cuda_launch_k(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-launch!");
  ll_try {
    Sexpr_t res = NIL;
    mop3_gc_frame({
      Sexpr_t out = lamb.cadr(sexpr, env_exec);
      LLCuArr x;
      Sexpr_t outs = ll_cu_array(lamb, out, x) ? lamb.cons(out, NIL, env_exec) : out;
      rootstack.push(outs);
      Sexpr_t d = ll_cu_kernel_desc(lamb, lamb.car(sexpr, env_exec), me, env_exec);
      Sexpr_t args = lamb.cons(d, lamb.cons(outs, lamb.cons(lamb.cddr(sexpr, env_exec), NIL, env_exec), env_exec), env_exec);
      rootstack.push(args);                     //!< a mop3's argument list is its caller's to root
      res = mop3_cuda_launch(lamb, args, env_exec);
    });
    return res;
  }
  ll_catch();
}
//! (cuda-launch-indexed! k dims arg ...) -- dims is one extent or a list of them.
Sexpr_t mop3_cuda_launch_indexed_k(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-launch-indexed!");
  ll_try {
    Sexpr_t res = NIL;
    mop3_gc_frame({
      Sexpr_t dims = lamb.cadr(sexpr, env_exec);
      if (!dims->is_pair()) dims = lamb.cons(dims, NIL, env_exec);
      rootstack.push(dims);
      Sexpr_t d = ll_cu_kernel_desc(lamb, lamb.car(sexpr, env_exec), me, env_exec);
      Sexpr_t args = lamb.cons(d, lamb.cons(dims, lamb.cons(lamb.cddr(sexpr, env_exec), NIL, env_exec), env_exec), env_exec);
      rootstack.push(args);
      res = mop3_cuda_launch_indexed(lamb, args, env_exec);
    });
    return res;
  }
  ll_catch();
}
//! (cuda-launch-block! k blocks threads arg ...)
Sexpr_t mop3_cuda_launch_block_k(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-launch-block!");
  ll_try {
    Sexpr_t res = NIL;
    mop3_gc_frame({
      Sexpr_t d = ll_cu_kernel_desc(lamb, lamb.car(sexpr, env_exec), me, env_exec);
      Sexpr_t rest = lamb.cdr(sexpr, env_exec);
      Sexpr_t args = lamb.cons(d, lamb.cons(lamb.car(rest, env_exec), lamb.cons(lamb.cadr(rest, env_exec),
                               lamb.cons(lamb.cddr(rest, env_exec), NIL, env_exec), env_exec), env_exec), env_exec);
      rootstack.push(args);
      res = mop3_cuda_launch_block(lamb, args, env_exec);
    });
    return res;
  }
  ll_catch();
}

//! (%cuda-sync [spin-us]) waits for every kernel launched without waiting, and raises any error they
//! recorded.  spin-us, when given, overrides the wait mode for this one wait (0 = sleep).
LL_MOP3_ARGV(cuda_sync)
{
  ME("cuda-sync!"); LL_ARGV_ARITY(0, 1);
  (void) env_exec;
  ll_try {
    LL_int32 spin = ll_wait_spin_us;
    if (nargs > 0) spin = argv[0]->mustbe_int32();
    if (spin < 0) throw NIL->mk_error("%s: spin time %s us is negative", me, ascii.dec(spin));
    ll_gpu_settle(me, spin);
    return OBJ_VOID;
  }
  ll_catch();
}
//! (%cuda-wait-spin [us]) -> the spin limit in microseconds (0 = sleep); sets it first when given.
LL_MOP3_ARGV(cuda_wait_spin)
{
  ME("cuda-wait-mode!"); LL_ARGV_ARITY(0, 1);
  ll_try {
    if (nargs > 0) {
      LL_int32 us = argv[0]->mustbe_int32();
      if (us < 0) throw NIL->mk_error("%s: spin time %s us is negative", me, ascii.dec(us));
      ll_wait_spin_us = us;
    }
    return lamb.mk_integer((LL_int64) ll_wait_spin_us, env_exec);
  }
  ll_catch();
}
//! (%cuda-zero-copy [on?]) -> whether launches use large host arrays in place; sets it first when given.
//! Turning it off unregisters every host array, so the next launch copies again.
LL_MOP3_ARGV(cuda_zero_copy)
{ ME("::mop3_cuda_zero_copy()"); LL_ARGV_ARITY(0, 1);
  (void) env_exec;
  if (nargs > 0) {
    ll_cu_map_on = argv[0] != HASHF;
    if (!ll_cu_map_on) { for (auto &m : ll_cu_maps) cuMemHostUnregister((void *) m.first); ll_cu_maps.clear(); }
  }
  return ll_cu_map_on ? HASHT : HASHF;
}
//! (%cuda-unroll [on?]) -> whether kernels compiled from now on unroll literal-bounded loops; sets it first when given.
LL_MOP3_ARGV(cuda_unroll)
{ ME("::mop3_cuda_unroll()"); LL_ARGV_ARITY(0, 1);
  (void) env_exec;
  if (nargs > 0) ll_ptx_unroll = argv[0] != HASHF;
  return ll_ptx_unroll ? HASHT : HASHF;
}
//! (%cuda-fma [on?]) -> whether kernels compiled from now on fuse a float multiply and add; sets it first when given.
LL_MOP3_ARGV(cuda_fma)
{ ME("::mop3_cuda_fma()"); LL_ARGV_ARITY(0, 1);
  (void) env_exec;
  if (nargs > 0) ll_ptx_fma = argv[0] != HASHF;
  return ll_ptx_fma ? HASHT : HASHF;
}
//! (%cuda-matmul-min host gpu) sets the array-matmul! GPU thresholds (multiply-adds, -1 = never).
LL_MOP3_ARGV(cuda_matmul_min)
{ ME("::mop3_cuda_matmul_min()"); LL_ARGV_ARITY(2, 2);
  (void) env_exec;
  ll_mm_min_host = argv[0]->coerce_int64();
  ll_mm_min_gpu  = argv[1]->coerce_int64();
  return OBJ_UNDEF;
}
//! (%cuda-matmul-mode [code]) -> how float32 array-matmul! multiplies on the GPU, as a code: 0 float32,
//! 1 tf32, 2 fp16, 3 bf16 (the last three on the tensor cores); sets it first when given.
LL_MOP3_ARGV(cuda_matmul_mode)
{ ME("::mop3_cuda_matmul_mode()"); LL_ARGV_ARITY(0, 1);
  static const cublasComputeType_t modes[] = { CUBLAS_COMPUTE_32F, CUBLAS_COMPUTE_32F_FAST_TF32,
                                               CUBLAS_COMPUTE_32F_FAST_16F, CUBLAS_COMPUTE_32F_FAST_16BF };
  if (nargs > 0) {
    LL_int64 c = argv[0]->coerce_int64();
    if (c < 0 || c > 3) throw NIL->mk_error("%%cuda-matmul-mode: the code is 0 to 3, not %s\n", AC().dec(c));
    ll_mm_compute = modes[c];
  }
  LL_int32 cur = 0;
  for (int i = 0; i < 4; i++) if (modes[i] == ll_mm_compute) cur = i;
  return lamb.mk_integer(cur, env_exec);
}
//! (%cuda-matmul-gpu-count) -> array-matmul! calls run on the GPU so far.
LL_MOP3_ARGV(cuda_matmul_gpu_count)
{ ME("::mop3_cuda_matmul_gpu_count()"); LL_ARGV_ARITY(0, 0);return lamb.mk_integer(ll_mm_gpu_runs, env_exec); }
//! (%cuda-zero-copy-count) -> (registered-since-boot . registered-now) host arrays.
LL_MOP3_ARGV(cuda_zero_copy_count)
{ ME("::mop3_cuda_zero_copy_count()"); LL_ARGV_ARITY(0, 0);
  Sexpr_t res = NIL;
  mop3_gc_frame({
    Sexpr_t a = lamb.mk_integer(ll_cu_map_count, env_exec);
    rootstack.push(a);
    res = lamb.cons(a, lamb.mk_integer((LL_int64) ll_cu_maps.size(), env_exec), env_exec);
  });
  return res;
}
//! (%cuda-pending?) -> #t while kernels launched without waiting may still be running.
LL_MOP3_ARGV(cuda_pending_q)
{ ME("::mop3_cuda_pending_q()"); LL_ARGV_ARITY(0, 0); (void) lamb;(void) env_exec; return ll_gpu_pending ? HASHT : HASHF; }

LL_MOP3_ARGV(cuda_array_count)
{ ME("::mop3_cuda_array_count()"); LL_ARGV_ARITY(0, 0);return lamb.mk_integer((LL_int64) ll_gpu_blocks.size(), env_exec); }
LL_MOP3_ARGV(cuda_copy_count)
{ ME("::mop3_cuda_copy_count()"); LL_ARGV_ARITY(0, 0);return lamb.mk_integer(ll_cu_copies + ll_mm_copies, env_exec); }

//! (cuda-mem-info) -> (free-bytes . total-bytes) of device memory, from the driver.
LL_MOP3_ARGV(cuda_mem_info)
{
  ME("cuda-mem-info"); LL_ARGV_ARITY(0, 0);
  Sexpr_t res = NIL;
  ll_try {
    if (!ll_cu_init()) throw lamb.mk_syserror("%s: no CUDA device", me);
    size_t fr = 0, tot = 0;
    ll_cu_check(lamb, cuMemGetInfo(&fr, &tot), me, "cuMemGetInfo");
    mop3_gc_frame({
      Sexpr_t f = lamb.mk_integer((LL_int64) fr, env_exec);
      rootstack.push(f);
      Sexpr_t t = lamb.mk_integer((LL_int64) tot, env_exec);
      res = lamb.cons(f, t, env_exec);
    });
    return res;
  }
  ll_catch();
}

//! (cuda-drain! [budget-us]) -> number unloaded.  The loop-chain backstop; no budget = all.
LL_MOP3_ARGV(cuda_drain)
{ ME("::mop3_cuda_drain()"); LL_ARGV_ARITY(0, 1);
  long b = (nargs > 0) ? (long) argv[0]->mustbe_int32() : -1;
  return lamb.mk_integer(ll_cuda_drain(b), env_exec);
}

// --- streams ---------------------------------------------------------------------------------
static CUstream ll_cu_stream_of(Lamb &lamb, Sexpr_t cell, const char *me)
{
  if (cell == HASHF) return 0;
  if (cell->type() != Cell::T_CPP_HEAP || cell->prechecked_cppobj_get_deleter() != &ll_cu_stream_destroyer)
    throw lamb.mk_syserror("%s: not a CUDA stream", me);
  LLCuStream *st = (LLCuStream *) cell->prechecked_cppobj_get_ptr();
  if (!st || !st->s) throw lamb.mk_syserror("%s: not a CUDA stream", me);
  return st->s;
}
//! (%cuda-stream-new) -> a stream, destroyed when the collector finds it unreachable
LL_MOP3_ARGV(cuda_stream_new)
{
  ME("make-cuda-stream"); LL_ARGV_ARITY(0, 0);
  ll_try {
    if (!ll_cu_init()) throw lamb.mk_syserror("%s: no device", me);
    ll_cuda_drain(-1);
    LLCuStream *st = new LLCuStream;
    CUresult r = cuStreamCreate(&st->s, CU_STREAM_DEFAULT);
    if (r != CUDA_SUCCESS) { delete st; throw lamb.mk_syserror("%s: cuStreamCreate failed: %s", me, ll_cu_err(r)); }
    ll_streams.push_back(st->s);
    CPPDeleterPtr del = &ll_cu_stream_destroyer;
    return lamb.tcons(Cell::T_CPP_HEAP, (Word_t) del, (Word_t) st, env_exec);
  }
  ll_catch();
}
//! (%cuda-stream-set! s-or-#f): make s the stream launches and copies go to; #f the default stream
LL_MOP3_ARGV(cuda_stream_set)
{
  ME("cuda-with-stream"); LL_ARGV_ARITY(1, 1);
  (void) env_exec;
  ll_try { ll_cur_stream = ll_cu_stream_of(lamb, argv[0], me); return OBJ_VOID; }
  ll_catch();
}
LL_MOP3_ARGV(cuda_stream_q)
{ ME("::mop3_cuda_stream_q()"); LL_ARGV_ARITY(1, 1);
  (void) env_exec;
  Sexpr_t c = argv[0];
  return (c->type() == Cell::T_CPP_HEAP && c->prechecked_cppobj_get_deleter() == &ll_cu_stream_destroyer) ? HASHT : HASHF;
}
//! (%cuda-stream-sync s): wait for the work queued on s, and only that
LL_MOP3_ARGV(cuda_stream_sync)
{
  ME("cuda-stream-sync!"); LL_ARGV_ARITY(1, 1);
  (void) env_exec;
  ll_try {
    CUstream st = ll_cu_stream_of(lamb, argv[0], me);
    ll_cu_check(lamb, cuStreamSynchronize(st), me, "cuStreamSynchronize");
    return OBJ_VOID;
  }
  ll_catch();
}
//! (%cuda-copy-async dst src): queue a copy of src into GPU array dst on the current stream and
//! return.  src is a GPU array or a host array; a host array of 64 KB or more is used in place (it
//! is registered with the driver), so the copy runs while the CPU and other streams carry on.  A
//! smaller host array is copied before this returns.  dst may instead be a host array when src is a
//! GPU array: that copy is complete when this returns, so the CPU may read dst at once.  A host dst of
//! 64 KB or more is registered the same way, so the copy goes straight into it.
LL_MOP3_ARGV(cuda_copy_async)
{
  ME("cuda-copy-async!"); LL_ARGV_ARITY(2, 2);
  (void) env_exec;
  ll_try {
    LLCuArr d, x;
    if (!ll_cu_array(lamb, argv[0], d)) throw lamb.mk_syserror("%s: the destination is not a typed array", me);
    if (!ll_cu_array(lamb, argv[1], x)) throw lamb.mk_syserror("%s: the source is not a typed array", me);
    if (!d.gpu && !x.gpu) throw lamb.mk_syserror("%s: one of the arrays must be a GPU array", me);
    if (x.elem != d.elem || x.nbytes != d.nbytes) throw lamb.mk_syserror("%s: the arrays differ in element type or size", me);
    if (!d.gpu) {                                    //!< to a host array: done before returning
      CUdeviceptr dst = 0;
      if (ll_cu_map_on && d.heap && d.nbytes >= LL_CU_MAP_MIN && ll_cu_map(d, &dst))
        ll_cu_check(lamb, cuMemcpyAsync(dst, (CUdeviceptr) x.data, (size_t) d.nbytes, ll_cur_stream), me, "cuMemcpyAsync");
      else
        ll_cu_check(lamb, cuMemcpyDtoHAsync(d.data, (CUdeviceptr) x.data, (size_t) d.nbytes, ll_cur_stream), me, "cuMemcpyDtoHAsync");
      ll_cu_check(lamb, cuStreamSynchronize(ll_cur_stream), me, "cuStreamSynchronize");
      ll_cu_copies++;
      return OBJ_VOID;
    }
    CUdeviceptr src = 0;
    if (x.gpu) src = (CUdeviceptr) x.data;
    else if (!(ll_cu_map_on && x.heap && x.nbytes >= LL_CU_MAP_MIN && ll_cu_map(x, &src))) src = 0;
    if (src) ll_cu_check(lamb, cuMemcpyAsync((CUdeviceptr) d.data, src, (size_t) d.nbytes, ll_cur_stream), me, "cuMemcpyAsync");
    else ll_cu_check(lamb, cuMemcpyHtoDAsync((CUdeviceptr) d.data, x.data, (size_t) d.nbytes, ll_cur_stream), me, "cuMemcpyHtoDAsync");
    ll_cu_copies++;
    ll_gpu_mark_pending();
    return OBJ_VOID;
  }
  ll_catch();
}

//! (cuda-barrier): in a block kernel, wait until every thread of the block reaches it.  Called on
//! the CPU, where one caller is the whole "block", it does nothing.
LL_MOP3_ARGV(cuda_barrier)
{ ME("::mop3_cuda_barrier()"); LL_ARGV_ARITY(0, 0); (void) lamb;(void) env_exec; return OBJ_VOID; }

//! Warp operations, in a block kernel.  On the GPU every lane of the warp takes part:
//!   (cuda-shfl v lane)        v as held by lane `lane` of the warp
//!   (cuda-shfl-up v d)        v from lane - d, or this lane's own v where that is below lane 0
//!   (cuda-shfl-down v d)      v from lane + d, or this lane's own v where that is past lane 31
//!   (cuda-shfl-xor v m)       v from lane xor m
//!   (cuda-vote-any c)         #t when c is true in any lane;  (cuda-vote-all c): in every lane
//!   (cuda-ballot c)           an integer, bit k set when c is true in lane k
//!   (cuda-threadfence)        this thread's writes are seen by every thread before its later ones
//! v is an int32 or float32.  On the CPU, where one caller is the whole warp, a shuffle returns v,
//! a vote returns c's truth, a ballot 1 or 0, and the fence does nothing.
LL_MOP3_ARGV(cuda_shfl)
{
  ME("cuda-shfl"); LL_ARGV_ARITY(2, 2);
  (void) env_exec;
  ll_try {
    if (nargs == 0 || nargs < 2) throw lamb.mk_syserror("%s: takes a value and a lane", me);
    return argv[0];
  }
  ll_catch();
}
LL_MOP3_ARGV(cuda_vote_any)
{ ME("::mop3_cuda_vote_any()"); LL_ARGV_ARITY(1, 1); (void) env_exec; return argv[0] != HASHF ? HASHT : HASHF; }
LL_MOP3_ARGV(cuda_ballot)
{ ME("::mop3_cuda_ballot()"); LL_ARGV_ARITY(1, 1); return lamb.mk_integer(argv[0] != HASHF ? 1 : 0, env_exec); }
LL_MOP3_ARGV(cuda_threadfence)
{ ME("::mop3_cuda_threadfence()"); LL_ARGV_ARITY(0, 0); (void) lamb;(void) env_exec; return OBJ_VOID; }

//! (cuda-atomic-add! a i [j [k]] v) and -max! / -min!: update one element as a single indivisible
//! step and return the value it held before.  max and min take integer arrays only.  On the GPU
//! they are atomic across every thread of the launch; on the CPU they are an ordinary update.
static Sexpr_t ll_cpu_atomic(Lamb &lamb, Sexpr_t *argv, int nargs, int op, const char *me, Sexpr_t env_exec)
{
  std::vector<Sexpr_t> av(argv, argv + nargs);
  LLCuArr x;
  if (av.size() < 3 || !ll_cu_array(lamb, av[0], x)) throw lamb.mk_syserror("%s: expected an array, indices and a value", me);
  int nidx = (int) av.size() - 2;
  if (nidx != x.rank || nidx > 3) throw lamb.mk_syserror("%s: %d indices for an array of rank %d", me, nidx, x.rank);
  if (ll_ptx_elem_size(x.elem) < 4) throw lamb.mk_syserror("%s: atomics take 32- or 64-bit elements, not %s", me, ll_ptx_elem_name(x.elem));
  if (op != 0 && (x.elem == LLPX_F32 || x.elem == LLPX_F64)) throw lamb.mk_syserror("%s: needs an integer array", me);
  Sexpr_t v = av.back();
  if (!(v->is_any_int() || v->is_any_real())) throw lamb.mk_syserror("%s: the value must be a number", me);
  if (x.dev) throw lamb.mk_syserror("%s: a device GPU array can be updated only by a kernel", me);
  if (x.gpu && ll_gpu_pending) ll_gpu_settle(me);
  LL_int64 off = 0;
  for (int m = 0; m < nidx; m++) {
    Sexpr_t ix = av[(size_t) m + 1];
    if (!ix->is_any_int()) throw lamb.mk_syserror("%s: an index must be an integer", me);
    LL_int64 i = ix->coerce_int64(), d = x.dims[3 - nidx + m];
    if (i < 0 || i >= d) throw lamb.mk_syserror("%s: index %d is out of range", me, m + 1);
    off = off * d + i;
  }
  void *p = x.data + off * ll_ptx_elem_size(x.elem);
  Sexpr_t res = NIL;
  switch (x.elem) {
  case LLPX_I32: { LL_int32 o, b = (LL_int32) v->coerce_int64(), n; memcpy(&o, p, 4);
                   n = op == 0 ? (LL_int32) ((uint32_t) o + (uint32_t) b) : op == 1 ? (o > b ? o : b) : op == 2 ? (o < b ? o : b)
                     : op == 3 ? (o | b) : op == 4 ? (o & b) : (o ^ b);
                   memcpy(p, &n, 4); res = ll_cu_number(lamb, LLPX_I32, &o, env_exec); break; }
  case LLPX_I64: { LL_int64 o, b = v->coerce_int64(), n; memcpy(&o, p, 8);
                   n = op == 0 ? (LL_int64) ((uint64_t) o + (uint64_t) b) : op == 1 ? (o > b ? o : b) : op == 2 ? (o < b ? o : b)
                     : op == 3 ? (o | b) : op == 4 ? (o & b) : (o ^ b);
                   memcpy(p, &n, 8); res = ll_cu_number(lamb, LLPX_I64, &o, env_exec); break; }
  case LLPX_F32: { LL_float32 o, n; memcpy(&o, p, 4); n = o + v->coerce_float32(); memcpy(p, &n, 4); res = ll_cu_number(lamb, LLPX_F32, &o, env_exec); break; }
  default:       { LL_float64 o, n; memcpy(&o, p, 8); n = o + v->coerce_float64(); memcpy(p, &n, 8); res = ll_cu_number(lamb, LLPX_F64, &o, env_exec); break; }
  }
  return res;
}
LL_MOP3_ARGV(cuda_atomic_add) { ME("cuda-atomic-add!"); LL_ARGV_ARITY(3, 5); ll_try { return ll_cpu_atomic(lamb, argv, nargs, 0, me, env_exec); } ll_catch(); }
LL_MOP3_ARGV(cuda_atomic_max) { ME("cuda-atomic-max!"); LL_ARGV_ARITY(3, 5); ll_try { return ll_cpu_atomic(lamb, argv, nargs, 1, me, env_exec); } ll_catch(); }
LL_MOP3_ARGV(cuda_atomic_min) { ME("cuda-atomic-min!"); LL_ARGV_ARITY(3, 5); ll_try { return ll_cpu_atomic(lamb, argv, nargs, 2, me, env_exec); } ll_catch(); }
LL_MOP3_ARGV(cuda_atomic_or)  { ME("cuda-atomic-or!");  LL_ARGV_ARITY(3, 5); ll_try { return ll_cpu_atomic(lamb, argv, nargs, 3, me, env_exec); } ll_catch(); }
LL_MOP3_ARGV(cuda_atomic_and) { ME("cuda-atomic-and!"); LL_ARGV_ARITY(3, 5); ll_try { return ll_cpu_atomic(lamb, argv, nargs, 4, me, env_exec); } ll_catch(); }
LL_MOP3_ARGV(cuda_atomic_xor) { ME("cuda-atomic-xor!"); LL_ARGV_ARITY(3, 5); ll_try { return ll_cpu_atomic(lamb, argv, nargs, 5, me, env_exec); } ll_catch(); }

//! (%cuda-vector-loads [on?]) -> on?   (cuda-vector-load-count) -> element-wise launches made 4-wide
LL_MOP3_ARGV(cuda_vector_loads)
{ ME("::mop3_cuda_vector_loads()"); LL_ARGV_ARITY(0, 1);
  (void) lamb; (void) env_exec;
  if (nargs > 0) ll_vec4_on = (argv[0] != HASHF);
  return ll_vec4_on ? HASHT : HASHF;
}
LL_MOP3_ARGV(cuda_vector_load_count)
{ ME("::mop3_cuda_vector_load_count()"); LL_ARGV_ARITY(0, 0);return lamb.mk_integer(ll_vec4_launches, env_exec); }

LL_MOP3_ARGV(cuda_device_count)
{ ME("::mop3_cuda_device_count()"); LL_ARGV_ARITY(0, 0);
  int n = 0;
  if (ll_cu_init()) cuDeviceGetCount(&n);
  return lamb.mk_integer(n, env_exec);
}

Sexpr_t Cuda_install_mop3(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("::Cuda_install_mop3()");
  ll_try {

    static const Lamb::Mop3Def std_procs[] = {
      LL_MOP3_DEF(cudaGetDeviceCount, "cudaGetDeviceCount"),
      LL_MOP3_DEF(cudaGetDeviceProp, "cudaGetDeviceProperties"),

      LL_MOP3_DEF(cudaMalloc, "cudaMalloc"),
      LL_MOP3_DEF(cudaMallocHost, "cudaMallocHost"),
      LL_MOP3_DEF(cudaFree, "cudaFree"),
      LL_MOP3_DEF(cudaMemset, "cudaMemset"),
      LL_MOP3_DEF(cudaMemcpy, "cudaMemcpy"),
      LL_MOP3_DEF(cudaStreamCreate, "cudaStreamCreate"),
      LL_MOP3_DEF(cudaStreamSynchronize, "cudaStreamSynchronize"),
      LL_MOP3_DEF(cudaDeviceSynchronize, "cudaDeviceSynchronize"),

      //! kernels made from Scheme; the public names are defined in Cuda.scm  @internal [P90] @endinternal
      LL_MOP3_DEF(cuda_build, "%cuda-build"),
      LL_MOP3_DEF(cuda_launch, "%cuda-launch"),
      LL_MOP3_DEF(cuda_sync, "%cuda-sync"),
      LL_MOP3_DEF(cuda_pending_q, "%cuda-pending?"),
      LL_MOP3_DEF(cuda_wait_spin, "%cuda-wait-spin"),
      LL_MOP3_DEF(cuda_zero_copy, "%cuda-zero-copy"),
      LL_MOP3_DEF(cuda_unroll, "%cuda-unroll"),
      LL_MOP3_DEF(cuda_fma, "%cuda-fma"),
      LL_MOP3_DEF(cuda_zero_copy_count, "%cuda-zero-copy-count"),
      LL_MOP3_DEF(cuda_matmul_min, "%cuda-matmul-min"),
      LL_MOP3_DEF(cuda_matmul_mode, "%cuda-matmul-mode"),
      LL_MOP3_DEF(cuda_matmul_gpu_count, "%cuda-matmul-gpu-count"),
      LL_MOP3_DEF(cuda_launch_indexed, "%cuda-launch-indexed"),
      LL_MOP3_DEF(cuda_launch_block, "%cuda-launch-block"),
      { mop3_cuda_launch_k, nullptr, "%cuda-launch!", false },
      { mop3_cuda_launch_indexed_k, nullptr, "%cuda-launch-indexed!", false },
      { mop3_cuda_launch_block_k, nullptr, "%cuda-launch-block!", false },
      LL_MOP3_DEF(cuda_stream_new, "%cuda-stream-new"),
      LL_MOP3_DEF(cuda_stream_set, "%cuda-stream-set!"),
      LL_MOP3_DEF(cuda_stream_q, "cuda-stream?"),
      LL_MOP3_DEF(cuda_stream_sync, "%cuda-stream-sync"),
      LL_MOP3_DEF(cuda_copy_async, "%cuda-copy-async"),
      LL_MOP3_DEF(cuda_rng_new, "%cuda-rng-new"),
      LL_MOP3_DEF(cuda_rng_fill, "%cuda-rng-fill"),
      LL_MOP3_DEF(cuda_fft, "%cuda-fft"),
      LL_MOP3_DEF(cuda_lu_solve, "%cuda-lu-solve"),
      LL_MOP3_DEF(cuda_lu_batched, "%cuda-lu-batched"),
      LL_MOP3_DEF(cuda_sparse_solve, "%cuda-sparse-solve"),
      LL_MOP3_DEF(cuda_npp_histogram, "%cuda-npp-histogram"),
      LL_MOP3_DEF(cuda_npp_lut, "%cuda-npp-lut"),
      LL_MOP3_DEF(cuda_npp_canny, "%cuda-npp-canny"),
      LL_MOP3_DEF(cuda_npp_watershed, "%cuda-npp-watershed"),
      LL_MOP3_DEF(cuda_npp_label_batch_new, "%cuda-npp-label-batch-new"),
      LL_MOP3_DEF(cuda_npp_label_batch, "%cuda-npp-label-batch"),
      LL_MOP3_DEF(cuda_refactor_new, "%cuda-refactor-new"),
      LL_MOP3_DEF(cuda_refactor, "%cuda-refactor"),
      LL_MOP3_DEF(cuda_refactor_solve, "%cuda-refactor-solve"),
      LL_MOP3_DEF(cuda_csr_new, "%cuda-csr-new"),
      LL_MOP3_DEF(cuda_spmv, "%cuda-spmv"),
      LL_MOP3_DEF(cuda_ilu0_new, "%cuda-ilu0-new"),
      LL_MOP3_DEF(cuda_ilu0_solve, "%cuda-ilu0-solve"),
      LL_MOP3_DEF(cuda_jpeg_new, "%cuda-jpeg-new"),
      LL_MOP3_DEF(cuda_jpeg_encode, "%cuda-jpeg-encode"),
      LL_MOP3_DEF(cuda_jpeg_decode, "%cuda-jpeg-decode"),
#if LL_HAS_VPI
      LL_MOP3_DEF(vpi_image, "%vpi-image"),
      LL_MOP3_DEF(vpi_gaussian, "%vpi-gaussian"),
      LL_MOP3_DEF(vpi_convolve, "%vpi-convolve"),
      LL_MOP3_DEF(vpi_rescale, "%vpi-rescale"),
      LL_MOP3_DEF(vpi_perspwarp, "%vpi-perspective-warp"),
      LL_MOP3_DEF(vpi_fisheye_map, "%vpi-fisheye-map"),
      LL_MOP3_DEF(vpi_remap_make, "%vpi-remap-make"),
      LL_MOP3_DEF(vpi_remap, "%vpi-remap"),
      LL_MOP3_DEF(vpi_fft_make, "%vpi-fft-make"),
      LL_MOP3_DEF(vpi_fft, "%vpi-fft"),
      LL_MOP3_DEF(vpi_tm_make, "%vpi-tm-make"),
      LL_MOP3_DEF(vpi_tm, "%vpi-tm"),
      LL_MOP3_DEF(vpi_harris_make, "%vpi-harris-make"),
      LL_MOP3_DEF(vpi_harris, "%vpi-harris"),
      LL_MOP3_DEF(vpi_harris_corners, "%vpi-harris-corners"),
      LL_MOP3_DEF(vpi_stereo_make, "%vpi-stereo-make"),
      LL_MOP3_DEF(vpi_stereo, "%vpi-stereo"),
      LL_MOP3_DEF(vpi_tnr_make, "%vpi-tnr-make"),
      LL_MOP3_DEF(vpi_tnr, "%vpi-tnr"),
      LL_MOP3_DEF(vpi_bgsub_make, "%vpi-bgsub-make"),
      LL_MOP3_DEF(vpi_bgsub, "%vpi-bgsub"),
      LL_MOP3_DEF(vpi_lk_make, "%vpi-lk-make"),
      LL_MOP3_DEF(vpi_lk_points, "%vpi-lk-points"),
      LL_MOP3_DEF(vpi_lk_frame, "%vpi-lk-frame"),
      LL_MOP3_DEF(vpi_lk_result, "%vpi-lk-result"),
      LL_MOP3_DEF(vpi_orb_make, "%vpi-orb-make"),
      LL_MOP3_DEF(vpi_orb, "%vpi-orb"),
      LL_MOP3_DEF(vpi_orb_keypoints, "%vpi-orb-keypoints"),
      LL_MOP3_DEF(vpi_klt_make, "%vpi-klt-make"),
      LL_MOP3_DEF(vpi_klt, "%vpi-klt"),
      LL_MOP3_DEF(vpi_klt_result, "%vpi-klt-result"),
      LL_MOP3_DEF(vpi_dcf_make, "%vpi-dcf-make"),
      LL_MOP3_DEF(vpi_dcf, "%vpi-dcf"),
      LL_MOP3_DEF(vpi_dcf_result, "%vpi-dcf-result"),
      LL_MOP3_DEF(vpi_ofd_make, "%vpi-ofd-make"),
      LL_MOP3_DEF(vpi_ofd_frames, "%vpi-ofd-frames"),
      LL_MOP3_DEF(vpi_ofd, "%vpi-ofd"),
      LL_MOP3_DEF(vpi_ofd_vectors, "%vpi-ofd-vectors"),
#endif
      LL_MOP3_DEF(cuda_sparse_factor_new, "%cuda-sparse-factor-new"),
      LL_MOP3_DEF(cuda_sparse_factor, "%cuda-sparse-factor"),
      LL_MOP3_DEF(cuda_sparse_factor_solve, "%cuda-sparse-factor-solve"),
      LL_MOP3_DEF(cuda_sparse_factor_zero_pivot, "%cuda-sparse-factor-zero-pivot"),
      LL_MOP3_DEF(cuda_barrier, "cuda-barrier"),
      LL_MOP3_DEF(cuda_shfl, "cuda-shfl"),
      LL_MOP3_DEF(cuda_shfl, "cuda-shfl-up"),
      LL_MOP3_DEF(cuda_shfl, "cuda-shfl-down"),
      LL_MOP3_DEF(cuda_shfl, "cuda-shfl-xor"),
      LL_MOP3_DEF(cuda_vote_any, "cuda-vote-any"),
      LL_MOP3_DEF(cuda_vote_any, "cuda-vote-all"),
      LL_MOP3_DEF(cuda_ballot, "cuda-ballot"),
      LL_MOP3_DEF(cuda_threadfence, "cuda-threadfence"),
      LL_MOP3_DEF(cuda_atomic_add, "cuda-atomic-add!"),
      LL_MOP3_DEF(cuda_atomic_max, "cuda-atomic-max!"),
      LL_MOP3_DEF(cuda_atomic_min, "cuda-atomic-min!"),
      LL_MOP3_DEF(cuda_atomic_or, "cuda-atomic-or!"),
      LL_MOP3_DEF(cuda_atomic_and, "cuda-atomic-and!"),
      LL_MOP3_DEF(cuda_atomic_xor, "cuda-atomic-xor!"),
      LL_MOP3_DEF(cuda_vector_loads, "%cuda-vector-loads"),
      LL_MOP3_DEF(cuda_vector_load_count, "cuda-vector-load-count"),
      LL_MOP3_DEF(cuda_reduce, "%cuda-reduce"),
      LL_MOP3_DEF(cuda_kernel_ptx, "%cuda-kernel-ptx"),
      LL_MOP3_DEF(cuda_kernel_info, "%cuda-kernel-info"),
      LL_MOP3_DEF(cuda_release, "%cuda-release"),
      LL_MOP3_DEF(cuda_kernel_count, "cuda-kernel-count"),
      LL_MOP3_DEF(cuda_array, "%cuda-array"),
      LL_MOP3_DEF(cuda_alloc, "%cuda-alloc"),
      LL_MOP3_DEF(cuda_free, "%cuda-free"),
      LL_MOP3_DEF(cuda_array_q, "%cuda-array?"),
      LL_MOP3_DEF(cuda_device_q, "%cuda-device?"),
      LL_MOP3_DEF(cuda_to_host, "%cuda-to-host"),
      LL_MOP3_DEF(cuda_blas_transpose, "%cuda-blas-transpose"),
      LL_MOP3_DEF(cuda_matmul_batched, "%cuda-matmul-batched"),
      LL_MOP3_DEF(cuda_sort, "%cuda-sort"),
      LL_MOP3_DEF(cuda_sort_release, "%cuda-sort-release"),
      LL_MOP3_DEF(cuda_npp_filter, "%cuda-npp-filter"),
      LL_MOP3_DEF(cuda_npp_box, "%cuda-npp-box"),
      LL_MOP3_DEF(cuda_npp_argmax, "%cuda-npp-argmax"),
      LL_MOP3_DEF(cuda_vpi_convolve, "%cuda-vpi-convolve"),
      LL_MOP3_DEF(cuda_array_count, "cuda-array-count"),
      LL_MOP3_DEF(cuda_copy_count, "cuda-copy-count"),
      LL_MOP3_DEF(cuda_mem_info, "cuda-mem-info"),
      LL_MOP3_DEF(cuda_drain, "cuda-drain!"),
      LL_MOP3_DEF(cuda_device_count, "cuda-device-count"),

      { Cuda_install_mop3, nullptr, "Cuda-install-mop3", false }
    };

    const int Nstd_procs = sizeof(std_procs)/sizeof(std_procs[0]);

    lamb.log("%s defining %d Mops\n", me, Nstd_procs);
    lamb.mop3_install(lamb.car(sexpr, env_exec), std_procs, Nstd_procs, env_exec);

    return OBJ_UNDEF;
  }
  ll_catch();
}
//! @}

#endif  // LL_CUDA
