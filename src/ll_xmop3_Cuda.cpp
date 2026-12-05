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
static LL_int64 ll_mm_copies = 0;   //!< host<->device copies made by array-matmul!, counted in cuda-copy-count

//! array-matmul! sizes (m*k*n) at or above which it runs on the GPU; -1 = never.  Set by
//! (%cuda-matmul-min host gpu); "gpu" applies when all three arrays are GPU arrays.
static LL_int64 ll_mm_min_host = 1000000, ll_mm_min_gpu = 1000000;
static LL_int64 ll_mm_gpu_runs = 0;   //!< array-matmul! calls run on the GPU, in cuda-dispatch-count

/*! True when array-matmul! should run on the GPU for these buffers and this many multiply-adds. */
extern "C" int array_matmul_gpu_wanted(const void *A, const void *B, const void *C,
                                       size_t szA, size_t szB, size_t szC, LL_int64 work)
{
  bool g = ll_gpu_owns(A, szA) && ll_gpu_owns(B, szB) && ll_gpu_owns(C, szC);
  LL_int64 t = g ? ll_mm_min_gpu : ll_mm_min_host;
  return t >= 0 && work >= t;
}

static inline cublasStatus_t ll_gemm(int m, int k, int n, const LL_float32 *A, const LL_float32 *B, LL_float32 *C)
{
  const LL_float32 one = 1.0f, zero = 0.0f;
  return cublasSgemm(ll_cublas_get(), CUBLAS_OP_N, CUBLAS_OP_N, n, m, k, &one, B, n, A, k, &zero, C, n);
}
static inline cublasStatus_t ll_gemm(int m, int k, int n, const LL_float64 *A, const LL_float64 *B, LL_float64 *C)
{
  const LL_float64 one = 1.0, zero = 0.0;
  return cublasDgemm(ll_cublas_get(), CUBLAS_OP_N, CUBLAS_OP_N, n, m, k, &one, B, n, A, k, &zero, C, n);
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
template <typename T>
static int ll_mm_run(const T *A, const T *B, T *C, int m, int k, int n, unsigned heap)
{
  size_t szA = (size_t) m * k * sizeof(T), szB = (size_t) k * n * sizeof(T), szC = (size_t) m * n * sizeof(T);
  LLMmBuf a, b, c;
  int bad = ll_mm_place(a, A, szA, heap & 1, true) || ll_mm_place(b, B, szB, heap & 2, true)
         || ll_mm_place(c, C, szC, heap & 4, false);
  if (!bad) bad = ll_gemm(m, k, n, (const T *) a.d, (const T *) b.d, (T *) c.d) != CUBLAS_STATUS_SUCCESS;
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

//! Allocate n bytes of device memory; returns a T_CPP_HEAP object with cudaFree destructor.
Sexpr_t mop3_cudaMalloc(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("mop3_cudaMalloc()");
  ll_try {
    LL_int32 n = lamb.car_mustbe_int32(sexpr);
    void *devicePtr = 0;
    cudaError_t err = cudaMalloc(&devicePtr, n);
    if (err != cudaSuccess) throw NIL->mk_error("%s error %d\n", me, err);
    CPPDeleterPtr deleter = &cudaDevicePtrDestroyer;
    return lamb.tcons(Cell::T_CPP_HEAP, (Word_t) deleter, (Word_t) devicePtr, env_exec);
  }
  ll_catch();
}

//! Allocate n bytes of page-locked host memory; returns a T_CPP_HEAP object with cudaFreeHost destructor.
Sexpr_t mop3_cudaMallocHost(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("mop3_cudaMallocHost()");
  ll_try {
    LL_int32 n = lamb.car_mustbe_int32(sexpr);
    void *hostPtr = 0;
    cudaError_t err = cudaMallocHost(&hostPtr, n);
    if (err != cudaSuccess) throw NIL->mk_error("%s error %d\n", me, err);
    CPPDeleterPtr deleter = &cudaHostPtrDestroyer;
    return lamb.tcons(Cell::T_CPP_HEAP, (Word_t) deleter, (Word_t) hostPtr, env_exec);
  }
  ll_catch();
}

//! Free one or more device memory objects returned by cudaMalloc.
Sexpr_t mop3_cudaFree(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("mop3_cudaFree()");
  ll_try {
    while (sexpr != NIL) {
      Sexpr_t bv      = lamb.car(sexpr);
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
      sexpr = lamb.cdr(sexpr);
    }
    return OBJ_UNDEF;
  }
  ll_catch();
}

//! Combines cudaMemcpy() and cudaMemcpyAsync().  If the stream argument is provided then the asynchronous copy will be used.
//! count is in bytes.  dst and src may be device pointers (cudaMalloc), pinned host pointers (cudaMallocHost), or bytevectors.
Sexpr_t mop3_cudaMemcpy(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("mop3_cudaMemcpy()");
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
    void *dst = cuda_buf_ptr(lamb.car(sexpr),  dlen);
    void *src = cuda_buf_ptr(lamb.cadr(sexpr), slen);
    sexpr = lamb.cddr(sexpr);

    LL_int32 count = lamb.car_mustbe_int32(sexpr);
    if (count < 0 || (dlen >= 0 && dlen < count) || (slen >= 0 && slen < count)
        || (count > 0 && (dst == nullptr || src == nullptr)))
      throw NIL->mk_error("%s Bad count %s\n", me, ascii.dec(count));
    sexpr = lamb.cdr(sexpr);

    Sexpr_t dir = lamb.car(sexpr);
    cudaMemcpyKind idir;
    if      (dir == sym_h2d) idir = cudaMemcpyHostToDevice;
    else if (dir == sym_d2h) idir = cudaMemcpyDeviceToHost;
    else if (dir == sym_d2d) idir = cudaMemcpyDeviceToDevice;
    else throw NIL->mk_error("%s unrecognized direction symbol\n", me);
    sexpr = lamb.cdr(sexpr);

    cudaStream_t *cppstream = 0;
    if (sexpr != NIL) {
      Sexpr_t item = lamb.car(sexpr);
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
Sexpr_t mop3_cudaMemset(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("mop3_cudaMemset()");
  ll_try {
    LL_int32 nbytes;
    void *devPtr = cuda_buf_ptr(lamb.car(sexpr), nbytes);
    LL_int32 val    = lamb.car_mustbe_int32(lamb.cdr(sexpr));
    LL_int32 count  = lamb.car_mustbe_int32(lamb.cddr(sexpr));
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
Sexpr_t mop3_cudaStreamCreate(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("mop3_cudaStreamCreate()");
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
Sexpr_t mop3_cudaStreamSynchronize(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("mop3_cudaStreamSynchronize()");
  ll_try {
    cudaStream_t *s = (cudaStream_t *) lamb.car(sexpr)->mustbe_cppobj_t()->prechecked_cppobj_get_ptr();
    cudaError_t err = cudaStreamSynchronize(*s);
    if (err != cudaSuccess) throw NIL->mk_error("%s error %d\n", me, err);
    return OBJ_UNDEF;
  }
  ll_catch();
}

//! Block until all CUDA work on the current device has completed.
Sexpr_t mop3_cudaDeviceSynchronize(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("mop3_cudaDeviceSynchronize()");
  ll_try {
    cudaError_t err = cudaDeviceSynchronize();
    if (err != cudaSuccess) throw NIL->mk_error("%s error %d\n", me, err);
    return OBJ_UNDEF;
  }
  ll_catch();
}

//! Return the number of CUDA-capable devices available on the host.
Sexpr_t mop3_cudaGetDeviceCount(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("mop3_cudaGetDeviceCount()");
  ll_try {
    int n = -1;
    cudaError_t err = cudaGetDeviceCount(&n);
    if (err != cudaSuccess) throw NIL->mk_error("%s cuda returned %d\n", me, err);
    return lamb.mk_integer(n, env_exec);
  }
  ll_catch();
}

//! Return an association list of device properties for the given device index (default 0).
Sexpr_t mop3_cudaGetDeviceProp(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("mop3_cudaGetDeviceProp()");
  ll_try {
    LL_int32 dev = 0;
    if (sexpr != NIL) dev = lamb.car_mustbe_int32(sexpr);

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

//! Wait until every queued kernel has finished, by the current wait mode.
static CUresult ll_gpu_sync(LL_int32 spin_us)
{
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
static void ll_gpu_settle_hook(void);
static void ll_gpu_mark_pending() { ll_gpu_pending = true; ll_bvec_ext_hook = ll_gpu_settle_hook; }
//! Wait for queued kernels; `ew` receives the error flag, which is then cleared.
static CUresult ll_gpu_wait(LL_int32 ew[4], LL_int32 spin_us = ll_wait_spin_us)
{
  ew[0] = ew[1] = ew[2] = ew[3] = 0;
  ll_gpu_pending = false;
  ll_bvec_ext_hook = nullptr;
  CUresult r = ll_gpu_sync(spin_us);
  if (r == CUDA_SUCCESS && ll_err_dev) {
    r = cuMemcpyDtoH(ew, ll_err_dev, 16);
    if (r == CUDA_SUCCESS && ew[0]) r = cuMemsetD32(ll_err_dev, 0, 4);
  }
  return r;
}
static void ll_gpu_raise(CUresult r, const LL_int32 ew[4], const char *me)
{
  if (r != CUDA_SUCCESS) throw NIL->mk_error("%s: a kernel failed (CUDA error %d)", me, (int) r);
  if (ew[0]) throw NIL->mk_error("%s: index %d out of range for argument %d (index position %d)", me, (int) ew[3], (int) ew[1], (int) ew[2]);
}
//! Finish queued kernels and raise any error they recorded.
static void ll_gpu_settle(const char *me, LL_int32 spin_us = ll_wait_spin_us)
{
  if (!ll_gpu_pending) return;
  LL_int32 ew[4];
  CUresult r = ll_gpu_wait(ew, spin_us);
  ll_gpu_raise(r, ew, me);
}
static void ll_gpu_settle_hook(void) { ll_gpu_settle("cuda: a kernel launched earlier"); }

static void ll_cuda_drain_all(void);
//! A zeroed block of `n` bytes, or the driver's error.  Out of memory drains and retries, then collects.
static CUresult ll_gpu_alloc(Lamb &lamb, void **out, size_t n, Sexpr_t env_exec)
{
  if (n == 0) n = 4;
  CUdeviceptr d = 0;
  CUresult r = cuMemAllocManaged(&d, n, CU_MEM_ATTACH_GLOBAL);
  if (r == CUDA_ERROR_OUT_OF_MEMORY) { ll_cuda_drain_all(); r = cuMemAllocManaged(&d, n, CU_MEM_ATTACH_GLOBAL); }
  if (r == CUDA_ERROR_OUT_OF_MEMORY) { lamb.gc_collect(env_exec); ll_cuda_drain_all(); r = cuMemAllocManaged(&d, n, CU_MEM_ATTACH_GLOBAL); }
  if (r == CUDA_SUCCESS) {
    if (ll_gpu_pending) ll_gpu_sync();     //!< the CPU zero-fills it; the flag stays for the next settle
    memset((void *) d, 0, n); ll_gpu_blocks[(uintptr_t) d] = n; *out = (void *) d;
  }
  return r;
}

//! Free a block this file allocated.  false: `p` is not one (never ours, or already freed).
//! Waits for all GPU work first, so a copy still in flight on a stream finishes before the
//! memory it targets is returned.
static bool ll_gpu_free(void *p)
{
  auto it = ll_gpu_blocks.find((uintptr_t) p);
  if (it == ll_gpu_blocks.end()) return false;
  if (ll_cu_ready) { ll_gpu_sync();  cuMemFree((CUdeviceptr) p); }
  ll_gpu_blocks.erase(it);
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

//! Device allocation with the P90 5.5 failure path: drain and retry, then `gc!`, drain, retry.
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
static int ll_cu_elem_of_tag(LL_int32 tag)
{
  if (tag == Cell::T_INT32) return LLPX_I32;
  if (tag == Cell::T_INT64) return LLPX_I64;
  if (tag == Cell::T_FLOAT32) return LLPX_F32;
  if (tag == Cell::T_FLOAT64) return LLPX_F64;
  return -1;
}

struct LLCuArr { int elem = -1; int rank = 0; LL_int32 dims[3] = {1, 1, 1}; LL_int32 nbytes = 0; ByteVec_t data = nullptr; LL_int64 nelem = 0;
                 bool gpu = false;      //!< gpu: `data` is a GPU memory block, used in place
                 bool heap = false; };  //!< heap: `data` is a payload of its own (T_BVEC_HEAP)

static bool ll_cu_array(Lamb &lamb, Sexpr_t a, LLCuArr &out)
{
  if (!a->is_pair()) return false;
  Sexpr_t shape = lamb.car(a), data = lamb.cdr(a);
  if (!shape->is_any_bvec_atom() || !data->is_any_bvec_atom()) return false;
  out.elem = ll_cu_elem_of_tag(shape->bvec_elem_type());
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
  out.heap = data->type() == Cell::T_BVEC_HEAP;
  return true;
}

static Sexpr_t ll_cu_number(Lamb &lamb, int elem, const void *p, Sexpr_t env_exec)
{
  switch (elem) {
  case LLPX_I32: { LL_int32 v; memcpy(&v, p, 4); return lamb.mk_integer((LL_int64) v, env_exec); }
  case LLPX_I64: { LL_int64 v; memcpy(&v, p, 8); return lamb.mk_integer(v, env_exec); }
  case LLPX_F32: { LL_float32 v; memcpy(&v, p, 4); return lamb.mk_float32(v, env_exec); }
  default:       { LL_float64 v; memcpy(&v, p, 8); return lamb.mk_float64(v, env_exec); }
  }
}

static std::vector<int> ll_cu_intlist(Lamb &lamb, Sexpr_t l)
{
  std::vector<int> v;
  for (; l != NIL; l = lamb.cdr(l)) v.push_back((int) lamb.car_mustbe_int32(l));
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

//! A staged device copy of one array, freed when the launch ends.
struct LLCuStage {
  CUdeviceptr d = 0;
  bool own = true;                                  //!< false: a GPU array's memory, not ours to free
  bool mapped = false;                              //!< the host array itself, mapped: nothing to copy back
  LLCuStage() = default;
  LLCuStage(const LLCuStage &) = delete;            //!< owns `d`; a copy would free it twice
  LLCuStage &operator=(const LLCuStage &) = delete;
  ~LLCuStage() { if (d && own) cuMemFree(d); }
};

//! A device buffer kept for the life of the process, one per use, grown when a call needs more:
//! the launch paths reuse it rather than allocate and free one on every call.
enum { LL_SCR_ERR, LL_SCR_PART, LL_SCR_OUT, LL_SCR_N };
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
  ll_cu_check(lamb, ll_cu_alloc(lamb, &s.d, (size_t) x.nbytes, env_exec), me, "cuMemAlloc");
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
//!   deps: list of (symbol . object), the globals the PTX was built from.
Sexpr_t mop3_cuda_build(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("%cuda-build");
  Sexpr_t res = NIL;
  ll_try {
    mop3_gc_frame({
      ll_cuda_drain(-1);                                   //!< the demand drain
      LLPtxSpec spec;
      Sexpr_t a = sexpr;
      spec.kind = (int) lamb.car_mustbe_int32(a);           a = lamb.cdr(a);
      bool load = (lamb.car(a) != HASHF);                   a = lamb.cdr(a);
      Sexpr_t bc = lamb.car(a);                             a = lamb.cdr(a);
      spec.bc = (bc == HASHF) ? NIL : bc;
      spec.in_types  = ll_cu_intlist(lamb, lamb.car(a));    a = lamb.cdr(a);
      spec.out_types = ll_cu_intlist(lamb, lamb.car(a));    a = lamb.cdr(a);
      for (Sexpr_t l = lamb.car(a); l != NIL; l = lamb.cdr(l)) {
        //! (kind elem [d0 [d1 [d2]]]): kind 0 scalar, 1 array, 2 shared array, 3 constant array
        std::vector<int> d = ll_cu_intlist(lamb, lamb.car(l));
        if (d.size() < 2 || d[0] < 0 || d[0] > 3 || d.size() > 5) throw lamb.mk_syserror("%s: bad argument kind", me);
        LLPtxArg ag; ag.is_array = (d[0] != 0); ag.elem = d[1];
        ag.space = d[0] == 2 ? LLPS_SHARED : d[0] == 3 ? LLPS_CONST : LLPS_PARAM;
        ag.rank = (int) d.size() - 2;
        for (int i = 0; i < ag.rank; i++) ag.dims[3 - ag.rank + i] = d[(size_t) i + 2];
        spec.args.push_back(ag);
      }
      a = lamb.cdr(a);
      spec.ndims = (int) lamb.car_mustbe_int32(a);           a = lamb.cdr(a);
      Sexpr_t ob = lamb.car(a);                             a = lamb.cdr(a);
      spec.op_bc = (ob == HASHF) ? NIL : ob;
      spec.red_type = (int) lamb.car_mustbe_int32(a);        a = lamb.cdr(a);
      spec.identity = lamb.car(a);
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
          Sexpr_t pair = lamb.cons(pr.dep_syms[i], pr.dep_vals[i], env_exec);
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
Sexpr_t mop3_cuda_launch(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-launch!");
  ll_try {
    mop3_gc_frame({
      ll_cuda_drain(-1);
      LLCudaKernel *k = ll_cu_kernel_of(lamb, lamb.car(sexpr), me);
      if (k->kind != LLPX_ELEMENTWISE) throw lamb.mk_syserror("%s: not an element-wise kernel", me);
      std::vector<LLCuArr> outs, ins;
      for (Sexpr_t l = lamb.cadr(sexpr); l != NIL; l = lamb.cdr(l)) { LLCuArr x; if (!ll_cu_array(lamb, lamb.car(l), x)) throw lamb.mk_syserror("%s: an output is not a typed array", me); outs.push_back(x); }
      for (Sexpr_t l = lamb.caddr(sexpr); l != NIL; l = lamb.cdr(l)) { LLCuArr x; if (!ll_cu_array(lamb, lamb.car(l), x)) throw lamb.mk_syserror("%s: an input is not a typed array", me); ins.push_back(x); }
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
    CUdeviceptr e = ll_cu_scratch(lamb, LL_SCR_ERR, 16, me, env_exec);
    ll_cu_check(lamb, cuMemsetD32(e, 0, 4), me, "cuMemsetD32");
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
      if (x.elem != ag.elem) throw lamb.mk_syserror("%s: argument %d has the wrong element type", me, pos);
      if (ag.space == LLPS_CONST) {
        bool same = (x.rank == ag.rank);
        for (int e = 0; same && e < 3; e++) if (x.dims[e] != ag.dims[e]) same = false;
        if (!same) throw lamb.mk_syserror("%s: argument %d does not have the shape the constant array was declared with", me, pos);
        if (x.gpu && ll_gpu_pending) ll_gpu_settle(me);
        std::vector<char> &last = k->const_last[j];
        if (last.size() != (size_t) x.nbytes || memcmp(last.data(), x.data, (size_t) x.nbytes) != 0) {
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
  LL_int32 ew[4];
  CUresult r = ll_gpu_wait(ew);
  if (r == CUDA_SUCCESS)
    for (size_t j = 0; j < na; j++)
      if (k->args[j].is_array && k->args[j].space == LLPS_PARAM && k->writes[j]) ll_cu_unstage(lamb, L.st[j], L.arrs[j], me);
  ll_gpu_raise(r, ew, me);
}

// --- (%cuda-launch-indexed kernel dims args) -------------------------------------------------
Sexpr_t mop3_cuda_launch_indexed(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-launch-indexed!");
  ll_try {
    mop3_gc_frame({
      ll_cuda_drain(-1);
      LLCudaKernel *k = ll_cu_kernel_of(lamb, lamb.car(sexpr), me);
      if (k->kind != LLPX_INDEXED) throw lamb.mk_syserror("%s: not an indexed kernel", me);
      std::vector<int> dl = ll_cu_intlist(lamb, lamb.cadr(sexpr));
      if ((int) dl.size() != k->ndims) throw lamb.mk_syserror("%s: the kernel was compiled for %d dimension(s), launched with %d", me, k->ndims, (int) dl.size());
      unsigned ext[3] = {1, 1, 1};
      for (int i = 0; i < k->ndims; i++) { if (dl[(size_t) i] < 0) throw lamb.mk_syserror("%s: negative extent", me); ext[3 - k->ndims + i] = (unsigned) dl[(size_t) i]; }
      std::vector<Sexpr_t> av;
      for (Sexpr_t l = lamb.caddr(sexpr); l != NIL; l = lamb.cdr(l)) av.push_back(lamb.car(l));
      LLCuArgs L(k->args.size());
      L.params.push_back(&L.errd);
      for (int e = 0; e < 3; e++) L.params.push_back(&ext[e]);
      ll_cu_marshal(lamb, k, av, L, me, env_exec);
      std::vector<void *> &params = L.params;
      //! Block shape: the LAST launch index runs along x.
      unsigned bx = 256, by = 1, bz = 1;
      if (k->ndims == 2) { bx = 16; by = 16; }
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
Sexpr_t mop3_cuda_launch_block(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-launch-block!");
  ll_try {
    mop3_gc_frame({
      ll_cuda_drain(-1);
      LLCudaKernel *k = ll_cu_kernel_of(lamb, lamb.car(sexpr), me);
      if (k->kind != LLPX_BLOCK) throw lamb.mk_syserror("%s: not a block kernel", me);
      LL_int64 nb = lamb.cadr(sexpr)->coerce_int64(), nt = lamb.caddr(sexpr)->coerce_int64();
      if (nb < 1 || nb > 0x7fffffff) throw lamb.mk_syserror("%s: blocks must be 1 to 2^31-1", me);
      if (nt < 1 || nt > 1024) throw lamb.mk_syserror("%s: threads per block must be 1 to 1024", me);
      std::vector<Sexpr_t> av;
      for (Sexpr_t l = lamb.cadddr(sexpr); l != NIL; l = lamb.cdr(l)) av.push_back(lamb.car(l));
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
Sexpr_t mop3_cuda_reduce(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-reduce");
  Sexpr_t res = OBJ_VOID;
  ll_try {
    mop3_gc_frame({
      ll_cuda_drain(-1);
      LLCudaKernel *k = ll_cu_kernel_of(lamb, lamb.car(sexpr), me);
      if (k->kind != LLPX_REDUCE) throw lamb.mk_syserror("%s: not a reduction", me);
      std::vector<LLCuArr> ins;
      for (Sexpr_t l = lamb.cadr(sexpr); l != NIL; l = lamb.cdr(l)) { LLCuArr x; if (!ll_cu_array(lamb, lamb.car(l), x)) throw lamb.mk_syserror("%s: an input is not a typed array", me); ins.push_back(x); }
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
Sexpr_t mop3_cuda_kernel_ptx(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-kernel-ptx");
  ll_try {
    LLCudaKernel *k = ll_cu_kernel_of(lamb, lamb.car(sexpr), me);
    return lamb.mk_string(k->ptx.length(), k->ptx.c_str(), env_exec);
  }
  ll_catch();
}

Sexpr_t mop3_cuda_kernel_info(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-kernel-info");
  Sexpr_t res = NIL;
  ll_try {
    mop3_gc_frame({
      LLCudaKernel *k = ll_cu_kernel_of(lamb, lamb.car(sexpr), me);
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
Sexpr_t mop3_cuda_release(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-release!");
  ll_try {
    Sexpr_t cell = lamb.car(sexpr);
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

Sexpr_t mop3_cuda_kernel_count(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec) { (void) sexpr; return lamb.mk_integer(ll_live_kernels, env_exec); }

static LL_int32 ll_cu_tag_of_elem(int elem)
{
  if (elem == LLPX_I32) return Cell::T_INT32;
  if (elem == LLPX_I64) return Cell::T_INT64;
  if (elem == LLPX_F64) return Cell::T_FLOAT64;
  return Cell::T_FLOAT32;
}

//! A new GPU array of `elem` and `dims`: zeroed, or a copy of `host` when given.
static Sexpr_t ll_gpu_array_make(Lamb &lamb, int elem, const std::vector<LL_int32> &dims, const LLCuArr *host,
                                 const char *me, Sexpr_t env_exec)
{
  if (!ll_cu_init()) throw lamb.mk_syserror("%s: no CUDA device", me);
  LL_int64 nelem = 1;
  for (LL_int32 e : dims) { if (e < 0) throw lamb.mk_syserror("%s: negative extent", me); nelem *= e; }
  LL_int64 nbytes = nelem * ll_ptx_elem_size(elem);
  if (nbytes > 0x7fffffff) throw lamb.mk_syserror("%s: larger than 2 GB", me);
  void *p = nullptr;
  ll_cu_check(lamb, ll_gpu_alloc(lamb, &p, (size_t) nbytes, env_exec), me, "cuMemAllocManaged");
  if (host) memcpy(p, host->data, (size_t) nbytes);
  Sexpr_t res = NIL;
  try { res = lamb.mk_array_ext(ll_cu_tag_of_elem(elem), dims.data(), (int) dims.size(), (Bytest_t) p, (LL_int32) nbytes, env_exec); }
  catch (...) { ll_gpu_free(p); throw; }
  return res;
}

//! (%cuda-alloc elem shape-list) -> a zeroed GPU array.
Sexpr_t mop3_cuda_alloc(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("make-cuda-array");
  ll_try {
    int elem = (int) lamb.car_mustbe_int32(sexpr);
    if (elem < LLPX_I32 || elem > LLPX_F64) throw lamb.mk_syserror("%s: unknown element type", me);
    std::vector<int> v = ll_cu_intlist(lamb, lamb.cadr(sexpr));
    if (v.empty() || v.size() > 8) throw lamb.mk_syserror("%s: rank must be 1 to 8", me);
    return ll_gpu_array_make(lamb, elem, std::vector<LL_int32>(v.begin(), v.end()), nullptr, me, env_exec);
  }
  ll_catch();
}

//! (%cuda-array host-array) -> a GPU array holding a copy of it.
Sexpr_t mop3_cuda_array(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-array");
  ll_try {
    ll_gpu_settle(me);                                //!< the copy reads the source on the CPU
    Sexpr_t h = lamb.car(sexpr);
    LLCuArr x;
    if (!ll_cu_array(lamb, h, x)) throw lamb.mk_syserror("%s: not a typed array", me);
    Sexpr_t shape = lamb.car(h);
    LL_int32 slen; ByteVec_t sdata;
    shape->any_bvec_get_info(slen, sdata);
    const LL_int32 *dp; int nd;
    if (shape->type() == Cell::T_BVEC_IMM) { nd = (slen - 1) / 4; dp = (const LL_int32 *) (sdata + 1); }
    else { nd = slen / 4; dp = (const LL_int32 *) sdata; }
    return ll_gpu_array_make(lamb, x.elem, std::vector<LL_int32>(dp, dp + nd), &x, me, env_exec);
  }
  ll_catch();
}

//! (%cuda-free a): free a GPU array's memory now.  The data bytevector is emptied, so a later launch
//! on it raises; the CPU must not read it, since nothing yet stops array-ref from doing so.
Sexpr_t mop3_cuda_free(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-free!");
  (void) env_exec;
  ll_try {
    Sexpr_t a = lamb.car(sexpr);
    Sexpr_t data = a->is_pair() ? lamb.cdr(a) : NIL;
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
  if (elem >= 0 && x.elem != elem) throw lamb.mk_syserror("%s: %s has the wrong element type", me, what);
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

//! (%cuda-blas-transpose out a): out = a transposed, by cublas<t>geam; float32 or float64.
Sexpr_t mop3_cuda_blas_transpose(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-blas-transpose!");
  (void) env_exec;
  ll_try {
    LLCuArr o, a;
    ll_lib_gpu(lamb, lamb.car(sexpr), o, -1, 2, me, "out");
    ll_lib_gpu(lamb, lamb.cadr(sexpr), a, o.elem, 2, me, "the input");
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

struct LLNppiSize  { int width, height; };
struct LLNppiPoint { int x, y; };
static const char *const ll_npp_if[] = { "libnppif.so.13", "libnppif.so.12", "libnppif.so", nullptr };
static const char *const ll_npp_st[] = { "libnppist.so.13", "libnppist.so.12", "libnppist.so", nullptr };
enum { LL_NPP_BORDER_REPLICATE = 2 };

//! NppStreamContext, declared from nppdefs.h (identical in NPP 12 and 13).  NPP 13 has only the
//! `_Ctx` entry points, which NPP 12 also has, so one binding serves both.  [P332]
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
//! (cuda-stencil2d!'s clamp), by nppiFilterBorder_32f_C1R.  float32.
Sexpr_t mop3_cuda_npp_filter(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-npp-filter!");
  (void) env_exec;
  ll_try {
    typedef int (*fn_t)(const float *, int, LLNppiSize, LLNppiPoint, float *, int, LLNppiSize,
                        const float *, LLNppiSize, LLNppiPoint, int, LLNppStreamContext);
    static fn_t fn = nullptr;
    if (!fn) fn = (fn_t) ll_lib_sym(lamb, ll_npp_if, "nppiFilterBorder_32f_C1R_Ctx", me);
    LLCuArr o, a, w;
    ll_lib_gpu(lamb, lamb.car(sexpr), o, LLPX_F32, 2, me, "out");
    ll_lib_gpu(lamb, lamb.cadr(sexpr), a, LLPX_F32, 2, me, "the input");
    if (!ll_cu_array(lamb, lamb.caddr(sexpr), w) || w.elem != LLPX_F32 || w.rank != 2)
      throw lamb.mk_syserror("%s: the weights must be a rank-2 float32 array", me);
    int h = (int) a.dims[1], wd = (int) a.dims[2], kh = (int) w.dims[1], kw = (int) w.dims[2];
    if (o.dims[1] != h || o.dims[2] != wd) throw lamb.mk_syserror("%s: out must have the input's shape", me);
    if (kh % 2 == 0 || kw % 2 == 0) throw lamb.mk_syserror("%s: the weights need odd extents", me);
    float *dk = ll_npp_kernel(lamb, w, me);
    LLNppiSize sz = { wd, h }, ks = { kw, kh };
    LLNppiPoint org = { 0, 0 }, anchor = { kw / 2, kh / 2 };
    int st = fn((const float *) a.data, wd * 4, sz, org, (float *) o.data, wd * 4, sz, dk, ks, anchor, LL_NPP_BORDER_REPLICATE,
                ll_npp_ctx(lamb, me));
    cudaError_t ce = cudaDeviceSynchronize();
    if (st != 0 || ce != cudaSuccess) throw lamb.mk_syserror("%s: NPP status %d", me, st);
    return OBJ_UNDEF;
  }
  ll_catch();
}

//! (%cuda-npp-argmax a) -> the index of a largest element of a rank-1 float32 GPU array, by
//! nppiMaxIndx_32f_C1R.
Sexpr_t mop3_cuda_npp_argmax(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-npp-argmax");
  ll_try {
    typedef int (*buf_t)(LLNppiSize, size_t *, LLNppStreamContext);
    typedef int (*fn_t)(const float *, int, LLNppiSize, unsigned char *, float *, int *, int *, LLNppStreamContext);
    static buf_t bfn = nullptr;
    static fn_t fn = nullptr;
    if (!fn) { bfn = (buf_t) ll_lib_sym(lamb, ll_npp_st, "nppiMaxIndxGetBufferHostSize_32f_C1R_Ctx", me);
               fn  = (fn_t)  ll_lib_sym(lamb, ll_npp_st, "nppiMaxIndx_32f_C1R_Ctx", me); }
    LLCuArr a;
    ll_lib_gpu(lamb, lamb.car(sexpr), a, LLPX_F32, 1, me, "the input");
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
//! `offsetBytes` + `pBase`.  [P332]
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
Sexpr_t mop3_cuda_vpi_convolve(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-vpi-convolve!");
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
    ll_lib_gpu(lamb, lamb.car(sexpr), o, LLPX_F32, 2, me, "out");
    ll_lib_gpu(lamb, lamb.cadr(sexpr), a, LLPX_F32, 2, me, "the input");
    if (!ll_cu_array(lamb, lamb.caddr(sexpr), w) || w.elem != LLPX_F32 || w.rank != 2)
      throw lamb.mk_syserror("%s: the weights must be a rank-2 float32 array", me);
    int border = (int) lamb.car_mustbe_int32(lamb.cdddr(sexpr));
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

//! (%cuda-array? x) -> #t for an array whose data is a live GPU block.
Sexpr_t mop3_cuda_array_q(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  (void) env_exec;
  Sexpr_t a = lamb.car(sexpr);
  bool yes = false;
  if (a->is_pair()) {
    Sexpr_t data = lamb.cdr(a);
    if (data->type() == Cell::T_BVEC_EXT) { LL_int32 n = data->as_int32(); ByteVec_t p = data->as_ByteVec_t(); yes = p && ll_gpu_owns(p, (size_t) n); }
  }
  return yes ? HASHT : HASHF;
}

//! (%cuda-sync [spin-us]) waits for every kernel launched without waiting, and raises any error they
//! recorded.  spin-us, when given, overrides the wait mode for this one wait (0 = sleep).
Sexpr_t mop3_cuda_sync(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-sync!");
  (void) env_exec;
  ll_try {
    LL_int32 spin = ll_wait_spin_us;
    if (sexpr != NIL) spin = lamb.car_mustbe_int32(sexpr);
    if (spin < 0) throw NIL->mk_error("%s: spin time %s us is negative", me, ascii.dec(spin));
    ll_gpu_settle(me, spin);
    return OBJ_VOID;
  }
  ll_catch();
}
//! (%cuda-wait-spin [us]) -> the spin limit in microseconds (0 = sleep); sets it first when given.
Sexpr_t mop3_cuda_wait_spin(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-wait-mode!");
  ll_try {
    if (sexpr != NIL) {
      LL_int32 us = lamb.car_mustbe_int32(sexpr);
      if (us < 0) throw NIL->mk_error("%s: spin time %s us is negative", me, ascii.dec(us));
      ll_wait_spin_us = us;
    }
    return lamb.mk_integer((LL_int64) ll_wait_spin_us, env_exec);
  }
  ll_catch();
}
//! (%cuda-zero-copy [on?]) -> whether launches use large host arrays in place; sets it first when given.
//! Turning it off unregisters every host array, so the next launch copies again.
Sexpr_t mop3_cuda_zero_copy(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  (void) env_exec;
  if (sexpr != NIL) {
    ll_cu_map_on = lamb.car(sexpr) != HASHF;
    if (!ll_cu_map_on) { for (auto &m : ll_cu_maps) cuMemHostUnregister((void *) m.first); ll_cu_maps.clear(); }
  }
  return ll_cu_map_on ? HASHT : HASHF;
}
//! (%cuda-matmul-min host gpu) sets the array-matmul! GPU thresholds (multiply-adds, -1 = never).
Sexpr_t mop3_cuda_matmul_min(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  (void) env_exec;
  ll_mm_min_host = lamb.car(sexpr)->coerce_int64();
  ll_mm_min_gpu  = lamb.cadr(sexpr)->coerce_int64();
  return OBJ_UNDEF;
}
//! (%cuda-matmul-gpu-count) -> array-matmul! calls run on the GPU so far.
Sexpr_t mop3_cuda_matmul_gpu_count(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec) { (void) sexpr; return lamb.mk_integer(ll_mm_gpu_runs, env_exec); }
//! (%cuda-zero-copy-count) -> (registered-since-boot . registered-now) host arrays.
Sexpr_t mop3_cuda_zero_copy_count(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  (void) sexpr;
  Sexpr_t res = NIL;
  mop3_gc_frame({
    Sexpr_t a = lamb.mk_integer(ll_cu_map_count, env_exec);
    rootstack.push(a);
    res = lamb.cons(a, lamb.mk_integer((LL_int64) ll_cu_maps.size(), env_exec), env_exec);
  });
  return res;
}
//! (%cuda-pending?) -> #t while kernels launched without waiting may still be running.
Sexpr_t mop3_cuda_pending_q(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec) { (void) lamb; (void) sexpr; (void) env_exec; return ll_gpu_pending ? HASHT : HASHF; }

Sexpr_t mop3_cuda_array_count(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec) { (void) sexpr; return lamb.mk_integer((LL_int64) ll_gpu_blocks.size(), env_exec); }
Sexpr_t mop3_cuda_copy_count(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)  { (void) sexpr; return lamb.mk_integer(ll_cu_copies + ll_mm_copies, env_exec); }

//! (cuda-mem-info) -> (free-bytes . total-bytes) of device memory, from the driver.
Sexpr_t mop3_cuda_mem_info(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-mem-info");
  Sexpr_t res = NIL;
  (void) sexpr;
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
Sexpr_t mop3_cuda_drain(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  long b = (sexpr != NIL) ? (long) lamb.car_mustbe_int32(sexpr) : -1;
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
Sexpr_t mop3_cuda_stream_new(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("make-cuda-stream");
  (void) sexpr;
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
Sexpr_t mop3_cuda_stream_set(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-with-stream");
  (void) env_exec;
  ll_try { ll_cur_stream = ll_cu_stream_of(lamb, lamb.car(sexpr), me); return OBJ_VOID; }
  ll_catch();
}
Sexpr_t mop3_cuda_stream_q(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  (void) env_exec;
  Sexpr_t c = lamb.car(sexpr);
  return (c->type() == Cell::T_CPP_HEAP && c->prechecked_cppobj_get_deleter() == &ll_cu_stream_destroyer) ? HASHT : HASHF;
}
//! (%cuda-stream-sync s): wait for the work queued on s, and only that
Sexpr_t mop3_cuda_stream_sync(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-stream-sync!");
  (void) env_exec;
  ll_try {
    CUstream st = ll_cu_stream_of(lamb, lamb.car(sexpr), me);
    ll_cu_check(lamb, cuStreamSynchronize(st), me, "cuStreamSynchronize");
    return OBJ_VOID;
  }
  ll_catch();
}
//! (%cuda-copy-async dst src): queue a copy of src into GPU array dst on the current stream and
//! return.  src is a GPU array or a host array; a host array of 64 KB or more is used in place (it
//! is registered with the driver), so the copy runs while the CPU and other streams carry on.  A
//! smaller host array is copied before this returns.
Sexpr_t mop3_cuda_copy_async(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("cuda-copy-async!");
  (void) env_exec;
  ll_try {
    LLCuArr d, x;
    if (!ll_cu_array(lamb, lamb.car(sexpr), d) || !d.gpu) throw lamb.mk_syserror("%s: the destination must be a GPU array", me);
    if (!ll_cu_array(lamb, lamb.cadr(sexpr), x)) throw lamb.mk_syserror("%s: the source is not a typed array", me);
    if (x.elem != d.elem || x.nbytes != d.nbytes) throw lamb.mk_syserror("%s: the arrays differ in element type or size", me);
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
Sexpr_t mop3_cuda_barrier(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec) { (void) lamb; (void) sexpr; (void) env_exec; return OBJ_VOID; }

//! (cuda-atomic-add! a i [j [k]] v) and -max! / -min!: update one element as a single indivisible
//! step and return the value it held before.  max and min take integer arrays only.  On the GPU
//! they are atomic across every thread of the launch; on the CPU they are an ordinary update.
static Sexpr_t ll_cpu_atomic(Lamb &lamb, Sexpr_t sexpr, int op, const char *me, Sexpr_t env_exec)
{
  std::vector<Sexpr_t> av;
  for (Sexpr_t l = sexpr; l != NIL; l = lamb.cdr(l)) av.push_back(lamb.car(l));
  LLCuArr x;
  if (av.size() < 3 || !ll_cu_array(lamb, av[0], x)) throw lamb.mk_syserror("%s: expected an array, indices and a value", me);
  int nidx = (int) av.size() - 2;
  if (nidx != x.rank || nidx > 3) throw lamb.mk_syserror("%s: %d indices for an array of rank %d", me, nidx, x.rank);
  if (op != 0 && (x.elem == LLPX_F32 || x.elem == LLPX_F64)) throw lamb.mk_syserror("%s: needs an integer array", me);
  Sexpr_t v = av.back();
  if (!(v->is_any_int() || v->is_any_real())) throw lamb.mk_syserror("%s: the value must be a number", me);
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
                   n = op == 0 ? (LL_int32) ((uint32_t) o + (uint32_t) b) : op == 1 ? (o > b ? o : b) : (o < b ? o : b);
                   memcpy(p, &n, 4); res = ll_cu_number(lamb, LLPX_I32, &o, env_exec); break; }
  case LLPX_I64: { LL_int64 o, b = v->coerce_int64(), n; memcpy(&o, p, 8);
                   n = op == 0 ? (LL_int64) ((uint64_t) o + (uint64_t) b) : op == 1 ? (o > b ? o : b) : (o < b ? o : b);
                   memcpy(p, &n, 8); res = ll_cu_number(lamb, LLPX_I64, &o, env_exec); break; }
  case LLPX_F32: { LL_float32 o, n; memcpy(&o, p, 4); n = o + v->coerce_float32(); memcpy(p, &n, 4); res = ll_cu_number(lamb, LLPX_F32, &o, env_exec); break; }
  default:       { LL_float64 o, n; memcpy(&o, p, 8); n = o + v->coerce_float64(); memcpy(p, &n, 8); res = ll_cu_number(lamb, LLPX_F64, &o, env_exec); break; }
  }
  return res;
}
Sexpr_t mop3_cuda_atomic_add(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec) { ME("cuda-atomic-add!"); ll_try { return ll_cpu_atomic(lamb, sexpr, 0, me, env_exec); } ll_catch(); }
Sexpr_t mop3_cuda_atomic_max(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec) { ME("cuda-atomic-max!"); ll_try { return ll_cpu_atomic(lamb, sexpr, 1, me, env_exec); } ll_catch(); }
Sexpr_t mop3_cuda_atomic_min(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec) { ME("cuda-atomic-min!"); ll_try { return ll_cpu_atomic(lamb, sexpr, 2, me, env_exec); } ll_catch(); }

//! (%cuda-vector-loads [on?]) -> on?   (cuda-vector-load-count) -> element-wise launches made 4-wide
Sexpr_t mop3_cuda_vector_loads(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  (void) lamb; (void) env_exec;
  if (sexpr != NIL) ll_vec4_on = (lamb.car(sexpr) != HASHF);
  return ll_vec4_on ? HASHT : HASHF;
}
Sexpr_t mop3_cuda_vector_load_count(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec) { (void) sexpr; return lamb.mk_integer(ll_vec4_launches, env_exec); }

Sexpr_t mop3_cuda_device_count(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  (void) sexpr;
  int n = 0;
  if (ll_cu_init()) cuDeviceGetCount(&n);
  return lamb.mk_integer(n, env_exec);
}

Sexpr_t Cuda_install_mop3(Lamb &lamb, Sexpr_t sexpr, Sexpr_t env_exec)
{
  ME("::Cuda_install_mop3()");
  ll_try {

    static const struct { Lamb::Mop3st_t func;  const char *name; } std_procs[] = {
      { mop3_cudaGetDeviceCount,      "cudaGetDeviceCount"      },
      { mop3_cudaGetDeviceProp,       "cudaGetDeviceProperties" },

      { mop3_cudaMalloc,              "cudaMalloc"              },
      { mop3_cudaMallocHost,          "cudaMallocHost"          },
      { mop3_cudaFree,                "cudaFree"                },
      { mop3_cudaMemset,              "cudaMemset"              },
      { mop3_cudaMemcpy,              "cudaMemcpy"              },
      { mop3_cudaStreamCreate,        "cudaStreamCreate"        },
      { mop3_cudaStreamSynchronize,   "cudaStreamSynchronize"   },
      { mop3_cudaDeviceSynchronize,   "cudaDeviceSynchronize"   },

      //! [P90] kernels made from Scheme; the public names are defined in Cuda.scm
      { mop3_cuda_build,              "%cuda-build"             },
      { mop3_cuda_launch,             "%cuda-launch"            },
      { mop3_cuda_sync,               "%cuda-sync"              },
      { mop3_cuda_pending_q,          "%cuda-pending?"          },
      { mop3_cuda_wait_spin,          "%cuda-wait-spin"         },
      { mop3_cuda_zero_copy,          "%cuda-zero-copy"         },
      { mop3_cuda_zero_copy_count,    "%cuda-zero-copy-count"   },
      { mop3_cuda_matmul_min,         "%cuda-matmul-min"        },
      { mop3_cuda_matmul_gpu_count,   "%cuda-matmul-gpu-count"  },
      { mop3_cuda_launch_indexed,     "%cuda-launch-indexed"    },
      { mop3_cuda_launch_block,       "%cuda-launch-block"      },
      { mop3_cuda_stream_new,         "%cuda-stream-new"        },
      { mop3_cuda_stream_set,         "%cuda-stream-set!"       },
      { mop3_cuda_stream_q,           "cuda-stream?"            },
      { mop3_cuda_stream_sync,        "%cuda-stream-sync"       },
      { mop3_cuda_copy_async,         "%cuda-copy-async"        },
      { mop3_cuda_barrier,            "cuda-barrier"            },
      { mop3_cuda_atomic_add,         "cuda-atomic-add!"        },
      { mop3_cuda_atomic_max,         "cuda-atomic-max!"        },
      { mop3_cuda_atomic_min,         "cuda-atomic-min!"        },
      { mop3_cuda_vector_loads,       "%cuda-vector-loads"      },
      { mop3_cuda_vector_load_count,  "cuda-vector-load-count"  },
      { mop3_cuda_reduce,             "%cuda-reduce"            },
      { mop3_cuda_kernel_ptx,         "%cuda-kernel-ptx"        },
      { mop3_cuda_kernel_info,        "%cuda-kernel-info"       },
      { mop3_cuda_release,            "%cuda-release"           },
      { mop3_cuda_kernel_count,       "cuda-kernel-count"       },
      { mop3_cuda_array,              "%cuda-array"             },
      { mop3_cuda_alloc,              "%cuda-alloc"             },
      { mop3_cuda_free,               "%cuda-free"              },
      { mop3_cuda_array_q,            "%cuda-array?"            },
      { mop3_cuda_blas_transpose,     "%cuda-blas-transpose"    },
      { mop3_cuda_npp_filter,         "%cuda-npp-filter"        },
      { mop3_cuda_npp_argmax,         "%cuda-npp-argmax"        },
      { mop3_cuda_vpi_convolve,       "%cuda-vpi-convolve"      },
      { mop3_cuda_array_count,        "cuda-array-count"        },
      { mop3_cuda_copy_count,         "cuda-copy-count"         },
      { mop3_cuda_mem_info,           "cuda-mem-info"           },
      { mop3_cuda_drain,              "cuda-drain!"             },
      { mop3_cuda_device_count,       "cuda-device-count"       },

      { Cuda_install_mop3,            "Cuda-install-mop3"       }
    };

    const int Nstd_procs = sizeof(std_procs)/sizeof(std_procs[0]);

    lamb.log("%s defining %d Mops\n", me, Nstd_procs);
    Sexpr_t env_target = lamb.car(sexpr);
    for (int i=0; i<Nstd_procs; i++) {
      Sexpr_t proc = lamb.mk_Mop3_procst_t(std_procs[i].func, env_exec);
      mop3_gc_frame({ rootstack.push(proc);
          Sexpr_t sym = lamb.mk_symbol(std_procs[i].name, env_exec);
          lamb.dict_bind_bang(env_target, sym, proc, env_exec);
      });
    }

    return OBJ_UNDEF;
  }
  ll_catch();
}
//! @}

#endif  // LL_CUDA
