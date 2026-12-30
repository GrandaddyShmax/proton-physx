/* HIP virtual-memory backing for the 4 GB device window on AMD GPUs through ZLUDA.
 *
 * ZLUDA's Linux libcuda exposes the CUDA driver API PhysX and the bridge use, but its
 * VMM entry points are stubs. HIP itself has the same VMM API (hipMemAddressReserve,
 * hipMemCreate, hipMemMap, hipMemSetAccess), and ZLUDA's runtime allocates through the
 * same HIP primary context, so the window can be reserved/mapped with HIP directly while
 * everything else stays on ZLUDA's libcuda.
 */
#include <dlfcn.h>
#include <stdint.h>
#include <string.h>

#include "internal.h"

typedef int hipError_t;
typedef void *hipMemGenericAllocationHandle_t;

struct hip_location { int type; int id; };
struct hip_alloc_flags {
    unsigned char compressionType;
    unsigned char gpuDirectRDMACapable;
    unsigned short usage;
};
struct hip_alloc_prop {
    int type;
    int requestedHandleType;
    struct hip_location location;
    void *win32HandleMetaData;
    struct hip_alloc_flags allocFlags;
};
struct hip_access_desc { struct hip_location location; int flags; };

static void *hip;
static int (*h_granularity)(size_t *, const struct hip_alloc_prop *, int);
static int (*h_reserve)(void **, size_t, size_t, void *, unsigned long long);
static int (*h_free_addr)(void *, size_t);
static int (*h_create)(hipMemGenericAllocationHandle_t *, size_t, const struct hip_alloc_prop *, unsigned long long);
static int (*h_release)(hipMemGenericAllocationHandle_t);
static int (*h_map)(void *, size_t, size_t, hipMemGenericAllocationHandle_t, unsigned long long);
static int (*h_unmap)(void *, size_t);
static int (*h_set_access)(void *, size_t, const struct hip_access_desc *, size_t);
static int (*h_memset_d8)(void *, unsigned char, size_t);
static int (*h_sync)(void);
static int (*h_htod)(void *, const void *, size_t);
static int (*h_dtoh)(void *, const void *, size_t);
static int (*h_dtod)(void *, const void *, size_t);
static int (*h_htod_async)(void *, const void *, size_t, void *);
static int (*h_dtoh_async)(void *, const void *, size_t, void *);
static int (*h_dtod_async)(void *, const void *, size_t, void *);
static int (*h_memset_async)(void *, unsigned char, size_t, void *);
static int (*h_ctx_sync)(void);

static CUresult hip_result(int r)
{
    if (!r) return CUDA_SUCCESS;
    switch (r) {
    case 2: return CUDA_ERROR_OUT_OF_MEMORY;
    case 1: return CUDA_ERROR_INVALID_VALUE;
    default: return CUDA_ERROR_NOT_SUPPORTED;
    }
}

static void to_hip_prop(struct hip_alloc_prop *hp, const CUmemAllocationProp *p)
{
    memset(hp, 0, sizeof *hp);
    if (!p) return;
    hp->type = p->type;
    hp->requestedHandleType = p->requestedHandleTypes;
    hp->location.type = p->location.type;
    hp->location.id = p->location.id;
    hp->win32HandleMetaData = p->win32HandleMetaData;
    hp->allocFlags.compressionType = p->allocFlags.compressionType;
    hp->allocFlags.gpuDirectRDMACapable = p->allocFlags.gpuDirectRDMACapable;
    hp->allocFlags.usage = p->allocFlags.usage;
}

static void to_hip_access(struct hip_access_desc *hd, const CUmemAccessDesc *d)
{
    hd->location.type = d->location.type;
    hd->location.id = d->location.id;
    hd->flags = d->flags;
}

int hipvmm_init(const char *path)
{
    if (hip) return 0;
    hip = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
    if (!hip) {
        pxb_log(LOG_ERR, "cannot load HIP runtime %s: %s", path ? path : "(null)", dlerror());
        return -1;
    }
#define H(var, sym) if (!(*(void **)&var = dlsym(hip, sym))) goto missing
    H(h_granularity, "hipMemGetAllocationGranularity");
    H(h_reserve, "hipMemAddressReserve");
    H(h_free_addr, "hipMemAddressFree");
    H(h_create, "hipMemCreate");
    H(h_release, "hipMemRelease");
    H(h_map, "hipMemMap");
    H(h_unmap, "hipMemUnmap");
    H(h_set_access, "hipMemSetAccess");
    H(h_memset_d8, "hipMemsetD8");
    H(h_sync, "hipDeviceSynchronize");
    H(h_htod, "hipMemcpyHtoD");
    H(h_dtoh, "hipMemcpyDtoH");
    H(h_dtod, "hipMemcpyDtoD");
    H(h_htod_async, "hipMemcpyHtoDAsync");
    H(h_dtoh_async, "hipMemcpyDtoHAsync");
    H(h_dtod_async, "hipMemcpyDtoDAsync");
    H(h_memset_async, "hipMemsetD8Async");
    H(h_ctx_sync, "hipDeviceSynchronize");
#undef H
    return 0;
missing:
    pxb_log(LOG_ERR, "HIP runtime %s is missing a VMM entry point", path ? path : "(null)");
    dlclose(hip);
    hip = NULL;
    return -1;
}

CUresult hipvmm_cuMemGetAllocationGranularity(size_t *gran, const CUmemAllocationProp *prop, int option)
{
    struct hip_alloc_prop hp;
    to_hip_prop(&hp, prop);
    return hip_result(h_granularity(gran, &hp, option));
}

CUresult hipvmm_cuMemAddressReserve(CUdeviceptr *ptr, size_t size, size_t align, CUdeviceptr addr,
                                    unsigned long long flags)
{
    void *p = NULL;
    int r = h_reserve(&p, size, align, (void *)(uintptr_t)addr, flags);
    if (!r) *ptr = (CUdeviceptr)(uintptr_t)p;
    return hip_result(r);
}

CUresult hipvmm_cuMemAddressFree(CUdeviceptr ptr, size_t size)
{
    return hip_result(h_free_addr((void *)(uintptr_t)ptr, size));
}

CUresult hipvmm_cuMemCreate(CUmemGenericAllocationHandle *handle, size_t size, const CUmemAllocationProp *prop,
                            unsigned long long flags)
{
    struct hip_alloc_prop hp;
    hipMemGenericAllocationHandle_t h = NULL;
    to_hip_prop(&hp, prop);
    int r = h_create(&h, size, &hp, flags);
    if (!r) *handle = (CUmemGenericAllocationHandle)(uintptr_t)h;
    return hip_result(r);
}

CUresult hipvmm_cuMemRelease(CUmemGenericAllocationHandle handle)
{
    return hip_result(h_release((hipMemGenericAllocationHandle_t)(uintptr_t)handle));
}

CUresult hipvmm_cuMemMap(CUdeviceptr ptr, size_t size, size_t offset, CUmemGenericAllocationHandle handle,
                         unsigned long long flags)
{
    return hip_result(h_map((void *)(uintptr_t)ptr, size, offset,
                            (hipMemGenericAllocationHandle_t)(uintptr_t)handle, flags));
}

CUresult hipvmm_cuMemUnmap(CUdeviceptr ptr, size_t size)
{
    return hip_result(h_unmap((void *)(uintptr_t)ptr, size));
}

CUresult hipvmm_cuMemSetAccess(CUdeviceptr ptr, size_t size, const CUmemAccessDesc *desc, size_t count)
{
    struct hip_access_desc hd[8];
    if (!desc || count > sizeof hd / sizeof *hd) return CUDA_ERROR_INVALID_VALUE;
    for (size_t i = 0; i < count; i++) to_hip_access(&hd[i], &desc[i]);
    return hip_result(h_set_access((void *)(uintptr_t)ptr, size, hd, count));
}


CUresult hipvmm_cuCtxSynchronize(void) { return hip_result(h_ctx_sync()); }
CUresult hipvmm_cuMemcpyHtoD_v2(CUdeviceptr dst, const void *src, size_t n)
{ return hip_result(h_htod((void *)(uintptr_t)dst, src, n)); }
CUresult hipvmm_cuMemcpyDtoH_v2(void *dst, CUdeviceptr src, size_t n)
{ return hip_result(h_dtoh(dst, (const void *)(uintptr_t)src, n)); }
CUresult hipvmm_cuMemcpyDtoD_v2(CUdeviceptr dst, CUdeviceptr src, size_t n)
{ return hip_result(h_dtod((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, n)); }
CUresult hipvmm_cuMemcpyHtoDAsync_v2(CUdeviceptr dst, const void *src, size_t n, CUstream s)
{ return hip_result(h_htod_async((void *)(uintptr_t)dst, src, n, (void *)(uintptr_t)s)); }
CUresult hipvmm_cuMemcpyDtoHAsync_v2(void *dst, CUdeviceptr src, size_t n, CUstream s)
{ return hip_result(h_dtoh_async(dst, (const void *)(uintptr_t)src, n, (void *)(uintptr_t)s)); }
CUresult hipvmm_cuMemcpyDtoDAsync_v2(CUdeviceptr dst, CUdeviceptr src, size_t n, CUstream s)
{ return hip_result(h_dtod_async((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, n, (void *)(uintptr_t)s)); }
CUresult hipvmm_cuMemsetD8_v2(CUdeviceptr dst, unsigned char value, size_t n)
{ return hip_result(h_memset_d8((void *)(uintptr_t)dst, value, n)); }
