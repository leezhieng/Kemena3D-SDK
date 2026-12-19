#include "opencl_min.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace kcl
{
    namespace
    {
        template <typename Fn>
        bool loadSymbol(void *library, const char *name, Fn &out)
        {
#ifdef _WIN32
            out = reinterpret_cast<Fn>(GetProcAddress(reinterpret_cast<HMODULE>(library), name));
#else
            out = reinterpret_cast<Fn>(dlsym(library, name));
#endif
            return out != nullptr;
        }
    }

    bool Api::load()
    {
        if (loaded)
            return true;

#ifdef _WIN32
        libraryHandle = reinterpret_cast<void *>(LoadLibraryA("OpenCL.dll"));
        if (!libraryHandle)
        {
            loadError = "OpenCL.dll was not found (no OpenCL runtime installed).";
            return false;
        }
#else
        libraryHandle = dlopen("libOpenCL.so", RTLD_LAZY);
        if (!libraryHandle)
            libraryHandle = dlopen("libOpenCL.so.1", RTLD_LAZY);
        if (!libraryHandle)
        {
            loadError = "libOpenCL.so was not found (install an OpenCL ICD loader).";
            return false;
        }
#endif

        bool ok = true;
        ok &= loadSymbol(libraryHandle, "clGetPlatformIDs", clGetPlatformIDs);
        ok &= loadSymbol(libraryHandle, "clGetPlatformInfo", clGetPlatformInfo);
        ok &= loadSymbol(libraryHandle, "clGetDeviceIDs", clGetDeviceIDs);
        ok &= loadSymbol(libraryHandle, "clGetDeviceInfo", clGetDeviceInfo);
        ok &= loadSymbol(libraryHandle, "clCreateContext", clCreateContext);
        ok &= loadSymbol(libraryHandle, "clCreateCommandQueue", clCreateCommandQueue);
        ok &= loadSymbol(libraryHandle, "clCreateProgramWithSource", clCreateProgramWithSource);
        ok &= loadSymbol(libraryHandle, "clBuildProgram", clBuildProgram);
        ok &= loadSymbol(libraryHandle, "clGetProgramBuildInfo", clGetProgramBuildInfo);
        ok &= loadSymbol(libraryHandle, "clCreateKernel", clCreateKernel);
        ok &= loadSymbol(libraryHandle, "clSetKernelArg", clSetKernelArg);
        ok &= loadSymbol(libraryHandle, "clCreateBuffer", clCreateBuffer);
        ok &= loadSymbol(libraryHandle, "clEnqueueWriteBuffer", clEnqueueWriteBuffer);
        ok &= loadSymbol(libraryHandle, "clEnqueueReadBuffer", clEnqueueReadBuffer);
        ok &= loadSymbol(libraryHandle, "clEnqueueNDRangeKernel", clEnqueueNDRangeKernel);
        ok &= loadSymbol(libraryHandle, "clFinish", clFinish);
        ok &= loadSymbol(libraryHandle, "clFlush", clFlush);
        ok &= loadSymbol(libraryHandle, "clReleaseMemObject", clReleaseMemObject);
        ok &= loadSymbol(libraryHandle, "clReleaseKernel", clReleaseKernel);
        ok &= loadSymbol(libraryHandle, "clReleaseProgram", clReleaseProgram);
        ok &= loadSymbol(libraryHandle, "clReleaseCommandQueue", clReleaseCommandQueue);
        ok &= loadSymbol(libraryHandle, "clReleaseContext", clReleaseContext);

        if (!ok)
        {
            loadError = "OpenCL.dll is missing required entry points.";
            return false;
        }

        loaded = true;
        return true;
    }

    Api &api()
    {
        static Api instance;
        return instance;
    }
}
