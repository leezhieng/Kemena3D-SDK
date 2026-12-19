#pragma once

#include "kexport.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <glm/glm.hpp>

namespace lightingcl
{
    enum class ClDenoiser : int
    {
        None = 0,
        Gaussian = 1,
        Bilateral = 2,
        ATrous = 3,
        Median = 4,
        BM3D = 5,
        LFBM5D = 6,
        NLM = 7,
    };

    struct OpenClTriangle
    {
        glm::vec3 p[3];
        glm::vec3 n[3];
        glm::vec3 faceN{0.0f, 0.0f, 1.0f};
        glm::vec3 albedo{1.0f};
        glm::vec3 emission{0.0f};
        bool twoSided = false;
    };

    struct OpenClLight
    {
        int type = 0; // 0 sun, 1 point, 2 spot
        glm::vec3 diffuse{1.0f};
        float power = 1.0f;
        glm::vec3 position{0.0f};
        glm::vec3 direction{0.0f, -1.0f, 0.0f};
        float cutOff = -2.0f;
        float outerCutOff = -2.0f;
        float constant = 1.0f;
        float linear = 0.0f;
        float quadratic = 0.0f;
    };

    struct OpenClEmitter
    {
        int tri = -1;
        float area = 0.0f;
        float luminance = 0.0f;
        float cdf = 0.0f;
    };

    struct OpenClBvhNode
    {
        glm::vec3 bmin{0.0f};
        glm::vec3 bmax{0.0f};
        int left = -1;
        int right = -1;
        int start = 0;
        int count = 0;
    };

    struct OpenClEnvironment
    {
        glm::vec3 ambient{0.0f};
        glm::vec3 fallbackSky{0.0f};
        bool hasSkybox = false;
        bool includeSkyboxInDiffuse = false;
        float skyboxStrength = 1.0f;
        int diffuseSize = 0;
        std::vector<glm::vec4> diffuseFaces; // 6 * size * size linear RGB
        int reflectionSize = 0;
        std::vector<glm::vec4> reflectionFaces;
    };

    struct OpenClScene
    {
        std::vector<OpenClTriangle> triangles; // already in BVH leaf order
        std::vector<OpenClBvhNode> bvhNodes;
        std::vector<OpenClLight> lights;
        std::vector<OpenClEmitter> emitters;
        float emitterTotalWeight = 0.0f;
        OpenClEnvironment env;
    };

    /**
     * @brief GPU/CPU OpenCL baker & denoiser session.
     *
     * Create one per bake run with initialize(scene, deviceType), then call
     * bakeLightmap/denoise/bakeLightProbes/bakeReflectionProbe. The OpenCL
     * device type is 0 = CPU, 1 = GPU (matches LightingBakeDevice).
     */
    class KEMENA3D_API OpenClBaker
    {
    public:
        OpenClBaker();
        ~OpenClBaker();

        OpenClBaker(const OpenClBaker &) = delete;
        OpenClBaker &operator=(const OpenClBaker &) = delete;

        /**
         * @brief Selects the requested OpenCL device and uploads the scene.
         * @param deviceType 0 = CPU device, 1 = GPU device.
         */
        bool initialize(const OpenClScene &scene, int deviceType);

        bool isReady() const { return ready; }
        const std::string &deviceName() const { return deviceNameValue; }
        const std::string &lastError() const { return errorMessage; }

        /**
         * @brief Traces direct + indirect light for every covered lightmap texel.
         *
         * The mesh geometry arrays are needed so every path sample can jitter
         * its receiver position inside the texel footprint (like the CPU baker).
         * @p texelBaryU / @p texelBaryV hold the interpolated triangle barycentrics
         * at each texel centre. @p bounces <= 1 produces direct + sky visibility.
         */
        bool bakeLightmap(int w, int h,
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
                          const std::function<void(float)> &progress);

        bool denoise(int denoiser, int w, int h,
                     std::vector<glm::vec3> &indirect,
                     const std::vector<int> &texelTri,
                     const std::vector<glm::vec3> &texelPos,
                     const std::vector<glm::vec3> &texelNormal,
                     const std::vector<float> &texelWorldSize,
                     const std::atomic<bool> *cancel);

        bool bakeLightProbes(const std::vector<glm::vec3> &positions,
                             int samples, int hits, bool includeSkyInProbes,
                             std::vector<glm::vec3> &irradianceOut,
                             const std::atomic<bool> *cancel);

        bool bakeReflectionProbe(const glm::vec3 &position, int resolution,
                                 int samples, int bounces,
                                 std::vector<glm::vec4> &facesOut,
                                 const std::atomic<bool> *cancel);

    private:
        struct SceneBuffers;
        struct Private;

        bool ready = false;
        std::string deviceNameValue;
        std::string errorMessage;
        Private *priv = nullptr;
    };

    /** @brief True when OpenCL is present and a device of the requested type exists. */
    KEMENA3D_API bool probeOpenClDevice(int deviceType, std::string &deviceName, std::string &error);
}
