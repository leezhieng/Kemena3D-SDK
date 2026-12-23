#include "kcamera.h"

#include <algorithm>
#include <cmath>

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

        // Archimedes' constant (avoid M_PI, which MSVC only provides when
        // _USE_MATH_DEFINES is defined before <cmath>).
        constexpr float kCameraPi = 3.14159265358979323846f;

        // Smooth pseudo-random wobble in roughly [-1, 1]. A sum of
        // incommensurate sines never repeats exactly and has no discontinuities,
        // which reads like organic camera shake rather than a pure tone.
        // Evaluate the same phase/seed within a frame to get the same value
        // (getViewMatrix() is called several times per frame).
        float shakeWobble(float phase, float seed)
        {
            return std::sin(phase * 1.00f + seed) * 0.55f +
                   std::sin(phase * 2.37f + seed * 1.7f + 1.31f) * 0.30f +
                   std::sin(phase * 4.13f + seed * 2.9f + 4.17f) * 0.15f;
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
        // Shake is applied in view space so it works for both free and locked
        // cameras without touching the authored transform.
        if (shakeActive)
            view = computeShakeTransform() * view;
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

        // Procedural shake: a small view-space translation + rotation applied
        // on top of the regular view matrix. Deterministic for the current
        // frame, so repeated calls (renderer/picking) agree.
        if (shakeActive)
            view = computeShakeTransform() * view;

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

    // ------------------------------------------------------------------------
    // Presentation effects: easing, screen fade, camera shake
    // ------------------------------------------------------------------------

    float kCamera::applyEase(kCameraEase ease, float t)
    {
        t = glm::clamp(t, 0.0f, 1.0f);

        switch (ease)
        {
        case kCameraEase::Linear:
            return t;
        case kCameraEase::EaseIn:
            return t * t;
        case kCameraEase::EaseOut:
        {
            const float u = 1.0f - t;
            return 1.0f - u * u;
        }
        case kCameraEase::EaseInOut:
        {
            if (t < 0.5f)
                return 2.0f * t * t;
            const float u = 1.0f - t;
            return 1.0f - 2.0f * u * u;
        }
        case kCameraEase::SineIn:
            return 1.0f - std::cos(t * kCameraPi * 0.5f);
        case kCameraEase::SineOut:
            return std::sin(t * kCameraPi * 0.5f);
        case kCameraEase::SineInOut:
            return 0.5f * (1.0f - std::cos(kCameraPi * t));
        case kCameraEase::CubicIn:
            return t * t * t;
        case kCameraEase::CubicOut:
        {
            const float u = 1.0f - t;
            return 1.0f - u * u * u;
        }
        case kCameraEase::CubicInOut:
        {
            if (t < 0.5f)
                return 4.0f * t * t * t;
            const float u = 1.0f - t;
            return 1.0f - 4.0f * u * u * u;
        }
        case kCameraEase::QuintIn:
            return t * t * t * t * t;
        case kCameraEase::QuintOut:
        {
            const float u = 1.0f - t;
            return 1.0f - u * u * u * u * u;
        }
        case kCameraEase::QuintInOut:
        {
            if (t < 0.5f)
                return 16.0f * t * t * t * t * t;
            const float u = 1.0f - t;
            return 1.0f - 16.0f * u * u * u * u * u;
        }
        case kCameraEase::Exponential:
            // Exponential ease-out: fast approach, long settle.
            return t >= 1.0f ? 1.0f : 1.0f - std::pow(2.0f, -10.0f * t);
        case kCameraEase::ExponentialIn:
            return t <= 0.0f ? 0.0f : std::pow(2.0f, 10.0f * (t - 1.0f));
        case kCameraEase::ExponentialInOut:
        {
            if (t <= 0.0f)
                return 0.0f;
            if (t >= 1.0f)
                return 1.0f;
            if (t < 0.5f)
                return 0.5f * std::pow(2.0f, 20.0f * t - 10.0f);
            return 1.0f - 0.5f * std::pow(2.0f, -20.0f * t + 10.0f);
        }
        case kCameraEase::SmoothStep:
            return t * t * (3.0f - 2.0f * t);
        case kCameraEase::SmootherStep:
            return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
        case kCameraEase::BounceOut:
        {
            const float n1 = 7.5625f;
            const float d1 = 2.75f;
            if (t < 1.0f / d1)
                return n1 * t * t;
            if (t < 2.0f / d1)
            {
                const float u = t - 1.5f / d1;
                return n1 * u * u + 0.75f;
            }
            if (t < 2.5f / d1)
            {
                const float u = t - 2.25f / d1;
                return n1 * u * u + 0.9375f;
            }
            const float u = t - 2.625f / d1;
            return n1 * u * u + 0.984375f;
        }
        case kCameraEase::ElasticOut:
        {
            if (t <= 0.0f)
                return 0.0f;
            if (t >= 1.0f)
                return 1.0f;
            const float c4 = (2.0f * kCameraPi) / 3.0f;
            return std::pow(2.0f, -10.0f * t) * std::sin((t * 10.0f - 0.75f) * c4) + 1.0f;
        }
        }

        return t;
    }

    void kCamera::fadeIn(kVec3 color, float duration, kCameraEase ease)
    {
        // Start fully covered by the colour, then reveal the scene.
        fadeColor = color;
        fadeAlpha = 1.0f;
        fadeFromAlpha = 1.0f;
        fadeToAlpha = 0.0f;
        fadeDuration = std::max(duration, 0.0f);
        fadeElapsed = 0.0f;
        fadeEase = ease;

        if (fadeDuration <= 0.0f)
        {
            fadeAlpha = fadeToAlpha;
            fadeActive = false;
        }
        else
            fadeActive = true;
    }

    void kCamera::fadeOut(kVec3 color, float duration, kCameraEase ease)
    {
        // Start from the current overlay opacity so an interrupted fade-out
        // continues smoothly from where the screen currently is.
        fadeColor = color;
        fadeFromAlpha = fadeAlpha;
        fadeToAlpha = 1.0f;
        fadeDuration = std::max(duration, 0.0f);
        fadeElapsed = 0.0f;
        fadeEase = ease;

        if (fadeDuration <= 0.0f)
        {
            fadeAlpha = fadeToAlpha;
            fadeActive = false;
        }
        else
            fadeActive = true;
    }

    void kCamera::fadeTo(float alpha, kVec3 color, float duration, kCameraEase ease)
    {
        const float target = glm::clamp(alpha, 0.0f, 1.0f);
        fadeColor = color;
        fadeFromAlpha = fadeAlpha;
        fadeToAlpha = target;
        fadeDuration = std::max(duration, 0.0f);
        fadeElapsed = 0.0f;
        fadeEase = ease;

        if (fadeDuration <= 0.0f)
        {
            fadeAlpha = target;
            fadeActive = false;
        }
        else
            fadeActive = true;
    }

    void kCamera::cancelFade()
    {
        fadeActive = false;
        fadeElapsed = 0.0f;
    }

    void kCamera::setFade(float alpha, kVec3 color)
    {
        fadeAlpha = glm::clamp(alpha, 0.0f, 1.0f);
        fadeColor = color;
        fadeActive = false;
        fadeElapsed = 0.0f;
    }

    void kCamera::shake(float strength, float duration, float frequency)
    {
        shakeStrength = std::max(strength, 0.0f);
        shakeDuration = std::max(duration, 0.0f);
        shakeFrequency = std::max(frequency, 0.0f);
        shakeElapsed = 0.0f;
        shakeTime = 0.0f;
        shakeActive = (shakeStrength > 0.0f && shakeDuration > 0.0f);
    }

    void kCamera::stopShake()
    {
        shakeActive = false;
        shakeElapsed = 0.0f;
        shakeTime = 0.0f;
    }

    void kCamera::computeShakePose(kVec3 &outPosition, kVec3 &outAngles) const
    {
        outPosition = kVec3(0.0f);
        outAngles = kVec3(0.0f);
        if (!shakeActive)
            return;

        const float duration = std::max(shakeDuration, 1e-4f);
        const float t = glm::clamp(shakeElapsed / duration, 0.0f, 1.0f);

        // Quadratic falloff: the shake hits at full strength and settles out.
        const float envelope = (1.0f - t) * (1.0f - t);
        const float amplitude = shakeStrength * envelope;

        const float phase = shakeTime * shakeFrequency;

        // Camera-local displacement (x = right, y = up, z = forward), with the
        // depth channel damped so the view does not visibly "zoom".
        outPosition = kVec3(shakeWobble(phase, 0.0f),
                           shakeWobble(phase, 11.3f),
                           shakeWobble(phase, 23.7f) * 0.35f) * amplitude;

        // Rotational kick (~2 degrees per unit of strength), with roll slightly
        // stronger because it reads most clearly on screen.
        const float angularAmplitude = amplitude * 0.035f; // radians
        outAngles = kVec3(shakeWobble(phase, 37.1f) * angularAmplitude,
                          shakeWobble(phase, 53.9f) * angularAmplitude,
                          shakeWobble(phase, 71.3f) * angularAmplitude * 1.5f);
    }

    kVec3 kCamera::getShakeOffset() const
    {
        kVec3 position, angles;
        computeShakePose(position, angles);
        return position;
    }

    kMat4 kCamera::computeShakeTransform() const
    {
        kVec3 position, angles;
        computeShakePose(position, angles);
        if (!shakeActive)
            return kMat4(1.0f);

        // Shake is expressed in camera-local axes, which are also the view
        // space axes. Translating the view by -offset moves the camera by
        // +offset; the rotations then tilt the view about the camera axes.
        kMat4 transform(1.0f);
        transform = glm::translate(transform, -position);
        transform = glm::rotate(transform, angles.x, kVec3(1.0f, 0.0f, 0.0f));
        transform = glm::rotate(transform, angles.y, kVec3(0.0f, 1.0f, 0.0f));
        transform = glm::rotate(transform, angles.z, kVec3(0.0f, 0.0f, 1.0f));
        return transform;
    }

    void kCamera::update(float deltaTime)
    {
        if (deltaTime <= 0.0f)
            return;

        // Advance the screen fade.
        if (fadeActive)
        {
            fadeElapsed += deltaTime;
            const float t = (fadeDuration <= 0.0f)
                                ? 1.0f
                                : glm::clamp(fadeElapsed / fadeDuration, 0.0f, 1.0f);
            // Clamp after mixing: overshooting curves (ElasticOut) may produce
            // values just outside [0,1].
            fadeAlpha = glm::clamp(
                glm::mix(fadeFromAlpha, fadeToAlpha, applyEase(fadeEase, t)),
                0.0f, 1.0f);
            if (t >= 1.0f)
            {
                fadeAlpha = fadeToAlpha;
                fadeActive = false;
            }
        }

        // Advance the shake. The noise phase keeps accumulating so the wobble
        // does not restart from zero on subsequent shakes.
        if (shakeActive)
        {
            shakeElapsed += deltaTime;
            shakeTime += deltaTime;
            if (shakeElapsed >= shakeDuration)
            {
                shakeActive = false;
                shakeElapsed = 0.0f;
                shakeTime = 0.0f;
            }
        }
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
            {"fog_volumetric", screenEffects.fogVolumetric},
            {"fog_noise_scale", screenEffects.fogNoiseScale},
            {"fog_noise_strength", screenEffects.fogNoiseStrength},
            {"fog_noise_speed", screenEffects.fogNoiseSpeed},
            {"fog_height_falloff", screenEffects.fogHeightFalloff},
            {"fog_max_distance", screenEffects.fogMaxDistance},
            {"fog_steps", screenEffects.fogSteps},
            {"fog_light_strength", screenEffects.fogLightStrength},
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
