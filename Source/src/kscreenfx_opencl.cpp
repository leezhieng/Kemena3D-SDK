#include "kscreenfx_opencl.h"
#include "kscreenfx_opencl_kernels.h"
#include "opencl_min.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace kemena
{
    using namespace kcl;

    namespace
    {
        // ---------------------------------------------------------------------
        // Small OpenCL helpers (device selection, buffers, kernel arguments)
        // ---------------------------------------------------------------------
        bool getDeviceString(cl_device_id device, cl_uint param, std::string &out)
        {
            size_t size = 0;
            if (api().clGetDeviceInfo(device, param, 0, nullptr, &size) != CL_SUCCESS || size == 0)
                return false;
            std::vector<char> buffer(size + 1, 0);
            if (api().clGetDeviceInfo(device, param, size, buffer.data(), nullptr) != CL_SUCCESS)
                return false;
            out = std::string(buffer.data());
            return true;
        }

        bool findDevice(int deviceType, cl_platform_id &platformOut,
                        cl_device_id &deviceOut, std::string &nameOut,
                        std::string &errorOut)
        {
            const cl_device_type type =
                (deviceType == 1) ? CL_DEVICE_TYPE_GPU : CL_DEVICE_TYPE_CPU;
            cl_uint platformCount = 0;
            cl_int err = api().clGetPlatformIDs(0, nullptr, &platformCount);
            if (err != CL_SUCCESS || platformCount == 0)
            {
                errorOut = "No OpenCL platforms found.";
                return false;
            }
            std::vector<cl_platform_id> platforms(platformCount);
            if (api().clGetPlatformIDs(platformCount, platforms.data(), nullptr) != CL_SUCCESS)
            {
                errorOut = "Failed to enumerate OpenCL platforms.";
                return false;
            }
            for (cl_platform_id platform : platforms)
            {
                cl_uint deviceCount = 0;
                if (api().clGetDeviceIDs(platform, type, 0, nullptr, &deviceCount) != CL_SUCCESS ||
                    deviceCount == 0)
                    continue;
                std::vector<cl_device_id> devices(deviceCount);
                if (api().clGetDeviceIDs(platform, type, deviceCount, devices.data(), nullptr) !=
                    CL_SUCCESS)
                    continue;
                for (cl_device_id device : devices)
                {
                    cl_bool available = 0;
                    cl_bool compiler = 0;
                    api().clGetDeviceInfo(device, CL_DEVICE_AVAILABLE, sizeof(available),
                                          &available, nullptr);
                    api().clGetDeviceInfo(device, CL_DEVICE_COMPILER_AVAILABLE, sizeof(compiler),
                                          &compiler, nullptr);
                    if (!available || !compiler)
                        continue;
                    platformOut = platform;
                    deviceOut = device;
                    getDeviceString(device, CL_DEVICE_NAME, nameOut);
                    return true;
                }
            }
            errorOut = (deviceType == 1)
                ? "No OpenCL GPU device was found (install a GPU OpenCL runtime)."
                : "No OpenCL CPU device was found.";
            return false;
        }

        bool ensureBuffer(cl_context context, cl_mem &buf, size_t &cap, size_t bytes)
        {
            if (buf != nullptr && cap >= bytes)
                return true;
            if (bytes == 0)
                return false;
            if (buf != nullptr)
            {
                api().clReleaseMemObject(buf);
                buf = nullptr;
                cap = 0;
            }
            cl_int err = CL_SUCCESS;
            buf = api().clCreateBuffer(context, CL_MEM_READ_WRITE, bytes, nullptr, &err);
            if (buf == nullptr || err != CL_SUCCESS)
            {
                buf = nullptr;
                return false;
            }
            cap = bytes;
            return true;
        }

        bool setArgMem(cl_kernel kernel, cl_uint index, cl_mem mem)
        {
            return api().clSetKernelArg(kernel, index, sizeof(cl_mem), &mem) == CL_SUCCESS;
        }
        bool setArgInt(cl_kernel kernel, cl_uint index, int value)
        {
            return api().clSetKernelArg(kernel, index, sizeof(int), &value) == CL_SUCCESS;
        }
        bool setArgFloat(cl_kernel kernel, cl_uint index, float value)
        {
            return api().clSetKernelArg(kernel, index, sizeof(float), &value) == CL_SUCCESS;
        }
        bool setArgFloat16(cl_kernel kernel, cl_uint index, const float *m)
        {
            return api().clSetKernelArg(kernel, index, sizeof(float) * 16, m) == CL_SUCCESS;
        }
    }

    // -------------------------------------------------------------------------
    // Session implementation
    // -------------------------------------------------------------------------
    struct kScreenFxOpenCL::Impl
    {
        std::mutex mutex;
        bool attempted = false;
        bool ok = false;
        cl_context context = nullptr;
        cl_command_queue queue = nullptr;
        cl_program program = nullptr;
        cl_kernel ssgiKernel = nullptr;
        cl_kernel ssrKernel = nullptr;
        cl_kernel blurKernel = nullptr;
        cl_mem colorBuf = nullptr;
        size_t colorBytes = 0;
        cl_mem depthBuf = nullptr;
        size_t depthBytes = 0;
        cl_mem rawBuf = nullptr;
        size_t rawBytes = 0;
        cl_mem blurBuf = nullptr;
        size_t blurBytes = 0;
        std::string deviceName;
        std::string error;

        bool buildSession();
    };

    bool kScreenFxOpenCL::Impl::buildSession()
    {
        Api &cl = api();
        if (!cl.load())
        {
            error = cl.loadError;
            return false;
        }

        // Prefer the GPU; fall back to a CPU OpenCL runtime so the OpenCL
        // effect path can still be used on machines without a GPU driver.
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            const int deviceType = (attempt == 0) ? 1 : 0;
            cl_platform_id platform = nullptr;
            cl_device_id device = nullptr;
            std::string name;
            std::string findError;
            if (!findDevice(deviceType, platform, device, name, findError))
            {
                error = findError;
                continue;
            }

            cl_int err = CL_SUCCESS;
            cl_context newContext =
                cl.clCreateContext(nullptr, 1, &device, nullptr, nullptr, &err);
            if (!newContext || err != CL_SUCCESS)
            {
                error = "Failed to create OpenCL context.";
                continue;
            }
            cl_command_queue newQueue = cl.clCreateCommandQueue(newContext, device, 0, &err);
            if (!newQueue || err != CL_SUCCESS)
            {
                cl.clReleaseContext(newContext);
                error = "Failed to create OpenCL command queue.";
                continue;
            }
            const char *source = screenfxcl::kScreenFxOpenClSource;
            cl_program newProgram =
                cl.clCreateProgramWithSource(newContext, 1, &source, nullptr, &err);
            if (!newProgram || err != CL_SUCCESS)
            {
                cl.clReleaseCommandQueue(newQueue);
                cl.clReleaseContext(newContext);
                error = "Failed to create OpenCL program.";
                continue;
            }
            err = cl.clBuildProgram(newProgram, 1, &device, "-cl-std=CL1.2", nullptr, nullptr);
            if (err != CL_SUCCESS)
            {
                size_t logSize = 0;
                cl.clGetProgramBuildInfo(newProgram, device, CL_PROGRAM_BUILD_LOG, 0, nullptr,
                                         &logSize);
                std::string log;
                if (logSize > 0)
                {
                    std::vector<char> logBuffer(logSize + 1, 0);
                    cl.clGetProgramBuildInfo(newProgram, device, CL_PROGRAM_BUILD_LOG, logSize,
                                             logBuffer.data(), nullptr);
                    log = std::string(logBuffer.data());
                }
                error = "OpenCL screen-fx kernel build failed: " + log;
                cl.clReleaseProgram(newProgram);
                cl.clReleaseCommandQueue(newQueue);
                cl.clReleaseContext(newContext);
                continue;
            }

            cl_kernel newSsgi = cl.clCreateKernel(newProgram, "ssgi_main", &err);
            if (!newSsgi || err != CL_SUCCESS)
            {
                error = "Failed to create ssgi_main kernel.";
                if (newSsgi) cl.clReleaseKernel(newSsgi);
                cl.clReleaseProgram(newProgram);
                cl.clReleaseCommandQueue(newQueue);
                cl.clReleaseContext(newContext);
                continue;
            }
            cl_kernel newSsr = cl.clCreateKernel(newProgram, "ssr_main", &err);
            if (!newSsr || err != CL_SUCCESS)
            {
                error = "Failed to create ssr_main kernel.";
                if (newSsr) cl.clReleaseKernel(newSsr);
                cl.clReleaseKernel(newSsgi);
                cl.clReleaseProgram(newProgram);
                cl.clReleaseCommandQueue(newQueue);
                cl.clReleaseContext(newContext);
                continue;
            }
            cl_kernel newBlur = cl.clCreateKernel(newProgram, "fx_blur_main", &err);
            if (!newBlur || err != CL_SUCCESS)
            {
                error = "Failed to create fx_blur_main kernel.";
                if (newBlur) cl.clReleaseKernel(newBlur);
                cl.clReleaseKernel(newSsr);
                cl.clReleaseKernel(newSsgi);
                cl.clReleaseProgram(newProgram);
                cl.clReleaseCommandQueue(newQueue);
                cl.clReleaseContext(newContext);
                continue;
            }

            context = newContext;
            queue = newQueue;
            program = newProgram;
            ssgiKernel = newSsgi;
            ssrKernel = newSsr;
            blurKernel = newBlur;
            deviceName = name;
            ok = true;
            error.clear();
            return true;
        }
        return false;
    }

    kScreenFxOpenCL &kScreenFxOpenCL::instance()
    {
        static kScreenFxOpenCL inst;
        return inst;
    }

    kScreenFxOpenCL::kScreenFxOpenCL()
        : impl(new Impl())
    {
    }

    kScreenFxOpenCL::~kScreenFxOpenCL()
    {
        // OpenCL objects are intentionally left to process teardown; the
        // dynamically loaded ICD may already be gone during static destruction.
        delete impl;
        impl = nullptr;
    }

    bool kScreenFxOpenCL::available()
    {
        if (!impl)
            return false;
        std::lock_guard<std::mutex> lock(impl->mutex);
        if (!impl->attempted)
        {
            impl->attempted = true;
            impl->ok = impl->buildSession();
        }
        return impl->ok;
    }

    void kScreenFxOpenCL::shutdown()
    {
        if (!impl)
            return;
        std::lock_guard<std::mutex> lock(impl->mutex);
        Api &cl = api();
        auto releaseMem = [&cl](cl_mem &m, size_t &cap)
        {
            if (m != nullptr)
            {
                cl.clReleaseMemObject(m);
                m = nullptr;
            }
            cap = 0;
        };
        releaseMem(impl->colorBuf, impl->colorBytes);
        releaseMem(impl->depthBuf, impl->depthBytes);
        releaseMem(impl->rawBuf, impl->rawBytes);
        releaseMem(impl->blurBuf, impl->blurBytes);
        if (impl->ssgiKernel) { cl.clReleaseKernel(impl->ssgiKernel); impl->ssgiKernel = nullptr; }
        if (impl->ssrKernel) { cl.clReleaseKernel(impl->ssrKernel); impl->ssrKernel = nullptr; }
        if (impl->blurKernel) { cl.clReleaseKernel(impl->blurKernel); impl->blurKernel = nullptr; }
        if (impl->program) { cl.clReleaseProgram(impl->program); impl->program = nullptr; }
        if (impl->queue) { cl.clReleaseCommandQueue(impl->queue); impl->queue = nullptr; }
        if (impl->context) { cl.clReleaseContext(impl->context); impl->context = nullptr; }
        impl->attempted = false;
        impl->ok = false;
    }

    bool kScreenFxOpenCL::runSSGI(const float *srcColor, const float *srcDepth,
                                  int srcWidth, int srcHeight,
                                  const float *proj, const float *invProj,
                                  const kScreenFxSsgiParams &params,
                                  std::vector<float> &outRGBA)
    {
        outRGBA.clear();
        if (!impl || !srcColor || !srcDepth || !proj || !invProj ||
            srcWidth <= 0 || srcHeight <= 0 ||
            params.outWidth <= 0 || params.outHeight <= 0)
            return false;

        std::lock_guard<std::mutex> lock(impl->mutex);
        if (!impl->attempted)
        {
            impl->attempted = true;
            impl->ok = impl->buildSession();
        }
        if (!impl->ok)
            return false;

        Impl &s = *impl;
        Api &cl = api();
        const int outW = params.outWidth;
        const int outH = params.outHeight;
        const size_t colorBytes = (size_t)srcWidth * (size_t)srcHeight * 4 * sizeof(float);
        const size_t depthBytes = (size_t)srcWidth * (size_t)srcHeight * sizeof(float);
        const size_t outBytes = (size_t)outW * (size_t)outH * 4 * sizeof(float);

        if (!ensureBuffer(s.context, s.colorBuf, s.colorBytes, colorBytes) ||
            !ensureBuffer(s.context, s.depthBuf, s.depthBytes, depthBytes) ||
            !ensureBuffer(s.context, s.rawBuf, s.rawBytes, outBytes) ||
            !ensureBuffer(s.context, s.blurBuf, s.blurBytes, outBytes))
            return false;

        if (cl.clEnqueueWriteBuffer(s.queue, s.colorBuf, CL_TRUE, 0, colorBytes, srcColor,
                                    0, nullptr, nullptr) != CL_SUCCESS ||
            cl.clEnqueueWriteBuffer(s.queue, s.depthBuf, CL_TRUE, 0, depthBytes, srcDepth,
                                    0, nullptr, nullptr) != CL_SUCCESS)
            return false;

        cl_uint a = 0;
        if (!setArgMem(s.ssgiKernel, a++, s.colorBuf) ||
            !setArgMem(s.ssgiKernel, a++, s.depthBuf) ||
            !setArgMem(s.ssgiKernel, a++, s.rawBuf) ||
            !setArgInt(s.ssgiKernel, a++, srcWidth) ||
            !setArgInt(s.ssgiKernel, a++, srcHeight) ||
            !setArgInt(s.ssgiKernel, a++, outW) ||
            !setArgInt(s.ssgiKernel, a++, outH) ||
            !setArgFloat16(s.ssgiKernel, a++, proj) ||
            !setArgFloat16(s.ssgiKernel, a++, invProj) ||
            !setArgFloat(s.ssgiKernel, a++, std::max(params.radius, 0.001f)) ||
            !setArgFloat(s.ssgiKernel, a++, params.intensity) ||
            !setArgInt(s.ssgiKernel, a++, std::max(1, params.rays)) ||
            !setArgInt(s.ssgiKernel, a++, std::max(1, params.steps)))
            return false;

        size_t global[2] = {(size_t)outW, (size_t)outH};
        if (cl.clEnqueueNDRangeKernel(s.queue, s.ssgiKernel, 2, nullptr, global, nullptr,
                                      0, nullptr, nullptr) != CL_SUCCESS)
            return false;

        cl_mem readBuf = s.rawBuf;
        const int blurRadius = std::max(0, std::min(3, params.blurRadius));
        if (blurRadius > 0)
        {
            cl_uint b = 0;
            if (!setArgMem(s.blurKernel, b++, s.rawBuf) ||
                !setArgMem(s.blurKernel, b++, s.depthBuf) ||
                !setArgMem(s.blurKernel, b++, s.blurBuf) ||
                !setArgInt(s.blurKernel, b++, outW) ||
                !setArgInt(s.blurKernel, b++, outH) ||
                !setArgInt(s.blurKernel, b++, srcWidth) ||
                !setArgInt(s.blurKernel, b++, srcHeight) ||
                !setArgFloat16(s.blurKernel, b++, invProj) ||
                !setArgInt(s.blurKernel, b++, blurRadius) ||
                !setArgInt(s.blurKernel, b++, 0))
                return false;
            if (cl.clEnqueueNDRangeKernel(s.queue, s.blurKernel, 2, nullptr, global, nullptr,
                                          0, nullptr, nullptr) != CL_SUCCESS)
                return false;
            readBuf = s.blurBuf;
        }

        outRGBA.resize((size_t)outW * (size_t)outH * 4);
        if (cl.clEnqueueReadBuffer(s.queue, readBuf, CL_TRUE, 0, outBytes, outRGBA.data(),
                                   0, nullptr, nullptr) != CL_SUCCESS)
        {
            outRGBA.clear();
            return false;
        }
        return true;
    }

    bool kScreenFxOpenCL::runSSR(const float *srcColor, const float *srcDepth,
                                 int srcWidth, int srcHeight,
                                 const float *proj, const float *invProj,
                                 const kScreenFxSsrParams &params,
                                 std::vector<float> &outRGBA)
    {
        outRGBA.clear();
        if (!impl || !srcColor || !srcDepth || !proj || !invProj ||
            srcWidth <= 0 || srcHeight <= 0 ||
            params.outWidth <= 0 || params.outHeight <= 0)
            return false;

        std::lock_guard<std::mutex> lock(impl->mutex);
        if (!impl->attempted)
        {
            impl->attempted = true;
            impl->ok = impl->buildSession();
        }
        if (!impl->ok)
            return false;

        Impl &s = *impl;
        Api &cl = api();
        const int outW = params.outWidth;
        const int outH = params.outHeight;
        const size_t colorBytes = (size_t)srcWidth * (size_t)srcHeight * 4 * sizeof(float);
        const size_t depthBytes = (size_t)srcWidth * (size_t)srcHeight * sizeof(float);
        const size_t outBytes = (size_t)outW * (size_t)outH * 4 * sizeof(float);

        if (!ensureBuffer(s.context, s.colorBuf, s.colorBytes, colorBytes) ||
            !ensureBuffer(s.context, s.depthBuf, s.depthBytes, depthBytes) ||
            !ensureBuffer(s.context, s.rawBuf, s.rawBytes, outBytes) ||
            !ensureBuffer(s.context, s.blurBuf, s.blurBytes, outBytes))
            return false;

        if (cl.clEnqueueWriteBuffer(s.queue, s.colorBuf, CL_TRUE, 0, colorBytes, srcColor,
                                    0, nullptr, nullptr) != CL_SUCCESS ||
            cl.clEnqueueWriteBuffer(s.queue, s.depthBuf, CL_TRUE, 0, depthBytes, srcDepth,
                                    0, nullptr, nullptr) != CL_SUCCESS)
            return false;

        cl_uint a = 0;
        if (!setArgMem(s.ssrKernel, a++, s.colorBuf) ||
            !setArgMem(s.ssrKernel, a++, s.depthBuf) ||
            !setArgMem(s.ssrKernel, a++, s.rawBuf) ||
            !setArgInt(s.ssrKernel, a++, srcWidth) ||
            !setArgInt(s.ssrKernel, a++, srcHeight) ||
            !setArgInt(s.ssrKernel, a++, outW) ||
            !setArgInt(s.ssrKernel, a++, outH) ||
            !setArgFloat16(s.ssrKernel, a++, proj) ||
            !setArgFloat16(s.ssrKernel, a++, invProj) ||
            !setArgFloat(s.ssrKernel, a++, std::max(params.maxDistance, 0.01f)) ||
            !setArgInt(s.ssrKernel, a++, std::max(1, params.steps)) ||
            !setArgFloat(s.ssrKernel, a++, params.intensity) ||
            !setArgFloat(s.ssrKernel, a++, params.thickness))
            return false;

        size_t global[2] = {(size_t)outW, (size_t)outH};
        if (cl.clEnqueueNDRangeKernel(s.queue, s.ssrKernel, 2, nullptr, global, nullptr,
                                      0, nullptr, nullptr) != CL_SUCCESS)
            return false;

        cl_mem readBuf = s.rawBuf;
        const int blurRadius = std::max(0, std::min(3, params.blurRadius));
        if (blurRadius > 0)
        {
            cl_uint b = 0;
            if (!setArgMem(s.blurKernel, b++, s.rawBuf) ||
                !setArgMem(s.blurKernel, b++, s.depthBuf) ||
                !setArgMem(s.blurKernel, b++, s.blurBuf) ||
                !setArgInt(s.blurKernel, b++, outW) ||
                !setArgInt(s.blurKernel, b++, outH) ||
                !setArgInt(s.blurKernel, b++, srcWidth) ||
                !setArgInt(s.blurKernel, b++, srcHeight) ||
                !setArgFloat16(s.blurKernel, b++, invProj) ||
                !setArgInt(s.blurKernel, b++, blurRadius) ||
                !setArgInt(s.blurKernel, b++, 1))
                return false;
            if (cl.clEnqueueNDRangeKernel(s.queue, s.blurKernel, 2, nullptr, global, nullptr,
                                          0, nullptr, nullptr) != CL_SUCCESS)
                return false;
            readBuf = s.blurBuf;
        }

        outRGBA.resize((size_t)outW * (size_t)outH * 4);
        if (cl.clEnqueueReadBuffer(s.queue, readBuf, CL_TRUE, 0, outBytes, outRGBA.data(),
                                   0, nullptr, nullptr) != CL_SUCCESS)
        {
            outRGBA.clear();
            return false;
        }
        return true;
    }
}
