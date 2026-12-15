/* cudart32_41_22.dll (the CUDA runtime, stdcall: the callee pops its arguments, as the calls in the library show)
 * as a machine without an NVIDIA GPU sees it: every call that needs a device fails with cudaErrorNoDevice (100),
 * so the libraries that use it (PhysX among them) fall back to the CPU. Frees and registrations of the module's
 * own images succeed. cudaCreateChannelDesc is pure: it fills the struct of four ints and a format at the hidden
 * result pointer (its first argument) and returns that pointer. */
#include "host.h"

#define CUDA_SUCCESS_ 0u
#define CUDA_ERROR_NO_DEVICE_ 100u
#define CUDART "cudart32_41_22.dll"

WINAPI_EXPORT(CUDART, cudaCreateChannelDesc, 6)
{
    uint32_t out = ARG(0);
    if (!void_vm_writable(out, 20)) return 0;
    MEM32(out + 0) = ARG(1);
    MEM32(out + 4) = ARG(2);
    MEM32(out + 8) = ARG(3);
    MEM32(out + 12) = ARG(4);
    MEM32(out + 16) = ARG(5);
    return out;
}

WINAPI_EXPORT(CUDART, cudaGetLastError, 0) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaGetDeviceProperties, 2) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaMalloc, 2) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaMallocHost, 2) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaMemcpy, 4) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaMemcpyAsync, 5) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaMemcpyToSymbolAsync, 6) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaMemset, 3) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaThreadSynchronize, 0) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaBindTexture, 5) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaUnbindTexture, 1) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaLaunch, 1) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaSetupArgument, 3) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaConfigureCall, 4) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaEventCreate, 1) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaEventRecord, 2) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaEventQuery, 1) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaEventSynchronize, 1) { return CUDA_ERROR_NO_DEVICE_; }
WINAPI_EXPORT(CUDART, cudaEventElapsedTime, 3) { return CUDA_ERROR_NO_DEVICE_; }

WINAPI_EXPORT(CUDART, cudaFree, 1) { return CUDA_SUCCESS_; }
WINAPI_EXPORT(CUDART, cudaFreeHost, 1) { return CUDA_SUCCESS_; }
WINAPI_EXPORT(CUDART, cudaGetErrorString, 1)
{
    (void)ARG(0);
    return void_gstrdup("no CUDA-capable device is detected");
}

/* Registration of the module's images and kernels: nothing to load without a device. */
WINAPI_EXPORT(CUDART, __cudaRegisterFatBinary, 1) { return void_galloc(8); }
WINAPI_EXPORT(CUDART, __cudaUnregisterFatBinary, 1) { return 0; }
WINAPI_EXPORT(CUDART, __cudaRegisterFunction, 10) { return 0; }
WINAPI_EXPORT(CUDART, __cudaRegisterVar, 8) { return 0; }
WINAPI_EXPORT(CUDART, __cudaRegisterTexture, 7) { return 0; }
