#pragma once

// kemena.h pulls in <windows.h> on Windows; keep std::min/std::max usable
// regardless of whether the compiler command line defines NOMINMAX.
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "kexport.h"
#include "kemena.h"

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

using namespace kemena;

/**
 * @brief Indirect-light denoiser applied to baked lightmaps.
 */
enum class LightmapDenoiser : int
{
    None = 0,      ///< No denoising (default): raw path-traced indirect light.
    Gaussian = 1,  ///< Simple two-pass separable Gaussian blur of the indirect term.
    Bilateral = 2, ///< Single-pass edge-aware bilateral (position + normal guided).
    ATrous = 3,    ///< Multi-pass edge-aware A-Trous wavelet (stronger smooth).
    Median = 4,    ///< 3x3 vector median filter (removes fireflies, keeps edges).
    BM3D = 5,      ///< BM3D collaborative filter (block matching + 3D transform + Wiener).
    LFBM5D = 6,    ///< LFBM5D-style guided collaborative filter (wider 5D-style grouping).
    NLM = 7,       ///< OpenCL Non-Local Means patch-similarity denoiser.
};

/**
 * @brief OpenCL device used for lightmap baking and denoising.
 *
 * Both options run on OpenCL: CPU selects an OpenCL CPU runtime (e.g. the
 * Intel OpenCL CPU driver), GPU selects an OpenCL GPU device. When OpenCL or
 * the requested device is unavailable the baker falls back to the built-in
 * legacy CPU path so baking still succeeds.
 */
enum class LightingBakeDevice : int
{
    CPU = 0, ///< OpenCL CPU device.
    GPU = 1, ///< OpenCL GPU device.
};

/**
 * @brief User-visible static-lighting bake settings (owned by Manager).
 */
struct LightingBakeSettings
{
    int lightmapResolution = 128;   ///< Per-mesh lightmap edge length in pixels.
    int lightmapSamples = 8;        ///< Path samples per lightmap texel (direct + indirect).
    int lightBounces = 2;           ///< 1 = direct + sky visibility; 2+ adds bounced GI.
    int lightmapDenoiser = (int)LightmapDenoiser::None; ///< See LightmapDenoiser.
    int bakeDevice = (int)LightingBakeDevice::GPU;      ///< See LightingBakeDevice.

    bool bakeLightmaps = true;
    bool bakeLightProbes = true;
    bool bakeReflectionProbes = true;

    float lightProbeSpacing = 2.0f;       ///< Auto-placement spacing for light probes.
    int lightProbeSamples = 16;           ///< Rays per light probe.
    float reflectionProbeSpacing = 4.0f;  ///< Auto-placement spacing for reflection probes.
    int reflectionProbeResolution = 32;   ///< Cubemap face resolution (32-4096 px).
};

struct BakedLightmapInfo
{
    kMesh *mesh = nullptr;
    kString key;          ///< Stable root-instance + hierarchy-path key.
    kString relativeFile; ///< Project-relative PNG path.
    int width = 0;
    int height = 0;
    float scale = 1.0f;
    kVec2 uvScale = kVec2(1.0f);
    kVec2 uvOffset = kVec2(0.0f);
    bool usePrimaryUV = false;
};

struct BakedLightProbeInfo
{
    kLightProbe *probe = nullptr;
    kVec3 irradiance = kVec3(0.0f);
};

struct BakedReflectionProbeInfo
{
    kReflectionProbe *probe = nullptr;
    kString relativeBase; ///< Project-relative face path without suffix.
    int resolution = 0;
};

struct LightingBakeResult
{
    bool success = false;
    std::vector<BakedLightmapInfo> lightmaps;
    std::vector<BakedLightProbeInfo> lightProbes;
    std::vector<BakedReflectionProbeInfo> reflectionProbes;
    std::vector<std::string> warnings;
    int skippedMeshes = 0;
};

/**
 * @brief Progress callback invoked from the bake worker thread.
 * @param fraction 0..1 overall completion.
 * @param status   Human-readable stage description.
 */
using LightingBakeProgressFn = std::function<void(float fraction, const std::string &status)>;

/**
 * @brief Self-contained scene snapshot captured for a lighting bake.
 *
 * @ref prepareLightingBakeJob copies the geometry, lights and bake targets on
 * the calling (main) thread. @ref runLightingBakeJob then only touches this
 * snapshot and writes PNGs, so it can safely run on a background thread while
 * the editor keeps rendering and editing the live scene. The baked metadata is
 * written back to the scene objects on the main thread by
 * @ref applyLightingBakeResult.
 */
class KEMENA3D_API LightingBakeJob
{
public:
    LightingBakeJob();
    ~LightingBakeJob();
    LightingBakeJob(LightingBakeJob &&) noexcept;
    LightingBakeJob &operator=(LightingBakeJob &&) noexcept;
    LightingBakeJob(const LightingBakeJob &) = delete;
    LightingBakeJob &operator=(const LightingBakeJob &) = delete;

    struct Impl;
    std::unique_ptr<Impl> impl;
};

/**
 * @brief Assign stable lightmap cache keys to every mesh in a scene.
 *
 * The key is the top-level serialized object's UUID plus the hierarchy path
 * below it. This survives imported sub-mesh UUID regeneration across loads.
 */
KEMENA3D_API void assignLightingCacheKeys(kScene *scene);

/**
 * @brief Resolves the effective diffuse albedo of a material for light bounces.
 *
 * Textured materials usually carry a white material colour and get their hue
 * from the albedo texture; the host can supply a resolver that averages that
 * texture (in linear space) and multiplies it by the material colour. When
 * empty, the bake falls back to @c kMaterial::getDiffuseColor() alone.
 */
using LightingAlbedoResolverFn = std::function<kVec3(kMaterial *)>;

/**
 * @brief Resolves the emissive radiance of a material for GI.
 *
 * Combines the `material.emissive` colour with the average of the emissive
 * texture (decoded to linear) when available. Emissive surfaces are traced as
 * area lights in the lightmap and as visible emitters in probe rays.
 */
using LightingEmissiveResolverFn = std::function<kVec3(kMaterial *)>;

/**
 * @brief Captures a self-contained snapshot of the scene for baking.
 *
 * Must be called on the main thread. Returns nullptr when the scene is empty.
 * Also assigns stable lighting cache keys to the scene meshes.
 */
KEMENA3D_API std::unique_ptr<LightingBakeJob> prepareLightingBakeJob(kScene *scene,
                                                        const std::filesystem::path &projectPath,
                                                        const LightingBakeSettings &settings,
                                                        const LightingAlbedoResolverFn &albedoResolver = {},
                                                        const LightingEmissiveResolverFn &emissiveResolver = {});

/**
 * @brief Runs the bake on the snapshot and writes lightmap / light probe PNGs.
 *
 * Does not touch live scene objects (apart from writing files under
 * <project>/Library/Lighting). Safe to run on a worker thread; uses
 * @p progress to publish progress and @p cancel to allow early termination.
 * When cancelled, the returned result has @c success == false.
 *
 * Reflection-probe cube maps are NOT ray traced here: they are captured by
 * rendering the live scene through six cameras (see renderCubemapFaces()).
 */
KEMENA3D_API LightingBakeResult runLightingBakeJob(LightingBakeJob &job,
                                      const LightingBakeProgressFn &progress = nullptr,
                                      const std::atomic<bool> *cancel = nullptr);

/**
 * @brief Writes the baked metadata from @p result back to scene objects.
 *
 * Must be called on the main thread after a successful
 * @ref runLightingBakeJob.
 */
KEMENA3D_API void applyLightingBakeResult(LightingBakeJob &job, LightingBakeResult &result);

/**
 * @brief Bake lightmaps and light probes for a scene.
 *
 * Convenience synchronous wrapper: prepare + run + apply on the calling
 * thread. Lightmap PNGs are written under <project>/Library/Lighting; the
 * caller applies the returned references to the objects and writes the cache
 * manifest. Reflection-probe cube maps are rendered separately through six
 * cameras with renderCubemapFaces() (they do not use ray tracing).
 */
KEMENA3D_API LightingBakeResult bakeStaticLighting(kScene *scene,
                                      const std::filesystem::path &projectPath,
                                      const LightingBakeSettings &settings,
                                      const LightingBakeProgressFn &progress = nullptr,
                                      const std::atomic<bool> *cancel = nullptr);
