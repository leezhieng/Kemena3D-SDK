/**
 * @file kcamera.h
 * @brief Perspective camera node (free-look or look-at).
 */

#ifndef KCAMERA_H
#define KCAMERA_H

#include <iostream>
#include <string>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include "kdatatype.h"
#include "kmesh.h"

namespace kemena
{
    /**
     * @brief Scene-graph camera node.
     *
     * Supports two modes selected at construction:
     * - @c CAMERA_TYPE_FREE  — orientation is controlled by position + rotation.
     * - @c CAMERA_TYPE_LOCKED — orientation always faces the look-at target.
     *
     * View and projection matrices are computed on demand via getViewMatrix()
     * and getProjectionMatrix().
     */
    class kCamera : public kObject
    {
    public:
        /**
         * @brief Constructs a camera and optionally attaches it to a parent.
         * @param parentNode Parent scene-graph node, or nullptr.
         * @param type       Camera mode (free-look or locked look-at).
         */
        kCamera(kObject *parentNode = nullptr, kCameraType type = kCameraType::CAMERA_TYPE_FREE);

        /**
         * @brief Destroys the camera, including its hidden planar-reflection mirror camera.
         */
        ~kCamera();

        /**
         * @brief Sets the camera mode.
         * @param newType New camera mode.
         */
        void setCameraType(kCameraType newType);

        /**
         * @brief Returns the current camera mode.
         * @return Camera type enum value.
         */
        kCameraType getCameraType();

        /**
         * @brief Sets the look-at target used when the camera is locked.
         * @param newLookAt World-space point the camera faces.
         */
        void setLookAt(kVec3 newLookAt);

        /**
         * @brief Returns the look-at target.
         * @return World-space target point.
         */
        kVec3 getLookAt();

        /**
         * @brief Sets the vertical field of view.
         * @param newFOV FOV in degrees.
         */
        void setFOV(float newFOV);

        /**
         * @brief Returns the vertical field of view.
         * @return FOV in degrees.
         */
        float getFOV();

        /**
         * @brief Sets the near clipping plane distance.
         * @param newNearClip Near plane distance (positive, in world units).
         */
        void setNearClip(float newNearClip);

        /**
         * @brief Returns the near clipping plane distance.
         * @return Near plane distance.
         */
        float getNearClip();

        /**
         * @brief Sets the far clipping plane distance.
         * @param newFarClip Far plane distance (positive, in world units).
         */
        void setFarClip(float newFarClip);

        /**
         * @brief Returns the far clipping plane distance.
         * @return Far plane distance.
         */
        float getFarClip();

        /**
         * @brief Sets the viewport aspect ratio (width / height).
         * @param newAspectRatio Aspect ratio.
         */
        void setAspectRatio(float newAspectRatio);

        /**
         * @brief Returns the viewport aspect ratio.
         * @return Aspect ratio (width / height).
         */
        float getAspectRatio();

        /**
         * @brief Computes the combined Model-View-Projection matrix for a mesh.
         * @param mesh Target mesh whose model matrix is used.
         * @return MVP matrix.
         */
        kMat4 calculateMVP(kMesh *mesh);

        /**
         * @brief Returns the view matrix for this camera.
         * @return World-to-view transform.
         */
        kMat4 getViewMatrix();

        /**
         * @brief Returns the projection matrix for this camera.
         * @return Perspective projection matrix.
         */
        kMat4 getProjectionMatrix();

        /**
         * @brief Sets a temporary sub-pixel projection jitter (NDC units).
         *
         * Used by temporal anti-aliasing. The offset is added to the
         * projection matrix so the scene is sampled on a jittered sub-pixel
         * grid. Callers should reset it to zero after the frame.
         */
        void setProjectionJitter(const kVec2 &jitter) { projectionJitter = jitter; }

        /** @brief Returns the current projection jitter (NDC units). */
        kVec2 getProjectionJitter() const { return projectionJitter; }

        /**
         * @brief Applies mouse-delta rotation to a free-look camera.
         * @param rotation    Current orientation quaternion.
         * @param deltaX      Horizontal mouse delta in pixels.
         * @param deltaY      Vertical mouse delta in pixels.
         * @param sensitivity Radians-per-pixel multiplier (default 0.005).
         * @param pitchLimit  Maximum pitch angle in degrees (default 89).
         */
        void rotateByMouse(kQuat rotation, float deltaX, float deltaY, float sensitivity = 0.005f, float pitchLimit = 89.0f);

        /**
         * @brief Converts a viewport-relative pixel coordinate into a world-space ray.
         *
         * Use the returned ray with kPhysicsManager::raycast() for game-play
         * picking, or with kRenderer::pickObject() for editor picking.
         *
         * @code
         *   kVec3 origin, dir;
         *   camera->screenToRay(mouseX, mouseY, viewWidth, viewHeight, origin, dir);
         *   auto hit = physics->raycast(origin, dir, 1000.0f);
         * @endcode
         *
         * @param mouseX      Viewport-relative X (0 = left edge).
         * @param mouseY      Viewport-relative Y (0 = top edge).
         * @param viewWidth   Viewport width in pixels.
         * @param viewHeight  Viewport height in pixels.
         * @param outOrigin   World-space ray origin (camera position).
         * @param outDirection Normalised world-space ray direction.
         */
        void screenToRay(float mouseX, float mouseY,
                         float viewWidth, float viewHeight,
                         kVec3 &outOrigin, kVec3 &outDirection);

        /** @brief Sets the local position and updates all dependent matrices. */
        void setPosition(kVec3 newPosition);
        /** @brief Sets the local rotation and updates all dependent matrices. */
        void setRotation(kQuat newRotation);

        /**
         * @brief Serialises the camera to JSON.
         * @return JSON object with all camera fields.
         */
        json serialize();

        /**
         * @brief Restores the camera state from a JSON object.
         * @param data JSON produced by serialize().
         */
        void deserialize(json data);

        /** @brief UUID of the scene this camera renders (empty = auto/default). */
        kString getSceneUuid() const { return sceneUuid; }
        /** @brief Sets the UUID of the scene this camera renders (empty = auto/default). */
        void setSceneUuid(const kString &uuid) { sceneUuid = uuid; }

        // ------------------------------------------------------------------
        // Planar reflection
        // ------------------------------------------------------------------

        /** @brief True when this camera renders a real-time planar reflection. */
        bool getPlanarReflection() const { return planarReflection; }
        /** @brief Enables/disables real-time planar reflection for this camera. */
        void setPlanarReflection(bool enable) { planarReflection = enable; }

        /** @brief True when static objects are included in the planar reflection. */
        bool getPlanarReflectStatic() const { return planarReflectStatic; }
        /** @brief Sets whether static objects are captured in the planar reflection. */
        void setPlanarReflectStatic(bool enable) { planarReflectStatic = enable; }

        /** @brief True when dynamic objects are included in the planar reflection. */
        bool getPlanarReflectDynamic() const { return planarReflectDynamic; }
        /** @brief Sets whether dynamic objects are captured in the planar reflection. */
        void setPlanarReflectDynamic(bool enable) { planarReflectDynamic = enable; }

        /**
         * @brief Normal direction of the reflective plane (authored in world space).
         *
         * The plane is offset from the camera along this direction by
         * planarReflectorDistance, so a floor below a camera at height 2 uses
         * direction (0,1,0) and distance 2.
         */
        kVec3 getPlanarReflectorDirection() const { return planarReflectorDirection; }
        /** @brief Sets the reflective plane normal direction (world space). */
        void setPlanarReflectorDirection(kVec3 dir) { planarReflectorDirection = dir; }

        /** @brief Signed distance from the camera to the reflective plane along its normal. */
        float getPlanarReflectorDistance() const { return planarReflectorDistance; }
        /** @brief Sets the signed distance from the camera to the reflective plane. */
        void setPlanarReflectorDistance(float distance) { planarReflectorDistance = distance; }

        /** @brief How far from the plane (world units) fragments still receive the planar reflection. */
        float getPlanarClip() const { return planarClip; }
        /** @brief Sets the planar reflection surface clip distance. */
        void setPlanarClip(float clip) { planarClip = clip; }

        /**
         * @brief Resolves the world-space reflective plane for this camera.
         *
         * The returned normal always points toward the camera (the side the
         * reflected scene lies on), so callers can use it directly for mirroring
         * and oblique near-plane clipping.
         *
         * @param outPoint  World-space point on the plane.
         * @param outNormal Unit world-space plane normal pointing toward the camera.
         */
        void getPlanarReflectionPlane(kVec3 &outPoint, kVec3 &outNormal);

        /**
         * @brief Hidden mirror camera used to render the planar reflection.
         *
         * Lazily allocated the first time it is requested. It is owned by this
         * camera and is never parented into the scene graph or serialized.
         */
        kCamera *getPlanarReflectionCamera();

        /**
         * @brief Updates the hidden mirror camera to the reflected pose of this camera.
         *
         * Mirrors the camera position, forward and up vectors across the
         * reflective plane and copies FOV/clip/aspect state. Returns nullptr when
         * planar reflection is not enabled or this instance is itself a mirror.
         */
        kCamera *updatePlanarReflectionCamera();

        /**
         * @brief Per-camera screen-space post effect settings.
         *
         * Applied only when this camera renders the Game panel. The editor
         * viewport never runs the post pass.
         */
        struct kScreenEffects
        {
            bool hdr = false;
            float exposure = 1.0f;
            bool ssao = false;
            float ssaoRadius = 0.6f;
            float ssaoIntensity = 1.2f;
            bool ssr = false;
            bool ssrPlanarReflection = false;
            float ssrMaxDistance = 25.0f;
            int ssrSteps = 32;
            bool ssgi = false;
            float ssgiRadius = 2.0f;
            float ssgiIntensity = 1.0f;

            float ssaoResolution = 1.0f;
            int ssaoBlur = 1;
            float ssgiResolution = 0.5f;
            int ssgiBlur = 1;
            int ssgiRays = 24;
            int ssgiSteps = 8;
            float ssrResolution = 1.0f;
            int ssrBlur = 1;
            float ssrIntensity = 0.15f;
            float ssrThickness = 1.5f;
            float ssrEdgeFade = 0.05f;

            bool autoExposure = false;
            float autoExposureKey = 0.18f;
            float autoExposureMin = 0.1f;
            float autoExposureMax = 8.0f;
            float autoExposureSpeed = 2.0f;

            // ---- New screen-space effects ----
            bool contactShadows = false;
            float contactShadowDistance = 0.4f;
            float contactShadowIntensity = 0.5f;
            float contactShadowThickness = 0.25f;
            int contactShadowSteps = 12;

            bool bloom = false;
            float bloomThreshold = 0.8f;
            float bloomIntensity = 0.5f;
            float bloomRadius = 2.0f;
            float bloomResolution = 0.5f;

            bool lensFlare = false;
            float lensFlareIntensity = 0.4f;
            float lensFlareSpread = 1.0f;
            int lensFlareGhosts = 4;

            bool lensDirt = false;
            float lensDirtIntensity = 0.5f;
            float lensDirtScale = 1.0f;

            bool waterDrops = false;
            float waterDropIntensity = 1.0f;
            float waterDropDensity = 1.0f;
            float waterDropSpeed = 1.0f;
            float waterRain = 0.6f;

            bool depthOfField = false;
            float dofFocusDistance = 8.0f;
            float dofFocusRange = 4.0f;
            float dofIntensity = 12.0f;
            int dofSamples = 16;

            bool motionBlur = false;
            float motionBlurStrength = 1.0f;
            int motionBlurSamples = 8;

            bool fogScattering = false;
            float fogDensity = 0.02f;
            float fogStart = 2.0f;
            float fogIntensity = 0.6f;
            float fogAnisotropy = 0.5f;
            float fogSunStrength = 0.6f;
            float fogColorR = 0.65f;
            float fogColorG = 0.72f;
            float fogColorB = 0.82f;

            bool refraction = false;
            float refractionStrength = 0.5f;
            float refractionScale = 6.0f;
            float refractionSpeed = 0.5f;

            bool subsurface = false;
            float sssStrength = 0.35f;
            float sssRadius = 8.0f;
            int sssSamples = 12;
            float sssColorR = 1.0f;
            float sssColorG = 0.35f;
            float sssColorB = 0.2f;

            bool vignette = false;
            float vignetteStrength = 0.5f;
            float vignetteRadius = 0.7f;
            float vignetteSoftness = 0.3f;

            bool fisheye = false;
            float fisheyeStrength = 0.35f;

            // ---- Anti-aliasing ----
            bool fxaa = false;
            bool taa = false;
            float taaBlend = 0.85f;

            // ---- Chromatic aberration / film grain ----
            bool chromaticAberration = false;
            float chromaticAberrationIntensity = 0.25f;
            bool filmGrain = false;
            float filmGrainIntensity = 0.15f;
            float filmGrainSize = 1.0f;
            float filmGrainSpeed = 1.0f;

            // ---- God rays (screen-space radial light shafts) ----
            bool godRays = false;
            float godRayIntensity = 0.2f;
            float godRayThreshold = 0.9f;
            float godRayDecay = 0.95f;
            int godRaySamples = 24;
            float godRayResolution = 0.5f;

            bool toneMap = false;
            float toneMapBrightness = 1.0f;
            float toneMapContrast = 1.0f;
            float toneMapSaturation = 1.0f;
            float toneMapHue = 0.0f;
            float toneMapGamma = 1.0f;
            float toneMapBlack = 0.0f;
            float toneMapWhite = 1.0f;
            float toneMapColorR = 1.0f;
            float toneMapColorG = 1.0f;
            float toneMapColorB = 1.0f;

            bool anyEnabled() const
            {
                return ssao || ssr || ssrPlanarReflection || ssgi || hdr || toneMap ||
                       contactShadows || bloom || lensFlare || lensDirt || waterDrops ||
                       depthOfField || motionBlur || fogScattering ||
                       refraction || subsurface || vignette || fisheye ||
                       fxaa || taa || chromaticAberration || filmGrain || godRays;
            }
        };

        /** @brief Returns this camera's screen-space effect settings. */
        kScreenEffects getScreenEffects() const { return screenEffects; }

        /** @brief Replaces this camera's screen-space effect settings. */
        void setScreenEffects(const kScreenEffects &effects) { screenEffects = effects; }

    protected:
    private:
        kCameraType cameraType;
        kVec3  lookAt      = kVec3(0.0f, 0.0f, 0.0f); ///< Look-at target (locked mode).
        float fov         = 45.0f;                   ///< Vertical FOV in degrees.
        float nearClip    = 0.1f;                    ///< Near clipping distance.
        float farClip     = 100.0f;                  ///< Far clipping distance.
        float aspectRatio = 4.0f / 3.0f;             ///< Viewport aspect ratio (4:3 default).
        kString sceneUuid = "";                      ///< Scene UUID this camera renders (empty = default).
        kScreenEffects screenEffects;                ///< Game-view post effect settings.
        kVec2 projectionJitter = kVec2(0.0f);        ///< Temporary TAA sub-pixel projection jitter (NDC).

        // Planar reflection settings.
        bool  planarReflection = false;              ///< Renders a real-time planar reflection.
        bool  planarReflectStatic = true;            ///< Include static meshes in the reflection.
        bool  planarReflectDynamic = true;           ///< Include dynamic meshes in the reflection.
        kVec3 planarReflectorDirection = kVec3(0.0f, 1.0f, 0.0f); ///< Reflector plane normal (faces the camera).
        float planarReflectorDistance = 1.0f;        ///< Distance from camera to plane along normal.
        float planarClip = 0.05f;                    ///< Surface proximity threshold for planar sampling.

        // Hidden mirror camera used to capture the reflection. Owned by this
        // camera; never parented into the scene graph or serialized.
        kCamera *planarReflectionCamera = nullptr;
        bool    planarMirrorInternal = false;        ///< True for the hidden mirror camera itself.
    };
}

#endif // KCAMERA_H
