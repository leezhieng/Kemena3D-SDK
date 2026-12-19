#include "lighting_opencl.h"
#include "lighting_opencl_kernels.h"
#include "lighting_denoise_scale.h"
#include "opencl_min.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace lightingcl
{
    using namespace kcl;

    namespace
    {

        struct Vec4f
        {
            float x, y, z, w;
        };
        struct Vec2f
        {
            float x, y;
        };
        struct Int4
        {
            int x, y, z, w;
        };
        static_assert(sizeof(Vec4f) == 16, "Vec4f must be 16 bytes");
        static_assert(sizeof(Vec2f) == 8, "Vec2f must be 8 bytes");
        static_assert(sizeof(Int4) == 16, "Int4 must be 16 bytes");

        inline Vec4f toV4(const glm::vec3 &v, float w = 0.0f)
        {
            return Vec4f{v.x, v.y, v.z, w};
        }
        inline Vec4f toV4(const glm::vec4 &v)
        {
            return Vec4f{v.x, v.y, v.z, v.w};
        }
        inline glm::vec3 toV3(const Vec4f &v)
        {
            return glm::vec3(v.x, v.y, v.z);
        }

        // ------------------------------------------------------------------
        // OpenCL session cache (one compiled program per device type)
        // ------------------------------------------------------------------
        struct ClSession
        {
            bool attempted = false;
            bool ok = false;
            int deviceType = -1;
            cl_platform_id platform = nullptr;
            cl_device_id device = nullptr;
            cl_context context = nullptr;
            cl_command_queue queue = nullptr;
            cl_program program = nullptr;
            std::map<std::string, cl_kernel> kernels;
            std::string deviceName;
            std::string error;
        };

        std::mutex g_sessionMutex;
        std::mutex g_kernelMutex;
        ClSession g_sessions[2];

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
                if (api().clGetDeviceIDs(platform, type, deviceCount, devices.data(), nullptr) != CL_SUCCESS)
                    continue;
                for (cl_device_id device : devices)
                {
                    cl_bool available = 0;
                    cl_bool compiler = 0;
                    api().clGetDeviceInfo(device, CL_DEVICE_AVAILABLE, sizeof(available), &available, nullptr);
                    api().clGetDeviceInfo(device, CL_DEVICE_COMPILER_AVAILABLE, sizeof(compiler), &compiler, nullptr);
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
                : "No OpenCL CPU device was found (install an OpenCL CPU runtime such as the Intel CPU runtime).";
            return false;
        }

        bool buildSession(ClSession &session, int deviceType)
        {
            session.error.clear();
            if (!api().load())
            {
                session.error = api().loadError;
                return false;
            }
            cl_platform_id platform = nullptr;
            cl_device_id device = nullptr;
            std::string deviceName;
            if (!findDevice(deviceType, platform, device, deviceName, session.error))
                return false;

            cl_int err = CL_SUCCESS;
            cl_context context = api().clCreateContext(nullptr, 1, &device, nullptr, nullptr, &err);
            if (!context || err != CL_SUCCESS)
            {
                session.error = "Failed to create OpenCL context.";
                return false;
            }
            cl_command_queue queue = api().clCreateCommandQueue(context, device, 0, &err);
            if (!queue || err != CL_SUCCESS)
            {
                api().clReleaseContext(context);
                session.error = "Failed to create OpenCL command queue.";
                return false;
            }
            const char *source = kLightingOpenClSource;
            cl_program program = api().clCreateProgramWithSource(context, 1, &source, nullptr, &err);
            if (!program || err != CL_SUCCESS)
            {
                api().clReleaseCommandQueue(queue);
                api().clReleaseContext(context);
                session.error = "Failed to create OpenCL program.";
                return false;
            }
            err = api().clBuildProgram(program, 1, &device, "-cl-std=CL1.2", nullptr, nullptr);
            if (err != CL_SUCCESS)
            {
                size_t logSize = 0;
                api().clGetProgramBuildInfo(program, device, CL_PROGRAM_BUILD_LOG, 0, nullptr, &logSize);
                std::string log;
                if (logSize > 0)
                {
                    std::vector<char> logBuffer(logSize + 1, 0);
                    api().clGetProgramBuildInfo(program, device, CL_PROGRAM_BUILD_LOG,
                                                logSize, logBuffer.data(), nullptr);
                    log = std::string(logBuffer.data());
                }
                session.error = "OpenCL kernel build failed: " + log;
                api().clReleaseProgram(program);
                api().clReleaseCommandQueue(queue);
                api().clReleaseContext(context);
                return false;
            }

            session.deviceType = deviceType;
            session.platform = platform;
            session.device = device;
            session.context = context;
            session.queue = queue;
            session.program = program;
            session.deviceName = deviceName;
            session.ok = true;
            session.error.clear();
            return true;
        }

        ClSession *getSession(int deviceType, std::string &errorOut)
        {
            const int index = (deviceType == 1) ? 1 : 0;
            std::lock_guard<std::mutex> lock(g_sessionMutex);
            ClSession &session = g_sessions[index];
            if (session.ok)
                return &session;
            if (session.attempted)
            {
                errorOut = session.error;
                return nullptr;
            }
            session.attempted = true;
            if (!buildSession(session, deviceType))
            {
                errorOut = session.error;
                return nullptr;
            }
            return &session;
        }

        cl_kernel getKernel(ClSession &session, const char *name)
        {
            std::lock_guard<std::mutex> lock(g_kernelMutex);
            auto it = session.kernels.find(name);
            if (it != session.kernels.end())
                return it->second;
            cl_int err = CL_SUCCESS;
            cl_kernel kernel = api().clCreateKernel(session.program, name, &err);
            if (!kernel || err != CL_SUCCESS)
                return nullptr;
            session.kernels[name] = kernel;
            return kernel;
        }

        template <typename T>
        bool setArg(cl_kernel kernel, cl_uint index, const T &value)
        {
            return api().clSetKernelArg(kernel, index, sizeof(T), &value) == CL_SUCCESS;
        }

        bool setMemArg(cl_kernel kernel, cl_uint index, cl_mem mem)
        {
            return api().clSetKernelArg(kernel, index, sizeof(cl_mem), &mem) == CL_SUCCESS;
        }

        struct MemGuard
        {
            std::vector<cl_mem> mems;
            ~MemGuard()
            {
                for (cl_mem mem : mems)
                {
                    if (mem)
                        api().clReleaseMemObject(mem);
                }
            }
        };

        cl_mem uploadBuffer(ClSession &session, MemGuard &guard, const void *host,
                            size_t bytes, cl_mem_flags flags)
        {
            if (bytes == 0)
                bytes = 16;
            cl_int err = CL_SUCCESS;
            cl_mem mem = api().clCreateBuffer(session.context, flags, bytes,
                                              const_cast<void *>(host), &err);
            if (err != CL_SUCCESS || !mem)
                return nullptr;
            guard.mems.push_back(mem);
            return mem;
        }

        cl_mem scratchBuffer(ClSession &session, MemGuard &guard, size_t bytes,
                             cl_mem_flags flags = CL_MEM_READ_WRITE)
        {
            if (bytes == 0)
                bytes = 16;
            cl_int err = CL_SUCCESS;
            cl_mem mem = api().clCreateBuffer(session.context, flags, bytes, nullptr, &err);
            if (err != CL_SUCCESS || !mem)
                return nullptr;
            guard.mems.push_back(mem);
            return mem;
        }

        bool readBuffer(ClSession &session, cl_mem mem, size_t bytes, void *host)
        {
            return api().clEnqueueReadBuffer(session.queue, mem, CL_TRUE, 0, bytes, host,
                                             0, nullptr, nullptr) == CL_SUCCESS;
        }

        bool writeBuffer(ClSession &session, cl_mem mem, size_t bytes, const void *host)
        {
            return api().clEnqueueWriteBuffer(session.queue, mem, CL_TRUE, 0, bytes, host,
                                              0, nullptr, nullptr) == CL_SUCCESS;
        }

        bool launch(ClSession &session, cl_kernel kernel, size_t global)
        {
            if (!kernel)
                return false;
            return api().clEnqueueNDRangeKernel(session.queue, kernel, 1, nullptr, &global,
                                                nullptr, 0, nullptr, nullptr) == CL_SUCCESS;
        }

        bool finish(ClSession &session)
        {
            return api().clFinish(session.queue) == CL_SUCCESS;
        }

        // ------------------------------------------------------------------
        // Scene buffers
        // ------------------------------------------------------------------
        struct SceneBufs
        {
            cl_mem tris = nullptr;
            cl_mem bvhMin = nullptr;
            cl_mem bvhMax = nullptr;
            cl_mem bvhMeta = nullptr;
            cl_mem lightData = nullptr;
            cl_mem emitterData = nullptr;
            cl_mem envInfo = nullptr;
            cl_mem envMeta = nullptr;
            cl_mem envDiffuse = nullptr;
            cl_mem envReflect = nullptr;
            int lightCount = 0;
            int emitterCount = 0;
            float emitterTotal = 0.0f;
        };

        bool setSceneArgs(ClSession &session, cl_kernel kernel, const SceneBufs &scene)
        {
            bool ok = true;
            ok &= setMemArg(kernel, 0, scene.tris);
            ok &= setMemArg(kernel, 1, scene.bvhMin);
            ok &= setMemArg(kernel, 2, scene.bvhMax);
            ok &= setMemArg(kernel, 3, scene.bvhMeta);
            ok &= setMemArg(kernel, 4, scene.lightData);
            ok &= setArg(kernel, 5, scene.lightCount);
            ok &= setMemArg(kernel, 6, scene.emitterData);
            ok &= setArg(kernel, 7, scene.emitterCount);
            ok &= setArg(kernel, 8, scene.emitterTotal);
            ok &= setMemArg(kernel, 9, scene.envInfo);
            ok &= setMemArg(kernel, 10, scene.envMeta);
            ok &= setMemArg(kernel, 11, scene.envDiffuse);
            ok &= setMemArg(kernel, 12, scene.envReflect);
            return ok;
        }

        // Robust host-side noise estimate (see lighting_denoise_scale.h):
        // median-of-neighbours residual with an 85th percentile so dark/smooth
        // charts cannot collapse sigma to ~0 and fireflies cannot inflate it.
        void estimateSigma(const std::vector<glm::vec3> &img,
                           const std::vector<int> &texelTri,
                           int w, int h, float sigma[3])
        {
            lightingdenoise::estimateNoiseSigma(img, texelTri, w, h, sigma);
        }

        bool uploadMeshVec4(ClSession &session, MemGuard &guard, cl_mem &out,
                            const std::vector<glm::vec3> &values)
        {
            std::vector<Vec4f> packed(values.size());
            for (size_t i = 0; i < values.size(); ++i)
                packed[i] = toV4(values[i]);
            if (packed.empty())
                packed.push_back(Vec4f{0, 0, 0, 0});
            out = uploadBuffer(session, guard, packed.data(),
                               packed.size() * sizeof(Vec4f),
                               CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
            return out != nullptr;
        }

        bool uploadIntVec(ClSession &session, MemGuard &guard, cl_mem &out,
                          const std::vector<int> &values)
        {
            std::vector<int> packed = values;
            if (packed.empty())
                packed.push_back(0);
            out = uploadBuffer(session, guard, packed.data(),
                               packed.size() * sizeof(int),
                               CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
            return out != nullptr;
        }

        bool uploadFloatVec(ClSession &session, MemGuard &guard, cl_mem &out,
                            const std::vector<float> &values)
        {
            std::vector<float> packed = values;
            if (packed.empty())
                packed.push_back(0.0f);
            out = uploadBuffer(session, guard, packed.data(),
                               packed.size() * sizeof(float),
                               CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
            return out != nullptr;
        }
    } // namespace

    struct OpenClBaker::Private
    {
        ClSession *session = nullptr;
        SceneBufs scene;
        MemGuard sceneGuard;
    };

    OpenClBaker::OpenClBaker()
    {
        priv = new Private();
    }

    OpenClBaker::~OpenClBaker()
    {
        ready = false;
        delete priv;
        priv = nullptr;
    }

    bool probeOpenClDevice(int deviceType, std::string &deviceName, std::string &error)
    {
        if (!api().load())
        {
            error = api().loadError;
            return false;
        }
        cl_platform_id platform = nullptr;
        cl_device_id device = nullptr;
        if (!findDevice(deviceType, platform, device, deviceName, error))
            return false;
        error.clear();
        return true;
    }

    bool OpenClBaker::initialize(const OpenClScene &scene, int deviceType)
    {
        ready = false;
        errorMessage.clear();
        deviceNameValue.clear();
        if (!priv)
            return false;

        std::string sessionError;
        ClSession *session = getSession(deviceType, sessionError);
        if (!session)
        {
            errorMessage = sessionError;
            return false;
        }
        priv->session = session;
        deviceNameValue = session->deviceName;

        // Scene buffers are owned by the baker for its lifetime. Release any
        // buffers from a previous (possibly failed) initialize attempt first.
        for (cl_mem mem : priv->sceneGuard.mems)
        {
            if (mem)
                api().clReleaseMemObject(mem);
        }
        priv->sceneGuard.mems.clear();
        SceneBufs &sb = priv->scene;
        sb = SceneBufs{};

        // Triangles (already in BVH leaf order): 9 float4s per triangle.
        {
            std::vector<Vec4f> triData;
            triData.reserve(scene.triangles.size() * 9);
            for (const OpenClTriangle &t : scene.triangles)
            {
                triData.push_back(toV4(t.p[0]));
                triData.push_back(toV4(t.p[1]));
                triData.push_back(toV4(t.p[2]));
                triData.push_back(toV4(t.n[0]));
                triData.push_back(toV4(t.n[1]));
                triData.push_back(toV4(t.n[2]));
                triData.push_back(Vec4f{t.faceN.x, t.faceN.y, t.faceN.z, t.twoSided ? 1.0f : 0.0f});
                triData.push_back(toV4(t.albedo));
                triData.push_back(toV4(t.emission));
            }
            if (triData.empty())
                triData.push_back(Vec4f{0, 0, 0, 0});
            sb.tris = uploadBuffer(*session, priv->sceneGuard,
                                   triData.data(), triData.size() * sizeof(Vec4f),
                                   CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
            if (!sb.tris)
            {
                errorMessage = "Failed to upload triangle buffer to OpenCL device.";
                return false;
            }
        }

        // BVH nodes.
        {
            std::vector<Vec4f> bmin, bmax;
            std::vector<Int4> meta;
            bmin.reserve(scene.bvhNodes.size());
            bmax.reserve(scene.bvhNodes.size());
            meta.reserve(scene.bvhNodes.size());
            for (const OpenClBvhNode &n : scene.bvhNodes)
            {
                bmin.push_back(toV4(n.bmin));
                bmax.push_back(toV4(n.bmax));
                meta.push_back(Int4{n.left, n.right, n.start, n.count});
            }
            if (bmin.empty())
            {
                bmin.push_back(Vec4f{0, 0, 0, 0});
                bmax.push_back(Vec4f{0, 0, 0, 0});
                meta.push_back(Int4{-1, -1, 0, 0});
            }
            sb.bvhMin = uploadBuffer(*session, priv->sceneGuard,
                                     bmin.data(), bmin.size() * sizeof(Vec4f),
                                     CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
            sb.bvhMax = uploadBuffer(*session, priv->sceneGuard,
                                     bmax.data(), bmax.size() * sizeof(Vec4f),
                                     CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
            sb.bvhMeta = uploadBuffer(*session, priv->sceneGuard,
                                      meta.data(), meta.size() * sizeof(Int4),
                                      CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
            if (!sb.bvhMin || !sb.bvhMax || !sb.bvhMeta)
            {
                errorMessage = "Failed to upload BVH buffer to OpenCL device.";
                return false;
            }
        }

        // Lights (4 float4s each).
        {
            std::vector<Vec4f> lightData;
            lightData.reserve(scene.lights.size() * 4);
            for (const OpenClLight &l : scene.lights)
            {
                lightData.push_back(Vec4f{l.diffuse.x, l.diffuse.y, l.diffuse.z, l.power});
                lightData.push_back(Vec4f{l.position.x, l.position.y, l.position.z, (float)l.type});
                lightData.push_back(Vec4f{l.direction.x, l.direction.y, l.direction.z, l.cutOff});
                lightData.push_back(Vec4f{l.outerCutOff, l.constant, l.linear, l.quadratic});
            }
            sb.lightCount = (int)scene.lights.size();
            if (lightData.empty())
                lightData.push_back(Vec4f{0, 0, 0, 0});
            sb.lightData = uploadBuffer(*session, priv->sceneGuard,
                                        lightData.data(), lightData.size() * sizeof(Vec4f),
                                        CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
            if (!sb.lightData)
            {
                errorMessage = "Failed to upload light buffer to OpenCL device.";
                return false;
            }
        }

        // Emissive triangles.
        {
            std::vector<Vec4f> emitters;
            emitters.reserve(scene.emitters.size());
            for (const OpenClEmitter &e : scene.emitters)
                emitters.push_back(Vec4f{(float)e.tri, e.area, e.luminance, e.cdf});
            sb.emitterCount = (int)scene.emitters.size();
            sb.emitterTotal = scene.emitterTotalWeight;
            if (emitters.empty())
                emitters.push_back(Vec4f{-1.0f, 0.0f, 0.0f, 0.0f});
            sb.emitterData = uploadBuffer(*session, priv->sceneGuard,
                                          emitters.data(), emitters.size() * sizeof(Vec4f),
                                          CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
            if (!sb.emitterData)
            {
                errorMessage = "Failed to upload emitter buffer to OpenCL device.";
                return false;
            }
        }

        // Environment.
        {
            const OpenClEnvironment &env = scene.env;
            float envInfo[8] = {
                env.ambient.x, env.ambient.y, env.ambient.z,
                env.fallbackSky.x, env.fallbackSky.y, env.fallbackSky.z,
                env.skyboxStrength, 0.0f};
            int envMeta[4] = {
                env.hasSkybox ? 1 : 0,
                env.includeSkyboxInDiffuse ? 1 : 0,
                env.diffuseSize,
                env.reflectionSize};

            std::vector<Vec4f> diffuseData;
            const size_t diffuseCount = (size_t)std::max(0, env.diffuseSize) *
                                        (size_t)std::max(0, env.diffuseSize) * 6;
            if (env.diffuseSize > 0 && env.diffuseFaces.size() >= diffuseCount)
            {
                diffuseData.resize(diffuseCount);
                for (size_t i = 0; i < diffuseCount; ++i)
                    diffuseData[i] = toV4(env.diffuseFaces[i]);
            }
            else
            {
                envMeta[2] = 0;
                diffuseData.push_back(Vec4f{0, 0, 0, 0});
            }

            std::vector<Vec4f> reflectData;
            const size_t reflectCount = (size_t)std::max(0, env.reflectionSize) *
                                        (size_t)std::max(0, env.reflectionSize) * 6;
            if (env.reflectionSize > 0 && env.reflectionFaces.size() >= reflectCount)
            {
                reflectData.resize(reflectCount);
                for (size_t i = 0; i < reflectCount; ++i)
                    reflectData[i] = toV4(env.reflectionFaces[i]);
            }
            else
            {
                envMeta[3] = 0;
                reflectData.push_back(Vec4f{0, 0, 0, 0});
            }

            sb.envInfo = uploadBuffer(*session, priv->sceneGuard, envInfo, sizeof(envInfo),
                                      CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
            sb.envMeta = uploadBuffer(*session, priv->sceneGuard, envMeta, sizeof(envMeta),
                                      CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
            sb.envDiffuse = uploadBuffer(*session, priv->sceneGuard,
                                         diffuseData.data(), diffuseData.size() * sizeof(Vec4f),
                                         CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
            sb.envReflect = uploadBuffer(*session, priv->sceneGuard,
                                         reflectData.data(), reflectData.size() * sizeof(Vec4f),
                                         CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
            if (!sb.envInfo || !sb.envMeta || !sb.envDiffuse || !sb.envReflect)
            {
                errorMessage = "Failed to upload environment buffers to OpenCL device.";
                return false;
            }
        }

        ready = true;
        return true;
    }

    bool OpenClBaker::bakeLightmap(int w, int h,
                                   const std::vector<glm::vec3> &texelPos,
                                   const std::vector<glm::vec3> &texelNormal,
                                   const std::vector<glm::vec3> &texelGeoNormal,
                                   const std::vector<int> &texelTri,
                                   const std::vector<glm::vec3> &meshPositions,
                                   const std::vector<glm::vec3> &meshNormals,
                                   const std::vector<glm::vec2> &meshTargetUVs,
                                   const std::vector<uint32_t> &meshIndices,
                                   const std::vector<float> &texelBaryU,
                                   const std::vector<float> &texelBaryV,
                                   int samples, int bounces, int meshIndex,
                                   std::vector<glm::vec3> &directOut,
                                   std::vector<glm::vec3> &indirectOut,
                                   const std::atomic<bool> *cancel,
                                   const std::function<void(float)> &progress)
    {
        (void)texelPos;
        (void)texelNormal;
        if (!ready || !priv || !priv->session || w <= 0 || h <= 0)
            return false;
        const size_t count = (size_t)w * h;
        if (texelTri.size() < count || texelGeoNormal.size() < count ||
            texelBaryU.size() < count || texelBaryV.size() < count)
            return false;

        ClSession &session = *priv->session;
        MemGuard guard;

        cl_mem texelTriBuf = uploadBuffer(session, guard, texelTri.data(),
                                          count * sizeof(int),
                                          CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
        cl_mem baryUBuf = uploadBuffer(session, guard, texelBaryU.data(),
                                       count * sizeof(float),
                                       CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
        cl_mem baryVBuf = uploadBuffer(session, guard, texelBaryV.data(),
                                       count * sizeof(float),
                                       CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
        cl_mem geoNormalBuf = nullptr;
        cl_mem meshPosBuf = nullptr;
        cl_mem meshNormBuf = nullptr;
        cl_mem meshUVBuf = nullptr;
        cl_mem meshIdxBuf = nullptr;
        if (!texelTriBuf || !baryUBuf || !baryVBuf ||
            !uploadMeshVec4(session, guard, geoNormalBuf, texelGeoNormal) ||
            !uploadMeshVec4(session, guard, meshPosBuf, meshPositions) ||
            !uploadMeshVec4(session, guard, meshNormBuf, meshNormals))
        {
            errorMessage = "OpenCL lightmap upload failed (texel/mesh buffers).";
            return false;
        }
        {
            std::vector<Vec2f> uvs(meshTargetUVs.size());
            for (size_t i = 0; i < meshTargetUVs.size(); ++i)
                uvs[i] = Vec2f{meshTargetUVs[i].x, meshTargetUVs[i].y};
            if (uvs.empty())
                uvs.push_back(Vec2f{0, 0});
            meshUVBuf = uploadBuffer(session, guard, uvs.data(), uvs.size() * sizeof(Vec2f),
                                     CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
        }
        {
            std::vector<int> idx(meshIndices.size());
            for (size_t i = 0; i < meshIndices.size(); ++i)
                idx[i] = (int)meshIndices[i];
            if (idx.empty())
                idx.push_back(0);
            meshIdxBuf = uploadBuffer(session, guard, idx.data(), idx.size() * sizeof(int),
                                      CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR);
        }
        if (!meshUVBuf || !meshIdxBuf)
        {
            errorMessage = "OpenCL lightmap upload failed (UV/index buffers).";
            return false;
        }

        cl_mem directBuf = scratchBuffer(session, guard, count * sizeof(Vec4f));
        cl_mem indirectBuf = scratchBuffer(session, guard, count * sizeof(Vec4f));
        if (!directBuf || !indirectBuf)
        {
            errorMessage = "OpenCL lightmap output buffer allocation failed.";
            return false;
        }

        cl_kernel kernel = getKernel(session, "bake_lightmap");
        if (!kernel)
        {
            errorMessage = "Missing OpenCL kernel bake_lightmap.";
            return false;
        }

        const int sampleCount = std::max(1, samples);
        const int indirectHits = (bounces <= 1) ? 0 : std::clamp(bounces, 1, 64);
        const int bandRows = std::max(1, std::min(h, 16));

        for (int y0 = 0; y0 < h; y0 += bandRows)
        {
            if (cancel && cancel->load())
                return false;
            const int rows = std::min(bandRows, h - y0);
            bool ok = setSceneArgs(session, kernel, priv->scene);
            ok &= setArg(kernel, 13, 1); // envMode = Diffuse
            ok &= setArg(kernel, 14, w);
            ok &= setArg(kernel, 15, h);
            ok &= setArg(kernel, 16, y0);
            ok &= setMemArg(kernel, 17, texelTriBuf);
            ok &= setMemArg(kernel, 18, baryUBuf);
            ok &= setMemArg(kernel, 19, baryVBuf);
            ok &= setMemArg(kernel, 20, geoNormalBuf);
            ok &= setMemArg(kernel, 21, meshPosBuf);
            ok &= setMemArg(kernel, 22, meshNormBuf);
            ok &= setMemArg(kernel, 23, meshUVBuf);
            ok &= setMemArg(kernel, 24, meshIdxBuf);
            ok &= setArg(kernel, 25, meshIndex);
            ok &= setArg(kernel, 26, sampleCount);
            ok &= setArg(kernel, 27, indirectHits);
            ok &= setMemArg(kernel, 28, directBuf);
            ok &= setMemArg(kernel, 29, indirectBuf);
            if (!ok || !launch(session, kernel, (size_t)rows * (size_t)w) || !finish(session))
            {
                errorMessage = "OpenCL lightmap kernel launch failed.";
                return false;
            }
            if (progress)
                progress((float)(y0 + rows) / (float)h);
        }

        std::vector<Vec4f> hostDirect(count);
        std::vector<Vec4f> hostIndirect(count);
        if (!readBuffer(session, directBuf, count * sizeof(Vec4f), hostDirect.data()) ||
            !readBuffer(session, indirectBuf, count * sizeof(Vec4f), hostIndirect.data()))
        {
            errorMessage = "OpenCL lightmap read-back failed.";
            return false;
        }

        directOut.assign(count, glm::vec3(0.0f));
        indirectOut.assign(count, glm::vec3(0.0f));
        for (size_t i = 0; i < count; ++i)
        {
            if (texelTri[i] < 0)
                continue;
            directOut[i] = toV3(hostDirect[i]);
            indirectOut[i] = toV3(hostIndirect[i]);
        }
        return true;
    }

    // Core OpenCL denoiser working on the arrays/dimensions given by the
    // caller (OpenClBaker::denoise may run it on a downsampled working grid).
    static bool denoiseCore(ClSession &session, std::string &errorMessage,
                            int denoiser, int w, int h,
                            std::vector<glm::vec3> &indirect,
                            const std::vector<int> &texelTri,
                            const std::vector<glm::vec3> &texelPos,
                            const std::vector<glm::vec3> &texelNormal,
                            const std::vector<float> &texelWorldSize,
                            const std::atomic<bool> *cancel)
    {
        if (denoiser <= 0 || w <= 0 || h <= 0)
            return true;
        const size_t count = (size_t)w * h;
        if (indirect.size() < count || texelTri.size() < count)
            return false;

        MemGuard guard;

        std::vector<Vec4f> inputPacked(count);
        for (size_t i = 0; i < count; ++i)
            inputPacked[i] = toV4(indirect[i]);
        // READ_WRITE: multi-pass filters reuse this upload buffer as a
        // ping-pong target, and the firefly prefilter writes its result back.
        cl_mem inBuf = uploadBuffer(session, guard, inputPacked.data(),
                                    count * sizeof(Vec4f),
                                    CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR);
        cl_mem outBuf = scratchBuffer(session, guard, count * sizeof(Vec4f));
        cl_mem triBuf = nullptr;
        if (!uploadIntVec(session, guard, triBuf, texelTri))
        {
            errorMessage = "OpenCL denoiser upload failed (texelTri).";
            return false;
        }
        if (!inBuf || !outBuf || !triBuf)
        {
            errorMessage = "OpenCL denoiser buffer allocation failed.";
            return false;
        }

        cl_mem posBuf = nullptr;
        cl_mem normalBuf = nullptr;
        cl_mem worldSizeBuf = nullptr;
        const bool needsGeometry = (denoiser == (int)ClDenoiser::Bilateral ||
                                    denoiser == (int)ClDenoiser::ATrous ||
                                    denoiser == (int)ClDenoiser::BM3D ||
                                    denoiser == (int)ClDenoiser::LFBM5D ||
                                    denoiser == (int)ClDenoiser::NLM);
        if (needsGeometry)
        {
            if (texelPos.size() < count || texelNormal.size() < count ||
                texelWorldSize.size() < count)
                return false;
            if (!uploadMeshVec4(session, guard, posBuf, texelPos) ||
                !uploadMeshVec4(session, guard, normalBuf, texelNormal) ||
                !uploadFloatVec(session, guard, worldSizeBuf, texelWorldSize))
            {
                errorMessage = "OpenCL denoiser upload failed (geometry).";
                return false;
            }
        }

        // Remove isolated Monte Carlo fireflies before any denoiser runs.
        // Two passes ping-pong inBuf -> outBuf -> inBuf so the selected
        // denoiser keeps reading the cleaned image from inBuf.
        {
            // Robust global brightness scale (75th percentile luminance) used
            // as a floor by the firefly clamp.
            std::vector<float> lums;
            const size_t stride = std::max<size_t>(1, count / 262144);
            lums.reserve(count / stride + 1);
            for (size_t i = 0; i < count; i += stride)
            {
                if (texelTri[i] < 0)
                    continue;
                const glm::vec3 &v = indirect[i];
                if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z))
                    continue;
                lums.push_back(0.2126f * v.x + 0.7152f * v.y + 0.0722f * v.z);
            }
            float globalLum = 0.0f;
            if (!lums.empty())
            {
                const size_t p75 = std::min(lums.size() - 1, (lums.size() * 3) / 4);
                std::nth_element(lums.begin(), lums.begin() + (std::ptrdiff_t)p75, lums.end());
                globalLum = lums[p75];
            }

            cl_kernel fireflyKernel = getKernel(session, "firefly_prefilter");
            if (!fireflyKernel)
            {
                errorMessage = "Missing OpenCL kernel firefly_prefilter.";
                return false;
            }
            for (int pass = 0; pass < 2; ++pass)
            {
                if (cancel && cancel->load())
                    return false;
                cl_mem pfIn = (pass == 0) ? inBuf : outBuf;
                cl_mem pfOut = (pass == 0) ? outBuf : inBuf;
                bool ok = true;
                ok &= setMemArg(fireflyKernel, 0, pfIn);
                ok &= setMemArg(fireflyKernel, 1, pfOut);
                ok &= setMemArg(fireflyKernel, 2, triBuf);
                ok &= setArg(fireflyKernel, 3, w);
                ok &= setArg(fireflyKernel, 4, h);
                ok &= setArg(fireflyKernel, 5, globalLum);
                if (!ok || !launch(session, fireflyKernel, count) || !finish(session))
                {
                    errorMessage = "OpenCL firefly prefilter failed.";
                    return false;
                }
            }
        }

        const int den = denoiser;
        if (den == (int)ClDenoiser::Gaussian ||
            den == (int)ClDenoiser::Bilateral ||
            den == (int)ClDenoiser::ATrous ||
            den == (int)ClDenoiser::Median)
        {
            cl_mem curIn = inBuf;
            cl_mem curOut = outBuf;
            int passes = 1;
            int startStep = 1;
            bool doubleStep = false;
            const char *kernelName = "denoise_median";
            if (den == (int)ClDenoiser::Gaussian)
            {
                passes = 2;
                kernelName = "denoise_gaussian";
            }
            else if (den == (int)ClDenoiser::Bilateral)
            {
                passes = 1;
                startStep = 1;
                kernelName = "denoise_edge_aware";
            }
            else if (den == (int)ClDenoiser::ATrous)
            {
                passes = 2;
                startStep = 1;
                doubleStep = true;
                kernelName = "denoise_edge_aware";
            }
            cl_kernel kernel = getKernel(session, kernelName);
            if (!kernel)
            {
                errorMessage = std::string("Missing OpenCL kernel ") + kernelName;
                return false;
            }
            for (int pass = 0; pass < passes; ++pass)
            {
                if (cancel && cancel->load())
                    return false;
                bool ok = true;
                ok &= setMemArg(kernel, 0, curIn);
                ok &= setMemArg(kernel, 1, curOut);
                ok &= setMemArg(kernel, 2, triBuf);
                if (den == (int)ClDenoiser::Gaussian || den == (int)ClDenoiser::Median)
                {
                    ok &= setArg(kernel, 3, w);
                    ok &= setArg(kernel, 4, h);
                    ok &= launch(session, kernel, count);
                }
                else
                {
                    const int step = doubleStep ? (startStep << pass) : startStep;
                    ok &= setMemArg(kernel, 3, posBuf);
                    ok &= setMemArg(kernel, 4, normalBuf);
                    ok &= setMemArg(kernel, 5, worldSizeBuf);
                    ok &= setArg(kernel, 6, w);
                    ok &= setArg(kernel, 7, h);
                    ok &= setArg(kernel, 8, step);
                    ok &= launch(session, kernel, count);
                }
                if (!ok || !finish(session))
                {
                    errorMessage = std::string("OpenCL denoiser kernel failed: ") + kernelName;
                    return false;
                }
                std::swap(curIn, curOut);
            }
            std::vector<Vec4f> result(count);
            if (!readBuffer(session, curIn, count * sizeof(Vec4f), result.data()))
            {
                errorMessage = "OpenCL denoiser read-back failed.";
                return false;
            }
            for (size_t i = 0; i < count; ++i)
                indirect[i] = toV3(result[i]);
            return true;
        }

        if (den == (int)ClDenoiser::NLM)
        {
            float sigma[3];
            estimateSigma(indirect, texelTri, w, h, sigma);
            const float sigmaSqSum = sigma[0] * sigma[0] + sigma[1] * sigma[1] +
                                     sigma[2] * sigma[2];
            // Patch-based NLM (tkarabela/nlmeans style): the weighted SSD of
            // two 5x5 supports has E[D] ~= 2*sigmaSqSum for independent noise,
            // so h^2 = 6*sigmaSqSum keeps similar patches strongly blended.
            const float h2 = std::max(6.0f * sigmaSqSum, 1e-8f);
            const int searchRadius = 4;
            cl_kernel kernel = getKernel(session, "denoise_nlm");
            if (!kernel)
            {
                errorMessage = "Missing OpenCL kernel denoise_nlm.";
                return false;
            }
            bool ok = true;
            ok &= setMemArg(kernel, 0, inBuf);
            ok &= setMemArg(kernel, 1, outBuf);
            ok &= setMemArg(kernel, 2, triBuf);
            ok &= setMemArg(kernel, 3, posBuf);
            ok &= setMemArg(kernel, 4, normalBuf);
            ok &= setMemArg(kernel, 5, worldSizeBuf);
            ok &= setArg(kernel, 6, w);
            ok &= setArg(kernel, 7, h);
            ok &= setArg(kernel, 8, h2);
            ok &= setArg(kernel, 9, searchRadius);
            if (!ok || !launch(session, kernel, count) || !finish(session))
            {
                errorMessage = "OpenCL NLM kernel failed.";
                return false;
            }
            std::vector<Vec4f> result(count);
            if (!readBuffer(session, outBuf, count * sizeof(Vec4f), result.data()))
            {
                errorMessage = "OpenCL NLM read-back failed.";
                return false;
            }
            for (size_t i = 0; i < count; ++i)
                indirect[i] = toV3(result[i]);
            return true;
        }

        if (den == (int)ClDenoiser::BM3D || den == (int)ClDenoiser::LFBM5D)
        {
            const bool guided = (den == (int)ClDenoiser::LFBM5D);
            const int blockSize = 4;
            const int step = 3;
            const int searchRadius = guided ? 10 : 6;
            const int maxMatches = 8;
            const float lambda = guided ? 2.5f : 2.8f;
            if (w < blockSize || h < blockSize)
                return true;

            float sigma[3];
            estimateSigma(indirect, texelTri, w, h, sigma);
            const float sigmaAvg2 = std::max(1e-6f,
                (sigma[0] * sigma[0] + sigma[1] * sigma[1] + sigma[2] * sigma[2]) / 3.0f);

            std::vector<int> xs, ys;
            for (int x = 0; x + blockSize <= w; x += step)
                xs.push_back(x);
            if (xs.empty() || xs.back() != w - blockSize)
                xs.push_back(w - blockSize);
            for (int y = 0; y + blockSize <= h; y += step)
                ys.push_back(y);
            if (ys.empty() || ys.back() != h - blockSize)
                ys.push_back(h - blockSize);
            if (xs.empty() || ys.empty())
                return true;

            cl_mem guideBuf = scratchBuffer(session, guard, count * sizeof(float));
            cl_mem accR = scratchBuffer(session, guard, count * sizeof(float));
            cl_mem accG = scratchBuffer(session, guard, count * sizeof(float));
            cl_mem accB = scratchBuffer(session, guard, count * sizeof(float));
            cl_mem weightBuf = scratchBuffer(session, guard, count * sizeof(float));
            cl_mem stage1Buf = scratchBuffer(session, guard, count * sizeof(Vec4f));
            cl_mem outBuf2 = scratchBuffer(session, guard, count * sizeof(Vec4f));
            cl_mem xsBuf = nullptr;
            cl_mem ysBuf = nullptr;
            if (!uploadIntVec(session, guard, xsBuf, xs) ||
                !uploadIntVec(session, guard, ysBuf, ys))
            {
                errorMessage = "OpenCL BM3D upload failed (block grid).";
                return false;
            }
            if (!guideBuf || !accR || !accG || !accB || !weightBuf ||
                !stage1Buf || !outBuf2 || !xsBuf || !ysBuf)
            {
                errorMessage = "OpenCL BM3D buffer allocation failed.";
                return false;
            }

            cl_kernel guideKernel = getKernel(session, "compute_guide");
            cl_kernel stageKernel = getKernel(session, "bm3d_stage");
            cl_kernel normKernel = getKernel(session, "bm3d_normalize");
            cl_kernel clearKernel = getKernel(session, "clear_f1");
            if (!guideKernel || !stageKernel || !normKernel || !clearKernel)
            {
                errorMessage = "Missing OpenCL BM3D kernels.";
                return false;
            }

            const int blockGrid = (int)(xs.size() * ys.size());
            auto clearAccum = [&]() -> bool
            {
                bool ok = true;
                auto clearOne = [&](cl_mem mem)
                {
                    ok &= setMemArg(clearKernel, 0, mem);
                    ok &= setArg(clearKernel, 1, (int)count);
                    ok &= launch(session, clearKernel, count);
                };
                clearOne(accR);
                clearOne(accG);
                clearOne(accB);
                clearOne(weightBuf);
                return ok && finish(session);
            };
            auto computeGuide = [&](cl_mem pilotMem, int usePilot) -> bool
            {
                bool ok = true;
                ok &= setMemArg(guideKernel, 0, inBuf);
                ok &= setMemArg(guideKernel, 1, pilotMem);
                ok &= setMemArg(guideKernel, 2, triBuf);
                ok &= setArg(guideKernel, 3, usePilot);
                ok &= setArg(guideKernel, 4, (int)count);
                ok &= setMemArg(guideKernel, 5, guideBuf);
                return ok && launch(session, guideKernel, count) && finish(session);
            };
            auto runStage = [&](cl_mem pilotMem, int usePilot) -> bool
            {
                bool ok = true;
                ok &= setMemArg(stageKernel, 0, inBuf);
                ok &= setMemArg(stageKernel, 1, pilotMem);
                ok &= setMemArg(stageKernel, 2, guideBuf);
                ok &= setMemArg(stageKernel, 3, triBuf);
                ok &= setMemArg(stageKernel, 4, normalBuf);
                ok &= setMemArg(stageKernel, 5, xsBuf);
                ok &= setMemArg(stageKernel, 6, ysBuf);
                ok &= setArg(stageKernel, 7, (int)xs.size());
                ok &= setArg(stageKernel, 8, (int)ys.size());
                ok &= setArg(stageKernel, 9, w);
                ok &= setArg(stageKernel, 10, h);
                ok &= setArg(stageKernel, 11, maxMatches);
                ok &= setArg(stageKernel, 12, searchRadius);
                ok &= setArg(stageKernel, 13, lambda);
                ok &= setArg(stageKernel, 14, sigma[0]);
                ok &= setArg(stageKernel, 15, sigma[1]);
                ok &= setArg(stageKernel, 16, sigma[2]);
                ok &= setArg(stageKernel, 17, sigmaAvg2);
                ok &= setArg(stageKernel, 18, guided ? 1 : 0);
                ok &= setArg(stageKernel, 19, usePilot);
                ok &= setMemArg(stageKernel, 20, accR);
                ok &= setMemArg(stageKernel, 21, accG);
                ok &= setMemArg(stageKernel, 22, accB);
                ok &= setMemArg(stageKernel, 23, weightBuf);
                return ok && launch(session, stageKernel, (size_t)blockGrid) && finish(session);
            };
            auto normalize = [&](cl_mem inputMem, cl_mem outputMem) -> bool
            {
                bool ok = true;
                ok &= setMemArg(normKernel, 0, accR);
                ok &= setMemArg(normKernel, 1, accG);
                ok &= setMemArg(normKernel, 2, accB);
                ok &= setMemArg(normKernel, 3, weightBuf);
                ok &= setMemArg(normKernel, 4, inputMem);
                ok &= setMemArg(normKernel, 5, outputMem);
                ok &= setMemArg(normKernel, 6, triBuf);
                ok &= setArg(normKernel, 7, (int)count);
                return ok && launch(session, normKernel, count) && finish(session);
            };

            // Stage 1: hard thresholding.
            if (cancel && cancel->load())
                return false;
            if (!computeGuide(inBuf, 0) || !clearAccum() || !runStage(inBuf, 0) ||
                !normalize(inBuf, stage1Buf))
            {
                errorMessage = "OpenCL BM3D stage 1 failed.";
                return false;
            }
            // Stage 2: Wiener filtering using stage 1 as pilot.
            if (cancel && cancel->load())
                return false;
            if (!computeGuide(stage1Buf, 1) || !clearAccum() || !runStage(stage1Buf, 1) ||
                !normalize(inBuf, outBuf2))
            {
                errorMessage = "OpenCL BM3D stage 2 failed.";
                return false;
            }
            std::vector<Vec4f> result(count);
            if (!readBuffer(session, outBuf2, count * sizeof(Vec4f), result.data()))
            {
                errorMessage = "OpenCL BM3D read-back failed.";
                return false;
            }
            for (size_t i = 0; i < count; ++i)
                indirect[i] = toV3(result[i]);
            return true;
        }

        return true;
    }

    bool OpenClBaker::denoise(int denoiser, int w, int h,
                              std::vector<glm::vec3> &indirect,
                              const std::vector<int> &texelTri,
                              const std::vector<glm::vec3> &texelPos,
                              const std::vector<glm::vec3> &texelNormal,
                              const std::vector<float> &texelWorldSize,
                              const std::atomic<bool> *cancel)
    {
        if (!ready || !priv || !priv->session)
            return false;
        if (denoiser <= 0 || w <= 0 || h <= 0)
            return true;
        const size_t count = (size_t)w * h;
        if (indirect.size() < count || texelTri.size() < count)
            return false;

        ClSession &session = *priv->session;
        const int factor = lightingdenoise::filterDownsampleFactor(w, h);
        if (factor <= 1)
            return denoiseCore(session, errorMessage, denoiser, w, h, indirect,
                               texelTri, texelPos, texelNormal, texelWorldSize, cancel);

        // Filter on a bounded working grid (~192 max) so the denoiser's
        // spatial support covers a consistent fraction of UV space at any
        // lightmap resolution and the GPU cost stays bounded.
        lightingdenoise::CoarseGrid coarse;
        lightingdenoise::downsample(w, h, factor, indirect, texelTri, texelPos,
                                    texelNormal, texelWorldSize, coarse);
        if (coarse.tri.empty())
            return true;
        if (!denoiseCore(session, errorMessage, denoiser,
                         coarse.width, coarse.height, coarse.values,
                         coarse.tri, coarse.pos, coarse.normal, coarse.worldSize,
                         cancel))
            return false;
        lightingdenoise::upsample(w, h, factor, coarse, texelTri, texelPos,
                                  texelNormal, texelWorldSize, indirect);
        return true;
    }

    bool OpenClBaker::bakeLightProbes(const std::vector<glm::vec3> &positions,
                                      int samples, int hits, bool includeSkyInProbes,
                                      std::vector<glm::vec3> &irradianceOut,
                                      const std::atomic<bool> *cancel)
    {
        irradianceOut.clear();
        if (!ready || !priv || !priv->session)
            return false;
        if (positions.empty())
            return true;
        ClSession &session = *priv->session;
        MemGuard guard;

        const int probeCount = (int)positions.size();
        const int sampleCount = std::max(1, samples);
        const int hitCount = std::max(1, hits);

        cl_mem posBuf = nullptr;
        if (!uploadMeshVec4(session, guard, posBuf, positions))
        {
            errorMessage = "OpenCL light probe upload failed.";
            return false;
        }
        std::vector<float> zeros((size_t)probeCount, 0.0f);
        cl_mem accR = uploadBuffer(session, guard, zeros.data(), zeros.size() * sizeof(float),
                                   CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR);
        cl_mem accG = uploadBuffer(session, guard, zeros.data(), zeros.size() * sizeof(float),
                                   CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR);
        cl_mem accB = uploadBuffer(session, guard, zeros.data(), zeros.size() * sizeof(float),
                                   CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR);
        if (!posBuf || !accR || !accG || !accB)
        {
            errorMessage = "OpenCL light probe buffer allocation failed.";
            return false;
        }
        cl_kernel kernel = getKernel(session, "bake_light_probes");
        if (!kernel)
        {
            errorMessage = "Missing OpenCL kernel bake_light_probes.";
            return false;
        }
        bool ok = setSceneArgs(session, kernel, priv->scene);
        ok &= setArg(kernel, 13, includeSkyInProbes ? 2 : 0); // envMode Probe / None
        ok &= setArg(kernel, 14, probeCount);
        ok &= setArg(kernel, 15, sampleCount);
        ok &= setArg(kernel, 16, hitCount);
        ok &= setMemArg(kernel, 17, posBuf);
        ok &= setMemArg(kernel, 18, accR);
        ok &= setMemArg(kernel, 19, accG);
        ok &= setMemArg(kernel, 20, accB);
        if (!ok || !launch(session, kernel, (size_t)probeCount * (size_t)sampleCount) ||
            !finish(session))
        {
            errorMessage = "OpenCL light probe kernel failed.";
            return false;
        }
        if (cancel && cancel->load())
            return false;

        std::vector<float> r(probeCount), g(probeCount), b(probeCount);
        if (!readBuffer(session, accR, r.size() * sizeof(float), r.data()) ||
            !readBuffer(session, accG, g.size() * sizeof(float), g.data()) ||
            !readBuffer(session, accB, b.size() * sizeof(float), b.data()))
        {
            errorMessage = "OpenCL light probe read-back failed.";
            return false;
        }
        irradianceOut.resize(probeCount);
        const float invSamples = 1.0f / (float)sampleCount;
        for (int i = 0; i < probeCount; ++i)
        {
            auto sanitize = [invSamples](float v) -> float
            {
                if (!std::isfinite(v))
                    return 0.0f;
                return std::clamp(v * invSamples, 0.0f, 8.0f);
            };
            irradianceOut[i] = glm::vec3(sanitize(r[i]), sanitize(g[i]), sanitize(b[i]));
        }
        return true;
    }

    bool OpenClBaker::bakeReflectionProbe(const glm::vec3 &position, int resolution,
                                          int samples, int bounces,
                                          std::vector<glm::vec4> &facesOut,
                                          const std::atomic<bool> *cancel)
    {
        facesOut.clear();
        if (!ready || !priv || !priv->session)
            return false;
        const int size = std::max(1, resolution);
        const int sampleCount = std::max(1, samples);
        const int bounceCount = std::max(1, bounces);
        const size_t totalPixels = (size_t)6 * (size_t)size * (size_t)size;
        ClSession &session = *priv->session;
        MemGuard guard;

        std::vector<float> zeros(totalPixels, 0.0f);
        cl_mem accR = uploadBuffer(session, guard, zeros.data(), zeros.size() * sizeof(float),
                                   CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR);
        cl_mem accG = uploadBuffer(session, guard, zeros.data(), zeros.size() * sizeof(float),
                                   CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR);
        cl_mem accB = uploadBuffer(session, guard, zeros.data(), zeros.size() * sizeof(float),
                                   CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR);
        if (!accR || !accG || !accB)
        {
            errorMessage = "OpenCL reflection probe buffer allocation failed.";
            return false;
        }
        cl_kernel kernel = getKernel(session, "bake_reflection_probe");
        if (!kernel)
        {
            errorMessage = "Missing OpenCL kernel bake_reflection_probe.";
            return false;
        }
        // Position-derived salt keeps noise patterns different between probes.
        auto positionHash = [](float v) -> uint32_t
        {
            return (uint32_t)(int32_t)std::lround(v * 1000.0f);
        };
        const uint32_t salt = (positionHash(position.x) * 73856093u) ^
                              (positionHash(position.y) * 19349663u) ^
                              (positionHash(position.z) * 83492791u);

        bool ok = setSceneArgs(session, kernel, priv->scene);
        ok &= setArg(kernel, 13, 3); // envMode = Reflection
        ok &= setArg(kernel, 14, size);
        ok &= setArg(kernel, 15, sampleCount);
        ok &= setArg(kernel, 16, bounceCount);
        ok &= setArg(kernel, 17, (int)salt);
        ok &= setArg(kernel, 18, position.x);
        ok &= setArg(kernel, 19, position.y);
        ok &= setArg(kernel, 20, position.z);
        ok &= setMemArg(kernel, 21, accR);
        ok &= setMemArg(kernel, 22, accG);
        ok &= setMemArg(kernel, 23, accB);
        if (!ok || !launch(session, kernel, totalPixels * (size_t)sampleCount) ||
            !finish(session))
        {
            errorMessage = "OpenCL reflection probe kernel failed.";
            return false;
        }
        if (cancel && cancel->load())
            return false;

        std::vector<float> r(totalPixels), g(totalPixels), b(totalPixels);
        if (!readBuffer(session, accR, r.size() * sizeof(float), r.data()) ||
            !readBuffer(session, accG, g.size() * sizeof(float), g.data()) ||
            !readBuffer(session, accB, b.size() * sizeof(float), b.data()))
        {
            errorMessage = "OpenCL reflection probe read-back failed.";
            return false;
        }
        facesOut.resize(totalPixels);
        const float invSamples = 1.0f / (float)sampleCount;
        for (size_t i = 0; i < totalPixels; ++i)
            facesOut[i] = glm::vec4(r[i] * invSamples, g[i] * invSamples, b[i] * invSamples, 1.0f);
        return true;
    }
}
