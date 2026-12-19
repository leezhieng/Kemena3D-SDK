#include "lighting_baker.h"
#include "lighting_opencl.h"
#include "lighting_denoise_scale.h"

#include "klight.h"
#include "klightingprobe.h"
#include "kmaterial.h"
#include "kmesh.h"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include "stb_image.h"
#include "stb_image_write.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace
{
    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kInvPi = 1.0f / kPi;
    constexpr float kRayBias = 0.0015f;

    // Apparent angular radius of the sun used when sampling its disc for soft
    // shadow penumbrae. ~0.7 degrees reads as a natural, slightly soft shadow.
    constexpr float kSunAngularRadius = 0.012f;

    // ------------------------------------------------------------------
    // Small helpers
    // ------------------------------------------------------------------
    float srgbEncode(float c)
    {
        c = std::clamp(c, 0.0f, 1.0f);
        return (c <= 0.0031308f) ? (12.92f * c)
                                 : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
    }

    float srgbToLinear(float c)
    {
        c = std::clamp(c, 0.0f, 1.0f);
        return (c <= 0.04045f) ? (c / 12.92f)
                               : std::pow((c + 0.055f) / 1.055f, 2.4f);
    }

    uint64_t fnv1a64(const std::string &text)
    {
        uint64_t hash = 1469598103934665603ull;
        for (unsigned char c : text)
        {
            hash ^= (uint64_t)c;
            hash *= 1099511628211ull;
        }
        return hash;
    }

    std::string hashToHex(uint64_t value)
    {
        std::ostringstream ss;
        ss << std::hex << std::setfill('0') << std::setw(16) << value;
        return ss.str();
    }

    // Content hash over covered lightmap texels, used to verify that a
    // denoiser actually modified the indirect buffer.
    uint64_t hashLightmapValues(const std::vector<kVec3> &values,
                                const std::vector<int> &texelTri)
    {
        uint64_t hash = 1469598103934665603ull;
        const size_t n = std::min(values.size(), texelTri.size());
        for (size_t i = 0; i < n; ++i)
        {
            if (texelTri[i] < 0)
                continue;
            const float comps[3] = {values[i].x, values[i].y, values[i].z};
            for (float c : comps)
            {
                uint32_t bits = 0;
                std::memcpy(&bits, &c, sizeof(bits));
                hash ^= (uint64_t)bits;
                hash *= 1099511628211ull;
            }
        }
        return hash;
    }

    uint32_t hashSeed(uint32_t a, uint32_t b, uint32_t c = 0)
    {
        uint32_t h = a * 73856093u ^ b * 19349663u ^ c * 83492791u ^ 0x9e3779b9u;
        h ^= h >> 16;
        h *= 0x7feb352du;
        h ^= h >> 15;
        h *= 0x846ca68bu;
        h ^= h >> 16;
        return h ? h : 0x9e3779b9u;
    }

    float hashToUnit(uint32_t h)
    {
        return (float)(h & 0x00FFFFFFu) / 16777216.0f;
    }

    struct BakeRng
    {
        uint32_t state;

        explicit BakeRng(uint32_t seed) : state(seed ? seed : 0x9e3779b9u) {}

        uint32_t nextU32()
        {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            return state;
        }

        float next()
        {
            return hashToUnit(nextU32());
        }
    };

    // ------------------------------------------------------------------
    // Quasi-Monte Carlo sampling (Halton / radical inverse with a
    // per-texel Cranley-Patterson rotation).
    //
    // Using low-discrepancy sequences for the hemisphere directions, the
    // sun disc and the light jitter instead of a stream of uniform random
    // numbers gives a much lower noise floor at the same sample count,
    // which is what the reference bakers (ands/lightmapper's stratified
    // hemisphere samples and tblut's progressively accumulated samples)
    // rely on as well.
    // ------------------------------------------------------------------
    const uint32_t kPrimes[64] = {
        2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37, 41, 43, 47, 53,
        59, 61, 67, 71, 73, 79, 83, 89, 97, 101, 103, 107, 109, 113, 127, 131,
        137, 139, 149, 151, 157, 163, 167, 173, 179, 181, 191, 193, 197, 199, 211, 223,
        227, 229, 233, 239, 241, 251, 257, 263, 269, 271, 277, 281, 283, 293, 307, 311
    };

    float radicalInverse(uint32_t n, uint32_t base)
    {
        const float invBase = 1.0f / (float)base;
        float invBaseN = invBase;
        float result = 0.0f;
        while (n > 0)
        {
            const uint32_t digit = n % base;
            result += (float)digit * invBaseN;
            n /= base;
            invBaseN *= invBase;
        }
        return result;
    }

    kVec2 qmc2(uint32_t sampleIndex, int dimension, uint32_t seed)
    {
        const int d = ((dimension % 32) + 32) % 32;
        const uint32_t base0 = kPrimes[d * 2];
        const uint32_t base1 = kPrimes[d * 2 + 1];
        const float off0 = hashToUnit(hashSeed(seed, (uint32_t)(d * 2 + 1), 0x51u));
        const float off1 = hashToUnit(hashSeed(seed, (uint32_t)(d * 2 + 2), 0x97u));
        float x = radicalInverse(sampleIndex, base0) + off0;
        float y = radicalInverse(sampleIndex, base1) + off1;
        x -= std::floor(x);
        y -= std::floor(y);
        return kVec2(x, y);
    }

    // Branchless orthonormal basis (Duff et al. 2017) - numerically robust
    // for every normal orientation, unlike the "pick an up vector" trick.
    void buildOnb(const kVec3 &n, kVec3 &t, kVec3 &b)
    {
        const float sign = (n.z >= 0.0f) ? 1.0f : -1.0f;
        const float a = -1.0f / (sign + n.z);
        const float bx = n.x * n.y * a;
        t = kVec3(1.0f + sign * n.x * n.x * a, sign * bx, -sign * n.x);
        b = kVec3(bx, sign + n.y * n.y * a, -n.y);
    }

    kVec3 cosineHemisphere(const kVec3 &normal, float u1, float u2)
    {
        const float r = std::sqrt(std::max(0.0f, u1));
        const float phi = 2.0f * kPi * u2;
        const float x = r * std::cos(phi);
        const float y = r * std::sin(phi);
        const float z = std::sqrt(std::max(0.0f, 1.0f - u1));
        kVec3 t;
        kVec3 b;
        buildOnb(normal, t, b);
        return glm::normalize(t * x + b * y + normal * z);
    }

    kVec3 uniformSphere(float u1, float u2)
    {
        const float z = 1.0f - 2.0f * u1;
        const float r = std::sqrt(std::max(0.0f, 1.0f - z * z));
        const float phi = 2.0f * kPi * u2;
        return kVec3(r * std::cos(phi), z, r * std::sin(phi));
    }

    kVec3 sampleCone(const kVec3 &axis, float cosMaxAngle, float u1, float u2)
    {
        const float cosTheta = 1.0f - u1 * (1.0f - cosMaxAngle);
        const float sinTheta = std::sqrt(std::max(0.0f, 1.0f - cosTheta * cosTheta));
        const float phi = 2.0f * kPi * u2;
        kVec3 t;
        kVec3 b;
        buildOnb(axis, t, b);
        return glm::normalize(t * (sinTheta * std::cos(phi)) +
                              b * (sinTheta * std::sin(phi)) +
                              axis * cosTheta);
    }

    // ------------------------------------------------------------------
    // Environment / skybox lighting
    //
    // Both reference bakers treat the environment as a light source: rays that
    // escape the scene return sky radiance, and because the rays are traced
    // against the BVH the prime sky term is naturally occluded (baked ambient
    // occlusion) and the sky itself takes part in multi-bounce GI.
    //
    // The engine's default skybox is uploaded with SRGB decoding, so the TGA
    // faces are decoded to linear and prefiltered to a small cubemap. Diffuse
    // GI uses a very blurred version (matching the mip-8 irradiance lookup the
    // PBR shader uses), reflection probes sample a sharper version.
    // ------------------------------------------------------------------
    struct CubemapData
    {
        int size = 0;
        std::vector<kVec3> faces[6];
        int diffuseSize = 0;
        std::vector<kVec3> diffuseFaces[6];

        static void directionToFace(const kVec3 &d, int &face, float &u, float &v)
        {
            const float ax = std::fabs(d.x);
            const float ay = std::fabs(d.y);
            const float az = std::fabs(d.z);
            float sc = 0.0f;
            float tc = 0.0f;
            float ma = 1.0f;
            if (ax >= ay && ax >= az)
            {
                ma = std::max(ax, 1e-8f);
                if (d.x >= 0.0f) { face = 0; sc = -d.z / ma; tc = -d.y / ma; }
                else             { face = 1; sc =  d.z / ma; tc = -d.y / ma; }
            }
            else if (ay >= az)
            {
                ma = std::max(ay, 1e-8f);
                if (d.y >= 0.0f) { face = 2; sc = d.x / ma; tc =  d.z / ma; }
                else             { face = 3; sc = d.x / ma; tc = -d.z / ma; }
            }
            else
            {
                ma = std::max(az, 1e-8f);
                if (d.z >= 0.0f) { face = 4; sc =  d.x / ma; tc = -d.y / ma; }
                else             { face = 5; sc = -d.x / ma; tc = -d.y / ma; }
            }
            u = 0.5f * (sc + 1.0f);
            v = 0.5f * (tc + 1.0f);
        }

        static kVec3 sampleFace(const std::vector<kVec3> &pixels, int faceSize,
                                float u, float v)
        {
            u = std::clamp(u, 0.0f, 1.0f);
            v = std::clamp(v, 0.0f, 1.0f);
            const float fx = u * (float)faceSize - 0.5f;
            const float fy = v * (float)faceSize - 0.5f;
            const int x0 = (int)std::floor(fx);
            const int y0 = (int)std::floor(fy);
            const float tx = fx - (float)x0;
            const float ty = fy - (float)y0;
            auto fetch = [&](int x, int y) -> const kVec3 &
            {
                x = std::clamp(x, 0, faceSize - 1);
                y = std::clamp(y, 0, faceSize - 1);
                return pixels[(size_t)y * (size_t)faceSize + (size_t)x];
            };
            const kVec3 c00 = fetch(x0, y0);
            const kVec3 c10 = fetch(x0 + 1, y0);
            const kVec3 c01 = fetch(x0, y0 + 1);
            const kVec3 c11 = fetch(x0 + 1, y0 + 1);
            return glm::mix(glm::mix(c00, c10, tx), glm::mix(c01, c11, tx), ty);
        }

        kVec3 sampleDiffuse(const kVec3 &dir) const
        {
            if (diffuseSize <= 0)
                return kVec3(0.0f);
            int face = 0;
            float u = 0.0f, v = 0.0f;
            directionToFace(dir, face, u, v);
            return sampleFace(diffuseFaces[face], diffuseSize, u, v);
        }

        kVec3 sampleReflection(const kVec3 &dir) const
        {
            if (size <= 0)
                return kVec3(0.0f);
            int face = 0;
            float u = 0.0f, v = 0.0f;
            directionToFace(dir, face, u, v);
            return sampleFace(faces[face], size, u, v);
        }
    };

    void downsampleSkyboxFaceLinear(const std::vector<kVec3> &src, int srcSize,
                                    int dstSize, std::vector<kVec3> &dst)
    {
        dst.assign((size_t)dstSize * (size_t)dstSize, kVec3(0.0f));
        for (int y = 0; y < dstSize; ++y)
        {
            const int y0 = y * srcSize / dstSize;
            const int y1 = std::max(y0 + 1, (y + 1) * srcSize / dstSize);
            for (int x = 0; x < dstSize; ++x)
            {
                const int x0 = x * srcSize / dstSize;
                const int x1 = std::max(x0 + 1, (x + 1) * srcSize / dstSize);
                kVec3 sum(0.0f);
                int count = 0;
                for (int sy = y0; sy < y1 && sy < srcSize; ++sy)
                {
                    for (int sx = x0; sx < x1 && sx < srcSize; ++sx)
                    {
                        sum += src[(size_t)sy * (size_t)srcSize + (size_t)sx];
                        ++count;
                    }
                }
                dst[(size_t)y * (size_t)dstSize + (size_t)x] =
                    sum / (float)std::max(count, 1);
            }
        }
    }

    void downsampleSkyboxFace(const unsigned char *pixels, int w, int h,
                              int dstSize, std::vector<kVec3> &dst)
    {
        dst.assign((size_t)dstSize * (size_t)dstSize, kVec3(0.0f));
        for (int y = 0; y < dstSize; ++y)
        {
            const int y0 = y * h / dstSize;
            const int y1 = std::max(y0 + 1, (y + 1) * h / dstSize);
            for (int x = 0; x < dstSize; ++x)
            {
                const int x0 = x * w / dstSize;
                const int x1 = std::max(x0 + 1, (x + 1) * w / dstSize);
                kVec3 sum(0.0f);
                int count = 0;
                for (int sy = y0; sy < y1 && sy < h; ++sy)
                {
                    for (int sx = x0; sx < x1 && sx < w; ++sx)
                    {
                        const unsigned char *p = pixels + ((size_t)sy * (size_t)w + (size_t)sx) * 3;
                        sum += kVec3(srgbToLinear((float)p[0] / 255.0f),
                                     srgbToLinear((float)p[1] / 255.0f),
                                     srgbToLinear((float)p[2] / 255.0f));
                        ++count;
                    }
                }
                dst[(size_t)y * (size_t)dstSize + (size_t)x] =
                    sum / (float)std::max(count, 1);
            }
        }
    }

    std::vector<unsigned char> readSkyboxResource(const char *resourceName,
                                                  const char *fileName)
    {
#ifdef _WIN32
        HRSRC hRes = FindResourceA(NULL, resourceName, MAKEINTRESOURCEA(10));
        if (hRes)
        {
            HGLOBAL hData = LoadResource(NULL, hRes);
            const DWORD size = SizeofResource(NULL, hRes);
            const void *ptr = hData ? LockResource(hData) : nullptr;
            if (ptr && size > 0)
            {
                const unsigned char *bytes = static_cast<const unsigned char *>(ptr);
                return std::vector<unsigned char>(bytes, bytes + size);
            }
        }
#endif
        // Fallback for builds/runs where the resource is not embedded.
        const char *prefixes[] = {"res/textures/skybox/", "../res/textures/skybox/",
                                  "../../res/textures/skybox/",
                                  "../../../res/textures/skybox/"};
        for (const char *prefix : prefixes)
        {
            std::error_code ec;
            const fs::path path = fs::path(prefix) / fileName;
            if (!fs::exists(path, ec))
                continue;
            std::ifstream in(path, std::ios::binary);
            if (!in)
                continue;
            return std::vector<unsigned char>((std::istreambuf_iterator<char>(in)),
                                              std::istreambuf_iterator<char>());
        }
        return {};
    }

    std::shared_ptr<const CubemapData> loadDefaultSkyboxData()
    {
        static std::mutex mutex;
        static std::shared_ptr<const CubemapData> cached;
        static bool attempted = false;
        std::lock_guard<std::mutex> lock(mutex);
        if (attempted)
            return cached;
        attempted = true;

        static const char *kResourceNames[6] = {
            "TEXTURE_SKYBOX_RIGHT", "TEXTURE_SKYBOX_LEFT",
            "TEXTURE_SKYBOX_TOP", "TEXTURE_SKYBOX_BOTTOM",
            "TEXTURE_SKYBOX_FRONT", "TEXTURE_SKYBOX_BACK"};
        static const char *kFileNames[6] = {
            "right.tga", "left.tga", "top.tga",
            "bottom.tga", "front.tga", "back.tga"};

        auto data = std::make_shared<CubemapData>();
        data->size = 32;
        data->diffuseSize = 16;

        bool ok = true;
        for (int f = 0; f < 6 && ok; ++f)
        {
            const std::vector<unsigned char> bytes =
                readSkyboxResource(kResourceNames[f], kFileNames[f]);
            if (bytes.empty())
            {
                ok = false;
                break;
            }
            int w = 0, h = 0, comp = 0;
            unsigned char *pixels = stbi_load_from_memory(bytes.data(), (int)bytes.size(),
                                                          &w, &h, &comp, 3);
            if (!pixels || w <= 0 || h <= 0)
            {
                if (pixels)
                    stbi_image_free(pixels);
                ok = false;
                break;
            }
            downsampleSkyboxFace(pixels, w, h, data->size, data->faces[f]);
            downsampleSkyboxFaceLinear(data->faces[f], data->size,
                                       data->diffuseSize, data->diffuseFaces[f]);
            stbi_image_free(pixels);
        }

        if (ok)
            cached = data;
        return cached;
    }

    struct EnvironmentLight
    {
        kVec3 ambient = kVec3(0.0f);        ///< kScene ambient light colour.
        kVec3 fallbackSky = kVec3(0.0f);    ///< Sky approximation when no skybox data exists.
        bool hasSkybox = false;             ///< Scene has a skybox material.
        bool includeSkyboxInDiffuse = false;///< skyboxAmbientEnabled and skybox material present.
        float skyboxStrength = 1.0f;
        std::shared_ptr<const CubemapData> skybox;

        /** @brief Diffuse environment radiance used by the lightmap bake. */
        kVec3 diffuseRadiance(const kVec3 &dir) const
        {
            kVec3 L = ambient;
            if (includeSkyboxInDiffuse)
            {
                if (skybox)
                    L += skybox->sampleDiffuse(dir) * skyboxStrength;
                else
                    L += fallbackSky * skyboxStrength;
            }
            return L;
        }

        /** @brief Environment used for light probes (ambient + optional skybox). */
        kVec3 probeRadiance(const kVec3 &dir) const
        {
            if (hasSkybox)
            {
                if (skybox)
                    return ambient + skybox->sampleDiffuse(dir) * skyboxStrength;
                return ambient + fallbackSky * skyboxStrength;
            }
            return ambient;
        }

        /** @brief Environment used for reflection probes (sharper skybox sample). */
        kVec3 reflectionRadiance(const kVec3 &dir) const
        {
            if (hasSkybox && skybox)
                return skybox->sampleReflection(dir);
            return fallbackSky;
        }
    };

    enum class EnvMode
    {
        None,
        Diffuse,
        Probe,
        Reflection
    };

    // ------------------------------------------------------------------
    // BVH
    // ------------------------------------------------------------------
    struct BakeTriangle
    {
        kVec3 p[3];
        kVec3 n[3];
        kVec3 faceN;
        kVec3 albedo;
        kVec3 emission = kVec3(0.0f);
        bool twoSided = false;
    };

    struct RayHit
    {
        float t = 0.0f;
        int tri = -1;
        float u = 0.0f;
        float v = 0.0f;
    };

    struct BVHNode
    {
        kVec3 bmin;
        kVec3 bmax;
        int left = -1;
        int right = -1;
        int start = 0;
        int count = 0;
    };

    class BakeBVH
    {
    public:
        std::vector<BakeTriangle> triangles;
        std::vector<BVHNode> nodes;
        std::vector<int> order;

        void build()
        {
            nodes.clear();
            order.clear();
            if (triangles.empty())
                return;

            order.resize(triangles.size());
            for (int i = 0; i < (int)triangles.size(); ++i)
                order[i] = i;
            nodes.reserve(triangles.size() * 2);
            buildNode(0, (int)triangles.size());
        }

        bool closestHit(const kVec3 &origin, const kVec3 &direction,
                        float tMin, float tMax, RayHit &hit) const
        {
            if (nodes.empty())
                return false;

            hit.tri = -1;
            hit.t = tMax;

            const kVec3 invDir(
                std::fabs(direction.x) > 1e-12f ? 1.0f / direction.x : 1e30f,
                std::fabs(direction.y) > 1e-12f ? 1.0f / direction.y : 1e30f,
                std::fabs(direction.z) > 1e-12f ? 1.0f / direction.z : 1e30f);

            int stack[96];
            int stackSize = 0;
            stack[stackSize++] = 0;
            bool found = false;
            while (stackSize > 0)
            {
                const BVHNode &node = nodes[stack[--stackSize]];
                if (!rayAABB(node.bmin, node.bmax, origin, invDir, tMin, hit.t))
                    continue;

                if (node.count > 0)
                {
                    for (int i = 0; i < node.count; ++i)
                    {
                        const BakeTriangle &tri = triangles[order[node.start + i]];
                        float t, u, v;
                        if (rayTriangle(origin, direction, tri, tMin, hit.t, t, u, v))
                        {
                            hit.t = t;
                            hit.tri = order[node.start + i];
                            hit.u = u;
                            hit.v = v;
                            found = true;
                        }
                    }
                }
                else
                {
                    if (node.right >= 0)
                        stack[stackSize++] = node.right;
                    if (node.left >= 0)
                        stack[stackSize++] = node.left;
                }
            }
            return found;
        }

        bool anyHit(const kVec3 &origin, const kVec3 &direction,
                    float tMin, float tMax) const
        {
            if (nodes.empty())
                return false;

            const kVec3 invDir(
                std::fabs(direction.x) > 1e-12f ? 1.0f / direction.x : 1e30f,
                std::fabs(direction.y) > 1e-12f ? 1.0f / direction.y : 1e30f,
                std::fabs(direction.z) > 1e-12f ? 1.0f / direction.z : 1e30f);

            int stack[96];
            int stackSize = 0;
            stack[stackSize++] = 0;
            while (stackSize > 0)
            {
                const BVHNode &node = nodes[stack[--stackSize]];
                if (!rayAABB(node.bmin, node.bmax, origin, invDir, tMin, tMax))
                    continue;

                if (node.count > 0)
                {
                    for (int i = 0; i < node.count; ++i)
                    {
                        const BakeTriangle &tri = triangles[order[node.start + i]];
                        float t, u, v;
                        if (rayTriangle(origin, direction, tri, tMin, tMax, t, u, v))
                            return true;
                    }
                }
                else
                {
                    if (node.right >= 0)
                        stack[stackSize++] = node.right;
                    if (node.left >= 0)
                        stack[stackSize++] = node.left;
                }
            }
            return false;
        }

    private:
        static bool rayAABB(const kVec3 &bmin, const kVec3 &bmax,
                            const kVec3 &origin, const kVec3 &invDir,
                            float tMin, float tMax)
        {
            float t0 = tMin;
            float t1 = tMax;
            for (int axis = 0; axis < 3; ++axis)
            {
                const float originAxis = origin[axis];
                const float inv = invDir[axis];
                if (std::fabs(inv) > 1e20f)
                {
                    if (originAxis < bmin[axis] || originAxis > bmax[axis])
                        return false;
                    continue;
                }
                float a = (bmin[axis] - originAxis) * inv;
                float b = (bmax[axis] - originAxis) * inv;
                if (a > b)
                    std::swap(a, b);
                t0 = std::max(t0, a);
                t1 = std::min(t1, b);
                if (t0 > t1)
                    return false;
            }
            return true;
        }

        static bool rayTriangle(const kVec3 &origin, const kVec3 &direction,
                                const BakeTriangle &tri, float tMin, float tMax,
                                float &t, float &u, float &v)
        {
            const kVec3 e1 = tri.p[1] - tri.p[0];
            const kVec3 e2 = tri.p[2] - tri.p[0];
            const kVec3 pvec = glm::cross(direction, e2);
            const float det = glm::dot(e1, pvec);
            if (std::fabs(det) < 1e-9f)
                return false;

            const float invDet = 1.0f / det;
            const kVec3 tvec = origin - tri.p[0];
            u = glm::dot(tvec, pvec) * invDet;
            if (u < -0.0001f || u > 1.0001f)
                return false;

            const kVec3 qvec = glm::cross(tvec, e1);
            v = glm::dot(direction, qvec) * invDet;
            if (v < -0.0001f || u + v > 1.0001f)
                return false;

            t = glm::dot(e2, qvec) * invDet;
            return t >= tMin && t <= tMax;
        }

        int buildNode(int start, int count)
        {
            const int index = (int)nodes.size();
            nodes.emplace_back();

            kVec3 bmin(1e30f);
            kVec3 bmax(-1e30f);
            for (int i = start; i < start + count; ++i)
            {
                const BakeTriangle &tri = triangles[order[i]];
                for (int k = 0; k < 3; ++k)
                {
                    bmin = glm::min(bmin, tri.p[k]);
                    bmax = glm::max(bmax, tri.p[k]);
                }
            }
            nodes[index].bmin = bmin;
            nodes[index].bmax = bmax;

            if (count <= 4)
            {
                nodes[index].start = start;
                nodes[index].count = count;
                return index;
            }

            const kVec3 extent = bmax - bmin;
            int axis = 0;
            if (extent.y > extent.x)
                axis = 1;
            if (extent.z > extent[axis])
                axis = 2;

            const int mid = start + count / 2;
            std::nth_element(order.begin() + start, order.begin() + mid,
                             order.begin() + start + count,
                             [&](int a, int b)
                             {
                                 const BakeTriangle &ta = triangles[a];
                                 const BakeTriangle &tb = triangles[b];
                                 const float ca = (ta.p[0][axis] + ta.p[1][axis] + ta.p[2][axis]);
                                 const float cb = (tb.p[0][axis] + tb.p[1][axis] + tb.p[2][axis]);
                                 return ca < cb;
                             });

            const int left = buildNode(start, mid - start);
            const int right = buildNode(mid, start + count - mid);
            nodes[index].left = left;
            nodes[index].right = right;
            nodes[index].start = 0;
            nodes[index].count = 0;
            return index;
        }
    };

    // ------------------------------------------------------------------
    // Scene snapshot data
    // ------------------------------------------------------------------
    struct BakeLight
    {
        int type = 0; // 0 sun, 1 point, 2 spot
        kVec3 diffuse = kVec3(1.0f);
        float power = 1.0f;
        kVec3 position = kVec3(0.0f);
        kVec3 direction = kVec3(0.0f, -1.0f, 0.0f);
        float cutOff = -2.0f;
        float outerCutOff = -2.0f;
        float constant = 1.0f;
        float linear = 0.0f;
        float quadratic = 0.0f;
    };

    struct EmitterTriangle
    {
        int tri = -1;
        float area = 0.0f;
        float luminance = 0.0f;
        float cdf = 0.0f;
    };

    struct SceneBakeData
    {
        BakeBVH bvh;
        std::vector<BakeLight> lights;
        EnvironmentLight env;
        std::vector<EmitterTriangle> emitters;
        float emitterWeightTotal = 0.0f;
    };

    // ------------------------------------------------------------------
    // OpenCL scene conversion
    //
    // The GPU kernels index triangles directly by their BVH leaf position,
    // so triangles are reordered by bvh.order and emitter triangle indices
    // are remapped to the new ordering. The environment cubemaps are passed
    // as flat linear RGB float4 arrays.
    // ------------------------------------------------------------------
    lightingcl::OpenClEnvironment toOpenClEnvironment(const EnvironmentLight &env)
    {
        lightingcl::OpenClEnvironment out;
        out.ambient = env.ambient;
        out.fallbackSky = env.fallbackSky;
        out.hasSkybox = env.hasSkybox;
        out.includeSkyboxInDiffuse = env.includeSkyboxInDiffuse;
        out.skyboxStrength = env.skyboxStrength;
        if (env.skybox)
        {
            const CubemapData &cube = *env.skybox;
            out.diffuseSize = cube.diffuseSize;
            if (cube.diffuseSize > 0)
            {
                const size_t perFace = (size_t)cube.diffuseSize * (size_t)cube.diffuseSize;
                out.diffuseFaces.assign(perFace * 6, glm::vec4(0.0f));
                for (int f = 0; f < 6; ++f)
                {
                    const std::vector<kVec3> &face = cube.diffuseFaces[f];
                    for (size_t i = 0; i < perFace && i < face.size(); ++i)
                    {
                        const kVec3 &c = face[i];
                        out.diffuseFaces[(size_t)f * perFace + i] = glm::vec4(c.x, c.y, c.z, 1.0f);
                    }
                }
            }
            out.reflectionSize = cube.size;
            if (cube.size > 0)
            {
                const size_t perFace = (size_t)cube.size * (size_t)cube.size;
                out.reflectionFaces.assign(perFace * 6, glm::vec4(0.0f));
                for (int f = 0; f < 6; ++f)
                {
                    const std::vector<kVec3> &face = cube.faces[f];
                    for (size_t i = 0; i < perFace && i < face.size(); ++i)
                    {
                        const kVec3 &c = face[i];
                        out.reflectionFaces[(size_t)f * perFace + i] = glm::vec4(c.x, c.y, c.z, 1.0f);
                    }
                }
            }
        }
        return out;
    }

    lightingcl::OpenClScene buildOpenClScene(const SceneBakeData &data)
    {
        lightingcl::OpenClScene scene;
        const size_t triCount = data.bvh.triangles.size();
        std::vector<int> remap(triCount, -1);
        scene.triangles.resize(triCount);
        for (size_t oi = 0; oi < data.bvh.order.size(); ++oi)
        {
            const int oldIdx = data.bvh.order[oi];
            if (oldIdx < 0 || oldIdx >= (int)triCount)
                continue;
            remap[oldIdx] = (int)oi;
            const BakeTriangle &src = data.bvh.triangles[oldIdx];
            lightingcl::OpenClTriangle &dst = scene.triangles[oi];
            dst.p[0] = src.p[0];
            dst.p[1] = src.p[1];
            dst.p[2] = src.p[2];
            dst.n[0] = src.n[0];
            dst.n[1] = src.n[1];
            dst.n[2] = src.n[2];
            dst.faceN = src.faceN;
            dst.albedo = src.albedo;
            dst.emission = src.emission;
            dst.twoSided = src.twoSided;
        }

        scene.bvhNodes.reserve(data.bvh.nodes.size());
        for (const BVHNode &n : data.bvh.nodes)
        {
            lightingcl::OpenClBvhNode node;
            node.bmin = n.bmin;
            node.bmax = n.bmax;
            node.left = n.left;
            node.right = n.right;
            node.start = n.start;
            node.count = n.count;
            scene.bvhNodes.push_back(node);
        }

        scene.lights.reserve(data.lights.size());
        for (const BakeLight &l : data.lights)
        {
            lightingcl::OpenClLight ol;
            ol.type = l.type;
            ol.diffuse = l.diffuse;
            ol.power = l.power;
            ol.position = l.position;
            ol.direction = l.direction;
            ol.cutOff = l.cutOff;
            ol.outerCutOff = l.outerCutOff;
            ol.constant = l.constant;
            ol.linear = l.linear;
            ol.quadratic = l.quadratic;
            scene.lights.push_back(ol);
        }

        scene.emitters.reserve(data.emitters.size());
        for (const EmitterTriangle &e : data.emitters)
        {
            lightingcl::OpenClEmitter oe;
            const int mapped = (e.tri >= 0 && e.tri < (int)remap.size()) ? remap[e.tri] : -1;
            oe.tri = mapped;
            oe.area = e.area;
            oe.luminance = e.luminance;
            oe.cdf = e.cdf;
            scene.emitters.push_back(oe);
        }
        scene.emitterTotalWeight = data.emitterWeightTotal;
        scene.env = toOpenClEnvironment(data.env);
        return scene;
    }

    struct ReceiverSnapshot
    {
        kMesh *mesh = nullptr;
        kString key;
        kString name;
        bool usePrimaryUV = false;
        std::vector<kVec3> worldPositions;
        std::vector<kVec3> worldNormals;
        std::vector<kVec2> sourceUVs;
        std::vector<uint32_t> indices;
    };

    struct LightProbeTarget
    {
        kLightProbe *probe = nullptr;
        kVec3 position = kVec3(0.0f);
    };

    struct ReflectionProbeTarget
    {
        kReflectionProbe *probe = nullptr;
        kVec3 position = kVec3(0.0f);
        kString uuid;
    };

    // ------------------------------------------------------------------
    // Direct lighting (next-event estimation)
    // ------------------------------------------------------------------
    kVec3 directLighting(const SceneBakeData &data, const kVec3 &pos,
                         const kVec3 &shadingNormal, const kVec3 &geoNormal,
                         uint32_t sampleIndex, uint32_t seed, int dimensionBase)
    {
        kVec3 sum(0.0f);
        const kVec3 origin = pos + geoNormal * kRayBias;
        const float cosSun = std::cos(kSunAngularRadius);

        for (size_t li = 0; li < data.lights.size(); ++li)
        {
            const BakeLight &light = data.lights[li];
            if (light.power <= 0.0f)
                continue;

            kVec3 toLight;
            float radiancePower = 0.0f;
            float maxDistance = 1e30f;

            if (light.type == 0)
            {
                kVec3 dir = -light.direction;
                const float len = glm::length(dir);
                if (len < 1e-8f)
                    continue;
                dir /= len;
                // Sample the solar disc: one jittered direction per path sample
                // produces a soft penumbra instead of an aliased hard edge.
                const kVec2 u = qmc2(sampleIndex, dimensionBase + (int)li, seed);
                dir = sampleCone(dir, cosSun, u.x, u.y);
                toLight = dir;
                radiancePower = light.power;
            }
            else
            {
                const kVec3 delta = light.position - pos;
                const float dist = glm::length(delta);
                if (dist < 1e-5f)
                    continue;
                toLight = delta / dist;
                const float denom = light.constant + light.linear * dist +
                                    light.quadratic * dist * dist;
                float att = (denom > 1e-8f) ? (light.power / denom) : 0.0f;
                if (light.type == 2)
                {
                    const float theta = glm::dot(toLight, glm::normalize(-light.direction));
                    const float eps = light.cutOff - light.outerCutOff;
                    const float spot = (std::fabs(eps) > 1e-8f)
                                           ? std::clamp((theta - light.outerCutOff) / eps, 0.0f, 1.0f)
                                           : ((theta >= light.cutOff) ? 1.0f : 0.0f);
                    att *= spot;
                }
                radiancePower = att;
                maxDistance = dist - 0.01f;
            }

            if (radiancePower <= 0.0f)
                continue;

            const float nDotL = glm::dot(shadingNormal, toLight);
            if (nDotL <= 0.0f)
                continue;

            if (maxDistance > 0.0f &&
                data.bvh.anyHit(origin, toLight, 0.0005f, maxDistance))
                continue;

            sum += light.diffuse * radiancePower * (nDotL * kInvPi);
        }
        return sum;
    }

    // Ambient-equivalent direct lighting captured at a light probe position.
    // Light probes have no surface normal, so each visible light contributes
    // its spherical-average cosine factor (0.25) divided by PI, matching the
    // lightmap/probe irradiance convention used by the shaders. Visibility is
    // still tested so probes in shadow do not receive the sun.
    kVec3 probeDirectLighting(const SceneBakeData &data, const kVec3 &pos)
    {
        kVec3 sum(0.0f);
        for (size_t li = 0; li < data.lights.size(); ++li)
        {
            const BakeLight &light = data.lights[li];
            if (light.power <= 0.0f)
                continue;

            kVec3 toLight;
            float radiancePower = 0.0f;
            float maxDistance = 1e30f;
            if (light.type == 0)
            {
                kVec3 dir = -light.direction;
                const float len = glm::length(dir);
                if (len < 1e-8f)
                    continue;
                toLight = dir / len;
                radiancePower = light.power;
            }
            else
            {
                const kVec3 delta = light.position - pos;
                const float dist = glm::length(delta);
                if (dist < 1e-5f)
                    continue;
                toLight = delta / dist;
                const float denom = light.constant + light.linear * dist +
                                    light.quadratic * dist * dist;
                float att = (denom > 1e-8f) ? (light.power / denom) : 0.0f;
                if (light.type == 2)
                {
                    const float theta = glm::dot(toLight, glm::normalize(-light.direction));
                    const float eps = light.cutOff - light.outerCutOff;
                    const float spot = (std::fabs(eps) > 1e-8f)
                                           ? std::clamp((theta - light.outerCutOff) / eps, 0.0f, 1.0f)
                                           : ((theta >= light.cutOff) ? 1.0f : 0.0f);
                    att *= spot;
                }
                radiancePower = att;
                maxDistance = dist - 0.01f;
            }
            if (radiancePower <= 0.0f)
                continue;
            const kVec3 origin = pos + toLight * kRayBias;
            if (maxDistance > 0.0f &&
                data.bvh.anyHit(origin, toLight, 0.0005f, maxDistance))
                continue;
            sum += light.diffuse * radiancePower * (0.25f * kInvPi);
        }
        return sum;
    }

    // ------------------------------------------------------------------
    // Emissive surfaces as area lights (next-event estimation)
    //
    // Mirrors directLighting() but samples a point on an emissive triangle,
    // weighted by area * emission luminance to keep variance low. Receivers
    // get the same (1/pi) * integral(L * cos) convention as analytic lights.
    // ------------------------------------------------------------------
    kVec3 emissiveLighting(const SceneBakeData &data, const kVec3 &pos,
                           const kVec3 &shadingNormal, const kVec3 &geoNormal,
                           uint32_t sampleIndex, uint32_t seed, int dimensionBase,
                           int selfTri = -1)
    {
        if (data.emitters.empty() || data.emitterWeightTotal <= 0.0f)
            return kVec3(0.0f);

        const kVec2 rndA = qmc2(sampleIndex, dimensionBase, seed);
        const kVec2 rndB = qmc2(sampleIndex, dimensionBase + 1, seed);

        // Pick an emitter triangle from the CDF (cdf is in weight units).
        const float target = rndA.x * data.emitterWeightTotal;
        size_t lo = 0;
        size_t hi = data.emitters.size() - 1;
        while (lo < hi)
        {
            const size_t mid = lo + (hi - lo) / 2;
            if (data.emitters[mid].cdf < target)
                lo = mid + 1;
            else
                hi = mid;
        }
        const EmitterTriangle &em = data.emitters[lo];
        if (em.tri == selfTri || em.tri < 0)
            return kVec3(0.0f);

        const BakeTriangle &tri = data.bvh.triangles[em.tri];
        const float u1 = rndA.y;
        const float u2 = rndB.x;
        const float r = std::sqrt(std::clamp(u1, 0.0f, 1.0f));
        const float b0 = 1.0f - r;
        const float b1 = r * (1.0f - u2);
        const float b2 = r * u2;
        const kVec3 lightPos = tri.p[0] * b0 + tri.p[1] * b1 + tri.p[2] * b2;

        const kVec3 toLight = lightPos - pos;
        const float dist2 = glm::dot(toLight, toLight);
        if (dist2 < 1e-4f)
            return kVec3(0.0f);
        const float dist = std::sqrt(dist2);
        const kVec3 toLightDir = toLight / dist;

        // Emissive surfaces emit from their front face (both sides when the
        // material is double-sided).
        float cosLight = glm::dot(tri.faceN, -toLightDir);
        if (tri.twoSided)
            cosLight = std::fabs(cosLight);
        if (cosLight <= 1e-4f)
            return kVec3(0.0f);
        const float cosSurface = glm::dot(shadingNormal, toLightDir);
        if (cosSurface <= 1e-4f)
            return kVec3(0.0f);
        // Reject coplanar self-emission (same surface plane).
        if (glm::dot(geoNormal, toLightDir) <= 1e-4f)
            return kVec3(0.0f);

        const kVec3 origin = pos + geoNormal * kRayBias;
        if (data.bvh.anyHit(origin, toLightDir, 0.0005f, dist - 0.002f))
            return kVec3(0.0f);

        // Point pdf = luminance / totalWeight; estimator carries totalWeight.
        const float denom = kPi * dist2 * std::max(em.luminance, 1e-6f);
        if (denom <= 0.0f)
            return kVec3(0.0f);
        return tri.emission * (cosSurface * cosLight * data.emitterWeightTotal / denom);
    }

    kVec3 normalAtHit(const BakeTriangle &tri, const RayHit &hit)
    {
        const float w = std::max(0.0f, 1.0f - hit.u - hit.v);
        const kVec3 n = tri.n[0] * w + tri.n[1] * hit.u + tri.n[2] * hit.v;
        const float len2 = glm::dot(n, n);
        if (len2 < 1e-10f || !std::isfinite(len2))
            return tri.faceN;
        return n / std::sqrt(len2);
    }

    // ------------------------------------------------------------------
    // Path traced radiance (NEE at every bounce vertex)
    //
    // Radiance is accumulated in the same convention the runtime shaders
    // expect: the lightmap stores (1/pi) * integral(L * cos). A cosine
    // weighted hemisphere sample therefore integrates that directly, and a
    // surface hit contributes albedo * (direct + indirect) as outgoing
    // radiance. Direct light is evaluated analytically (with shadow rays) at
    // every bounce vertex, matching the "light sampling + BSDF sampling"
    // estimator from tblut's path tracer and ands/lightmapper's recursive
    // hemisphere integration.
    // ------------------------------------------------------------------
    kVec3 traceRadiancePath(const SceneBakeData &data, kVec3 rayOrigin, kVec3 rayDirection,
                            int hits, EnvMode envMode,
                            uint32_t sampleIndex, uint32_t seed, int directionDimBase,
                            BakeRng &rng)
    {
        kVec3 radiance(0.0f);
        kVec3 throughput(1.0f);

        for (int bounce = 0; bounce < hits; ++bounce)
        {
            RayHit hit;
            if (!data.bvh.closestHit(rayOrigin, rayDirection, 0.0005f, 1e30f, hit))
            {
                if (envMode == EnvMode::Diffuse)
                    radiance += throughput * data.env.diffuseRadiance(rayDirection);
                else if (envMode == EnvMode::Probe)
                    radiance += throughput * data.env.probeRadiance(rayDirection);
                else if (envMode == EnvMode::Reflection)
                    radiance += throughput * data.env.reflectionRadiance(rayDirection);
                break;
            }
            if (hit.tri < 0 || hit.t < 0.0f)
                break;

            const BakeTriangle &tri = data.bvh.triangles[hit.tri];
            const kVec3 hitPos = rayOrigin + rayDirection * hit.t;

            kVec3 faceN = tri.faceN;
            if (glm::dot(faceN, rayDirection) > 0.0f)
                faceN = -faceN;

            kVec3 smoothN = normalAtHit(tri, hit);
            if (glm::dot(smoothN, rayDirection) > 0.0f)
                smoothN = -smoothN;
            // Never let a bad/interpolated normal point through the surface.
            if (glm::dot(smoothN, faceN) < 0.05f)
                smoothN = faceN;

            // Lightmap paths use NEE for emitters at every vertex; probe and
            // reflection rays have no vertex NEE so they see emission directly.
            if (envMode != EnvMode::Diffuse)
            {
                const float facing = glm::dot(tri.faceN, rayDirection);
                if (tri.twoSided || facing < 0.0f)
                    radiance += throughput * tri.emission;
            }

            kVec3 direct = directLighting(data, hitPos, smoothN, faceN,
                                          sampleIndex, seed, 100 + bounce * 8);
            if (envMode == EnvMode::Diffuse)
                direct += emissiveLighting(data, hitPos, smoothN, faceN,
                                           sampleIndex, seed, 104 + bounce * 8, hit.tri);
            throughput *= tri.albedo;
            radiance += throughput * direct;

            if (bounce + 1 >= hits)
                break;

            // Russian roulette for deeper bounces keeps the estimator unbiased
            // while cutting off negligible paths.
            if (bounce >= 1)
            {
                const float p = std::clamp(std::max(throughput.r,
                                            std::max(throughput.g, throughput.b)),
                                           0.05f, 0.95f);
                if (rng.next() >= p)
                    break;
                throughput /= p;
            }

            const kVec2 u = qmc2(sampleIndex, directionDimBase + bounce, seed);
            kVec3 nextDir = cosineHemisphere(smoothN, u.x, u.y);
            if (glm::dot(nextDir, faceN) <= 0.0f)
                nextDir = cosineHemisphere(faceN, u.x, u.y);

            rayOrigin = hitPos + faceN * kRayBias;
            rayDirection = nextDir;
        }
        return radiance;
    }

    kVec3 cubeDirection(int face, float u, float v)
    {
        switch (face)
        {
        case 0: return glm::normalize(kVec3(1.0f, -v, -u));   // +X
        case 1: return glm::normalize(kVec3(-1.0f, -v, u));   // -X
        case 2: return glm::normalize(kVec3(u, 1.0f, v));     // +Y
        case 3: return glm::normalize(kVec3(u, -1.0f, -v));   // -Y
        case 4: return glm::normalize(kVec3(u, -v, 1.0f));    // +Z
        case 5: return glm::normalize(kVec3(-u, -v, -1.0f));  // -Z
        default: return kVec3(0.0f, 0.0f, 1.0f);
        }
    }

    const char *kFaceSuffix[6] = {"_px", "_nx", "_py", "_ny", "_pz", "_nz"};

    // ------------------------------------------------------------------
    // Nearest point on a 2D triangle (returns barycentric coordinates).
    // Used by the conservative rasterizer: a texel is covered when its
    // centre is inside the UV triangle or within half a texel of it, so
    // thin triangles and chart borders never produce holes.
    // ------------------------------------------------------------------
    kVec2 closestPointOnTriangle2D(const kVec2 &p, const kVec2 &a, const kVec2 &b, const kVec2 &c,
                                   float &bw0, float &bw1, float &bw2)
    {
        const kVec2 ab = b - a;
        const kVec2 ac = c - a;
        const kVec2 ap = p - a;
        const float d1 = glm::dot(ab, ap);
        const float d2 = glm::dot(ac, ap);
        if (d1 <= 0.0f && d2 <= 0.0f)
        {
            bw0 = 1.0f; bw1 = 0.0f; bw2 = 0.0f;
            return a;
        }

        const kVec2 bp = p - b;
        const float d3 = glm::dot(ab, bp);
        const float d4 = glm::dot(ac, bp);
        if (d3 >= 0.0f && d4 <= d3)
        {
            bw0 = 0.0f; bw1 = 1.0f; bw2 = 0.0f;
            return b;
        }

        const float vc = d1 * d4 - d3 * d2;
        if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f)
        {
            const float v = d1 / (d1 - d3);
            bw0 = 1.0f - v; bw1 = v; bw2 = 0.0f;
            return a + ab * v;
        }

        const kVec2 cp = p - c;
        const float d5 = glm::dot(ab, cp);
        const float d6 = glm::dot(ac, cp);
        if (d6 >= 0.0f && d5 <= d6)
        {
            bw0 = 0.0f; bw1 = 0.0f; bw2 = 1.0f;
            return c;
        }

        const float vb = d5 * d2 - d1 * d6;
        if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f)
        {
            const float w = d2 / (d2 - d6);
            bw0 = 1.0f - w; bw1 = 0.0f; bw2 = w;
            return a + ac * w;
        }

        const float va = d3 * d6 - d5 * d4;
        if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f)
        {
            const float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
            bw0 = 0.0f; bw1 = 1.0f - w; bw2 = w;
            return b + (c - b) * w;
        }

        const float denom = 1.0f / (va + vb + vc);
        const float v = vb * denom;
        const float w = vc * denom;
        bw0 = 1.0f - v - w; bw1 = v; bw2 = w;
        return a + ab * v + ac * w;
    }

    // ------------------------------------------------------------------
    // Seam welding (ands/lightmapper)
    //
    // UV charts split at seams map the same world-space point onto two
    // different lightmap texels. Averaging their baked values removes the
    // visible discontinuity without touching texels inside a chart.
    // ------------------------------------------------------------------
    struct SeamKey
    {
        int32_t x, y, z;
        bool operator==(const SeamKey &o) const { return x == o.x && y == o.y && z == o.z; }
    };

    struct SeamKeyHash
    {
        size_t operator()(const SeamKey &k) const
        {
            uint64_t h = (uint64_t)(uint32_t)k.x * 73856093ull ^
                         (uint64_t)(uint32_t)k.y * 19349663ull ^
                         (uint64_t)(uint32_t)k.z * 83492791ull;
            h ^= h >> 33;
            h *= 0xff51afd7ed558ccdull;
            h ^= h >> 33;
            return (size_t)h;
        }
    };

    void weldLightmapSeams(const std::vector<int> &texelTri,
                           const std::vector<kVec3> &texelPos,
                           const std::vector<kVec3> &texelNormal,
                           std::vector<kVec3> &directValues,
                           std::vector<kVec3> &indirectValues)
    {
        const size_t count = texelTri.size();
        std::unordered_map<SeamKey, std::vector<int>, SeamKeyHash> buckets;
        buckets.reserve(count / 2 + 16);
        for (size_t i = 0; i < count; ++i)
        {
            if (texelTri[i] < 0)
                continue;
            const kVec3 &p = texelPos[i];
            SeamKey key{(int32_t)std::llround(p.x * 1000.0f),
                        (int32_t)std::llround(p.y * 1000.0f),
                        (int32_t)std::llround(p.z * 1000.0f)};
            buckets[key].push_back((int)i);
        }

        std::vector<uint8_t> visited(count, 0);
        for (auto &kv : buckets)
        {
            const std::vector<int> &list = kv.second;
            if (list.size() < 2 || list.size() > 64)
                continue;

            for (int seedIdx : list)
            {
                if (visited[seedIdx])
                    continue;
                std::vector<int> group;
                group.push_back(seedIdx);
                for (int other : list)
                {
                    if (other == seedIdx || visited[other])
                        continue;
                    if (glm::dot(texelNormal[seedIdx], texelNormal[other]) > 0.9f)
                        group.push_back(other);
                }
                if (group.size() < 2)
                {
                    visited[seedIdx] = 1;
                    continue;
                }
                kVec3 dSum(0.0f);
                kVec3 iSum(0.0f);
                for (int gi : group)
                {
                    dSum += directValues[gi];
                    iSum += indirectValues[gi];
                    visited[gi] = 1;
                }
                dSum /= (float)group.size();
                iSum /= (float)group.size();
                for (int gi : group)
                {
                    directValues[gi] = dSum;
                    indirectValues[gi] = iSum;
                }
            }
        }
    }

    // ------------------------------------------------------------------
    // Edge-aware A-Trous denoiser for the indirect component.
    //
    // Indirect light is low frequency, so smoothing its Monte Carlo noise
    // is safe as long as the filter stops at geometric discontinuities:
    // weights use world-space distance (rejects UV chart jumps), the
    // interpolated normal (rejects creases) and the local texel footprint
    // so the filter adapts to the mesh's texel density.
    // ------------------------------------------------------------------
    void edgeAwareDenoise(std::vector<kVec3> &indirectValues,
                          const std::vector<int> &texelTri,
                          const std::vector<kVec3> &texelPos,
                          const std::vector<kVec3> &texelNormal,
                          const std::vector<float> &texelWorldSize,
                          int w, int h, int iterations)
    {
        static const float kernel[5] = {1.0f / 16.0f, 4.0f / 16.0f, 6.0f / 16.0f,
                                        4.0f / 16.0f, 1.0f / 16.0f};

        for (int iter = 0; iter < iterations; ++iter)
        {
            const int step = 1 << iter;
            std::vector<kVec3> out = indirectValues;
            for (int y = 0; y < h; ++y)
            {
                for (int x = 0; x < w; ++x)
                {
                    const size_t idx = (size_t)y * w + x;
                    if (texelTri[idx] < 0)
                        continue;

                    const kVec3 p0 = texelPos[idx];
                    const kVec3 n0 = texelNormal[idx];
                    const float localSize = std::max(texelWorldSize[idx], 1e-5f);
                    const float sigmaP = localSize * (float)step * 1.25f;
                    const float maxDist2 = sigmaP * sigmaP * 9.0f;

                    kVec3 sum(0.0f);
                    float weightSum = 0.0f;
                    for (int ky = -2; ky <= 2; ++ky)
                    {
                        for (int kx = -2; kx <= 2; ++kx)
                        {
                            const int nx = x + kx * step;
                            const int ny = y + ky * step;
                            if (nx < 0 || ny < 0 || nx >= w || ny >= h)
                                continue;
                            const size_t nidx = (size_t)ny * w + nx;
                            if (texelTri[nidx] < 0)
                                continue;

                            const float wSpatial = kernel[kx + 2] * kernel[ky + 2];
                            const float nd = glm::dot(n0, texelNormal[nidx]);
                            if (nd < 0.5f)
                                continue;

                            const kVec3 dp = texelPos[nidx] - p0;
                            const float d2 = glm::dot(dp, dp);
                            if (d2 > maxDist2)
                                continue;

                            const float wPos = std::exp(-d2 / (2.0f * sigmaP * sigmaP));
                            const float wNormal = std::pow(std::clamp(nd, 0.0f, 1.0f), 16.0f);
                            const float weight = wSpatial * wPos * wNormal;
                            if (weight <= 0.0f)
                                continue;

                            sum += indirectValues[nidx] * weight;
                            weightSum += weight;
                        }
                    }
                    if (weightSum > 0.0f)
                        out[idx] = sum / weightSum;
                }
            }
            indirectValues.swap(out);
        }
    }

    // ------------------------------------------------------------------
    // Plain Gaussian blur of the indirect term (fast, not edge-aware).
    // ------------------------------------------------------------------
    void gaussianBlurIndirect(std::vector<kVec3> &indirectValues,
                              const std::vector<int> &texelTri,
                              int w, int h, int passes)
    {
        static const float k1d[3] = {0.25f, 0.5f, 0.25f};
        const size_t count = (size_t)w * h;
        for (int pass = 0; pass < passes; ++pass)
        {
            std::vector<kVec3> out = indirectValues;
            for (int y = 0; y < h; ++y)
            {
                for (int x = 0; x < w; ++x)
                {
                    const size_t idx = (size_t)y * w + x;
                    if (texelTri[idx] < 0)
                        continue;
                    kVec3 sum(0.0f);
                    float weightSum = 0.0f;
                    for (int oy = -1; oy <= 1; ++oy)
                    {
                        const int ny = y + oy;
                        if (ny < 0 || ny >= h)
                            continue;
                        for (int ox = -1; ox <= 1; ++ox)
                        {
                            const int nx = x + ox;
                            if (nx < 0 || nx >= w)
                                continue;
                            const size_t ni = (size_t)ny * w + nx;
                            if (texelTri[ni] < 0)
                                continue;
                            const float weight = k1d[ox + 1] * k1d[oy + 1];
                            sum += indirectValues[ni] * weight;
                            weightSum += weight;
                        }
                    }
                    if (weightSum > 0.0f)
                        out[idx] = sum / weightSum;
                }
            }
            indirectValues.swap(out);
        }
        (void)count;
    }

    // ------------------------------------------------------------------
    // 3x3 vector median filter: removes firefly texels while preserving
    // edges. Picks the neighbourhood sample with the smallest total
    // squared distance to all covered samples.
    // ------------------------------------------------------------------
    void medianFilterIndirect(std::vector<kVec3> &indirectValues,
                              const std::vector<int> &texelTri,
                              int w, int h)
    {
        std::vector<kVec3> out = indirectValues;
        for (int y = 0; y < h; ++y)
        {
            for (int x = 0; x < w; ++x)
            {
                const size_t idx = (size_t)y * w + x;
                if (texelTri[idx] < 0)
                    continue;
                kVec3 candidates[9];
                int count = 0;
                for (int oy = -1; oy <= 1; ++oy)
                {
                    const int ny = y + oy;
                    if (ny < 0 || ny >= h)
                        continue;
                    for (int ox = -1; ox <= 1; ++ox)
                    {
                        const int nx = x + ox;
                        if (nx < 0 || nx >= w)
                            continue;
                        const size_t ni = (size_t)ny * w + nx;
                        if (texelTri[ni] < 0)
                            continue;
                        candidates[count++] = indirectValues[ni];
                    }
                }
                if (count <= 0)
                    continue;
                int bestIndex = 0;
                float bestCost = 1e30f;
                for (int i = 0; i < count; ++i)
                {
                    float cost = 0.0f;
                    for (int j = 0; j < count; ++j)
                    {
                        const kVec3 d = candidates[i] - candidates[j];
                        cost += glm::dot(d, d);
                    }
                    if (cost < bestCost)
                    {
                        bestCost = cost;
                        bestIndex = i;
                    }
                }
                out[idx] = candidates[bestIndex];
            }
        }
        indirectValues.swap(out);
    }

    // ------------------------------------------------------------------
    // BM3D / LFBM5D collaborative denoisers
    //
    // Implements the BM3D pipeline: block matching -> 2D DCT + 1D Hadamard
    // collaborative 3D transform -> hard-threshold shrinkage -> aggregation,
    // followed by a Wiener-filtering stage using the first pass as pilot.
    // The LFBM5D variant extends the grouping with normal-guided block
    // matching, wider search and a larger matched-block group.
    // ------------------------------------------------------------------
    constexpr int kBm3dMaxMatches = 16; // power of two
    constexpr int kBm3dMaxBlock = 8;

    struct Bm3dParams
    {
        int blockSize = 4;
        int step = 3;
        int searchRadius = 8;
        int maxMatches = 8;
        float lambda = 2.8f;
        bool guided = false;
        bool wiener = true;
    };

    struct Bm3dDctTable
    {
        int n = 0;
        float c[kBm3dMaxBlock][kBm3dMaxBlock];
    };

    const Bm3dDctTable &bm3dDctTable(int n)
    {
        static const Bm3dDctTable table4 = []()
        {
            Bm3dDctTable t;
            t.n = 4;
            for (int k = 0; k < 4; ++k)
                for (int i = 0; i < 4; ++i)
                    t.c[k][i] = (k == 0 ? std::sqrt(1.0f / 4.0f) : std::sqrt(2.0f / 4.0f)) *
                                std::cos(kPi * (2.0f * i + 1.0f) * k / 8.0f);
            return t;
        }();
        static const Bm3dDctTable table8 = []()
        {
            Bm3dDctTable t;
            t.n = 8;
            for (int k = 0; k < 8; ++k)
                for (int i = 0; i < 8; ++i)
                    t.c[k][i] = (k == 0 ? std::sqrt(1.0f / 8.0f) : std::sqrt(2.0f / 8.0f)) *
                                std::cos(kPi * (2.0f * i + 1.0f) * k / 16.0f);
            return t;
        }();
        return (n == 4) ? table4 : table8;
    }

    void bm3dDct2d(float *b, int n, bool inverse)
    {
        const Bm3dDctTable &t = bm3dDctTable(n);
        float tmp[kBm3dMaxBlock][kBm3dMaxBlock];
        if (!inverse)
        {
            for (int i = 0; i < n; ++i)
                for (int j = 0; j < n; ++j)
                {
                    float s = 0.0f;
                    for (int k = 0; k < n; ++k)
                        s += t.c[i][k] * b[k * n + j];
                    tmp[i][j] = s;
                }
            for (int i = 0; i < n; ++i)
                for (int j = 0; j < n; ++j)
                {
                    float s = 0.0f;
                    for (int k = 0; k < n; ++k)
                        s += tmp[i][k] * t.c[j][k];
                    b[i * n + j] = s;
                }
        }
        else
        {
            for (int i = 0; i < n; ++i)
                for (int j = 0; j < n; ++j)
                {
                    float s = 0.0f;
                    for (int k = 0; k < n; ++k)
                        s += t.c[k][i] * b[k * n + j];
                    tmp[i][j] = s;
                }
            for (int i = 0; i < n; ++i)
                for (int j = 0; j < n; ++j)
                {
                    float s = 0.0f;
                    for (int k = 0; k < n; ++k)
                        s += tmp[i][k] * t.c[k][j];
                    b[i * n + j] = s;
                }
        }
    }

    // Orthonormal Walsh-Hadamard transform (self-inverse).
    void bm3dHadamard(float *arr, int n)
    {
        for (int len = 1; len < n; len <<= 1)
        {
            for (int i = 0; i < n; i += (len << 1))
            {
                for (int j = 0; j < len; ++j)
                {
                    const float a = arr[i + j];
                    const float b = arr[i + j + len];
                    arr[i + j] = a + b;
                    arr[i + j + len] = a - b;
                }
            }
        }
        const float inv = 1.0f / std::sqrt((float)n);
        for (int i = 0; i < n; ++i)
            arr[i] *= inv;
    }

    float bm3dChannel(const kVec3 &v, int c)
    {
        return c == 0 ? v.r : (c == 1 ? v.g : v.b);
    }

    void bm3dEstimateSigma(const std::vector<kVec3> &img,
                           const std::vector<int> &texelTri,
                           int w, int h, float sigma[3])
    {
        // Shared robust estimate (median-of-neighbours residual, 85th
        // percentile) — stays stable on mostly-dark charts and ignores fireflies.
        lightingdenoise::estimateNoiseSigma(img, texelTri, w, h, sigma);
    }

    struct Bm3dMatch
    {
        int bx = 0;
        int by = 0;
        float dist = 0.0f;
    };

    int bm3dMatchBlocks(const std::vector<float> &guide,
                        const std::vector<int> &texelTri,
                        const std::vector<kVec3> &texelNormal,
                        int w, int h, int refX, int refY,
                        const Bm3dParams &prm, Bm3dMatch *matches)
    {
        const int B = prm.blockSize;
        const int maxMatches = std::min(prm.maxMatches, kBm3dMaxMatches);

        uint8_t refValid[kBm3dMaxBlock * kBm3dMaxBlock] = {0};
        float refVals[kBm3dMaxBlock * kBm3dMaxBlock] = {0.0f};
        int refCount = 0;
        for (int dy = 0; dy < B; ++dy)
            for (int dx = 0; dx < B; ++dx)
            {
                const int o = dy * B + dx;
                const size_t idx = (size_t)(refY + dy) * w + (refX + dx);
                if (texelTri[idx] >= 0)
                {
                    refValid[o] = 1;
                    refVals[o] = guide[idx];
                    ++refCount;
                }
            }
        if (refCount < std::max(1, (B * B) / 4))
            return 0;

        int count = 1;
        matches[0] = {refX, refY, 0.0f};
        auto insertMatch = [&](int bx, int by, float dist)
        {
            if (count < maxMatches)
            {
                int pos = count++;
                while (pos > 1 && matches[pos - 1].dist > dist)
                {
                    matches[pos] = matches[pos - 1];
                    --pos;
                }
                matches[pos] = {bx, by, dist};
            }
            else if (dist < matches[count - 1].dist)
            {
                int pos = count - 1;
                while (pos > 1 && matches[pos - 1].dist > dist)
                {
                    matches[pos] = matches[pos - 1];
                    --pos;
                }
                matches[pos] = {bx, by, dist};
            }
        };

        const int x0 = std::max(0, refX - prm.searchRadius);
        const int x1 = std::min(w - B, refX + prm.searchRadius);
        const int y0 = std::max(0, refY - prm.searchRadius);
        const int y1 = std::min(h - B, refY + prm.searchRadius);

        bool refHasNormal = false;
        kVec3 refNormal(0.0f);
        if (prm.guided)
        {
            const int rc = (refY + B / 2) * w + (refX + B / 2);
            if (texelTri[rc] >= 0)
            {
                refNormal = texelNormal[rc];
                refHasNormal = true;
            }
        }

        for (int cy = y0; cy <= y1; ++cy)
        {
            for (int cx = x0; cx <= x1; ++cx)
            {
                if (cx == refX && cy == refY)
                    continue;
                if (refHasNormal)
                {
                    const int cc = (cy + B / 2) * w + (cx + B / 2);
                    if (texelTri[cc] >= 0)
                    {
                        if (glm::dot(refNormal, texelNormal[cc]) < 0.5f)
                            continue;
                    }
                }
                float sum = 0.0f;
                int n = 0;
                for (int dy = 0; dy < B; ++dy)
                {
                    for (int dx = 0; dx < B; ++dx)
                    {
                        const int o = dy * B + dx;
                        if (!refValid[o])
                            continue;
                        const size_t ci = (size_t)(cy + dy) * w + (cx + dx);
                        if (texelTri[ci] < 0)
                            continue;
                        const float d = refVals[o] - guide[ci];
                        sum += d * d;
                        ++n;
                    }
                }
                if (n < std::max(1, refCount / 2))
                    continue;
                insertMatch(cx, cy, sum / (float)n);
            }
        }
        return count;
    }

    bool bm3dStage(const std::vector<kVec3> &input,
                   const std::vector<kVec3> *pilot,
                   const std::vector<int> &texelTri,
                   const std::vector<kVec3> &texelNormal,
                   int w, int h, const Bm3dParams &prm,
                   const float sigma[3],
                   std::vector<kVec3> &output,
                   const std::atomic<bool> *cancel)
    {
        output = input;
        const int B = prm.blockSize;
        if (w < B || h < B)
            return true;
        const int blockPixels = B * B;
        const int maxMatches = std::min(prm.maxMatches, kBm3dMaxMatches);

        // Guide luminance for block matching (pilot in the Wiener stage).
        std::vector<float> guide((size_t)w * h, 0.0f);
        for (size_t i = 0; i < guide.size(); ++i)
        {
            if (texelTri[i] < 0)
                continue;
            const kVec3 &v = pilot ? (*pilot)[i] : input[i];
            guide[i] = 0.2126f * v.r + 0.7152f * v.g + 0.0722f * v.b;
        }

        std::vector<int> xs, ys;
        for (int x = 0; x + B <= w; x += prm.step)
            xs.push_back(x);
        if (xs.empty() || xs.back() != w - B)
            xs.push_back(w - B);
        for (int y = 0; y + B <= h; y += prm.step)
            ys.push_back(y);
        if (ys.empty() || ys.back() != h - B)
            ys.push_back(h - B);

        const float sigmaAvg2 = std::max(1e-6f,
            (sigma[0] * sigma[0] + sigma[1] * sigma[1] + sigma[2] * sigma[2]) / 3.0f);

        std::vector<kVec3> accum((size_t)w * h, kVec3(0.0f));
        std::vector<float> weightMap((size_t)w * h, 0.0f);
        std::vector<float> group((size_t)3 * maxMatches * blockPixels, 0.0f);
        std::vector<float> pilotGroup;
        if (pilot)
            pilotGroup.assign((size_t)3 * maxMatches * blockPixels, 0.0f);

        Bm3dMatch matches[kBm3dMaxMatches];
        float arr[kBm3dMaxMatches];
        float pArr[kBm3dMaxMatches];

        for (int by : ys)
        {
            if (cancel && cancel->load())
                return false;
            for (int bx : xs)
            {
                const int matchCount = bm3dMatchBlocks(guide, texelTri, texelNormal,
                                                       w, h, bx, by, prm, matches);
                if (matchCount <= 0)
                    continue;
                int K = 1;
                while ((K << 1) <= matchCount && (K << 1) <= maxMatches)
                    K <<= 1;

                // Fill spatial blocks (zero outside valid texels).
                for (int c = 0; c < 3; ++c)
                {
                    float *dst = group.data() + (size_t)c * maxMatches * blockPixels;
                    for (int k = 0; k < K; ++k)
                    {
                        float *blk = dst + (size_t)k * blockPixels;
                        for (int dy = 0; dy < B; ++dy)
                        {
                            for (int dx = 0; dx < B; ++dx)
                            {
                                const size_t idx = (size_t)(matches[k].by + dy) * w +
                                                   (matches[k].bx + dx);
                                blk[dy * B + dx] = (texelTri[idx] >= 0)
                                    ? bm3dChannel(input[idx], c) : 0.0f;
                            }
                        }
                    }
                    for (int k = 0; k < K; ++k)
                        bm3dDct2d(dst + (size_t)k * blockPixels, B, false);
                }

                if (pilot)
                {
                    for (int c = 0; c < 3; ++c)
                    {
                        float *dst = pilotGroup.data() + (size_t)c * maxMatches * blockPixels;
                        for (int k = 0; k < K; ++k)
                        {
                            float *blk = dst + (size_t)k * blockPixels;
                            for (int dy = 0; dy < B; ++dy)
                            {
                                for (int dx = 0; dx < B; ++dx)
                                {
                                    const size_t idx = (size_t)(matches[k].by + dy) * w +
                                                       (matches[k].bx + dx);
                                    blk[dy * B + dx] = (texelTri[idx] >= 0)
                                        ? bm3dChannel((*pilot)[idx], c) : 0.0f;
                                }
                            }
                        }
                        for (int k = 0; k < K; ++k)
                            bm3dDct2d(dst + (size_t)k * blockPixels, B, false);
                    }
                }

                float keptTotal = 0.0f;
                float sumW2Total = 0.0f;
                for (int c = 0; c < 3; ++c)
                {
                    float *dst = group.data() + (size_t)c * maxMatches * blockPixels;
                    const float *pdst = pilot
                        ? (pilotGroup.data() + (size_t)c * maxMatches * blockPixels)
                        : nullptr;
                    const float thr = prm.lambda * sigma[c];
                    const float sig2 = sigma[c] * sigma[c];

                    for (int i = 0; i < blockPixels; ++i)
                    {
                        for (int k = 0; k < K; ++k)
                        {
                            arr[k] = dst[(size_t)k * blockPixels + i];
                            if (pilot)
                                pArr[k] = pdst[(size_t)k * blockPixels + i];
                        }
                        bm3dHadamard(arr, K);
                        if (pilot)
                            bm3dHadamard(pArr, K);

                        if (pilot)
                        {
                            for (int k = 0; k < K; ++k)
                            {
                                const float p2 = pArr[k] * pArr[k];
                                const float wien = p2 / (p2 + sig2);
                                arr[k] *= wien;
                                sumW2Total += wien * wien;
                            }
                        }
                        else
                        {
                            for (int k = 0; k < K; ++k)
                            {
                                if (std::fabs(arr[k]) > thr)
                                    keptTotal += 1.0f;
                                else
                                    arr[k] = 0.0f;
                            }
                        }

                        bm3dHadamard(arr, K);
                        for (int k = 0; k < K; ++k)
                            dst[(size_t)k * blockPixels + i] = arr[k];
                    }
                    for (int k = 0; k < K; ++k)
                        bm3dDct2d(dst + (size_t)k * blockPixels, B, true);
                }

                float weight = 0.0f;
                if (pilot)
                {
                    if (sumW2Total > 1e-12f)
                        weight = 1.0f / (sigmaAvg2 * sumW2Total);
                }
                else if (keptTotal > 0.0f)
                {
                    weight = 1.0f / (sigmaAvg2 * keptTotal);
                }
                if (weight <= 0.0f)
                    continue;

                for (int k = 0; k < K; ++k)
                {
                    for (int dy = 0; dy < B; ++dy)
                    {
                        for (int dx = 0; dx < B; ++dx)
                        {
                            const size_t idx = (size_t)(matches[k].by + dy) * w +
                                               (matches[k].bx + dx);
                            if (texelTri[idx] < 0)
                                continue;
                            const int o = dy * B + dx;
                            kVec3 v;
                            for (int c = 0; c < 3; ++c)
                            {
                                const float val = group[(size_t)c * maxMatches * blockPixels +
                                                        (size_t)k * blockPixels + o];
                                if (c == 0) v.r = val;
                                else if (c == 1) v.g = val;
                                else v.b = val;
                            }
                            accum[idx] += v * weight;
                            weightMap[idx] += weight;
                        }
                    }
                }
            }
        }

        for (size_t i = 0; i < output.size(); ++i)
        {
            if (texelTri[i] >= 0 && weightMap[i] > 0.0f)
                output[i] = accum[i] / weightMap[i];
        }
        return true;
    }

    bool bm3dDenoise(std::vector<kVec3> &indirectValues,
                     const std::vector<int> &texelTri,
                     const std::vector<kVec3> &texelNormal,
                     int w, int h, const Bm3dParams &prm,
                     const std::atomic<bool> *cancel)
    {
        float sigma[3];
        bm3dEstimateSigma(indirectValues, texelTri, w, h, sigma);

        std::vector<kVec3> stage1;
        if (!bm3dStage(indirectValues, nullptr, texelTri, texelNormal,
                       w, h, prm, sigma, stage1, cancel))
            return false;
        if (!prm.wiener)
        {
            indirectValues.swap(stage1);
            return true;
        }
        std::vector<kVec3> stage2;
        if (!bm3dStage(indirectValues, &stage1, texelTri, texelNormal,
                       w, h, prm, sigma, stage2, cancel))
            return false;
        indirectValues.swap(stage2);
        return true;
    }

    // ------------------------------------------------------------------
    // CPU Non-Local Means denoiser
    //
    // For every covered texel, search a local window for patches with a
    // similar neighbourhood and average them, weighting by exp(-distance/h^2).
    // The distance is computed over a 3x3 RGB patch using only covered texels,
    // so UV chart borders never bleed into each other. The noise floor and
    // bandwidth derive from the same residual-based sigma estimate as BM3D.
    // ------------------------------------------------------------------
    // Patch-based Non-Local Means (mirrors the OpenCL kernel and
    // tkarabela/nlmeans): 5x5 Gaussian-weighted patch SSD, explicit h^2 derived
    // from the robust noise estimate, geometry gating so UV chart borders do
    // not bleed, and exp(-D/h^2) weights with the centre texel always included.
    bool nlmDenoise(std::vector<kVec3> &indirectValues,
                    const std::vector<int> &texelTri,
                    const std::vector<kVec3> &texelPos,
                    const std::vector<kVec3> &texelNormal,
                    const std::vector<float> &texelWorldSize,
                    int w, int h,
                    const std::atomic<bool> *cancel)
    {
        if (w <= 0 || h <= 0)
            return true;
        const size_t count = (size_t)w * h;
        if (indirectValues.size() < count || texelTri.size() < count)
            return true;
        const bool hasGeom = texelPos.size() >= count &&
                             texelNormal.size() >= count &&
                             texelWorldSize.size() >= count;

        float sigma[3];
        bm3dEstimateSigma(indirectValues, texelTri, w, h, sigma);
        const float sigmaSqSum = sigma[0] * sigma[0] + sigma[1] * sigma[1] +
                                 sigma[2] * sigma[2];
        const float h2 = std::max(6.0f * sigmaSqSum, 1e-8f);
        constexpr int kSearchRadius = 4; // 9x9 search window
        constexpr int kPatchRadius = 2;  // 5x5 Gaussian-weighted support
        static const float gauss[5] = {0.0625f, 0.25f, 0.375f, 0.25f, 0.0625f};

        std::vector<kVec3> out = indirectValues;
        for (int y = 0; y < h; ++y)
        {
            if (cancel && cancel->load())
                return false;
            for (int x = 0; x < w; ++x)
            {
                const size_t idx = (size_t)y * w + x;
                if (texelTri[idx] < 0)
                    continue;

                const kVec3 p0 = hasGeom ? texelPos[idx] : kVec3(0.0f);
                const kVec3 n0 = hasGeom ? texelNormal[idx] : kVec3(0.0f, 0.0f, 1.0f);
                const float localSize = hasGeom
                    ? std::max(texelWorldSize[idx], 1e-5f) : 1.0f;
                const float maxDist = (float)kSearchRadius * 2.0f * localSize;
                const float maxDist2 = maxDist * maxDist;

                kVec3 acc(0.0f);
                float weightSum = 0.0f;
                const int sy0 = std::max(0, y - kSearchRadius);
                const int sy1 = std::min(h - 1, y + kSearchRadius);
                const int sx0 = std::max(0, x - kSearchRadius);
                const int sx1 = std::min(w - 1, x + kSearchRadius);

                for (int ny = sy0; ny <= sy1; ++ny)
                {
                    for (int nx = sx0; nx <= sx1; ++nx)
                    {
                        const size_t nidx = (size_t)ny * w + nx;
                        if (texelTri[nidx] < 0)
                            continue;
                        if (hasGeom)
                        {
                            const kVec3 dpc = texelPos[nidx] - p0;
                            if (glm::dot(dpc, dpc) > maxDist2)
                                continue;
                            if (glm::dot(n0, texelNormal[nidx]) < 0.5f)
                                continue;
                        }

                        float dsum = 0.0f;
                        float wsum = 0.0f;
                        for (int py = -kPatchRadius; py <= kPatchRadius; ++py)
                        {
                            const int ay = y + py;
                            const int by = ny + py;
                            if (ay < 0 || ay >= h || by < 0 || by >= h)
                                continue;
                            const float wy = gauss[py + kPatchRadius];
                            for (int px = -kPatchRadius; px <= kPatchRadius; ++px)
                            {
                                const int ax = x + px;
                                const int bx = nx + px;
                                if (ax < 0 || ax >= w || bx < 0 || bx >= w)
                                    continue;
                                const size_t a = (size_t)ay * w + ax;
                                const size_t b = (size_t)by * w + bx;
                                if (texelTri[a] < 0 || texelTri[b] < 0)
                                    continue;
                                const kVec3 d = indirectValues[a] - indirectValues[b];
                                const float wgt = wy * gauss[px + kPatchRadius];
                                dsum += glm::dot(d, d) * wgt;
                                wsum += wgt;
                            }
                        }
                        if (wsum <= 0.0f)
                            continue;
                        const float d2 = dsum / wsum;
                        const float wgt = std::exp(-d2 / h2);
                        acc += indirectValues[nidx] * wgt;
                        weightSum += wgt;
                    }
                }
                if (weightSum > 0.0f)
                    out[idx] = acc / weightSum;
            }
        }
        indirectValues.swap(out);
        return true;
    }

    // ------------------------------------------------------------------
    // Denoiser dispatch — selected by LightingBakeSettings::lightmapDenoiser.
    // Returns false only when cancellation was requested mid-denoise.
    // ------------------------------------------------------------------
    [[maybe_unused]] bool denoiseLightmapIndirectCore(const LightingBakeSettings &settings,
                                 std::vector<kVec3> &indirectValues,
                                 const std::vector<int> &texelTri,
                                 const std::vector<kVec3> &texelPos,
                                 const std::vector<kVec3> &texelNormal,
                                 const std::vector<float> &texelWorldSize,
                                 int w, int h, const std::atomic<bool> *cancel)
    {
        switch ((LightmapDenoiser)settings.lightmapDenoiser)
        {
        case LightmapDenoiser::Gaussian:
            gaussianBlurIndirect(indirectValues, texelTri, w, h, 2);
            return true;
        case LightmapDenoiser::Bilateral:
            edgeAwareDenoise(indirectValues, texelTri, texelPos, texelNormal,
                             texelWorldSize, w, h, 1);
            return true;
        case LightmapDenoiser::ATrous:
            edgeAwareDenoise(indirectValues, texelTri, texelPos, texelNormal,
                             texelWorldSize, w, h, 2);
            return true;
        case LightmapDenoiser::Median:
            medianFilterIndirect(indirectValues, texelTri, w, h);
            return true;
        case LightmapDenoiser::BM3D:
        {
            Bm3dParams prm;
            prm.blockSize = 4;
            prm.step = 3;
            prm.searchRadius = 6;
            prm.maxMatches = 8;
            prm.lambda = 2.8f;
            prm.guided = false;
            prm.wiener = true;
            return bm3dDenoise(indirectValues, texelTri, texelNormal, w, h, prm, cancel);
        }
        case LightmapDenoiser::LFBM5D:
        {
            Bm3dParams prm;
            prm.blockSize = 4;
            prm.step = 3;
            prm.searchRadius = 10;
            prm.maxMatches = 16;
            prm.lambda = 2.5f;
            prm.guided = true;
            prm.wiener = true;
            return bm3dDenoise(indirectValues, texelTri, texelNormal, w, h, prm, cancel);
        }
        case LightmapDenoiser::NLM:
            return nlmDenoise(indirectValues, texelTri, texelPos, texelNormal,
                              texelWorldSize, w, h, cancel);
        case LightmapDenoiser::None:
        default:
            return true;
        }
    }

    [[maybe_unused]] bool denoiseLightmapIndirect(const LightingBakeSettings &settings,
                                 std::vector<kVec3> &indirectValues,
                                 const std::vector<int> &texelTri,
                                 const std::vector<kVec3> &texelPos,
                                 const std::vector<kVec3> &texelNormal,
                                 const std::vector<float> &texelWorldSize,
                                 int w, int h, const std::atomic<bool> *cancel)
    {
        const int factor = lightingdenoise::filterDownsampleFactor(w, h);
        if (factor <= 1)
            return denoiseLightmapIndirectCore(settings, indirectValues, texelTri,
                                               texelPos, texelNormal, texelWorldSize,
                                               w, h, cancel);

        // Filter on a bounded working grid (~192 max) so the denoiser's
        // spatial support covers a consistent fraction of UV space at any
        // lightmap resolution.
        lightingdenoise::CoarseGrid coarse;
        lightingdenoise::downsample(w, h, factor, indirectValues, texelTri, texelPos,
                                    texelNormal, texelWorldSize, coarse);
        if (coarse.tri.empty())
            return true;
        if (!denoiseLightmapIndirectCore(settings, coarse.values, coarse.tri,
                                         coarse.pos, coarse.normal, coarse.worldSize,
                                         coarse.width, coarse.height, cancel))
            return false;
        lightingdenoise::upsample(w, h, factor, coarse, texelTri, texelPos,
                                  texelNormal, texelWorldSize, indirectValues);
        return true;
    }

    // ------------------------------------------------------------------
    // Dilate covered texels into the gutter so bilinear filtering does not
    // pull black into UV islands.
    // ------------------------------------------------------------------
    void dilateLightmap(std::vector<kVec3> &directValues,
                        std::vector<kVec3> &indirectValues,
                        const std::vector<int> &texelTri,
                        int w, int h, int passes)
    {
        const size_t count = (size_t)w * h;
        std::vector<uint8_t> filled(count, 0);
        for (size_t i = 0; i < count; ++i)
            filled[i] = (texelTri[i] >= 0) ? 1 : 0;

        for (int pass = 0; pass < passes; ++pass)
        {
            std::vector<uint8_t> next = filled;
            for (int y = 1; y < h - 1; ++y)
            {
                for (int x = 1; x < w - 1; ++x)
                {
                    const size_t idx = (size_t)y * w + x;
                    if (filled[idx])
                        continue;
                    kVec3 directSum(0.0f);
                    kVec3 indirectSum(0.0f);
                    int n = 0;
                    for (int oy = -1; oy <= 1; ++oy)
                    {
                        for (int ox = -1; ox <= 1; ++ox)
                        {
                            if (ox == 0 && oy == 0)
                                continue;
                            const size_t ni = (size_t)(y + oy) * w + (x + ox);
                            if (filled[ni])
                            {
                                directSum += directValues[ni];
                                indirectSum += indirectValues[ni];
                                ++n;
                            }
                        }
                    }
                    if (n > 0)
                    {
                        directValues[idx] = directSum / (float)n;
                        indirectValues[idx] = indirectSum / (float)n;
                        next[idx] = 1;
                    }
                }
            }
            filled.swap(next);
        }
    }

    // ------------------------------------------------------------------
    // Lightmap bake for one mesh
    // ------------------------------------------------------------------
    bool bakeLightmap(const SceneBakeData &data, const LightingBakeSettings &settings,
                      const ReceiverSnapshot &rec, int meshIndex, const fs::path &projectPath,
                      lightingcl::OpenClBaker *clBaker,
                      BakedLightmapInfo &info, std::vector<std::string> &warnings,
                      const LightingBakeProgressFn &progress, const std::atomic<bool> *cancel,
                      float progressBase, float progressSpan, const std::string &statusLabel)
    {
        const int resolution = std::clamp(settings.lightmapResolution, 32, 4096);

        if (rec.key.empty())
        {
            warnings.push_back("Mesh '" + rec.name +
                               "' has no lighting cache key; skipped for lightmapping.");
            return false;
        }

        const std::vector<kVec3> &positions = rec.worldPositions;
        const std::vector<kVec3> &normals = rec.worldNormals;
        const std::vector<kVec2> &sourceUVs = rec.sourceUVs;
        const std::vector<uint32_t> &indices = rec.indices;

        if (sourceUVs.empty())
        {
            warnings.push_back("Mesh '" + rec.name +
                               "' has no UVs; skipped for lightmapping.");
            return false;
        }
        if (rec.usePrimaryUV)
        {
            warnings.push_back("Mesh '" + rec.name +
                               "' has no second UV channel for lightmaps; using its primary UVs.");
        }
        if (positions.empty() || indices.size() < 3 || sourceUVs.size() != positions.size())
        {
            warnings.push_back("Mesh '" + rec.name +
                               "' has inconsistent geometry/UV data; skipped for lightmapping.");
            return false;
        }

        float minU = 1e30f, minV = 1e30f, maxU = -1e30f, maxV = -1e30f;
        for (const kVec2 &uv : sourceUVs)
        {
            minU = std::min(minU, uv.x);
            maxU = std::max(maxU, uv.x);
            minV = std::min(minV, uv.y);
            maxV = std::max(maxV, uv.y);
        }
        const float rangeU = maxU - minU;
        const float rangeV = maxV - minV;
        if (rangeU < 1e-6f || rangeV < 1e-6f)
        {
            warnings.push_back("Mesh '" + rec.name +
                               "' has degenerate lightmap UVs; skipped for lightmapping.");
            return false;
        }

        // Uniform UV scale (preserves texel aspect ratio) and centre the chart
        // inside [margin, 1-margin] so dilation has room on every side.
        const float margin = std::max(2.0f / (float)resolution, 0.002f);
        const float span = std::max(rangeU, rangeV);
        const float uvScale = (1.0f - 2.0f * margin) / span;
        const kVec2 uvOffset(0.5f * (1.0f - rangeU * uvScale) - minU * uvScale,
                             0.5f * (1.0f - rangeV * uvScale) - minV * uvScale);

        std::vector<kVec2> targetUVs(sourceUVs.size());
        for (size_t i = 0; i < sourceUVs.size(); ++i)
            targetUVs[i] = kVec2(sourceUVs[i].x * uvScale + uvOffset.x,
                                 sourceUVs[i].y * uvScale + uvOffset.y);

        const int w = resolution;
        const int h = resolution;
        const size_t texelCount = (size_t)w * h;
        const float invW = 1.0f / (float)w;
        const float invH = 1.0f / (float)h;

        std::vector<int> texelTri(texelCount, -1);
        std::vector<float> texelBestDist(texelCount, 1e30f);
        std::vector<float> texelU(texelCount, 0.0f);
        std::vector<float> texelV(texelCount, 0.0f);
        std::vector<kVec3> texelPos(texelCount, kVec3(0.0f));
        std::vector<kVec3> texelSmoothNormal(texelCount, kVec3(0.0f));
        std::vector<kVec3> texelGeoNormal(texelCount, kVec3(0.0f));
        std::vector<float> texelWorldSize(texelCount, 0.0f);
        bool anyCovered = false;

        const float coverageRadius = 0.7071f * std::max(invW, invH);

        for (size_t t = 0; t + 2 < indices.size(); t += 3)
        {
            const uint32_t i0 = indices[t];
            const uint32_t i1 = indices[t + 1];
            const uint32_t i2 = indices[t + 2];
            if (i0 >= positions.size() || i1 >= positions.size() || i2 >= positions.size())
                continue;

            const kVec2 uv0 = targetUVs[i0];
            const kVec2 uv1 = targetUVs[i1];
            const kVec2 uv2 = targetUVs[i2];

            const float area2 = (uv1.x - uv0.x) * (uv2.y - uv0.y) -
                                (uv1.y - uv0.y) * (uv2.x - uv0.x);
            if (std::fabs(area2) < 1e-12f)
                continue;
            const float invArea2 = 1.0f / area2;

            const kVec3 p0 = positions[i0];
            const kVec3 p1 = positions[i1];
            const kVec3 p2 = positions[i2];
            const kVec3 geo = glm::cross(p1 - p0, p2 - p0);
            const float geoLen = glm::length(geo);
            if (geoLen < 1e-12f)
                continue;
            kVec3 geoN = geo / geoLen;

            const float worldArea = 0.5f * geoLen;
            const float uvArea = 0.5f * std::fabs(area2);
            const float texelsInTri = uvArea * (float)w * (float)h;
            const float localSize = std::sqrt(worldArea / std::max(texelsInTri, 1e-12f));

            const float minX = std::min({uv0.x, uv1.x, uv2.x});
            const float maxX = std::max({uv0.x, uv1.x, uv2.x});
            const float minY = std::min({uv0.y, uv1.y, uv2.y});
            const float maxY = std::max({uv0.y, uv1.y, uv2.y});
            const int x0 = std::max(0, (int)std::floor(minX * (float)w) - 1);
            const int x1 = std::min(w - 1, (int)std::ceil(maxX * (float)w) + 1);
            const int y0 = std::max(0, (int)std::floor(minY * (float)h) - 1);
            const int y1 = std::min(h - 1, (int)std::ceil(maxY * (float)h) + 1);
            if (x0 > x1 || y0 > y1)
                continue;

            for (int y = y0; y <= y1; ++y)
            {
                for (int x = x0; x <= x1; ++x)
                {
                    const float pu = ((float)x + 0.5f) * invW;
                    const float pv = ((float)y + 0.5f) * invH;
                    const float w0 = ((uv1.y - uv2.y) * (pu - uv2.x) +
                                      (uv2.x - uv1.x) * (pv - uv2.y)) * invArea2;
                    const float w1 = ((uv2.y - uv0.y) * (pu - uv2.x) +
                                      (uv0.x - uv2.x) * (pv - uv2.y)) * invArea2;
                    const float w2 = 1.0f - w0 - w1;

                    float bw1 = 0.0f;
                    float bw2 = 0.0f;
                    float dist = 0.0f;
                    if (w0 >= -1e-6f && w1 >= -1e-6f && w2 >= -1e-6f)
                    {
                        const float sum = std::max(w0 + w1 + w2, 1e-8f);
                        bw1 = w1 / sum;
                        bw2 = w2 / sum;
                    }
                    else
                    {
                        // Conservative border coverage: snap to the closest
                        // point on the triangle if it is within half a texel.
                        float c0, c1, c2;
                        const kVec2 q = closestPointOnTriangle2D(
                            kVec2(pu, pv), uv0, uv1, uv2, c0, c1, c2);
                        dist = glm::length(q - kVec2(pu, pv));
                        if (dist > coverageRadius)
                            continue;
                        bw1 = c1;
                        bw2 = c2;
                    }
                    bw1 = std::clamp(bw1, 0.0f, 1.0f);
                    bw2 = std::clamp(bw2, 0.0f, 1.0f);
                    if (bw1 + bw2 > 1.0f)
                    {
                        const float s = bw1 + bw2;
                        bw1 /= s;
                        bw2 /= s;
                    }

                    const size_t idx = (size_t)y * w + x;
                    if (dist >= texelBestDist[idx])
                        continue;

                    texelBestDist[idx] = dist;
                    texelTri[idx] = (int)t;
                    texelU[idx] = bw1;
                    texelV[idx] = bw2;

                    const float b0 = 1.0f - bw1 - bw2;
                    const kVec3 pos = p0 * b0 + p1 * bw1 + p2 * bw2;
                    kVec3 smooth = normals[i0] * b0 + normals[i1] * bw1 + normals[i2] * bw2;
                    const float smoothLen2 = glm::dot(smooth, smooth);
                    if (smoothLen2 < 1e-10f)
                    {
                        smooth = geoN;
                    }
                    else
                    {
                        smooth /= std::sqrt(smoothLen2);
                        if (glm::dot(smooth, geoN) < 0.0f)
                            geoN = -geoN;
                        if (glm::dot(smooth, geoN) < 0.05f)
                            smooth = geoN;
                    }
                    texelPos[idx] = pos;
                    texelSmoothNormal[idx] = smooth;
                    texelGeoNormal[idx] = geoN;
                    texelWorldSize[idx] = localSize;
                    anyCovered = true;
                }
            }
        }

        if (!anyCovered)
        {
            warnings.push_back("Mesh '" + rec.name +
                               "': lightmap UVs did not cover any texels; skipped.");
            return false;
        }

        std::vector<kVec3> directValues(texelCount, kVec3(0.0f));
        std::vector<kVec3> indirectValues(texelCount, kVec3(0.0f));
        const int samples = std::max(1, settings.lightmapSamples);
        // Two "bounces" means: one surface bounce that can itself be lit by
        // direct lights and the sky (giving real colour bleeding + sky bounce).
        const int indirectHits = (settings.lightBounces <= 1)
                                     ? 0
                                     : std::clamp(settings.lightBounces, 1, 64);

        bool usedOpenCl = false;
        if (clBaker && clBaker->isReady())
        {
            const bool ok = clBaker->bakeLightmap(
                w, h, texelPos, texelSmoothNormal, texelGeoNormal, texelTri,
                positions, normals, targetUVs, indices, texelU, texelV,
                samples, settings.lightBounces, meshIndex,
                directValues, indirectValues, cancel,
                [&](float frac)
                {
                    if (progress)
                        progress(progressBase + progressSpan * std::clamp(frac, 0.0f, 1.0f),
                                 statusLabel);
                });
            if (ok)
            {
                usedOpenCl = true;
                if (cancel && cancel->load())
                    return false;
            }
            else if (cancel && cancel->load())
            {
                return false;
            }
            else
            {
                warnings.push_back("OpenCL lightmap bake failed (" + clBaker->lastError() +
                                   "); falling back to legacy CPU for mesh '" + rec.name + "'.");
                directValues.assign(texelCount, kVec3(0.0f));
                indirectValues.assign(texelCount, kVec3(0.0f));
            }
        }

        if (!usedOpenCl)
        for (int y = 0; y < h; ++y)
        {
            if (cancel && cancel->load())
                return false;

            for (int x = 0; x < w; ++x)
            {
                const size_t idx = (size_t)y * w + x;
                const int tri = texelTri[idx];
                if (tri < 0)
                    continue;

                const uint32_t i0 = indices[tri];
                const uint32_t i1 = indices[tri + 1];
                const uint32_t i2 = indices[tri + 2];
                const kVec2 uv0 = targetUVs[i0];
                const kVec2 uv1 = targetUVs[i1];
                const kVec2 uv2 = targetUVs[i2];
                const kVec2 e1 = uv1 - uv0;
                const kVec2 e2 = uv2 - uv0;
                const float area2 = e1.x * e2.y - e1.y * e2.x;
                const float invArea2 = (std::fabs(area2) > 1e-12f) ? (1.0f / area2) : 0.0f;
                const kVec2 gradB1(e2.y * invArea2, -e2.x * invArea2);
                const kVec2 gradB2(-e1.y * invArea2, e1.x * invArea2);

                const float baseB1 = texelU[idx];
                const float baseB2 = texelV[idx];
                const kVec3 geoN = texelGeoNormal[idx];
                const uint32_t texelSeed = hashSeed((uint32_t)meshIndex,
                                                    (uint32_t)(x + y * w),
                                                    (uint32_t)tri);

                kVec3 directSum(0.0f);
                const int storedSamples = std::min(samples, 64);
                kVec3 indirectSamples[64];

                for (int s = 0; s < storedSamples; ++s)
                {
                    // Jitter the sample position inside the texel footprint for
                    // anti-aliased shadow edges and smooth direct gradients.
                    const kVec2 jitter = qmc2((uint32_t)s, 0, texelSeed);
                    const kVec2 duv((jitter.x - 0.5f) * invW, (jitter.y - 0.5f) * invH);
                    float b1 = baseB1 + glm::dot(duv, gradB1);
                    float b2 = baseB2 + glm::dot(duv, gradB2);
                    b1 = std::clamp(b1, 0.0f, 1.0f);
                    b2 = std::clamp(b2, 0.0f, 1.0f);
                    if (b1 + b2 > 1.0f)
                    {
                        const float bs = b1 + b2;
                        b1 /= bs;
                        b2 /= bs;
                    }
                    const float b0 = 1.0f - b1 - b2;

                    const kVec3 pos = positions[i0] * b0 + positions[i1] * b1 +
                                      positions[i2] * b2;
                    kVec3 shadingN = normals[i0] * b0 + normals[i1] * b1 +
                                     normals[i2] * b2;
                    const float nLen2 = glm::dot(shadingN, shadingN);
                    if (nLen2 < 1e-10f)
                        shadingN = geoN;
                    else
                        shadingN /= std::sqrt(nLen2);
                    if (glm::dot(shadingN, geoN) < 0.05f)
                        shadingN = geoN;

                    directSum += directLighting(data, pos, shadingN, geoN,
                                                (uint32_t)s, texelSeed, 8);
                    // Emissive geometry acts as area lights. Each sample is
                    // stored individually so rare 1/d^2 emitter spikes can be
                    // clamped against the per-texel sample median.
                    kVec3 sampleIndirect = emissiveLighting(data, pos, shadingN, geoN,
                                                            (uint32_t)s, texelSeed, 16);

                    {
                        const kVec2 u = qmc2((uint32_t)s, 1, texelSeed);
                        kVec3 dir = cosineHemisphere(shadingN, u.x, u.y);
                        if (glm::dot(dir, geoN) <= 0.0f)
                            dir = cosineHemisphere(geoN, u.x, u.y);
                        const kVec3 rayOrigin = pos + geoN * kRayBias;

                        if (indirectHits > 0)
                        {
                            BakeRng rng(hashSeed(texelSeed, (uint32_t)s, 0x9e37u));
                            sampleIndirect += traceRadiancePath(data, rayOrigin, dir,
                                                                indirectHits, EnvMode::Diffuse,
                                                                (uint32_t)s, texelSeed, 2, rng);
                        }
                        else
                        {
                            // Direct-only mode still integrates the sky with
                            // visibility, so the lightmap carries ambient
                            // occlusion and sky colour instead of going black.
                            RayHit skyHit;
                            if (!data.bvh.closestHit(rayOrigin, dir, 0.0005f, 1e30f, skyHit))
                                sampleIndirect += data.env.diffuseRadiance(dir);
                        }
                    }
                    indirectSamples[s] = sampleIndirect;
                }

                // Per-texel firefly clamp (mirrors the OpenCL kernel).
                {
                    float lums[64];
                    int nz = 0;
                    for (int s = 0; s < storedSamples; ++s)
                    {
                        kVec3 &v = indirectSamples[s];
                        if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z))
                        {
                            v = kVec3(0.0f);
                            continue;
                        }
                        const float lum = 0.2126f * v.r + 0.7152f * v.g + 0.0722f * v.b;
                        if (lum > 0.0f)
                            lums[nz++] = lum;
                    }
                    if (nz >= 2)
                    {
                        std::sort(lums, lums + nz);
                        const float med = lums[(nz - 1) / 2];
                        const float limit = std::max(med * 4.0f, med + 1e-5f);
                        for (int s = 0; s < storedSamples; ++s)
                        {
                            kVec3 &v = indirectSamples[s];
                            const float lum = 0.2126f * v.r + 0.7152f * v.g + 0.0722f * v.b;
                            if (lum > limit && lum > 0.0f)
                                v *= (limit / lum);
                        }
                    }
                }

                kVec3 indirectSum(0.0f);
                for (int s = 0; s < storedSamples; ++s)
                    indirectSum += indirectSamples[s];

                const float invSamples = 1.0f / (float)std::max(storedSamples, 1);
                directValues[idx] = directSum * invSamples;
                indirectValues[idx] = indirectSum * invSamples;
            }

            if (progress && ((y & 3) == 3 || y == h - 1))
            {
                const float frac = (float)(y + 1) / (float)h;
                progress(progressBase + progressSpan * frac, statusLabel);
            }
        }

        if (cancel && cancel->load())
            return false;

        // Fix UV-seam discontinuities, denoise the noisy indirect term with
        // an edge-aware filter, then dilate into the gutter.
        weldLightmapSeams(texelTri, texelPos, texelSmoothNormal,
                          directValues, indirectValues);
        if (settings.lightmapDenoiser != (int)LightmapDenoiser::None)
        {
            // Prefer the OpenCL denoiser whenever the OpenCL session is
            // available. Verify that it actually changed the indirect buffer;
            // if it failed or produced no change (or OpenCL is unavailable)
            // fall back to the CPU denoiser so the selected filter always has
            // an effect on the baked lightmap.
            bool denoised = false;
            if (clBaker && clBaker->isReady())
            {
                const uint64_t beforeHash = hashLightmapValues(indirectValues, texelTri);
                if (clBaker->denoise(settings.lightmapDenoiser, w, h, indirectValues,
                                     texelTri, texelPos, texelSmoothNormal, texelWorldSize,
                                     cancel))
                {
                    const uint64_t afterHash = hashLightmapValues(indirectValues, texelTri);
                    if (afterHash != beforeHash)
                    {
                        denoised = true;
                    }
                    else
                    {
                        warnings.push_back("OpenCL denoiser produced no change; using CPU denoiser.");
                    }
                }
                else if (cancel && cancel->load())
                {
                    return false;
                }
                else
                {
                    warnings.push_back("OpenCL denoiser failed (" + clBaker->lastError() +
                                       "); using CPU denoiser.");
                }
            }
            if (!denoised && !(cancel && cancel->load()))
            {
                if (!denoiseLightmapIndirect(settings, indirectValues, texelTri, texelPos,
                                             texelSmoothNormal, texelWorldSize, w, h, cancel))
                    return false;
            }
        }
        dilateLightmap(directValues, indirectValues, texelTri, w, h, 6);

        std::vector<kVec3> light(texelCount, kVec3(0.0f));
        float maxChannel = 0.0f;
        for (size_t i = 0; i < light.size(); ++i)
        {
            light[i] = directValues[i] + indirectValues[i];
            maxChannel = std::max(maxChannel, std::max(light[i].r,
                                  std::max(light[i].g, light[i].b)));
        }

        const float scale = (maxChannel > 1e-6f) ? maxChannel : 1.0f;
        std::vector<uint8_t> pixels(texelCount * 4);
        for (size_t i = 0; i < light.size(); ++i)
        {
            const kVec3 c = light[i] / scale;
            pixels[i * 4 + 0] = (uint8_t)std::lround(srgbEncode(c.r) * 255.0f);
            pixels[i * 4 + 1] = (uint8_t)std::lround(srgbEncode(c.g) * 255.0f);
            pixels[i * 4 + 2] = (uint8_t)std::lround(srgbEncode(c.b) * 255.0f);
            pixels[i * 4 + 3] = 255;
        }

        const fs::path dir = projectPath / "Library" / "Lighting" / "Lightmaps";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const kString file = "Library/Lighting/Lightmaps/" +
                             hashToHex(fnv1a64(rec.key)) + ".png";
        const fs::path absFile = projectPath / fs::path(file);
        if (!stbi_write_png(absFile.string().c_str(), w, h, 4,
                            pixels.data(), w * 4))
        {
            warnings.push_back("Failed to write lightmap '" + absFile.string() + "'.");
            return false;
        }

        info.mesh = rec.mesh;
        info.key = rec.key;
        info.relativeFile = file;
        info.width = w;
        info.height = h;
        info.scale = scale;
        info.uvScale = kVec2(uvScale, uvScale);
        info.uvOffset = uvOffset;
        info.usePrimaryUV = rec.usePrimaryUV;
        return true;
    }

    // ------------------------------------------------------------------
    // Light probes / reflection probes
    // ------------------------------------------------------------------
    void bakeLightProbes(const SceneBakeData &data, const LightingBakeSettings &settings,
                         const std::vector<LightProbeTarget> &targets,
                         bool includeSkyInProbes,
                         lightingcl::OpenClBaker *clBaker,
                         LightingBakeResult &result,
                         const LightingBakeProgressFn &progress,
                         const std::atomic<bool> *cancel)
    {
        // Light probes are small, low-frequency samples; floor the sample
        // count so the result is not dominated by a handful of Monte Carlo
        // hits (which previously made neighbouring probes flip between black
        // and saturated).
        const int samples = std::max(32, std::max(1, settings.lightProbeSamples));
        // At least one surface interaction is processed even when the user
        // asks for direct-only lighting, otherwise probes would bake to black.
        const int hits = std::max(1, settings.lightBounces);
        (void)includeSkyInProbes;
        const EnvMode envMode = EnvMode::Probe;
        const size_t total = targets.size();

        if (clBaker && clBaker->isReady() && total > 0)
        {
            std::vector<kVec3> positions(total);
            for (size_t i = 0; i < total; ++i)
                positions[i] = targets[i].position;
            std::vector<kVec3> irradiance;
            if (clBaker->bakeLightProbes(positions, samples, hits, includeSkyInProbes,
                                         irradiance, cancel))
            {
                for (size_t i = 0; i < total && i < irradiance.size(); ++i)
                    result.lightProbes.push_back({targets[i].probe, irradiance[i]});
                if (progress)
                    progress(0.86f, "Light probes baked (OpenCL)");
                return;
            }
            if (cancel && cancel->load())
                return;
            result.warnings.push_back("OpenCL light probe bake failed (" + clBaker->lastError() +
                                      "); falling back to legacy CPU.");
        }
        for (size_t pi = 0; pi < total; ++pi)
        {
            if (cancel && cancel->load())
                return;

            const LightProbeTarget &target = targets[pi];
            const kVec3 pos = target.position;
            // One shared, coherent direction sequence for every probe reduces
            // spatial noise so interpolation between neighbours stays smooth.
            const uint32_t seed = hashSeed(0x4c50524fu, 0u, 0u);
            kVec3 totalRadiance(0.0f);

            for (int s = 0; s < samples; ++s)
            {
                const kVec2 u = qmc2((uint32_t)s, 0, seed);
                const kVec3 dir = uniformSphere(u.x, u.y);
                BakeRng rng(hashSeed(seed, (uint32_t)s, 0x1111u));
                kVec3 sampleRadiance = traceRadiancePath(data, pos, dir, hits, envMode,
                                                         (uint32_t)s, seed, 2, rng);
                sampleRadiance.x = std::isfinite(sampleRadiance.x)
                                       ? std::clamp(sampleRadiance.x, 0.0f, 8.0f) : 0.0f;
                sampleRadiance.y = std::isfinite(sampleRadiance.y)
                                       ? std::clamp(sampleRadiance.y, 0.0f, 8.0f) : 0.0f;
                sampleRadiance.z = std::isfinite(sampleRadiance.z)
                                       ? std::clamp(sampleRadiance.z, 0.0f, 8.0f) : 0.0f;
                totalRadiance += sampleRadiance;
            }

            kVec3 irradiance = totalRadiance / (float)samples;
            // Include the visible direct light (sun/point/spot) as part of
            // the probe's stored lighting field.
            irradiance += probeDirectLighting(data, pos);
            irradiance.x = std::clamp(irradiance.x, 0.0f, 8.0f);
            irradiance.y = std::clamp(irradiance.y, 0.0f, 8.0f);
            irradiance.z = std::clamp(irradiance.z, 0.0f, 8.0f);
            result.lightProbes.push_back({target.probe, irradiance});

            if (progress)
                progress(0.74f + 0.12f * ((float)(pi + 1) / (float)std::max<size_t>(total, 1)),
                         "Light probe " + std::to_string(pi + 1) + "/" + std::to_string(total));
        }
    }

    void bakeReflectionProbes(const SceneBakeData &data, const LightingBakeSettings &settings,
                              const std::vector<ReflectionProbeTarget> &targets,
                              const fs::path &projectPath,
                              lightingcl::OpenClBaker *clBaker,
                              LightingBakeResult &result,
                              const LightingBakeProgressFn &progress,
                              const std::atomic<bool> *cancel)
    {
        const int size = std::clamp(settings.reflectionProbeResolution, 8, 256);
        const int samples = std::max(1, settings.reflectionProbeSamples);
        const int bounces = std::max(1, settings.lightBounces);
        const fs::path dir = projectPath / "Library" / "Lighting" / "Probes";
        std::error_code ec;
        fs::create_directories(dir, ec);

        const size_t total = targets.size();
        for (size_t pi = 0; pi < total; ++pi)
        {
            if (cancel && cancel->load())
                return;

            const ReflectionProbeTarget &target = targets[pi];
            const kVec3 pos = target.position;
            const kString base = "Library/Lighting/Probes/" +
                                 (target.uuid.empty() ? ("probe_" + std::to_string(pi))
                                                      : target.uuid);

            bool wroteFaces = false;
            if (clBaker && clBaker->isReady())
            {
                std::vector<glm::vec4> faces;
                if (clBaker->bakeReflectionProbe(pos, size, samples, bounces, faces, cancel))
                {
                    for (int face = 0; face < 6; ++face)
                    {
                        std::vector<uint8_t> pixels((size_t)size * size * 3);
                        for (int y = 0; y < size; ++y)
                        {
                            for (int x = 0; x < size; ++x)
                            {
                                const glm::vec4 &c = faces[(size_t)face * size * size +
                                                           (size_t)y * size + x];
                                const size_t o = ((size_t)y * size + x) * 3;
                                pixels[o + 0] = (uint8_t)std::lround(srgbEncode(c.x) * 255.0f);
                                pixels[o + 1] = (uint8_t)std::lround(srgbEncode(c.y) * 255.0f);
                                pixels[o + 2] = (uint8_t)std::lround(srgbEncode(c.z) * 255.0f);
                            }
                        }
                        const std::string faceFile = base + kFaceSuffix[face] + ".png";
                        const fs::path absFile = projectPath / fs::path(faceFile);
                        if (!stbi_write_png(absFile.string().c_str(), size, size, 3,
                                            pixels.data(), size * 3))
                        {
                            result.warnings.push_back("Failed to write reflection probe face '" +
                                                      absFile.string() + "'.");
                        }
                    }
                    wroteFaces = true;
                }
                else if (cancel && cancel->load())
                {
                    return;
                }
                else
                {
                    result.warnings.push_back("OpenCL reflection probe bake failed (" +
                                              clBaker->lastError() +
                                              "); falling back to legacy CPU.");
                }
            }

            if (!wroteFaces)
            {
                for (int face = 0; face < 6; ++face)
                {
                    if (cancel && cancel->load())
                        return;

                    std::vector<uint8_t> pixels((size_t)size * size * 3);
                    for (int y = 0; y < size; ++y)
                    {
                        for (int x = 0; x < size; ++x)
                        {
                            const uint32_t texelSeed = hashSeed(0x5245464cu + (uint32_t)face,
                                                                (uint32_t)(x + y * size),
                                                                (uint32_t)pi);
                            kVec3 totalRadiance(0.0f);
                            for (int s = 0; s < samples; ++s)
                            {
                                const kVec2 jitter = qmc2((uint32_t)s, 0, texelSeed);
                                const float u = 2.0f * (((float)x + jitter.x) / (float)size) - 1.0f;
                                const float v = 1.0f - 2.0f * (((float)y + jitter.y) / (float)size);
                                const kVec3 dir = cubeDirection(face, u, v);
                                BakeRng rng(hashSeed(texelSeed, (uint32_t)s, 0x2222u));
                                totalRadiance += traceRadiancePath(data, pos, dir, bounces,
                                                                   EnvMode::Reflection,
                                                                   (uint32_t)s, texelSeed, 2, rng);
                            }
                            const kVec3 c = totalRadiance / (float)samples;
                            const size_t o = ((size_t)y * size + x) * 3;
                            pixels[o + 0] = (uint8_t)std::lround(srgbEncode(c.r) * 255.0f);
                            pixels[o + 1] = (uint8_t)std::lround(srgbEncode(c.g) * 255.0f);
                            pixels[o + 2] = (uint8_t)std::lround(srgbEncode(c.b) * 255.0f);
                        }
                    }

                    const std::string faceFile = base + kFaceSuffix[face] + ".png";
                    const fs::path absFile = projectPath / fs::path(faceFile);
                    if (!stbi_write_png(absFile.string().c_str(), size, size, 3,
                                        pixels.data(), size * 3))
                    {
                        result.warnings.push_back("Failed to write reflection probe face '" +
                                                  absFile.string() + "'.");
                    }
                }
            }

            result.reflectionProbes.push_back({target.probe, base, size});

            if (progress)
                progress(0.86f + 0.14f * ((float)(pi + 1) / (float)std::max<size_t>(total, 1)),
                         "Reflection probe " + std::to_string(pi + 1) + "/" + std::to_string(total));
        }
    }

} // namespace

// ----------------------------------------------------------------------
// LightingBakeJob pimpl
// ----------------------------------------------------------------------
struct LightingBakeJob::Impl
{
    std::filesystem::path projectPath;
    LightingBakeSettings settings;
    std::vector<BakeTriangle> triangles;
    std::vector<BakeLight> lights;
    std::vector<ReceiverSnapshot> receivers;
    std::vector<LightProbeTarget> lightProbes;
    std::vector<ReflectionProbeTarget> reflectionProbes;
    EnvironmentLight env;
    bool includeSkyInProbes = false;
};

LightingBakeJob::LightingBakeJob() = default;
LightingBakeJob::~LightingBakeJob() = default;
LightingBakeJob::LightingBakeJob(LightingBakeJob &&) noexcept = default;
LightingBakeJob &LightingBakeJob::operator=(LightingBakeJob &&) noexcept = default;

namespace
{
    void addMeshTriangles(LightingBakeJob::Impl &job, kMesh *mesh,
                          const LightingAlbedoResolverFn &albedoResolver,
                          const LightingEmissiveResolverFn &emissiveResolver)
    {
        kMaterial *mat = mesh->getMaterial();
        if (mat == nullptr)
            return;
        if (mat->getTransparent() == kTransparentType::TRANSP_TYPE_BLEND)
            return;

        const std::vector<kVec3> &verts = mesh->getVerticesRef();
        const std::vector<kVec3> &normals = mesh->getNormalsRef();
        const std::vector<uint32_t> indices = mesh->getIndices();
        if (verts.empty() || indices.size() < 3)
            return;

        const kMat4 model = mesh->getModelMatrixWorld();
        const kMat3 normalMat = glm::transpose(glm::inverse(glm::mat3(model)));
        // Bounce light carries the surface colour. Textured materials often
        // have a white material colour, so let the host resolve the average
        // textured albedo; otherwise fall back to the flat diffuse colour.
        const kVec3 albedo = albedoResolver ? albedoResolver(mat) : mat->getDiffuseColor();
        const kVec3 emission = emissiveResolver ? emissiveResolver(mat) : mat->getEmissiveColor();

        auto toWorld = [&](const kVec3 &p)
        {
            const kVec4 tp = model * kVec4(p, 1.0f);
            return kVec3(tp.x, tp.y, tp.z);
        };
        auto toWorldNormal = [&](const kVec3 &n)
        {
            return glm::normalize(normalMat * n);
        };

        for (size_t i = 0; i + 2 < indices.size(); i += 3)
        {
            const uint32_t i0 = indices[i];
            const uint32_t i1 = indices[i + 1];
            const uint32_t i2 = indices[i + 2];
            if (i0 >= verts.size() || i1 >= verts.size() || i2 >= verts.size())
                continue;

            BakeTriangle tri;
            tri.p[0] = toWorld(verts[i0]);
            tri.p[1] = toWorld(verts[i1]);
            tri.p[2] = toWorld(verts[i2]);

            const kVec3 geo = glm::cross(tri.p[1] - tri.p[0], tri.p[2] - tri.p[0]);
            if (glm::dot(geo, geo) < 1e-16f)
                continue;
            kVec3 geoN = glm::normalize(geo);

            // Match the winding-derived face normal to the vertex normals so
            // meshes with reversed winding still get an outward face normal.
            kVec3 localAvgN(0.0f);
            for (int k = 0; k < 3; ++k)
            {
                const uint32_t vi = indices[i + (size_t)k];
                if (vi < normals.size() && glm::dot(normals[vi], normals[vi]) > 1e-10f)
                    localAvgN += normals[vi];
            }
            if (glm::dot(localAvgN, localAvgN) > 1e-10f)
            {
                const kVec3 worldAvg = normalMat * localAvgN;
                if (glm::dot(geoN, worldAvg) < 0.0f)
                    geoN = -geoN;
            }
            tri.faceN = geoN;

            for (int k = 0; k < 3; ++k)
            {
                const uint32_t vi = indices[i + (size_t)k];
                if (vi < normals.size() && glm::dot(normals[vi], normals[vi]) > 1e-10f)
                {
                    kVec3 n = toWorldNormal(normals[vi]);
                    if (glm::dot(n, n) < 1e-10f)
                        n = geoN;
                    tri.n[k] = n;
                }
                else
                    tri.n[k] = geoN;
            }
            tri.albedo = albedo;
            tri.emission = emission;
            tri.twoSided = !mat->getSingleSided();
            job.triangles.push_back(tri);
        }
    }

    void addReceiverSnapshot(LightingBakeJob::Impl &job, kMesh *mesh)
    {
        kMaterial *mat = mesh->getMaterial();
        if (mat == nullptr)
            return;

        const bool hasSecond = mesh->hasLightmapUVs();
        std::vector<kVec2> sourceUVs = hasSecond ? mesh->getLightmapUVs() : mesh->getUVs();
        const std::vector<kVec3> &verts = mesh->getVerticesRef();
        const std::vector<kVec3> &normals = mesh->getNormalsRef();
        std::vector<uint32_t> indices = mesh->getIndices();
        if (verts.empty() || indices.size() < 3)
            return;

        ReceiverSnapshot rec;
        rec.mesh = mesh;
        rec.key = mesh->getLightmapCacheKey();
        rec.name = mesh->getName();
        rec.usePrimaryUV = !hasSecond;
        rec.sourceUVs = std::move(sourceUVs);
        rec.indices = std::move(indices);

        const kMat4 model = mesh->getModelMatrixWorld();
        const kMat3 normalMat = glm::transpose(glm::inverse(glm::mat3(model)));
        rec.worldPositions.resize(verts.size());
        rec.worldNormals.resize(verts.size());
        for (size_t i = 0; i < verts.size(); ++i)
        {
            rec.worldPositions[i] = kVec3(model * kVec4(verts[i], 1.0f));
            if (i < normals.size() && glm::dot(normals[i], normals[i]) > 1e-10f)
                rec.worldNormals[i] = glm::normalize(normalMat * normals[i]);
            else
                rec.worldNormals[i] = kVec3(0.0f);
        }
        job.receivers.push_back(std::move(rec));
    }

    void collectSceneSnapshot(kObject *node, bool ancestorActive, bool ancestorStatic,
                              LightingBakeJob::Impl &job,
                              const LightingAlbedoResolverFn &albedoResolver,
                              const LightingEmissiveResolverFn &emissiveResolver)
    {
        if (node == nullptr)
            return;

        const bool active = ancestorActive && node->getActive();
        if (!active)
            return;

        node->calculateModelMatrix();
        const bool effectiveStatic = ancestorStatic || node->getStatic();

        if (kMesh *mesh = dynamic_cast<kMesh *>(node))
        {
            if (mesh->getLoaded() && mesh->getVisible() && mesh->getMaterial() != nullptr)
            {
                // Static geometry is what the bake sees. Dynamic objects stay
                // out of the lightmap and probe rays: they may move after the
                // bake, and baking them in would leave stale shadows behind.
                if (effectiveStatic)
                {
                    addMeshTriangles(job, mesh, albedoResolver, emissiveResolver);

                    // Terrain tiles can occlude light but do not use the
                    // lightmap path, so they are not receivers for now.
                    if (mesh->getSerializeType() != "terrain")
                        addReceiverSnapshot(job, mesh);
                }
            }
        }
        else if (kLight *light = dynamic_cast<kLight *>(node))
        {
            if (light->getActive())
            {
                BakeLight bl;
                bl.diffuse = light->getDiffuseColor();
                bl.power = light->getPower();
                switch (light->getLightType())
                {
                case LIGHT_TYPE_SUN:
                    bl.type = 0;
                    bl.direction = glm::normalize(light->getGlobalRotation() *
                                                  kVec3(0.0f, -1.0f, 0.0f));
                    break;
                case LIGHT_TYPE_POINT:
                    bl.type = 1;
                    bl.position = light->getGlobalPosition();
                    bl.constant = light->getConstant();
                    bl.linear = light->getLinear();
                    bl.quadratic = light->getQuadratic();
                    break;
                case LIGHT_TYPE_SPOT:
                    bl.type = 2;
                    bl.position = light->getGlobalPosition();
                    bl.direction = glm::normalize(light->getGlobalRotation() *
                                                  kVec3(0.0f, -1.0f, 0.0f));
                    bl.cutOff = light->getCutOff();
                    bl.outerCutOff = light->getOuterCutOff();
                    bl.constant = light->getConstant();
                    bl.linear = light->getLinear();
                    bl.quadratic = light->getQuadratic();
                    break;
                }
                job.lights.push_back(bl);
            }
        }
        else if (kLightProbe *probe = dynamic_cast<kLightProbe *>(node))
        {
            job.lightProbes.push_back({probe, probe->getGlobalPosition()});
        }
        else if (kReflectionProbe *probe = dynamic_cast<kReflectionProbe *>(node))
        {
            job.reflectionProbes.push_back({probe, probe->getGlobalPosition(), probe->getUuid()});
        }

        for (kObject *child : node->getChildren())
            collectSceneSnapshot(child, active, effectiveStatic, job,
                                 albedoResolver, emissiveResolver);
    }

    void assignKeysRecursive(kObject *node, const kString &rootUuid,
                             const kString &path)
    {
        if (node == nullptr)
            return;

        if (kMesh *mesh = dynamic_cast<kMesh *>(node))
        {
            const kString key = path.empty() ? rootUuid : (rootUuid + "/" + path);
            mesh->setLightmapCacheKey(key);
        }

        const std::vector<kObject *> children = node->getChildren();
        for (size_t i = 0; i < children.size(); ++i)
        {
            const kString childPath = path.empty() ? std::to_string(i)
                                                    : (path + "/" + std::to_string(i));
            assignKeysRecursive(children[i], rootUuid, childPath);
        }
    }
} // namespace

void assignLightingCacheKeys(kScene *scene)
{
    if (scene == nullptr || scene->getRootNode() == nullptr)
        return;

    const std::vector<kObject *> roots = scene->getRootNode()->getChildren();
    for (kObject *root : roots)
    {
        if (root == nullptr)
            continue;
        kString rootUuid = root->getUuid();
        if (rootUuid.empty())
            rootUuid = root->getName();
        assignKeysRecursive(root, rootUuid, "");
    }
}

std::unique_ptr<LightingBakeJob> prepareLightingBakeJob(kScene *scene,
                                                        const std::filesystem::path &projectPath,
                                                        const LightingBakeSettings &settings,
                                                        const LightingAlbedoResolverFn &albedoResolver,
                                                        const LightingEmissiveResolverFn &emissiveResolver)
{
    if (scene == nullptr || scene->getRootNode() == nullptr)
        return nullptr;

    // Stable cache keys must be assigned while we still own the live scene.
    assignLightingCacheKeys(scene);

    auto job = std::make_unique<LightingBakeJob>();
    job->impl = std::make_unique<LightingBakeJob::Impl>();
    job->impl->projectPath = projectPath;
    job->impl->settings = settings;

    collectSceneSnapshot(scene->getRootNode(), true, false, *job->impl,
                         albedoResolver, emissiveResolver);

    // Capture the environment light on the main thread so the worker never
    // touches engine objects. The engine's default skybox cubemap is decoded
    // and prefiltered once; if the scene has a custom skybox we still fall back
    // to the ambient colour approximation.
    EnvironmentLight env;
    env.ambient = scene->getAmbientLightColor();
    env.hasSkybox = scene->getSkyboxMaterial() != nullptr;
    env.includeSkyboxInDiffuse = env.hasSkybox && scene->getSkyboxAmbientEnabled();
    env.skyboxStrength = scene->getSkyboxAmbientStrength();
    // The cubemap itself is decoded on the worker thread (see runLightingBakeJob).
    env.skybox.reset();
    kVec3 fallbackSky = scene->getAmbientLightColor() * 2.0f + kVec3(0.25f, 0.30f, 0.38f);
    if (!env.hasSkybox)
        fallbackSky = scene->getAmbientLightColor();
    env.fallbackSky = fallbackSky;
    job->impl->env = env;
    // Probes carry the complete low-frequency indirect field (ambient, sky
    // and bounced geometry). The shader uses them as the diffuse ambient for
    // covered dynamic meshes, so always include the environment.
    job->impl->includeSkyInProbes = true;
    return job;
}

LightingBakeResult runLightingBakeJob(LightingBakeJob &job,
                                      const LightingBakeProgressFn &progress,
                                      const std::atomic<bool> *cancel)
{
    LightingBakeResult result;
    if (!job.impl)
    {
        result.warnings.push_back("Invalid lighting bake job.");
        return result;
    }

    LightingBakeJob::Impl &impl = *job.impl;
    auto cancelled = [&]() { return cancel != nullptr && cancel->load(); };
    auto report = [&](float fraction, const std::string &status)
    {
        if (progress)
            progress(std::clamp(fraction, 0.0f, 1.0f), status);
    };

    report(0.0f, "Building acceleration structure...");
    SceneBakeData data;
    data.bvh.triangles = std::move(impl.triangles);
    data.bvh.build();
    data.lights = impl.lights;

    // Collect emissive triangles for area-light sampling.
    {
        float totalWeight = 0.0f;
        for (int i = 0; i < (int)data.bvh.triangles.size(); ++i)
        {
            const BakeTriangle &tri = data.bvh.triangles[i];
            const float lum = std::max(tri.emission.r,
                                std::max(tri.emission.g, tri.emission.b));
            if (lum <= 1e-5f)
                continue;
            const kVec3 e1 = tri.p[1] - tri.p[0];
            const kVec3 e2 = tri.p[2] - tri.p[0];
            const float area = 0.5f * glm::length(glm::cross(e1, e2));
            if (area <= 1e-8f)
                continue;
            totalWeight += area * lum;
            EmitterTriangle em;
            em.tri = i;
            em.area = area;
            em.luminance = lum;
            em.cdf = totalWeight;
            data.emitters.push_back(em);
        }
        data.emitterWeightTotal = totalWeight;
    }
    data.env = impl.env;
    // Decode/prefilter the skybox on the worker thread so starting a bake does
    // not stall the editor on the main thread.
    if (data.env.hasSkybox)
        data.env.skybox = loadDefaultSkyboxData();

    const LightingBakeSettings &settings = impl.settings;

    // OpenCL baker (CPU or GPU OpenCL device). Falls back to the legacy CPU
    // implementation when OpenCL or the requested device is unavailable.
    lightingcl::OpenClBaker clBaker;
    lightingcl::OpenClBaker *clBakerPtr = nullptr;
    if (settings.bakeLightmaps || settings.bakeLightProbes || settings.bakeReflectionProbes)
    {
        const lightingcl::OpenClScene clScene = buildOpenClScene(data);
        const int requested = (settings.bakeDevice == (int)LightingBakeDevice::GPU) ? 1 : 0;
        bool initialized = clBaker.initialize(clScene, requested);
        std::string clError = clBaker.lastError();
        if (!initialized)
        {
            // Requested OpenCL device type unavailable: try the other type
            // before falling back to the legacy CPU implementation.
            const int fallback = (requested == 1) ? 0 : 1;
            initialized = clBaker.initialize(clScene, fallback);
            clError = clBaker.lastError();
        }
        if (initialized)
        {
            clBakerPtr = &clBaker;
            report(0.012f, "OpenCL " + std::string(requested == 1 ? "GPU" : "CPU") +
                           " bake device: " + clBaker.deviceName());
        }
        else
        {
            result.warnings.push_back("OpenCL device unavailable (" + clError +
                                      "); using the legacy CPU lighting baker and CPU denoisers.");
        }
    }

    if (settings.bakeLightmaps)
    {
        const size_t total = impl.receivers.size();
        report(0.02f, "Baking lightmaps (" + std::to_string(total) + " mesh" +
                      (total == 1 ? ")" : "es)"));
        const float span = (total > 0) ? (0.70f / (float)total) : 0.0f;
        for (size_t i = 0; i < total; ++i)
        {
            if (cancelled())
            {
                result.success = false;
                result.warnings.push_back("Lighting bake cancelled.");
                return result;
            }

            const ReceiverSnapshot &rec = impl.receivers[i];
            const float base = 0.02f + span * (float)i;
            const std::string status = "Lightmap " + std::to_string(i + 1) + "/" +
                                       std::to_string(total) +
                                       (rec.name.empty() ? std::string() : (": " + rec.name));
            report(base, status);

            BakedLightmapInfo info;
            if (bakeLightmap(data, settings, rec, (int)i, impl.projectPath, clBakerPtr,
                             info, result.warnings, progress, cancel, base, span, status))
            {
                result.lightmaps.push_back(std::move(info));
            }
            else
            {
                if (cancelled())
                {
                    result.success = false;
                    result.warnings.push_back("Lighting bake cancelled.");
                    return result;
                }
                ++result.skippedMeshes;
            }
        }
    }

    if (settings.bakeLightProbes)
    {
        if (cancelled())
        {
            result.success = false;
            result.warnings.push_back("Lighting bake cancelled.");
            return result;
        }
        report(0.74f, "Baking light probes...");
        bakeLightProbes(data, settings, impl.lightProbes,
                        impl.includeSkyInProbes, clBakerPtr, result, progress, cancel);
        if (cancelled())
        {
            result.success = false;
            result.warnings.push_back("Lighting bake cancelled.");
            return result;
        }
    }

    if (settings.bakeReflectionProbes)
    {
        if (cancelled())
        {
            result.success = false;
            result.warnings.push_back("Lighting bake cancelled.");
            return result;
        }
        report(0.86f, "Baking reflection probes...");
        bakeReflectionProbes(data, settings, impl.reflectionProbes, impl.projectPath,
                             clBakerPtr, result, progress, cancel);
        if (cancelled())
        {
            result.success = false;
            result.warnings.push_back("Lighting bake cancelled.");
            return result;
        }
    }

    report(1.0f, "Finalizing lighting bake...");
    result.success = true;
    return result;
}

void applyLightingBakeResult(LightingBakeJob &job, LightingBakeResult &result)
{
    (void)job;
    for (BakedLightmapInfo &info : result.lightmaps)
    {
        if (info.mesh == nullptr)
            continue;
        info.mesh->setLightmapFile(info.relativeFile);
        info.mesh->setLightmapScale(info.scale);
        info.mesh->setLightmapUVTransform(info.uvScale, info.uvOffset);
        info.mesh->setLightmapUsePrimaryUV(info.usePrimaryUV);
    }
    for (BakedLightProbeInfo &info : result.lightProbes)
    {
        if (info.probe == nullptr)
            continue;
        info.probe->setBakedIrradiance(info.irradiance);
        info.probe->setBaked(true);
    }
    for (BakedReflectionProbeInfo &info : result.reflectionProbes)
    {
        if (info.probe == nullptr)
            continue;
        info.probe->setCubemapBasePath(info.relativeBase);
    }
}

LightingBakeResult bakeStaticLighting(kScene *scene,
                                      const std::filesystem::path &projectPath,
                                      const LightingBakeSettings &settings,
                                      const LightingBakeProgressFn &progress,
                                      const std::atomic<bool> *cancel)
{
    LightingBakeResult result;
    if (scene == nullptr || scene->getRootNode() == nullptr)
    {
        result.warnings.push_back("No active scene to bake.");
        return result;
    }

    std::unique_ptr<LightingBakeJob> job = prepareLightingBakeJob(scene, projectPath, settings);
    if (!job)
    {
        result.warnings.push_back("No active scene to bake.");
        return result;
    }

    result = runLightingBakeJob(*job, progress, cancel);
    if (result.success)
        applyLightingBakeResult(*job, result);
    return result;
}
