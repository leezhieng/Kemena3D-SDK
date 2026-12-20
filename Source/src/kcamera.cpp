#include "kcamera.h"

#include <glm/gtc/quaternion.hpp>

namespace kemena
{
    namespace
    {
        // Refresh the world transform for every ancestor of @p node, root-first,
        // so getGlobalPosition()/getGlobalRotation() reflect the full parent chain.
        // Cheap (a handful of 4x4 multiplies) and idempotent — safe to call from
        // the render hot path.
        void refreshWorldTransforms(kObject *node)
        {
            if (node == nullptr)
                return;
            if (node->getParent() != nullptr)
                refreshWorldTransforms(node->getParent());
            node->calculateModelMatrix();
        }
    }

    kCamera::kCamera(kObject *parentNode, kCameraType type)
    {
        if (parentNode != nullptr)
            setParent(parentNode);
        setType(kNodeType::NODE_TYPE_CAMERA);

        setCameraType(type);
    }

    kCamera::~kCamera()
    {
        delete planarReflectionCamera;
        planarReflectionCamera = nullptr;
    }

    void kCamera::getPlanarReflectionPlane(kVec3 &outPoint, kVec3 &outNormal)
    {
        refreshWorldTransforms(this);
        const kVec3 camPos = getGlobalPosition();

        // planarReflectorDirection is the reflective plane's normal (world
        // space), oriented from the plane toward the camera. The plane sits
        // `planarReflectorDistance` units from the camera on the opposite side
        // of that normal: planePoint = camPos - normal * distance.
        //
        // Examples:
        //   floor below the camera: normal = (0,1,0), distance = camera height
        //   wall in front (-Z view): normal = (0,0,1), distance = wall distance
        kVec3 n = planarReflectorDirection;
        const float len = glm::length(n);
        if (len < 1e-6f)
            n = kVec3(0.0f, 1.0f, 0.0f);
        else
            n /= len;

        outPoint = camPos - n * planarReflectorDistance;
        // Orient the normal toward the camera (handles negative distances too).
        if (glm::dot(n, camPos - outPoint) < 0.0f)
            n = -n;
        outNormal = n;
    }

    kCamera *kCamera::getPlanarReflectionCamera()
    {
        if (planarMirrorInternal)
            return nullptr;
        if (planarReflectionCamera == nullptr)
        {
            planarReflectionCamera = new kCamera(nullptr, kCameraType::CAMERA_TYPE_FREE);
            planarReflectionCamera->planarMirrorInternal = true;
            planarReflectionCamera->setPlanarReflection(false);
        }
        return planarReflectionCamera;
    }

    kCamera *kCamera::updatePlanarReflectionCamera()
    {
        if (planarMirrorInternal || !planarReflection)
            return nullptr;

        refreshWorldTransforms(this);

        const kVec3 camPos = getGlobalPosition();
        const kQuat worldRot = getGlobalRotation();

        kVec3 planePoint, planeNormal;
        getPlanarReflectionPlane(planePoint, planeNormal);

        kVec3 forward;
        if (cameraType == kCameraType::CAMERA_TYPE_LOCKED)
            forward = lookAt - camPos;
        else
            forward = worldRot * kVec3(0.0f, 0.0f, -1.0f);
        if (glm::length(forward) < 1e-6f)
            forward = kVec3(0.0f, 0.0f, -1.0f);
        forward = glm::normalize(forward);

        kVec3 up = worldRot * kVec3(0.0f, 1.0f, 0.0f);

        const float d = glm::dot(camPos - planePoint, planeNormal);
        const kVec3 mirrorPos = camPos - 2.0f * d * planeNormal;
        kVec3 mirrorForward = forward - 2.0f * glm::dot(forward, planeNormal) * planeNormal;
        kVec3 mirrorUp = up - 2.0f * glm::dot(up, planeNormal) * planeNormal;

        if (glm::length(mirrorForward) < 1e-6f)
            mirrorForward = forward;
        mirrorForward = glm::normalize(mirrorForward);
        if (glm::length(mirrorUp) < 1e-6f)
            mirrorUp = kVec3(0.0f, 1.0f, 0.0f);

        kVec3 right = glm::cross(mirrorForward, mirrorUp);
        if (glm::length(right) < 1e-6f)
            right = glm::cross(mirrorForward, kVec3(1.0f, 0.0f, 0.0f));
        right = glm::normalize(right);
        mirrorUp = glm::normalize(glm::cross(right, mirrorForward));

        // Camera basis: +X right, +Y up, -Z forward (so +Z column is -forward).
        const kMat3 basis(right, mirrorUp, -mirrorForward);
        const kQuat q = glm::normalize(glm::quat_cast(basis));

        kCamera *mirror = getPlanarReflectionCamera();
        if (mirror == nullptr)
            return nullptr;

        mirror->setCameraType(kCameraType::CAMERA_TYPE_FREE);
        mirror->setPosition(mirrorPos);
        mirror->setRotation(q);
        mirror->setFOV(fov);
        mirror->setNearClip(nearClip);
        mirror->setFarClip(farClip);
        mirror->setAspectRatio(aspectRatio);
        mirror->setProjectionJitter(kVec2(0.0f));
        return mirror;
    }

    void kCamera::setCameraType(kCameraType newType)
    {
        cameraType = newType;

        //setLookAt(getLookAt());
    }

    kCameraType kCamera::getCameraType()
    {
        return cameraType;
    }

    void kCamera::setLookAt(kVec3 newLookAt)
    {
        // Look at is always the front of the camera, otherwise gizmo and icons will display at the wrong position
        if (cameraType == kCameraType::CAMERA_TYPE_FREE)
        {
            // Resolve the camera's world-space origin so the look direction is
            // computed against the parent chain, not just the local transform.
            refreshWorldTransforms(this);
            kVec3 worldPos = getGlobalPosition();

            kVec3 forward = newLookAt - worldPos;
            float len = glm::length(forward);
            if (len < 1e-6f)
                return; // target coincides with the camera — keep current orientation
            forward /= len;

            kVec3 defaultForward(0.0f, 0.0f, -1.0f);
            kQuat desiredWorldRot = glm::rotation(defaultForward, forward);

            // World orientation = parent's world rotation * local rotation, so
            // solve for the local rotation that yields the desired world look.
            kQuat parentWorldRot(1.0f, 0.0f, 0.0f, 0.0f);
            if (getParent() != nullptr)
                parentWorldRot = getParent()->getGlobalRotation();

            setRotation(glm::normalize(glm::inverse(parentWorldRot) * desiredWorldRot));
        }
        else
            lookAt = newLookAt;
    }

    kVec3 kCamera::getLookAt()
    {
        // Free camera will always return the forward direction as lookAt

        if (cameraType == kCameraType::CAMERA_TYPE_LOCKED)
            return lookAt;
        else if (cameraType == kCameraType::CAMERA_TYPE_FREE)
        {
            refreshWorldTransforms(this);
            return getGlobalPosition() + (getGlobalRotation() * kVec3(0.0f, 0.0f, -1.0f));
        }

        return lookAt;
    }

    void kCamera::setFOV(float newFOV)
    {
        fov = newFOV;
    }

    float kCamera::getFOV()
    {
        return fov;
    }

    void kCamera::setNearClip(float newNearClip)
    {
        nearClip = newNearClip;
    }

    float kCamera::getNearClip()
    {
        return nearClip;
    }

    void kCamera::setFarClip(float newFarClip)
    {
        farClip = newFarClip;
    }

    float kCamera::getFarClip()
    {
        return farClip;
    }

    void kCamera::setAspectRatio(float newAspecRatio)
    {
        aspectRatio = newAspecRatio;
    }

    float kCamera::getAspectRatio()
    {
        return aspectRatio;
    }

    kMat4 kCamera::calculateMVP(kMesh *mesh)
    {
        // Build the view from the camera's world transform so a camera nested
        // under a moving/rotating parent follows it.
        refreshWorldTransforms(this);

        kMat4 model = mesh->getModelMatrixWorld();

        kVec3 eye     = getGlobalPosition();
        kQuat worldRot = getGlobalRotation();
        kVec3 up       = worldRot * kVec3(0.0f, 1.0f, 0.0f);

        kVec3 center = (cameraType == kCameraType::CAMERA_TYPE_FREE)
                           ? eye + (worldRot * kVec3(0.0f, 0.0f, -1.0f))
                           : lookAt;

        kMat4 view       = glm::lookAt(eye, center, up);
        kMat4 projection = glm::perspective(glm::radians(fov), aspectRatio, nearClip, farClip);

        return projection * view * model;
    }

    kMat4 kCamera::getViewMatrix()
    {
        // The view matrix must be derived from the camera's world-space pose.
        // A camera parented under another object inherits that object's
        // translation/rotation/scale, so using only the local transform here
        // would make the camera ignore its parent.
        refreshWorldTransforms(this);

        kMat4 view;

        kVec3 eye     = getGlobalPosition();
        kQuat worldRot = getGlobalRotation();
        kVec3 up       = worldRot * kVec3(0.0f, 1.0f, 0.0f);

        if (cameraType == kCameraType::CAMERA_TYPE_FREE)
            view = glm::lookAt(eye, eye + (worldRot * kVec3(0.0f, 0.0f, -1.0f)), up);
        else if (cameraType == kCameraType::CAMERA_TYPE_LOCKED)
            view = glm::lookAt(eye, lookAt, up);

        return view;
    }

    kMat4 kCamera::getProjectionMatrix()
    {
        kMat4 projection = glm::perspective(glm::radians(fov), aspectRatio, nearClip, farClip);
        if (projectionJitter.x != 0.0f || projectionJitter.y != 0.0f)
        {
            // Sub-pixel temporal-AA jitter. Adding the offset to the clip-space
            // translation shifts the projected image by the requested NDC amount.
            kMat4 jitter(1.0f);
            jitter[3][0] = projectionJitter.x;
            jitter[3][1] = projectionJitter.y;
            projection = jitter * projection;
        }
        return projection;
    }

    void kCamera::rotateByMouse(kQuat rotation, float deltaX, float deltaY, float sensitivity, float pitchLimit)
    {
        float yawAngle = -deltaX * sensitivity;
        float pitchAngle = -deltaY * sensitivity;

        // Clamp pitch to prevent flipping
        const float pitchLimitRadians = glm::radians(89.0f);
        pitchAngle = glm::clamp(pitchAngle, -pitchLimitRadians, pitchLimitRadians);

        // Step 1: Yaw - rotate around global Y axis
        kQuat qYaw = glm::angleAxis(yawAngle, kVec3(0, 1, 0));
        kQuat yawedRotation = qYaw * rotation;

        // Step 2: Pitch - rotate around local right axis (after yaw)
        kVec3 right = yawedRotation * kVec3(1, 0, 0);
        kQuat qPitch = glm::angleAxis(pitchAngle, right);

        kQuat finalRotation = qPitch * yawedRotation;

        setRotation(finalRotation);
    }

    void kCamera::screenToRay(float mouseX, float mouseY,
                              float viewWidth, float viewHeight,
                              kVec3 &outOrigin, kVec3 &outDirection)
    {
        // Convert pixel coordinate to NDC [-1, 1].
        // Screen Y is top-down; NDC Y is bottom-up, so flip.
        float ndcX = (2.0f * mouseX / viewWidth)  - 1.0f;
        float ndcY =  1.0f - (2.0f * mouseY / viewHeight);

        kMat4 invVP = glm::inverse(getProjectionMatrix() * getViewMatrix());

        kVec4 nearClip = invVP * kVec4(ndcX, ndcY, -1.0f, 1.0f);
        kVec4 farClip  = invVP * kVec4(ndcX, ndcY,  1.0f, 1.0f);

        nearClip /= nearClip.w;
        farClip  /= farClip.w;

        outOrigin    = kVec3(nearClip);
        outDirection = glm::normalize(kVec3(farClip) - kVec3(nearClip));
    }

    void kCamera::setPosition(kVec3 newPosition)
    {
        kObject::setPosition(newPosition);
    }

    void kCamera::setRotation(kQuat newRotation)
    {
        kObject::setRotation(newRotation);
    }

    json kCamera::serialize()
    {
        kString typeDisplay = "unknown";
        if (getCameraType() == kCameraType::CAMERA_TYPE_FREE)
            typeDisplay = "free";
        else if (getCameraType() == kCameraType::CAMERA_TYPE_LOCKED)
            typeDisplay = "locked";

        // Delegate to the base so transform, children, scripts, physics,
        // character and navigation components serialize consistently, then add
        // the camera-specific fields.
        json data = kObject::serialize();
        data["type"]         = "camera";
        data["camera_type"]  = typeDisplay;
        data["look_at"]      = {{"x", getLookAt().x}, {"y", getLookAt().y}, {"z", getLookAt().z}};
        data["up_axis"]      = {{"x", calculateUp().x}, {"y", calculateUp().y}, {"z", calculateUp().z}};
        data["fov"]          = getFOV();
        data["near_clip"]    = getNearClip();
        data["far_clip"]     = getFarClip();
        data["aspect_ratio"] = getAspectRatio();
        data["scene_uuid"]   = sceneUuid;
        data["planar_reflection"] = planarReflection;
        data["planar_reflect_static"] = planarReflectStatic;
        data["planar_reflect_dynamic"] = planarReflectDynamic;
        data["planar_reflector_direction"] = {
            {"x", planarReflectorDirection.x},
            {"y", planarReflectorDirection.y},
            {"z", planarReflectorDirection.z}};
        data["planar_reflector_distance"] = planarReflectorDistance;
        data["planar_clip"] = planarClip;
        data["screen_effects"] = {
            {"hdr", screenEffects.hdr},
            {"exposure", screenEffects.exposure},
            {"ssao", screenEffects.ssao},
            {"ssao_radius", screenEffects.ssaoRadius},
            {"ssao_intensity", screenEffects.ssaoIntensity},
            {"ssr", screenEffects.ssr},
            {"ssr_planar_reflection", screenEffects.ssrPlanarReflection},
            {"ssr_max_distance", screenEffects.ssrMaxDistance},
            {"ssr_steps", screenEffects.ssrSteps},
            {"ssgi", screenEffects.ssgi},
            {"ssgi_radius", screenEffects.ssgiRadius},
            {"ssgi_intensity", screenEffects.ssgiIntensity},
            {"ssao_resolution", screenEffects.ssaoResolution},
            {"ssao_blur", screenEffects.ssaoBlur},
            {"ssgi_resolution", screenEffects.ssgiResolution},
            {"ssgi_blur", screenEffects.ssgiBlur},
            {"ssgi_rays", screenEffects.ssgiRays},
            {"ssgi_steps", screenEffects.ssgiSteps},
            {"ssr_resolution", screenEffects.ssrResolution},
            {"ssr_blur", screenEffects.ssrBlur},
            {"ssr_intensity", screenEffects.ssrIntensity},
            {"ssr_thickness", screenEffects.ssrThickness},
            {"ssr_edge_fade", screenEffects.ssrEdgeFade},
            {"contact_shadows", screenEffects.contactShadows},
            {"contact_shadow_distance", screenEffects.contactShadowDistance},
            {"contact_shadow_intensity", screenEffects.contactShadowIntensity},
            {"contact_shadow_thickness", screenEffects.contactShadowThickness},
            {"contact_shadow_steps", screenEffects.contactShadowSteps},
            {"bloom", screenEffects.bloom},
            {"bloom_threshold", screenEffects.bloomThreshold},
            {"bloom_intensity", screenEffects.bloomIntensity},
            {"bloom_radius", screenEffects.bloomRadius},
            {"bloom_resolution", screenEffects.bloomResolution},
            {"lens_flare", screenEffects.lensFlare},
            {"lens_flare_intensity", screenEffects.lensFlareIntensity},
            {"lens_flare_ghosts", screenEffects.lensFlareGhosts},
            {"lens_flare_spread", screenEffects.lensFlareSpread},
            {"lens_dirt", screenEffects.lensDirt},
            {"lens_dirt_intensity", screenEffects.lensDirtIntensity},
            {"lens_dirt_scale", screenEffects.lensDirtScale},
            {"water_drops", screenEffects.waterDrops},
            {"water_drop_intensity", screenEffects.waterDropIntensity},
            {"water_drop_density", screenEffects.waterDropDensity},
            {"water_drop_speed", screenEffects.waterDropSpeed},
            {"water_rain", screenEffects.waterRain},
            {"depth_of_field", screenEffects.depthOfField},
            {"dof_focus_distance", screenEffects.dofFocusDistance},
            {"dof_focus_range", screenEffects.dofFocusRange},
            {"dof_intensity", screenEffects.dofIntensity},
            {"dof_samples", screenEffects.dofSamples},
            {"motion_blur", screenEffects.motionBlur},
            {"motion_blur_strength", screenEffects.motionBlurStrength},
            {"motion_blur_samples", screenEffects.motionBlurSamples},
            {"fog_scattering", screenEffects.fogScattering},
            {"fog_density", screenEffects.fogDensity},
            {"fog_start", screenEffects.fogStart},
            {"fog_intensity", screenEffects.fogIntensity},
            {"fog_anisotropy", screenEffects.fogAnisotropy},
            {"fog_sun_strength", screenEffects.fogSunStrength},
            {"fog_color", {screenEffects.fogColorR, screenEffects.fogColorG, screenEffects.fogColorB}},
            {"refraction", screenEffects.refraction},
            {"refraction_strength", screenEffects.refractionStrength},
            {"refraction_scale", screenEffects.refractionScale},
            {"refraction_speed", screenEffects.refractionSpeed},
            {"subsurface", screenEffects.subsurface},
            {"sss_strength", screenEffects.sssStrength},
            {"sss_radius", screenEffects.sssRadius},
            {"sss_samples", screenEffects.sssSamples},
            {"sss_color", {screenEffects.sssColorR, screenEffects.sssColorG, screenEffects.sssColorB}},
            {"vignette", screenEffects.vignette},
            {"vignette_strength", screenEffects.vignetteStrength},
            {"vignette_radius", screenEffects.vignetteRadius},
            {"vignette_softness", screenEffects.vignetteSoftness},
            {"fisheye", screenEffects.fisheye},
            {"fisheye_strength", screenEffects.fisheyeStrength},
            {"fxaa", screenEffects.fxaa},
            {"taa", screenEffects.taa},
            {"taa_blend", screenEffects.taaBlend},
            {"chromatic_aberration", screenEffects.chromaticAberration},
            {"chromatic_aberration_intensity", screenEffects.chromaticAberrationIntensity},
            {"film_grain", screenEffects.filmGrain},
            {"film_grain_intensity", screenEffects.filmGrainIntensity},
            {"film_grain_size", screenEffects.filmGrainSize},
            {"film_grain_speed", screenEffects.filmGrainSpeed},
            {"god_rays", screenEffects.godRays},
            {"god_ray_intensity", screenEffects.godRayIntensity},
            {"god_ray_threshold", screenEffects.godRayThreshold},
            {"god_ray_decay", screenEffects.godRayDecay},
            {"god_ray_samples", screenEffects.godRaySamples},
            {"god_ray_resolution", screenEffects.godRayResolution},
            {"auto_exposure", screenEffects.autoExposure},
            {"auto_exposure_key", screenEffects.autoExposureKey},
            {"auto_exposure_min", screenEffects.autoExposureMin},
            {"auto_exposure_max", screenEffects.autoExposureMax},
            {"auto_exposure_speed", screenEffects.autoExposureSpeed},
            {"tone_map", screenEffects.toneMap},
            {"tone_map_brightness", screenEffects.toneMapBrightness},
            {"tone_map_contrast", screenEffects.toneMapContrast},
            {"tone_map_saturation", screenEffects.toneMapSaturation},
            {"tone_map_hue", screenEffects.toneMapHue},
            {"tone_map_gamma", screenEffects.toneMapGamma},
            {"tone_map_black", screenEffects.toneMapBlack},
            {"tone_map_white", screenEffects.toneMapWhite},
            {"tone_map_color", {screenEffects.toneMapColorR, screenEffects.toneMapColorG, screenEffects.toneMapColorB}}};
        return data;
    }

    void kCamera::deserialize(json data)
    {
    }
}
