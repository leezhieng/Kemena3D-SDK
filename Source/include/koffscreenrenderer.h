/**
 * @file koffscreenrenderer.h
 * @brief Offscreen FBO renderer for thumbnails, previews, and image export.
 */

#ifndef KOFFSCREENRENDERER_H
#define KOFFSCREENRENDERER_H

#include "kexport.h"
#include "kdatatype.h"
#include "kcamera.h"

#include <filesystem>
#include <string>
#include <vector>

namespace kemena
{
    class kMesh;
    class kScene;
    class kWorld;
    class kObject;
    class kShader;
    class kDriver;

    /**
     * @brief Renders to an offscreen FBO for thumbnails, previews, and image export.
     *
     * Usage:
     * @code
     *   kOffscreenRenderer offscreen(256, 256);
     *
     *   // Full scene render from a custom camera
     *   offscreen.render(world, scene, &myCamera);
     *
     *   // Single mesh with auto-framed camera
     *   offscreen.renderMesh(mesh);
     *
     *   // Use as ImGui thumbnail
     *   ImGui::Image((ImTextureID)(uintptr_t)offscreen.getTexture(), {256, 256});
     *
     *   // Save to file
     *   offscreen.saveToFile("thumbnail.png");
     * @endcode
     */
    class kAssetManager;

    class KEMENA3D_API kOffscreenRenderer
    {
    public:
        /**
         * @brief Construct the renderer and allocate its offscreen FBO.
         *
         * @param width        Output texture width in pixels.
         * @param height       Output texture height in pixels.
         * @param supersampling Internal SSAA factor (1 = native, 2 = 2x2).
         */
        kOffscreenRenderer(int width = 256, int height = 256, int supersampling = 2);

        /**
         * @brief Set the asset manager used to load built-in shaders from
         *        embedded resources (SHADER_OFFSCREEN_PREVIEW etc.).
         *
         * Must be called before the first render*.  Without it the renderer
         * falls back to an internal white shader compiled from inline GLSL.
         *
         * @param am Pointer to an initialised kAssetManager.
         */
        void setAssetManager(kAssetManager *am);

        /**
         * @brief Destroy the renderer and release all GPU resources (FBO, textures, shaders).
         */
        ~kOffscreenRenderer();

        /**
         * @brief Resize the offscreen buffer.
         *
         * Destroys and recreates the FBO.  Any previous render result is lost.
         *
         * @param newWidth  New output texture width in pixels.
         * @param newHeight New output texture height in pixels.
         */
        void resize(int newWidth, int newHeight);

        /**
         * @brief Set the background clear color and alpha (default: opaque dark grey).
         *
         * Set alpha to 0 for a fully transparent background — useful when
         * compositing the thumbnail over other UI elements.
         *
         * @param color RGBA clear color in linear/normalized [0,1] components.
         */
        void setBackgroundColor(kVec4 color) { bgColor = color; }

        /**
         * @brief Restricts scene captures to meshes in a static hierarchy.
         *
         * A mesh counts as static when it or any ancestor node is marked
         * static (matching kRenderer's lightmap eligibility rule). Used by
         * reflection probe groups with "Static mesh only" enabled.
         */
        void setStaticMeshesOnly(bool enable)
        {
            captureStaticMeshes = true;
            captureDynamicMeshes = !enable;
        }
        /** @brief Returns whether static-only mesh filtering is enabled. */
        bool getStaticMeshesOnly() const { return captureStaticMeshes && !captureDynamicMeshes; }

        /**
         * @brief Selects which mesh kinds a scene capture includes.
         *
         * Used by planar reflections, which can independently include or
         * exclude static and dynamic objects.
         */
        void setReflectionFilters(bool includeStatic, bool includeDynamic)
        {
            captureStaticMeshes = includeStatic;
            captureDynamicMeshes = includeDynamic;
        }

        /**
         * @brief Enables or disables the shadow depth pass for subsequent captures.
         *
         * Planar reflections skip shadows to avoid re-rendering the cascade
         * array while capturing the mirror view.
         */
        void setShadowsEnabled(bool enable) { shadowsEnabled = enable; }
        /** @brief Returns whether the shadow pass is enabled for captures. */
        bool getShadowsEnabled() const { return shadowsEnabled; }

        /**
         * @brief Sets an optional world-space clip plane applied to mesh draws.
         *
         * The plane equation is dot(normal, p) + w = 0 with the visible half-space
         * on the +normal side. Implemented as an oblique projection so geometry
         * on the camera side of the plane is clipped without custom shaders.
         * The skybox drawn by render() is intentionally not clipped.
         *
         * @param enable True to apply the plane.
         * @param worldPlane Plane normal (xyz) and offset (w); normal is normalized internally.
         */
        void setClipPlane(bool enable, kVec4 worldPlane = kVec4(0.0f))
        {
            clipPlaneEnabled = enable;
            clipPlaneWorld = worldPlane;
        }
        /** @brief Returns whether the world clip plane is enabled. */
        bool getClipPlaneEnabled() const { return clipPlaneEnabled; }

        /**
         * @brief Sets the internal supersampling factor (1 = native, 2 = 2x2).
         *
         * Reallocates the offscreen FBO when the factor changes. Use 1 for
         * full-resolution captures such as reflection-probe cube faces where
         * the output resolution already matches the requested texel density.
         *
         * @param scale Supersampling factor (clamped to 1..4).
         */
        void setSupersampling(int scale);

        /**
         * @brief Get the current background clear color and alpha.
         * @return The RGBA background color.
         */
        kVec4 getBackgroundColor() const     { return bgColor; }

        /**
         * @brief Render the full scene to the offscreen buffer.
         *
         * Uses the provided camera for view/projection.  All scene lights,
         * materials, and textures are applied.  Shadows are not included.
         *
         * @param world  World (used only for skinning state, may be nullptr).
         * @param scene  Scene to render.
         * @param camera Camera defining the viewpoint.
         */
        void render(kWorld *world, kScene *scene, kCamera *camera);

        /**
         * @brief Render a single mesh to the offscreen buffer.
         *
         * If @p camera is nullptr, a camera is auto-positioned to frame the
         * mesh's world AABB from a 3/4 view angle.
         *
         * A simple three-point directional light setup is used.  The mesh's
         * own material and shader are applied if present.
         *
         * @param mesh   Mesh to render (must be loaded and have a material).
         * @param camera Override camera, or nullptr for auto-framing.
         */
        void renderMesh(kMesh *mesh, kCamera *camera = nullptr);

        /**
         * @brief Render a mesh using its assigned material shader and uniforms.
         *
         * Unlike renderMesh(), which uses the built-in preview shader, this
         * method binds the mesh's own kMaterial and kShader so that material
         * properties (diffuse, metallic, textures, etc.) are visible in the
         * result.  A simple sun light is injected so the result is shaded.
         *
         * The mesh must have a material with a compiled shader; if not, nothing
         * is drawn.
         *
         * @param mesh   Mesh to render.
         * @param camera Override camera, or nullptr for auto-framing.
         */
        void renderMeshWithMaterial(kMesh *mesh, kCamera *camera = nullptr);

        /**
         * @brief GPU texture ID of the current render result.
         *
         * Pass directly to ImGui::Image as @c (ImTextureID)(uintptr_t)getTexture().
         * Valid until the next resize() call.
         */
        uint32_t getTexture() const { return colorTex; }

        /**
         * @brief Get the output texture width in pixels.
         * @return Buffer width.
         */
        int getWidth()  const { return width;  }

        /**
         * @brief Get the output texture height in pixels.
         * @return Buffer height.
         */
        int getHeight() const { return height; }

        /**
         * @brief Save the current render result to an image file.
         *
         * The format is determined by the file extension:
         *   .png  — lossless, recommended
         *   .jpg  — lossy, smaller
         *   .bmp  — uncompressed
         *   .tga  — uncompressed with alpha
         *
         * @param filePath     Destination path including extension.
         * @param includeAlpha Write 4 channels when true, 3 (RGB) when false.
         * @param encodeSRGB   Encode linear framebuffer values to sRGB before
         *                     writing (use for textures uploaded as GL_SRGB8).
         * @param flipVertical Flip GL bottom-up rows to a top-down image. Pass
         *                     false for cubemap faces uploaded without a flip.
         * @return true on success.
         */
        bool saveToFile(const kString &filePath, bool includeAlpha = true,
                        bool encodeSRGB = false, bool flipVertical = true) const;

    private:
        kDriver *driver  = nullptr;
        uint32_t fbo      = 0;
        uint32_t colorTex = 0;
        uint32_t depthRbo = 0;

        int width;
        int height;
        int ssaaScale = 2; // render at Nx resolution, box-filter downsample on save
        bool captureStaticMeshes = true;  ///< Include static meshes during captures.
        bool captureDynamicMeshes = true; ///< Include dynamic meshes during captures.
        bool shadowsEnabled = true;       ///< Run the shadow pass during captures.
        bool clipPlaneEnabled = false;    ///< Apply clipPlaneWorld to mesh draws.
        kVec4 clipPlaneWorld = kVec4(0.0f); ///< World plane: xyz normal, w offset.
        kVec4 bgColor = kVec4(0.15f, 0.15f, 0.15f, 1.0f);

        kAssetManager *assetManager = nullptr; ///< Set via setAssetManager(); loads built-in shaders from resources.

        kShader *builtinShader = nullptr; ///< Lazy-compiled fallback for meshes with no material.

        // Cascaded-shadow-map resources for the offscreen pass. Lazily allocated
        // on the first render() call so headless thumbnail use cases that never
        // render a scene don't pay the VRAM cost.
        static constexpr int kMaxShadowCascades = 4;
        kShader *shadowShader        = nullptr;
        uint32_t shadowFbo           = 0;
        uint32_t shadowTexArray      = 0;
        int      shadowResolution    = 1024; // smaller than main renderer to save VRAM
        int      shadowCascadeCount  = 3;
        float    shadowSplitLambda   = 0.85f;
        kMat4    lightSpaceMatrices[kMaxShadowCascades];
        float    cascadeSplits[kMaxShadowCascades] = {};

        // Baked reflection probes collected once per full-scene render() so
        // previews/camera captures match the main renderer's PBR reflections.
        struct CachedReflectionProbe
        {
            kVec3 position = kVec3(0.0f);
            uint32_t cubemapTexture = 0;
            float influenceRadius = 0.0f;
            uint32_t affectLayerMask = 0xFFFFFFFFu;
            bool  hasGroupBox = false;
            kVec3 groupMin = kVec3(0.0f);
            kVec3 groupMax = kVec3(0.0f);
        };
        std::vector<CachedReflectionProbe> reflectionProbeCache;
        void collectReflectionProbes(kObject *node, bool ancestorActive);

        // Baked light probes (diffuse irradiance) collected once per render so
        // camera previews and captures match the main renderer's probe ambient.
        struct CachedLightProbe
        {
            kVec3 position = kVec3(0.0f);
            kVec3 irradiance = kVec3(0.0f);
            float influenceRadius = 0.0f;
            uint32_t affectLayerMask = 0xFFFFFFFFu;
        };
        std::vector<CachedLightProbe> lightProbeCache;
        void collectLightProbes(kObject *node, bool ancestorActive);

        // Real-time planar reflection prepass for camera previews/captures.
        kOffscreenRenderer *planarMirrorRenderer = nullptr;
        bool     planarReflectionActive = false;
        uint32_t planarReflectionTexture = 0;
        kMat4    planarReflectionViewProjection = kMat4(1.0f);
        kVec3    planarReflectionPlanePoint = kVec3(0.0f);
        kVec3    planarReflectionPlaneNormal = kVec3(0.0f, 1.0f, 0.0f);
        float    planarReflectionClip = 0.05f;
        void renderPlanarPrepass(kWorld *world, kScene *scene, kCamera *camera);

        void createFBO();
        void destroyFBO();
        void ensureBuiltinShader();

        bool meshPassesCaptureFilter(kObject *node) const;
        kMat4 effectiveProjectionMatrix(kCamera *camera) const;

        void ensureShadowResources();
        void applyShadowResolution(int resolution);
        void renderShadowPass(kWorld *world, kScene *scene, kCamera *camera);
        void renderShadowNode(kObject *node, const kMat4 &lightSpace, kShader *shader);

        void renderNodeFull(kObject *node, kScene *scene, kCamera *camera);
        void drawMeshWithMaterial(kMesh *mesh, kScene *scene, kCamera *camera,
                                  int sunCount, int pointCount, int spotCount);
        void drawMeshBuiltin(kMesh *mesh, kCamera *camera);
        void drawMeshHierarchy(kMesh *mesh, kCamera *camera);

        void setupLightsFromScene(kShader *shader, kScene *scene,
                                  int &outSun, int &outPoint, int &outSpot);
        void setupSingleSunLight(kShader *shader,
                                 kVec3 direction, kVec3 diffuse, float power);
        void bindMaterialTextures(kMesh *mesh, kShader *shader);
        void unbindMaterialTextures(kMesh *mesh);
    };

    /**
     * @brief Captures a reflection-probe cubemap by rendering six 90-degree views.
     *
     * Instead of path tracing the cubemap, this renders the live scene once per
     * cube face through a virtual camera positioned at @p position. The six RGB
     * PNGs are written using the standard GL cubemap face layout
     * (`<base>_px.png`, `_nx`, `_py`, `_ny`, `_pz`, `_nz`) and sRGB-encoded to
     * match the GL_SRGB8 upload used by kAssetManager::loadTextureCube().
     *
     * Requires a current graphics driver (main thread with a GL context).
     *
     * @param world           World passed to the offscreen renderer (may be nullptr).
     * @param scene           Scene to capture.
     * @param position        World-space probe position.
     * @param resolution      Face resolution in pixels (clamped to 32..4096).
     * @param baseRelativePath Project-relative path without face suffix/extension.
     * @param projectPath     Project root directory.
     * @param assetManager    Optional asset manager for built-in shadow shaders.
     * @param warnings        Optional list receiving failure descriptions.
     * @return true when all six faces were written.
     */
    KEMENA3D_API bool renderCubemapFaces(kWorld *world, kScene *scene,
                                         const kVec3 &position, int resolution,
                                         const kString &baseRelativePath,
                                         const std::filesystem::path &projectPath,
                                         kAssetManager *assetManager = nullptr,
                                         std::vector<std::string> *warnings = nullptr,
                                         bool staticMeshesOnly = false);
}

#endif // KOFFSCREENRENDERER_H
