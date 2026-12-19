#pragma once

// Minimal dynamically-loaded OpenCL API. The editor does not link against an
// OpenCL SDK; it loads the Khronos ICD loader (OpenCL.dll / libOpenCL.so) at
// runtime and resolves the handful of entry points it needs. When OpenCL is not
// installed the loader stays unavailable and callers fall back gracefully.

#include <cstddef>
#include <cstdint>
#include <string>

namespace kcl
{
    using cl_int = int32_t;
    using cl_uint = uint32_t;
    using cl_bool = uint32_t;
    using cl_ulong = uint64_t;
    using cl_bitfield = uint64_t;
    using cl_device_type = cl_bitfield;
    using cl_mem_flags = cl_bitfield;
    using cl_command_queue_properties = cl_bitfield;

    using cl_platform_id = void *;
    using cl_device_id = void *;
    using cl_context = void *;
    using cl_command_queue = void *;
    using cl_mem = void *;
    using cl_program = void *;
    using cl_kernel = void *;
    using cl_event = void *;

    constexpr cl_int CL_SUCCESS = 0;
    constexpr cl_int CL_DEVICE_NOT_FOUND = -1;
    constexpr cl_bool CL_TRUE = 1;
    constexpr cl_bool CL_FALSE = 0;

    constexpr cl_device_type CL_DEVICE_TYPE_DEFAULT = (1ull << 0);
    constexpr cl_device_type CL_DEVICE_TYPE_CPU = (1ull << 1);
    constexpr cl_device_type CL_DEVICE_TYPE_GPU = (1ull << 2);
    constexpr cl_device_type CL_DEVICE_TYPE_ALL = 0xFFFFFFFFull;

    constexpr cl_uint CL_PLATFORM_NAME = 0x0902;
    constexpr cl_uint CL_PLATFORM_VENDOR = 0x0903;

    constexpr cl_uint CL_DEVICE_TYPE_INFO = 0x1000;
    constexpr cl_uint CL_DEVICE_NAME = 0x102B;
    constexpr cl_uint CL_DEVICE_VENDOR = 0x102C;
    constexpr cl_uint CL_DEVICE_AVAILABLE = 0x1027;
    constexpr cl_uint CL_DEVICE_COMPILER_AVAILABLE = 0x1028;
    constexpr cl_uint CL_DEVICE_MAX_COMPUTE_UNITS = 0x1002;
    constexpr cl_uint CL_DEVICE_MAX_WORK_GROUP_SIZE = 0x1004;
    constexpr cl_uint CL_DEVICE_MAX_MEM_ALLOC_SIZE = 0x1010;
    constexpr cl_uint CL_DEVICE_GLOBAL_MEM_SIZE = 0x101F;
    constexpr cl_uint CL_DEVICE_EXTENSIONS = 0x1030;

    constexpr cl_mem_flags CL_MEM_READ_WRITE = (1ull << 0);
    constexpr cl_mem_flags CL_MEM_WRITE_ONLY = (1ull << 1);
    constexpr cl_mem_flags CL_MEM_READ_ONLY = (1ull << 2);
    constexpr cl_mem_flags CL_MEM_COPY_HOST_PTR = (1ull << 5);

    constexpr cl_uint CL_PROGRAM_BUILD_LOG = 0x1183;

    struct Api
    {
        bool loaded = false;
        std::string loadError;
        void *libraryHandle = nullptr;

        cl_int (*clGetPlatformIDs)(cl_uint numEntries, cl_platform_id *platforms,
                                   cl_uint *numPlatforms) = nullptr;
        cl_int (*clGetPlatformInfo)(cl_platform_id platform, cl_uint paramName,
                                    size_t paramValueSize, void *paramValue,
                                    size_t *paramValueSizeRet) = nullptr;
        cl_int (*clGetDeviceIDs)(cl_platform_id platform, cl_device_type deviceType,
                                 cl_uint numEntries, cl_device_id *devices,
                                 cl_uint *numDevices) = nullptr;
        cl_int (*clGetDeviceInfo)(cl_device_id device, cl_uint paramName,
                                  size_t paramValueSize, void *paramValue,
                                  size_t *paramValueSizeRet) = nullptr;

        cl_context (*clCreateContext)(const void *properties, cl_uint numDevices,
                                      const cl_device_id *devices,
                                      void *pfnNotify, void *userData,
                                      cl_int *errcodeRet) = nullptr;
        cl_command_queue (*clCreateCommandQueue)(cl_context context, cl_device_id device,
                                                 cl_command_queue_properties properties,
                                                 cl_int *errcodeRet) = nullptr;
        cl_program (*clCreateProgramWithSource)(cl_context context, cl_uint count,
                                                const char **strings,
                                                const size_t *lengths,
                                                cl_int *errcodeRet) = nullptr;
        cl_int (*clBuildProgram)(cl_program program, cl_uint numDevices,
                                 const cl_device_id *deviceList, const char *options,
                                 void *pfnNotify, void *userData) = nullptr;
        cl_int (*clGetProgramBuildInfo)(cl_program program, cl_device_id device,
                                        cl_uint paramName, size_t paramValueSize,
                                        void *paramValue, size_t *paramValueSizeRet) = nullptr;
        cl_kernel (*clCreateKernel)(cl_program program, const char *kernelName,
                                    cl_int *errcodeRet) = nullptr;
        cl_int (*clSetKernelArg)(cl_kernel kernel, cl_uint argIndex, size_t argSize,
                                 const void *argValue) = nullptr;

        cl_mem (*clCreateBuffer)(cl_context context, cl_mem_flags flags, size_t size,
                                 void *hostPtr, cl_int *errcodeRet) = nullptr;
        cl_int (*clEnqueueWriteBuffer)(cl_command_queue queue, cl_mem buffer,
                                       cl_bool blockingWrite, size_t offset, size_t size,
                                       const void *ptr, cl_uint numEvents,
                                       const cl_event *eventList,
                                       cl_event *event) = nullptr;
        cl_int (*clEnqueueReadBuffer)(cl_command_queue queue, cl_mem buffer,
                                      cl_bool blockingRead, size_t offset, size_t size,
                                      void *ptr, cl_uint numEvents,
                                      const cl_event *eventList,
                                      cl_event *event) = nullptr;
        cl_int (*clEnqueueNDRangeKernel)(cl_command_queue queue, cl_kernel kernel,
                                         cl_uint workDim, const size_t *globalOffset,
                                         const size_t *globalSize, const size_t *localSize,
                                         cl_uint numEvents, const cl_event *eventList,
                                         cl_event *event) = nullptr;
        cl_int (*clFinish)(cl_command_queue queue) = nullptr;
        cl_int (*clFlush)(cl_command_queue queue) = nullptr;

        cl_int (*clReleaseMemObject)(cl_mem mem) = nullptr;
        cl_int (*clReleaseKernel)(cl_kernel kernel) = nullptr;
        cl_int (*clReleaseProgram)(cl_program program) = nullptr;
        cl_int (*clReleaseCommandQueue)(cl_command_queue queue) = nullptr;
        cl_int (*clReleaseContext)(cl_context context) = nullptr;

        bool load();
    };

    /** @brief Returns the process-wide dynamically loaded OpenCL API. */
    Api &api();
}
