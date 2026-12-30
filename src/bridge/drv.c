/* Resolves the CUDA driver API from libcuda.so.1 (NVIDIA's 64-bit driver library, unmodified),
 * or, with PHYSX_BRIDGE_DRIVER=zluda, from ZLUDA's libcuda on AMD with HIP VMM. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "internal.h"

struct pxb_drv drv;
static void *lib;

CUresult drv_load(void)
{
    if (lib) return CUDA_SUCCESS;
    const char *backend = getenv("PHYSX_BRIDGE_DRIVER");
    int zluda = backend && !strcmp(backend, "zluda");
    char self[4096] = "", path[4096] = "", hip_path[4096] = "";
    Dl_info info;
    if (dladdr((void *)drv_load, &info) && info.dli_fname && strlen(info.dli_fname) < sizeof self) {
        strcpy(self, info.dli_fname);
        char *slash = strrchr(self, '/');
        if (slash) *slash = 0;
    }
    const char *chosen = NULL;
    const char *hip_chosen = NULL;
    if (zluda) {
        chosen = getenv("PHYSX_BRIDGE_ZLUDA");
        if (!chosen || !*chosen) {
            snprintf(path, sizeof path, "%s/physx-zluda/libnvcuda.so", self);
            chosen = path;
        }
        hip_chosen = getenv("PHYSX_BRIDGE_HIP");
        if (!hip_chosen || !*hip_chosen) {
            snprintf(hip_path, sizeof hip_path, "%s/physx-zluda/libamdhip64.so.7", self);
            hip_chosen = hip_path;
        }
        if (hipvmm_init(hip_chosen)) return CUDA_ERROR_NO_DEVICE;
    } else {
        chosen = getenv("PHYSX_BRIDGE_CUDA");
        if (!chosen || !*chosen) chosen = "libcuda.so.1";
    }
    void *h = dlopen(chosen, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        pxb_log(LOG_ERR, "cannot load %s: %s", chosen, dlerror());
        return CUDA_ERROR_NO_DEVICE;
    }
    int missing = 0;
#define PXB_X(name, params) \
    if (!(*(void **)&drv.name = dlsym(h, #name))) { \
        pxb_log(LOG_ERR, "%s has no %s (driver too old?)", chosen, #name); \
        missing++; \
    }
    PXB_DRV_FUNCS(PXB_X)
#undef PXB_X
    if (missing) {
        memset(&drv, 0, sizeof drv);
        dlclose(h);
        return CUDA_ERROR_NO_DEVICE;
    }
    if (zluda) {
        /* ZLUDA's Linux libcuda exports these as stubs; HIP provides the real VMM calls. */
        drv.cuMemAddressReserve = hipvmm_cuMemAddressReserve;
        drv.cuMemAddressFree = hipvmm_cuMemAddressFree;
        drv.cuMemGetAllocationGranularity = hipvmm_cuMemGetAllocationGranularity;
        drv.cuMemCreate = hipvmm_cuMemCreate;
        drv.cuMemRelease = hipvmm_cuMemRelease;
        drv.cuMemMap = hipvmm_cuMemMap;
        drv.cuMemUnmap = hipvmm_cuMemUnmap;
        drv.cuMemSetAccess = hipvmm_cuMemSetAccess;
        drv.cuMemsetD8_v2 = hipvmm_cuMemsetD8_v2;
        drv.cuCtxSynchronize = hipvmm_cuCtxSynchronize;
        drv.cuMemcpyHtoD_v2 = hipvmm_cuMemcpyHtoD_v2;
        drv.cuMemcpyDtoH_v2 = hipvmm_cuMemcpyDtoH_v2;
        drv.cuMemcpyDtoD_v2 = hipvmm_cuMemcpyDtoD_v2;
        drv.cuMemcpyHtoDAsync_v2 = hipvmm_cuMemcpyHtoDAsync_v2;
        drv.cuMemcpyDtoHAsync_v2 = hipvmm_cuMemcpyDtoHAsync_v2;
        drv.cuMemcpyDtoDAsync_v2 = hipvmm_cuMemcpyDtoDAsync_v2;
        pxb_log(LOG_INFO, "backend: ZLUDA (%s), HIP VMM (%s)", chosen, hip_chosen);
    }
    lib = h;
    return CUDA_SUCCESS;
}

int drv_is_zluda(void)
{
    const char *backend = getenv("PHYSX_BRIDGE_DRIVER");
    return backend && !strcmp(backend, "zluda");
}

const char *drv_error_name(CUresult r)
{
    const char *s = NULL;
    switch (r) { /* the ones the bridge returns itself, also before libcuda is loaded */
    case CUDA_SUCCESS: return "CUDA_SUCCESS";
    case CUDA_ERROR_INVALID_VALUE: return "CUDA_ERROR_INVALID_VALUE";
    case CUDA_ERROR_OUT_OF_MEMORY: return "CUDA_ERROR_OUT_OF_MEMORY";
    case CUDA_ERROR_NOT_INITIALIZED: return "CUDA_ERROR_NOT_INITIALIZED";
    case CUDA_ERROR_NO_DEVICE: return "CUDA_ERROR_NO_DEVICE";
    case CUDA_ERROR_INVALID_DEVICE: return "CUDA_ERROR_INVALID_DEVICE";
    case CUDA_ERROR_INVALID_CONTEXT: return "CUDA_ERROR_INVALID_CONTEXT";
    case CUDA_ERROR_NOT_SUPPORTED: return "CUDA_ERROR_NOT_SUPPORTED";
    }
    if (lib && drv.cuGetErrorName(r, &s) == CUDA_SUCCESS && s) return s;
    return "CUDA_ERROR_(unknown)";
}
