#include "kparticle.h"
#include "kdriver.h"
#include "kassetmanager.h"
#include "kfilesystem.h"
#include "kmesh.h"
#include "kaudiomanager.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <functional>
#include <vector>

#include "stb_image.h"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>

namespace kemena
{
    // =========================================================================
    // Built-in particle shader sources (GLSL 330 core)
    // =========================================================================

    static const char *kParticleBillboardVS = R"(
#version 330 core

layout(location = 0) in vec2 aCorner;          // billboard quad corner
layout(location = 1) in vec3 aInstancePos;     // world-space particle position
layout(location = 2) in float aInstanceSize;   // particle size
layout(location = 3) in vec4 aInstanceColor;   // particle colour (RGBA)
layout(location = 4) in float aInstanceRot;    // billboard rotation (radians)
layout(location = 5) in float aInstanceFrame;  // spritesheet frame index

uniform mat4 uView;
uniform mat4 uProjection;
uniform vec3 uCameraRight;
uniform vec3 uCameraUp;

out vec2 vTexCoord;
out vec4 vColor;
out float vFrame;

void main()
{
    float c = cos(aInstanceRot);
    float s = sin(aInstanceRot);
    vec2 corner = vec2(aCorner.x * c - aCorner.y * s,
                       aCorner.x * s + aCorner.y * c);

    vec3 worldPos = aInstancePos
                  + uCameraRight * corner.x * aInstanceSize
                  + uCameraUp    * corner.y * aInstanceSize;

    gl_Position = uProjection * uView * vec4(worldPos, 1.0);
    vTexCoord = aCorner + vec2(0.5);
    vColor    = aInstanceColor;
    vFrame    = aInstanceFrame;
}
)";

    static const char *kParticleBillboardFS = R"(
#version 330 core

in vec2 vTexCoord;
in vec4 vColor;
in float vFrame;

uniform sampler2D uTexture;
uniform int   uUseTexture;
uniform int   uSoftCircle;
uniform int   uSpriteCols;
uniform int   uSpriteRows;
uniform vec4  uSpriteCrop;

out vec4 fragColor;

void main()
{
    vec4 tex = vec4(1.0);
    if (uUseTexture == 1)
    {
        float cols = float(max(uSpriteCols, 1));
        float rows = float(max(uSpriteRows, 1));
        float frame = floor(vFrame + 0.5);
        float col = mod(frame, cols);
        float row = floor(frame / cols);
        vec2 frameUv = (vTexCoord + vec2(col, row)) / vec2(cols, rows);
        // Optional crop rectangle (u0, v0, u1, v1) selecting a sub-region of
        // the texture as the sprite sheet. Defaults to the whole texture.
        vec2 cropMin = uSpriteCrop.xy;
        vec2 cropSize = max(uSpriteCrop.zw - uSpriteCrop.xy, vec2(0.00001));
        vec2 uv = cropMin + frameUv * cropSize;
        tex = texture(uTexture, uv);
    }
    else if (uSoftCircle == 1)
    {
        float dist = length(vTexCoord - vec2(0.5));
        float alpha = 1.0 - smoothstep(0.4, 0.5, dist);
        if (alpha < 0.01)
            discard;
        tex.a = alpha;
    }

    vec4 result = vColor * tex;
    if (result.a < 0.004)
        discard;
    fragColor = result;
}
)";

    static const char *kParticleMeshVS = R"(
#version 330 core

layout(location = 0) in vec3 aPosition;
layout(location = 1) in vec2 aUV;

layout(location = 8)  in vec4 aInstanceM0;
layout(location = 9)  in vec4 aInstanceM1;
layout(location = 10) in vec4 aInstanceM2;
layout(location = 11) in vec4 aInstanceM3;
layout(location = 12) in vec4 aInstanceColor;

uniform mat4 uView;
uniform mat4 uProjection;

out vec2 vUV;
out vec4 vColor;

void main()
{
    mat4 model = mat4(aInstanceM0, aInstanceM1, aInstanceM2, aInstanceM3);
    gl_Position = uProjection * uView * model * vec4(aPosition, 1.0);
    vUV = aUV;
    vColor = aInstanceColor;
}
)";

    static const char *kParticleMeshFS = R"(
#version 330 core

in vec2 vUV;
in vec4 vColor;

uniform sampler2D uTexture;
uniform int uUseTexture;

out vec4 fragColor;

void main()
{
    vec4 tex = vec4(1.0);
    if (uUseTexture == 1)
        tex = texture(uTexture, vUV);
    vec4 result = vColor * tex;
    if (result.a < 0.004)
        discard;
    fragColor = result;
}
)";

    static const char *kParticleTrailVS = R"(
#version 330 core

layout(location = 0) in vec3 aPosition;
layout(location = 1) in vec4 aColor;
layout(location = 2) in vec2 aUV;

uniform mat4 uView;
uniform mat4 uProjection;

out vec4 vColor;
out vec2 vUV;

void main()
{
    gl_Position = uProjection * uView * vec4(aPosition, 1.0);
    vColor = aColor;
    vUV = aUV;
}
)";

    static const char *kParticleTrailFS = R"(
#version 330 core

in vec4 vColor;
in vec2 vUV;

uniform sampler2D uTexture;
uniform int uUseTexture;

out vec4 fragColor;

void main()
{
    vec4 tex = vec4(1.0);
    if (uUseTexture == 1)
        tex = texture(uTexture, vUV);
    vec4 result = vColor * tex;
    if (result.a < 0.004)
        discard;
    fragColor = result;
}
)";

    // =========================================================================
    // Serialisation helpers
    // =========================================================================

    namespace
    {
        kVec3 jsonVec3(const nlohmann::json &j, const kVec3 &def)
        {
            if (j.is_array() && j.size() >= 3)
                return kVec3(j[0].get<float>(), j[1].get<float>(), j[2].get<float>());
            if (j.is_object())
                return kVec3(j.value("x", def.x), j.value("y", def.y), j.value("z", def.z));
            return def;
        }

        nlohmann::json vec3Json(const kVec3 &v)
        {
            return nlohmann::json{{"x", v.x}, {"y", v.y}, {"z", v.z}};
        }

        kVec4 jsonVec4(const nlohmann::json &j, const kVec4 &def)
        {
            if (j.is_array() && j.size() >= 4)
                return kVec4(j[0].get<float>(), j[1].get<float>(), j[2].get<float>(), j[3].get<float>());
            if (j.is_object())
                return kVec4(j.value("r", def.r), j.value("g", def.g), j.value("b", def.b), j.value("a", def.a));
            return def;
        }

        nlohmann::json vec4Json(const kVec4 &v)
        {
            return nlohmann::json{{"r", v.r}, {"g", v.g}, {"b", v.b}, {"a", v.a}};
        }

        kVec3 bezier(const glm::vec3 &a, const glm::vec3 &b, float t)
        {
            return a + (b - a) * t;
        }
    }

    nlohmann::json kParticle::toJson() const
    {
        nlohmann::json j;
        j["uuid"] = uuid;
        j["name"] = name;
        j["active"] = isActive;
        j["looping"] = looping;
        j["duration"] = duration;

        j["start_time"] = startTime;
        j["end_time"] = endTime;
        j["forever"] = forever;
        j["prewarm"] = prewarm;
        j["pre_emit_count"] = preEmitCount;
        nlohmann::json burstsJson = nlohmann::json::array();
        for (const auto &b : bursts)
            burstsJson.push_back({{"time", b.time}, {"count", b.count}});
        j["bursts"] = burstsJson;

        j["max_particles"] = maxParticles;
        j["emission_rate"] = emissionRate;
        j["lifetime"] = lifetime;
        j["lifetime_var"] = lifetimeVar;
        j["gravity_scale"] = gravityScale;

        j["start_velocity"] = vec3Json(startVelocity);
        j["start_speed"] = startSpeed;
        j["speed_var"] = speedVar;
        j["velocity_variance"] = vec3Json(velocityVariance);

        j["color_start"] = vec4Json(colorStart);
        j["color_end"] = vec4Json(colorEnd);
        j["size_start"] = sizeStart;
        j["size_end"] = sizeEnd;
        j["start_rotation"] = startRotation;
        j["rotation_var"] = rotationVar;
        j["angular_velocity"] = angularVelocity;
        j["angular_velocity_var"] = angularVelocityVar;

        j["emission_shape"] = (int)emissionShape;
        j["shape_size"] = vec3Json(shapeSize);
        j["shape_surface"] = shapeSurface;

        j["local_space"] = localSpace;

        j["physics_enabled"] = physicsEnabled;
        j["physics_mass"] = physicsMass;
        j["physics_drag"] = physicsDrag;
        j["collide_ground"] = collideGround;
        j["ground_y"] = groundY;
        j["bounce"] = bounce;
        j["friction"] = friction;

        nlohmann::json affectorsJson = nlohmann::json::array();
        for (const auto &a : affectors)
        {
            affectorsJson.push_back({
                {"enabled", a.enabled},
                {"type", (int)a.type},
                {"strength", a.strength},
                {"vector", vec3Json(a.vector)},
                {"radius", a.radius},
                {"frequency", a.frequency}
            });
        }
        j["affectors"] = affectorsJson;

        auto curveJson = [](const std::vector<CurveKey> &curve)
        {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto &k : curve)
                arr.push_back({{"t", k.time}, {"v", k.value}});
            return arr;
        };
        j["size_curve"] = curveJson(sizeOverLifetime);
        j["speed_curve"] = curveJson(speedOverLifetime);
        nlohmann::json colorCurve = nlohmann::json::array();
        for (const auto &k : colorOverLifetime)
            colorCurve.push_back({{"t", k.time}, {"r", k.value.r}, {"g", k.value.g}, {"b", k.value.b}, {"a", k.value.a}});
        j["color_curve"] = colorCurve;

        j["render_mode"] = (int)renderMode;
        j["blend_mode"] = (int)blendMode;
        j["texture_path"] = texturePath;
        j["sprite_columns"] = spriteColumns;
        j["sprite_rows"] = spriteRows;
        j["sprite_fps"] = spriteFps;
        j["sprite_animate"] = spriteAnimate;
        j["sprite_random_frame"] = spriteRandomFrame;
        j["sprite_crop_enabled"] = spriteCropEnabled;
        j["sprite_crop"] = vec4Json(spriteCropRect);
        j["mesh_uuid"] = meshUuid;
        j["mesh_path"] = meshPath;
        j["material_uuid"] = materialUuid;
        j["mesh_scale"] = meshScale;
        j["trail_width"] = trailWidth;
        j["trail_time"] = trailTime;
        j["trail_segments"] = trailSegments;

        j["audio_uuid"]   = audioUuid;
        j["audio_file"]   = audioFile;
        j["audio_volume"] = audioVolume;
        j["audio_loop"]   = audioLoop;
        j["audio_fade_in"]  = audioFadeIn;
        j["audio_fade_out"] = audioFadeOut;
        return j;
    }

    void kParticle::fromJson(const nlohmann::json &j)
    {
        if (!j.is_object())
            return;
        uuid = j.value("uuid", uuid);
        name = j.value("name", name);
        isActive = j.value("active", isActive);
        looping = j.value("looping", looping);
        duration = j.value("duration", duration);

        startTime = j.value("start_time", startTime);
        endTime = j.value("end_time", endTime);
        forever = j.value("forever", forever);
        prewarm = j.value("prewarm", prewarm);
        preEmitCount = j.value("pre_emit_count", preEmitCount);
        bursts.clear();
        if (j.contains("bursts") && j["bursts"].is_array())
        {
            for (const auto &bj : j["bursts"])
            {
                Burst b;
                b.time = bj.value("time", 0.0f);
                b.count = bj.value("count", 1);
                bursts.push_back(b);
            }
        }

        maxParticles = j.value("max_particles", maxParticles);
        emissionRate = j.value("emission_rate", emissionRate);
        lifetime = j.value("lifetime", lifetime);
        lifetimeVar = j.value("lifetime_var", lifetimeVar);
        gravityScale = j.value("gravity_scale", gravityScale);

        if (j.contains("start_velocity"))
            startVelocity = jsonVec3(j["start_velocity"], startVelocity);
        startSpeed = j.value("start_speed", startSpeed);
        speedVar = j.value("speed_var", speedVar);
        if (j.contains("velocity_variance"))
            velocityVariance = jsonVec3(j["velocity_variance"], velocityVariance);

        if (j.contains("color_start"))
            colorStart = jsonVec4(j["color_start"], colorStart);
        if (j.contains("color_end"))
            colorEnd = jsonVec4(j["color_end"], colorEnd);
        sizeStart = j.value("size_start", sizeStart);
        sizeEnd = j.value("size_end", sizeEnd);
        startRotation = j.value("start_rotation", startRotation);
        rotationVar = j.value("rotation_var", rotationVar);
        angularVelocity = j.value("angular_velocity", angularVelocity);
        angularVelocityVar = j.value("angular_velocity_var", angularVelocityVar);

        if (j.contains("emission_shape"))
            emissionShape = (EmissionShape)j.value("emission_shape", (int)emissionShape);
        else if (j.contains("shape"))
            emissionShape = (EmissionShape)j.value("shape", (int)emissionShape);
        if (j.contains("shape_size"))
            shapeSize = jsonVec3(j["shape_size"], shapeSize);
        shapeSurface = j.value("shape_surface", shapeSurface);

        localSpace = j.value("local_space", localSpace);

        physicsEnabled = j.value("physics_enabled", physicsEnabled);
        physicsMass = j.value("physics_mass", physicsMass);
        physicsDrag = j.value("physics_drag", physicsDrag);
        collideGround = j.value("collide_ground", collideGround);
        groundY = j.value("ground_y", groundY);
        bounce = j.value("bounce", bounce);
        friction = j.value("friction", friction);

        affectors.clear();
        if (j.contains("affectors") && j["affectors"].is_array())
        {
            for (const auto &aj : j["affectors"])
            {
                Affector a;
                a.enabled = aj.value("enabled", true);
                a.type = (AffectorType)aj.value("type", (int)a.type);
                a.strength = aj.value("strength", a.strength);
                if (aj.contains("vector"))
                    a.vector = jsonVec3(aj["vector"], a.vector);
                a.radius = aj.value("radius", a.radius);
                a.frequency = aj.value("frequency", a.frequency);
                affectors.push_back(a);
            }
        }

        sizeOverLifetime.clear();
        if (j.contains("size_curve") && j["size_curve"].is_array())
            for (const auto &kj : j["size_curve"])
                sizeOverLifetime.push_back({kj.value("t", 0.0f), kj.value("v", 1.0f)});
        speedOverLifetime.clear();
        if (j.contains("speed_curve") && j["speed_curve"].is_array())
            for (const auto &kj : j["speed_curve"])
                speedOverLifetime.push_back({kj.value("t", 0.0f), kj.value("v", 1.0f)});
        colorOverLifetime.clear();
        if (j.contains("color_curve") && j["color_curve"].is_array())
            for (const auto &kj : j["color_curve"])
                colorOverLifetime.push_back({kj.value("t", 0.0f),
                    kVec4(kj.value("r", 1.0f), kj.value("g", 1.0f), kj.value("b", 1.0f), kj.value("a", 1.0f))});

        renderMode = (RenderMode)j.value("render_mode", (int)renderMode);
        blendMode = (BlendMode)j.value("blend_mode", (int)blendMode);
        texturePath = j.value("texture_path", texturePath);
        spriteColumns = j.value("sprite_columns", spriteColumns);
        spriteRows = j.value("sprite_rows", spriteRows);
        spriteFps = j.value("sprite_fps", spriteFps);
        spriteAnimate = j.value("sprite_animate", spriteAnimate);
        spriteRandomFrame = j.value("sprite_random_frame", spriteRandomFrame);
        spriteCropEnabled = j.value("sprite_crop_enabled", spriteCropEnabled);
        if (j.contains("sprite_crop"))
            spriteCropRect = jsonVec4(j["sprite_crop"], spriteCropRect);
        meshUuid = j.value("mesh_uuid", meshUuid);
        meshPath = j.value("mesh_path", meshPath);
        materialUuid = j.value("material_uuid", materialUuid);
        meshScale = j.value("mesh_scale", meshScale);
        trailWidth = j.value("trail_width", trailWidth);
        trailTime = j.value("trail_time", trailTime);
        trailSegments = j.value("trail_segments", trailSegments);

        audioUuid    = j.value("audio_uuid", audioUuid);
        audioFile    = j.value("audio_file", audioFile);
        audioVolume  = j.value("audio_volume", audioVolume);
        audioLoop    = j.value("audio_loop", audioLoop);
        audioFadeIn  = j.value("audio_fade_in", audioFadeIn);
        audioFadeOut = j.value("audio_fade_out", audioFadeOut);
    }

    namespace
    {
        kString g_particleAssetBasePath;
    }

    void setParticleAssetBasePath(const kString &root)
    {
        g_particleAssetBasePath = root;
    }

    // =========================================================================
    // kParticleManager
    // =========================================================================

    kParticleManager::kParticleManager()
    {
    }

    kParticleManager::~kParticleManager()
    {
        destroy();
    }

    void kParticleManager::setAudioManager(kAudioManager *manager)
    {
        if (audioManager == manager)
            return;
        // Release clips loaded through the previous manager before switching.
        releaseAllAudio();
        audioManager = manager;
    }

    // -------------------------------------------------------------------------
    // Emitter audio
    // -------------------------------------------------------------------------

    void kParticleManager::startEmitterAudio(Emitter &emitter)
    {
        if (!audioManager)
            return;

        auto audioExists = [](const kString &p) -> bool
        {
            if (p.empty())
                return false;
            std::error_code ec;
            if (std::filesystem::exists(p, ec))
                return true;
            return kFileSystem::fileExists(p);
        };

        kString audioPath = emitter.desc.audioFile;
        // The stored path may be an absolute editor path that no longer exists
        // on the runtime machine; fall back to the asset UUID under
        // Library/ImportedAssets.
        if (!audioExists(audioPath) && !emitter.desc.audioUuid.empty())
        {
            static const char *kExts[] = { ".wav", ".ogg", ".mp3", ".flac" };
            for (const char *ext : kExts)
            {
                kString rel = kString("Library/ImportedAssets/") + emitter.desc.audioUuid + ext;
                kString resolved = resolveAssetPath(rel);
                if (audioExists(resolved))
                {
                    audioPath = resolved;
                    break;
                }
                if (audioExists(rel))
                {
                    audioPath = rel;
                    break;
                }
            }
        }
        if (audioPath.empty())
            return;

        // Release the previous clip (fade out when configured, otherwise stop).
        if (emitter.audioClip)
            stopEmitterAudio(emitter, true);

        kAudio *clip = audioManager->loadAudio(audioPath);
        if (!clip)
            return;

        clip->setLooping(emitter.desc.audioLoop);
        clip->setVolume(emitter.desc.audioVolume);
        // Emitters are triggered as a general sound effect; 2-D playback keeps
        // the effect audible regardless of listener position.
        clip->setSpatialization(false);

        if (emitter.desc.audioFadeIn > 0.0f)
            clip->fadeIn(emitter.desc.audioFadeIn, emitter.desc.audioVolume);
        else
            clip->play();

        emitter.audioClip = clip;
    }

    void kParticleManager::stopEmitterAudio(Emitter &emitter, bool fade)
    {
        if (!emitter.audioClip)
            return;

        kAudio *clip = emitter.audioClip;
        emitter.audioClip = nullptr;

        if (!audioManager)
            return;

        if (fade && emitter.desc.audioFadeOut > 0.0f && clip->isPlaying())
        {
            clip->fadeOut(emitter.desc.audioFadeOut, /*stopWhenDone*/ true);
            retiredAudio.push_back(clip);
        }
        else
        {
            clip->stop();
            audioManager->unloadAudio(clip);
        }
    }

    void kParticleManager::cleanupRetiredAudio()
    {
        if (retiredAudio.empty())
            return;
        for (size_t i = 0; i < retiredAudio.size();)
        {
            kAudio *clip = retiredAudio[i];
            if (!clip || !clip->isPlaying())
            {
                if (clip && audioManager)
                    audioManager->unloadAudio(clip);
                retiredAudio.erase(retiredAudio.begin() + (ptrdiff_t)i);
            }
            else
            {
                ++i;
            }
        }
    }

    void kParticleManager::releaseAllAudio()
    {
        for (Emitter &emitter : emitters)
        {
            if (emitter.audioClip)
            {
                if (audioManager)
                {
                    emitter.audioClip->stop();
                    audioManager->unloadAudio(emitter.audioClip);
                }
                emitter.audioClip = nullptr;
            }
        }
        if (audioManager)
        {
            for (kAudio *clip : retiredAudio)
            {
                if (clip)
                {
                    clip->stop();
                    audioManager->unloadAudio(clip);
                }
            }
        }
        retiredAudio.clear();
    }

    bool kParticleManager::init()
    {
        if (initialized)
            return true;

        kDriver *driver = kDriver::getCurrent();
        if (!driver)
            return false;

        billboardShader = driver->compileShaderProgram(kParticleBillboardVS, kParticleBillboardFS);
        meshShader = driver->compileShaderProgram(kParticleMeshVS, kParticleMeshFS);
        trailShader = driver->compileShaderProgram(kParticleTrailVS, kParticleTrailFS);
        if (!billboardShader || !meshShader || !trailShader)
            return false;

        // ---- Billboard quad --------------------------------------------------
        float corners[] = {
            -0.5f, -0.5f,
             0.5f, -0.5f,
            -0.5f,  0.5f,
             0.5f,  0.5f,
        };
        uint32_t indices[] = { 0, 1, 2, 2, 1, 3 };

        quadVao = driver->createVertexArray();
        driver->bindVertexArray(quadVao);

        quadVbo = driver->createBuffer();
        driver->uploadVertexBuffer(quadVbo, corners, sizeof(corners));
        driver->setVertexAttribFloat(0, 2, 2 * sizeof(float), 0);

        quadEbo = driver->createBuffer();
        driver->uploadIndexBuffer(quadEbo, indices, sizeof(indices));

        instanceVbo = driver->createBuffer();
        instanceCapacity = 256 * sizeof(ParticleInstanceData);
        driver->uploadVertexBuffer(instanceVbo, nullptr, instanceCapacity);

        driver->setVertexAttribFloat(1, 3, sizeof(ParticleInstanceData), 0);
        driver->setVertexAttribDivisor(1, 1);
        driver->setVertexAttribFloat(2, 1, sizeof(ParticleInstanceData), sizeof(float) * 3);
        driver->setVertexAttribDivisor(2, 1);
        driver->setVertexAttribFloat(3, 4, sizeof(ParticleInstanceData), sizeof(float) * 4);
        driver->setVertexAttribDivisor(3, 1);
        driver->setVertexAttribFloat(4, 1, sizeof(ParticleInstanceData), sizeof(float) * 8);
        driver->setVertexAttribDivisor(4, 1);
        driver->setVertexAttribFloat(5, 1, sizeof(ParticleInstanceData), sizeof(float) * 9);
        driver->setVertexAttribDivisor(5, 1);
        driver->unbindVertexArray();

        // ---- Mesh particle instance stream -----------------------------------
        meshInstanceVbo = driver->createBuffer();
        meshInstanceCapacity = 256 * sizeof(MeshInstanceData);
        driver->uploadVertexBuffer(meshInstanceVbo, nullptr, meshInstanceCapacity);

        // ---- Trail vertex stream ---------------------------------------------
        trailVao = driver->createVertexArray();
        driver->bindVertexArray(trailVao);
        trailVbo = driver->createBuffer();
        trailCapacity = 1024 * sizeof(TrailVertex);
        driver->uploadVertexBuffer(trailVbo, nullptr, trailCapacity);
        driver->setVertexAttribFloat(0, 3, sizeof(TrailVertex), 0);
        driver->setVertexAttribFloat(1, 4, sizeof(TrailVertex), sizeof(float) * 3);
        driver->setVertexAttribFloat(2, 2, sizeof(TrailVertex), sizeof(float) * 7);
        driver->unbindVertexArray();

        initialized = true;
        return true;
    }

    void kParticleManager::destroy()
    {
        releaseAllAudio();
        emitters.clear();

        kDriver *driver = kDriver::getCurrent();
        if (!driver)
        {
            textureCache.clear();
            meshCache.clear();
            initialized = false;
            return;
        }

        for (auto &kv : textureCache)
            if (kv.second)
                driver->deleteTexture(kv.second);
        for (auto &kv : meshCache)
        {
            MeshGeometry &g = kv.second;
            if (g.vao) driver->deleteVertexArray(g.vao);
            if (g.vbo) driver->deleteBuffer(g.vbo);
            if (g.uvVbo) driver->deleteBuffer(g.uvVbo);
            if (g.ebo) driver->deleteBuffer(g.ebo);
        }
        textureCache.clear();
        meshCache.clear();

        if (billboardShader) { driver->deleteShaderProgram(billboardShader); billboardShader = 0; }
        if (meshShader) { driver->deleteShaderProgram(meshShader); meshShader = 0; }
        if (trailShader) { driver->deleteShaderProgram(trailShader); trailShader = 0; }

        if (quadVao) { driver->deleteVertexArray(quadVao); quadVao = 0; }
        if (quadVbo) { driver->deleteBuffer(quadVbo); quadVbo = 0; }
        if (quadEbo) { driver->deleteBuffer(quadEbo); quadEbo = 0; }
        if (instanceVbo) { driver->deleteBuffer(instanceVbo); instanceVbo = 0; }
        if (meshInstanceVbo) { driver->deleteBuffer(meshInstanceVbo); meshInstanceVbo = 0; }
        if (trailVao) { driver->deleteVertexArray(trailVao); trailVao = 0; }
        if (trailVbo) { driver->deleteBuffer(trailVbo); trailVbo = 0; }

        instanceCapacity = 0;
        meshInstanceCapacity = 0;
        trailCapacity = 0;
        loadedMeshes.clear();
        initialized = false;
    }

    void kParticleManager::setAssetManager(kAssetManager *manager)
    {
        assetManager = manager;
    }

    void kParticleManager::setAssetBasePath(const kString &path)
    {
        assetBasePath = path;
    }

    // -------------------------------------------------------------------------
    // Assets
    // -------------------------------------------------------------------------

    kString kParticleManager::resolveAssetPath(const kString &path) const
    {
        if (path.empty())
            return {};
        namespace fs = std::filesystem;
        auto exists = [](const kString &p)
        {
            std::error_code ec;
            return fs::exists(p, ec);
        };
        if (exists(path))
            return path;
        for (const kString &base : {assetBasePath, g_particleAssetBasePath})
        {
            if (base.empty())
                continue;
            kString candidate = (fs::path(base) / path).string();
            if (exists(candidate))
                return candidate;
            // Editor asset paths are relative to the project's Assets folder
            // (e.g. "Textures/sheet.png"), so also try <root>/Assets/<path>.
            candidate = (fs::path(base) / "Assets" / path).string();
            if (exists(candidate))
                return candidate;
        }
        if (kFileSystem::isPackaged() || !kFileSystem::resolveOSPath(path).empty())
        {
            kString vfs = kFileSystem::resolveOSPath(path);
            if (!vfs.empty() && exists(vfs))
                return vfs;
        }
        return path;
    }

    uint32_t kParticleManager::loadTextureFile(const kString &rawPath)
    {
        if (rawPath.empty())
            return 0;
        auto it = textureCache.find(rawPath);
        if (it != textureCache.end())
            return it->second;

        kDriver *driver = kDriver::getCurrent();
        if (!driver)
            return 0;

        int w = 0, h = 0, channels = 0;
        unsigned char *data = nullptr;
        kString resolved = resolveAssetPath(rawPath);
        data = stbi_load(resolved.c_str(), &w, &h, &channels, 4);

        if (!data)
        {
            // Published games keep assets inside a package; read through the VFS
            // and decode from memory.
            std::vector<kString> candidates;
            if (rawPath.rfind("Assets/", 0) == 0)
                candidates.push_back(rawPath.substr(7));
            candidates.push_back(rawPath);
            candidates.push_back(kString("Assets/") + rawPath);
            for (const kString &candidate : candidates)
            {
                std::vector<uint8_t> bytes = kFileSystem::readFile(candidate);
                if (bytes.empty())
                    continue;
                data = stbi_load_from_memory(reinterpret_cast<const unsigned char *>(bytes.data()),
                                             static_cast<int>(bytes.size()), &w, &h, &channels, 4);
                if (data)
                    break;
            }
        }

        if (!data)
        {
            textureCache[rawPath] = 0;
            return 0;
        }

        uint32_t id = driver->createTexture2D(w, h, kTextureFormat::TEX_FORMAT_SRGBA, data,
                                              kTextureWrap::CLAMP_TO_EDGE,
                                              kTextureFilter::LINEAR_MIPMAP_LINEAR,
                                              kTextureFilter::LINEAR, true);
        stbi_image_free(data);
        textureCache[rawPath] = id;
        return id;
    }

    uint32_t kParticleManager::getEmitterTexture(Emitter &emitter)
    {
        const kString &path = emitter.desc.texturePath;
        if (path.empty())
        {
            emitter.textureId = 0;
            emitter.loadedTexturePath.clear();
            return 0;
        }
        if (emitter.textureId != 0 || emitter.loadedTexturePath == path)
            return emitter.textureId;
        emitter.loadedTexturePath = path;
        emitter.textureId = loadTextureFile(path);
        return emitter.textureId;
    }

    kParticleManager::MeshGeometry *kParticleManager::getMeshGeometry(const kString &rawPath)
    {
        if (rawPath.empty() || !assetManager)
            return nullptr;
        auto it = meshCache.find(rawPath);
        if (it != meshCache.end())
            return it->second.indexCount > 0 ? &it->second : nullptr;

        kString resolved = resolveAssetPath(rawPath);
        kMesh *root = assetManager->loadMesh(resolved);
        if (!root)
        {
            meshCache[rawPath] = MeshGeometry();
            return nullptr;
        }
        loadedMeshes.push_back(root);

        // FBX/glTF files often return a container root; the actual geometry is
        // on a child mesh node. Pick the first mesh with vertices + indices.
        kMesh *mesh = nullptr;
        std::function<void(kObject *)> findGeometry = [&](kObject *node)
        {
            if (!node || mesh)
                return;
            if (node->getType() == NODE_TYPE_MESH)
            {
                kMesh *candidate = static_cast<kMesh *>(node);
                if (candidate->getVertexCount() > 0 && candidate->getUVs().size() > 0)
                {
                    mesh = candidate;
                    return;
                }
            }
            for (kObject *child : node->getChildren())
                findGeometry(child);
        };
        findGeometry(root);
        if (!mesh)
            mesh = root;

        std::vector<kVec3> vertices = mesh->getVertices();
        std::vector<uint32_t> indices = mesh->getIndices();
        std::vector<kVec2> uvs = mesh->getUVs();
        if (vertices.empty() || indices.empty())
        {
            meshCache[rawPath] = MeshGeometry();
            return nullptr;
        }

        kDriver *driver = kDriver::getCurrent();
        if (!driver)
            return nullptr;

        MeshGeometry g;
        g.vertexCount = (int)vertices.size();
        g.indexCount = (int)indices.size();
        g.hasUV = uvs.size() == vertices.size();

        g.vao = driver->createVertexArray();
        driver->bindVertexArray(g.vao);
        g.vbo = driver->createBuffer();
        driver->uploadVertexBuffer(g.vbo, vertices.data(), vertices.size() * sizeof(kVec3));
        driver->setVertexAttribFloat(0, 3, sizeof(kVec3), 0);
        if (g.hasUV)
        {
            g.uvVbo = driver->createBuffer();
            driver->uploadVertexBuffer(g.uvVbo, uvs.data(), uvs.size() * sizeof(kVec2));
            driver->setVertexAttribFloat(1, 2, sizeof(kVec2), 0);
        }
        g.ebo = driver->createBuffer();
        driver->uploadIndexBuffer(g.ebo, indices.data(), indices.size() * sizeof(uint32_t));
        driver->unbindVertexArray();

        auto inserted = meshCache.emplace(rawPath, g);
        return &inserted.first->second;
    }

    void kParticleManager::ensureBufferSize(uint32_t buffer, size_t &capacity, size_t requiredBytes)
    {
        if (requiredBytes <= capacity)
            return;
        size_t newCap = std::max(capacity * 2, requiredBytes);
        if (newCap < 1024)
            newCap = 1024;
        kDriver *driver = kDriver::getCurrent();
        if (!driver)
            return;
        driver->uploadVertexBuffer(buffer, nullptr, newCap);
        capacity = newCap;
    }

    // -------------------------------------------------------------------------
    // Emitter registration
    // -------------------------------------------------------------------------

    void kParticleManager::addEmitter(const kParticle &particle, const kVec3 &worldPosition)
    {
        addEmitter(particle, worldPosition, kQuat(1.0f, 0.0f, 0.0f, 0.0f), kVec3(1.0f));
    }

    void kParticleManager::addEmitter(const kParticle &particle, const kVec3 &worldPosition,
                                      const kQuat &worldRotation, const kVec3 &worldScale,
                                      bool emitting)
    {
        Emitter e;
        e.desc = particle;
        e.worldPosition = worldPosition;
        e.worldRotation = glm::normalize(worldRotation);
        e.worldScale = worldScale;
        e.worldMatrix = glm::translate(kMat4(1.0f), worldPosition) *
                        glm::mat4_cast(e.worldRotation) *
                        glm::scale(kMat4(1.0f), worldScale);
        e.lastWorldMatrix = e.worldMatrix;
        e.dist01 = std::uniform_real_distribution<float>(0.0f, 1.0f);

        auto now = std::chrono::high_resolution_clock::now().time_since_epoch().count();
        uint64_t seed = static_cast<uint64_t>(now);
        for (char c : particle.uuid)
            seed = seed * 31 + static_cast<uint64_t>(c);
        e.rng = std::mt19937(static_cast<unsigned int>(seed));

        const float prewarm = std::max(0.0f, particle.prewarm);

        // Reset state & pre-emit (before pre-warm).
        e.particles.clear();
        e.age = 0.0f;
        e.emissionAccum = 0.0f;
        e.burstFired.assign(particle.bursts.size(), false);
        e.emitting = emitting;
        e.finished = false;
        e.started = true;
        // Pre-emit and pre-warm spawn particles, so they only run while the
        // emitter is allowed to emit (an inactive object starts with none).
        if (e.emitting)
        {
            if (particle.preEmitCount > 0 && particle.maxParticles > 0)
                spawnParticle(e, std::min(particle.preEmitCount, particle.maxParticles));

            if (prewarm > 0.0f)
            {
                const float step = 1.0f / 60.0f;
                float remaining = prewarm;
                while (remaining > 1e-4f)
                {
                    const float dt = std::min(step, remaining);
                    simulateEmitter(e, dt);
                    remaining -= dt;
                }
            }
        }

        emitters.push_back(std::move(e));
        if (emitters.back().emitting)
            startEmitterAudio(emitters.back());
    }

    void kParticleManager::removeEmitter(const kString &uuid)
    {
        for (Emitter &e : emitters)
        {
            if (e.desc.uuid == uuid)
                stopEmitterAudio(e, true);
        }
        emitters.erase(
            std::remove_if(emitters.begin(), emitters.end(),
                [&uuid](const Emitter &e) { return e.desc.uuid == uuid; }),
            emitters.end());
    }

    void kParticleManager::clear()
    {
        for (Emitter &e : emitters)
            stopEmitterAudio(e, true);
        emitters.clear();
        cleanupRetiredAudio();
    }

    void kParticleManager::setPaused(bool pause)
    {
        if (paused == pause)
            return;
        paused = pause;
        for (Emitter &e : emitters)
        {
            if (!e.audioClip)
                continue;
            if (paused)
            {
                if (e.audioClip->isPlaying())
                    e.audioClip->pause();
            }
            else if (e.audioClip->isPaused())
            {
                e.audioClip->resume();
            }
        }
    }

    void kParticleManager::restart()
    {
        cleanupRetiredAudio();
        for (Emitter &e : emitters)
        {
            // Re-trigger the emitter's sound effect from the start of the cycle.
            stopEmitterAudio(e, false);
            e.particles.clear();
            e.age = 0.0f;
            e.emissionAccum = 0.0f;
            e.burstFired.assign(e.desc.bursts.size(), false);
            e.finished = false;
            e.started = true;
            if (e.emitting)
            {
                if (e.desc.preEmitCount > 0 && e.desc.maxParticles > 0)
                    spawnParticle(e, std::min(e.desc.preEmitCount, e.desc.maxParticles));

                if (e.desc.prewarm > 0.0f)
                {
                    const float step = 1.0f / 60.0f;
                    float remaining = e.desc.prewarm;
                    while (remaining > 1e-4f)
                    {
                        const float dt = std::min(step, remaining);
                        simulateEmitter(e, dt);
                        remaining -= dt;
                    }
                }
            }

            if (e.desc.isActive && e.emitting)
                startEmitterAudio(e);
        }
    }

    void kParticleManager::setEmitterTransform(const kString &uuid,
                                               const kVec3 &worldPosition,
                                               const kQuat &worldRotation,
                                               const kVec3 &worldScale)
    {
        for (Emitter &e : emitters)
        {
            if (e.desc.uuid == uuid)
            {
                e.worldPosition = worldPosition;
                e.worldRotation = glm::normalize(worldRotation);
                e.worldScale = worldScale;
                e.worldMatrix = glm::translate(kMat4(1.0f), worldPosition) *
                                glm::mat4_cast(e.worldRotation) *
                                glm::scale(kMat4(1.0f), worldScale);
                return;
            }
        }
    }

    void kParticleManager::setEmitterEmitting(const kString &uuid, bool emitting)
    {
        for (Emitter &e : emitters)
        {
            if (e.desc.uuid != uuid)
                continue;
            if (e.emitting == emitting)
                break;
            e.emitting = emitting;
            if (!emitting)
            {
                // No new particles; the live ones keep running until their
                // lifetime ends. Fade out a looping emitter sound.
                e.emissionAccum = 0.0f;
                stopEmitterAudio(e, true);
            }
            else
            {
                // Resume spawning from the current cycle position. An emitter
                // that has never run (registered inactive, e.g. enabled later by
                // a script or a cinematic track) starts its cycle from scratch
                // so pre-emit and pre-warm still apply.
                e.finished = false;
                if (e.age <= 0.0f && e.particles.empty())
                {
                    if (e.desc.preEmitCount > 0 && e.desc.maxParticles > 0)
                        spawnParticle(e, std::min(e.desc.preEmitCount, e.desc.maxParticles));
                    if (e.desc.prewarm > 0.0f)
                    {
                        const float step = 1.0f / 60.0f;
                        float remaining = e.desc.prewarm;
                        while (remaining > 1e-4f)
                        {
                            const float dt = std::min(step, remaining);
                            simulateEmitter(e, dt);
                            remaining -= dt;
                        }
                    }
                }
                if (e.desc.isActive)
                    startEmitterAudio(e);
            }
            break;
        }
    }

    bool kParticleManager::isEmitterEmitting(const kString &uuid) const
    {
        for (const Emitter &e : emitters)
            if (e.desc.uuid == uuid)
                return e.emitting;
        return false;
    }

    bool kParticleManager::hasEmitter(const kString &uuid) const
    {
        for (const Emitter &e : emitters)
            if (e.desc.uuid == uuid)
                return true;
        return false;
    }

    void kParticleManager::syncEmitterDesc(const kString &uuid, const kParticle &particle)
    {
        for (Emitter &e : emitters)
        {
            if (e.desc.uuid != uuid)
                continue;

            // Keep the live emitter in sync with the descriptor without
            // resetting its runtime state (age, alive particles, audio).
            e.desc = particle;
            if (e.burstFired.size() != particle.bursts.size())
                e.burstFired.resize(particle.bursts.size(), false);
            return;
        }
    }

    void kParticleManager::pruneEmitters(const std::unordered_set<kString> &keepUuids)
    {
        if (emitters.empty())
            return;

        // Collect first: removeEmitter() mutates the emitter vector.
        std::vector<kString> stale;
        for (const Emitter &e : emitters)
        {
            if (keepUuids.find(e.desc.uuid) == keepUuids.end())
                stale.push_back(e.desc.uuid);
        }
        for (const kString &uuid : stale)
            removeEmitter(uuid);
    }

    void kParticleManager::setEmitterPosition(const kString &uuid, const kVec3 &worldPosition)
    {
        setEmitterTransform(uuid, worldPosition, kQuat(1.0f, 0.0f, 0.0f, 0.0f), kVec3(1.0f));
    }

    int kParticleManager::getEmitterCount() const
    {
        return (int)emitters.size();
    }

    int kParticleManager::getLiveParticleCount() const
    {
        int count = 0;
        for (const Emitter &e : emitters)
            count += static_cast<int>(e.particles.size());
        return count;
    }

    // -------------------------------------------------------------------------
    // Curves
    // -------------------------------------------------------------------------

    float kParticleManager::sampleCurve(const std::vector<kParticle::CurveKey> &curve,
                                        float t, float fallback) const
    {
        if (curve.empty())
            return fallback;
        kParticle::CurveKey lower = curve.front();
        kParticle::CurveKey upper = curve.front();
        bool hasLower = false, hasUpper = false;
        for (const auto &k : curve)
        {
            if (k.time <= t && (!hasLower || k.time > lower.time))
            {
                lower = k;
                hasLower = true;
            }
            if (k.time >= t && (!hasUpper || k.time < upper.time))
            {
                upper = k;
                hasUpper = true;
            }
        }
        if (!hasLower)
            return upper.value;
        if (!hasUpper)
            return lower.value;
        if (std::abs(upper.time - lower.time) < 1e-5f)
            return lower.value;
        const float f = (t - lower.time) / (upper.time - lower.time);
        return lower.value + (upper.value - lower.value) * f;
    }

    kVec4 kParticleManager::sampleColor(const std::vector<kParticle::ColorKey> &curve,
                                        float t, kVec4 fallback) const
    {
        if (curve.empty())
            return fallback;
        kParticle::ColorKey lower = curve.front();
        kParticle::ColorKey upper = curve.front();
        bool hasLower = false, hasUpper = false;
        for (const auto &k : curve)
        {
            if (k.time <= t && (!hasLower || k.time > lower.time))
            {
                lower = k;
                hasLower = true;
            }
            if (k.time >= t && (!hasUpper || k.time < upper.time))
            {
                upper = k;
                hasUpper = true;
            }
        }
        if (!hasLower)
            return upper.value;
        if (!hasUpper)
            return lower.value;
        if (std::abs(upper.time - lower.time) < 1e-5f)
            return lower.value;
        const float f = (t - lower.time) / (upper.time - lower.time);
        return lower.value + (upper.value - lower.value) * f;
    }

    // -------------------------------------------------------------------------
    // Spawning
    // -------------------------------------------------------------------------

    void kParticleManager::spawnParticle(Emitter &emitter, int count)
    {
        const kParticle &desc = emitter.desc;
        for (int n = 0; n < count; ++n)
        {
            if ((int)emitter.particles.size() >= desc.maxParticles)
                break;
            if (desc.maxParticles <= 0)
                break;

            Particle p;
            p.maxLife = std::max(0.01f, desc.lifetime + (emitter.dist01(emitter.rng) * 2.0f - 1.0f) * desc.lifetimeVar);
            p.life = p.maxLife;
            p.age = 0.0f;

            // --- Emission offset in emitter-local space -----------------------
            kVec3 offset(0.0f);
            const kVec3 &ss = desc.shapeSize;
            switch (desc.emissionShape)
            {
                case kParticle::SHAPE_POINT:
                    break;
                case kParticle::SHAPE_SPHERE:
                case kParticle::SHAPE_HEMISPHERE:
                {
                    const float r = ss.x;
                    bool ok = false;
                    for (int attempt = 0; attempt < 12 && !ok; ++attempt)
                    {
                        kVec3 cand((emitter.dist01(emitter.rng) * 2.0f - 1.0f) * r,
                                   (emitter.dist01(emitter.rng) * 2.0f - 1.0f) * r,
                                   (emitter.dist01(emitter.rng) * 2.0f - 1.0f) * r);
                        if (desc.emissionShape == kParticle::SHAPE_HEMISPHERE && cand.y < 0.0f)
                            cand.y = -cand.y;
                        const float len = glm::length(cand);
                        if (desc.shapeSurface)
                        {
                            if (len > 1e-5f)
                            {
                                offset = cand / len * r;
                                ok = true;
                            }
                        }
                        else if (len <= r)
                        {
                            offset = cand;
                            ok = true;
                        }
                    }
                    break;
                }
                case kParticle::SHAPE_CONE:
                {
                    const float h = ss.y;
                    const float r = ss.x;
                    const float t = emitter.dist01(emitter.rng);
                    const float maxR = r * (1.0f - t);
                    const float angle = emitter.dist01(emitter.rng) * 6.283185307f;
                    const float rad = desc.shapeSurface ? maxR
                                                        : std::sqrt(emitter.dist01(emitter.rng)) * maxR;
                    offset = kVec3(std::cos(angle) * rad, t * h, std::sin(angle) * rad);
                    break;
                }
                case kParticle::SHAPE_BOX:
                {
                    const kVec3 hs = ss;
                    if (desc.shapeSurface)
                    {
                        const int face = (int)(emitter.dist01(emitter.rng) * 6.0f) % 6;
                        kVec3 pt((emitter.dist01(emitter.rng) * 2.0f - 1.0f) * hs.x,
                                 (emitter.dist01(emitter.rng) * 2.0f - 1.0f) * hs.y,
                                 (emitter.dist01(emitter.rng) * 2.0f - 1.0f) * hs.z);
                        if (face == 0) pt.x = -hs.x;
                        else if (face == 1) pt.x = hs.x;
                        else if (face == 2) pt.y = -hs.y;
                        else if (face == 3) pt.y = hs.y;
                        else if (face == 4) pt.z = -hs.z;
                        else pt.z = hs.z;
                        offset = pt;
                    }
                    else
                    {
                        offset = kVec3((emitter.dist01(emitter.rng) * 2.0f - 1.0f) * hs.x,
                                       (emitter.dist01(emitter.rng) * 2.0f - 1.0f) * hs.y,
                                       (emitter.dist01(emitter.rng) * 2.0f - 1.0f) * hs.z);
                    }
                    break;
                }
                case kParticle::SHAPE_CIRCLE:
                {
                    const float r = ss.x;
                    const float a = emitter.dist01(emitter.rng) * 6.283185307f;
                    const float rad = desc.shapeSurface ? r : std::sqrt(emitter.dist01(emitter.rng)) * r;
                    offset = kVec3(std::cos(a) * rad, 0.0f, std::sin(a) * rad);
                    break;
                }
                case kParticle::SHAPE_RING:
                {
                    const float r = ss.x;
                    const float thickness = std::max(ss.y, 0.0f);
                    const float a = emitter.dist01(emitter.rng) * 6.283185307f;
                    const float rad = r + (emitter.dist01(emitter.rng) * 2.0f - 1.0f) * thickness;
                    offset = kVec3(std::cos(a) * rad, 0.0f, std::sin(a) * rad);
                    break;
                }
                case kParticle::SHAPE_LINE:
                {
                    offset = kVec3((emitter.dist01(emitter.rng) * 2.0f - 1.0f) * ss.x, 0.0f, 0.0f);
                    break;
                }
                case kParticle::SHAPE_CYLINDER:
                {
                    const float r = ss.x;
                    const float halfH = std::max(ss.y, 0.0f);
                    const float a = emitter.dist01(emitter.rng) * 6.283185307f;
                    const float y = (emitter.dist01(emitter.rng) * 2.0f - 1.0f) * halfH;
                    float rad;
                    if (desc.shapeSurface)
                    {
                        const bool cap = emitter.dist01(emitter.rng) < 0.25f;
                        if (cap)
                        {
                            rad = std::sqrt(emitter.dist01(emitter.rng)) * r;
                            offset = kVec3(std::cos(a) * rad, (y >= 0.0f ? halfH : -halfH), std::sin(a) * rad);
                            break;
                        }
                        rad = r;
                    }
                    else
                    {
                        rad = std::sqrt(emitter.dist01(emitter.rng)) * r;
                    }
                    offset = kVec3(std::cos(a) * rad, y, std::sin(a) * rad);
                    break;
                }
            }

            p.position = kVec3(emitter.worldMatrix * kVec4(offset, 1.0f));

            // --- Velocity ------------------------------------------------------
            kVec3 baseVel = desc.startVelocity.length() > 0.0001f ? desc.startVelocity : kVec3(0.0f, 1.0f, 0.0f);
            baseVel = glm::normalize(baseVel);
            kVec3 var((emitter.dist01(emitter.rng) * 2.0f - 1.0f) * desc.velocityVariance.x,
                      (emitter.dist01(emitter.rng) * 2.0f - 1.0f) * desc.velocityVariance.y,
                      (emitter.dist01(emitter.rng) * 2.0f - 1.0f) * desc.velocityVariance.z);
            kVec3 localVel = (baseVel + var) * desc.startSpeed;
            localVel *= 1.0f + (emitter.dist01(emitter.rng) * 2.0f - 1.0f) * desc.speedVar;
            p.velocity = emitter.worldRotation * localVel;
            p.initialSpeed = glm::length(p.velocity);

            // --- Rotation ------------------------------------------------------
            const float PI = 3.14159265358979f;
            p.rotation = (desc.startRotation + (emitter.dist01(emitter.rng) * 2.0f - 1.0f) * desc.rotationVar) * PI / 180.0f;
            p.angularVelocity = (desc.angularVelocity + (emitter.dist01(emitter.rng) * 2.0f - 1.0f) * desc.angularVelocityVar) * PI / 180.0f;

            // --- Spritesheet frame ---------------------------------------------
            const int frames = std::max(1, desc.spriteColumns * desc.spriteRows);
            p.startFrame = desc.spriteRandomFrame ? (float)((int)(emitter.dist01(emitter.rng) * frames) % frames) : 0.0f;

            emitter.particles.push_back(std::move(p));
        }
    }

    // -------------------------------------------------------------------------
    // Simulation
    // -------------------------------------------------------------------------

    void kParticleManager::simulateEmitter(Emitter &emitter, float dt)
    {
        if (dt <= 0.0f)
            return;
        const kParticle &desc = emitter.desc;

        // Local-space particles follow the emitter's transform delta.
        if (desc.localSpace)
        {
            const kMat4 delta = emitter.worldMatrix * glm::inverse(emitter.lastWorldMatrix);
            const kMat3 rotation = kMat3(delta);
            for (Particle &p : emitter.particles)
            {
                p.position = kVec3(delta * kVec4(p.position, 1.0f));
                p.velocity = rotation * p.velocity;
                for (TrailPoint &tp : p.trail)
                    tp.position = kVec3(delta * kVec4(tp.position, 1.0f));
            }
        }
        emitter.lastWorldMatrix = emitter.worldMatrix;

        // --- Emitter clock / looping -----------------------------------------
        // While emission is disabled (object inactive) the emitter clock is
        // paused, so re-activating the object resumes the effect where it left
        // off (and a one-shot effect does not silently expire while inactive).
        if (emitter.emitting)
            emitter.age += dt;
        const float cycle = desc.duration > 0.0f
                            ? desc.duration
                            : (desc.forever ? 0.0f : (desc.endTime > desc.startTime ? desc.endTime : 0.0f));
        if (cycle > 0.0f && desc.looping && emitter.age >= cycle)
        {
            emitter.age = std::fmod(emitter.age, cycle);
            std::fill(emitter.burstFired.begin(), emitter.burstFired.end(), false);
            // A looping emitter restarts its cycle: replay its sound effect when
            // the clip itself is not already looping.
            if (desc.isActive && emitter.emitting && !desc.audioLoop)
                startEmitterAudio(emitter);
        }

        const bool withinCycle = !(cycle > 0.0f && !desc.looping && emitter.age >= cycle);
        const bool emissionAllowed = emitter.emitting && withinCycle && emitter.age >= desc.startTime &&
                                     (desc.forever || desc.endTime <= desc.startTime || emitter.age < desc.endTime);

        if (emissionAllowed && desc.emissionRate > 0.0f && desc.maxParticles > 0)
        {
            emitter.emissionAccum += desc.emissionRate * dt;
            int toSpawn = (int)emitter.emissionAccum;
            emitter.emissionAccum -= (float)toSpawn;
            int capacity = std::max(0, desc.maxParticles - (int)emitter.particles.size());
            toSpawn = std::min(toSpawn, capacity);
            if (toSpawn > 0)
                spawnParticle(emitter, toSpawn);
        }

        if (emitter.emitting && withinCycle && desc.maxParticles > 0)
        {
            for (size_t i = 0; i < desc.bursts.size() && i < emitter.burstFired.size(); ++i)
            {
                if (!emitter.burstFired[i] && emitter.age >= desc.bursts[i].time)
                {
                    emitter.burstFired[i] = true;
                    const int capacity = std::max(0, desc.maxParticles - (int)emitter.particles.size());
                    spawnParticle(emitter, std::min(desc.bursts[i].count, capacity));
                }
            }
        }

        // --- Integrate particles ----------------------------------------------
        const kVec3 gravity(0.0f, -9.81f * desc.gravityScale, 0.0f);
        const float dragFactor = desc.physicsEnabled && desc.physicsDrag > 0.0f
                                 ? std::exp(-desc.physicsDrag * dt) : 1.0f;
        const float bounce = glm::clamp(desc.bounce, 0.0f, 1.0f);
        const float friction = glm::clamp(desc.friction, 0.0f, 1.0f);

        for (int i = (int)emitter.particles.size() - 1; i >= 0; --i)
        {
            Particle &p = emitter.particles[i];
            p.age += dt;
            p.life -= dt;
            if (p.life <= 0.0f)
            {
                p = emitter.particles.back();
                emitter.particles.pop_back();
                continue;
            }

            const float t = glm::clamp(p.age / std::max(p.maxLife, 0.0001f), 0.0f, 1.0f);

            p.velocity += gravity * dt;
            if (dragFactor != 1.0f)
                p.velocity *= dragFactor;

            for (const auto &a : desc.affectors)
            {
                if (!a.enabled)
                    continue;
                switch (a.type)
                {
                    case kParticle::AffectorType::Gravity:
                    case kParticle::AffectorType::Wind:
                        p.velocity += a.vector * (a.strength * dt);
                        break;
                    case kParticle::AffectorType::Drag:
                        p.velocity *= std::exp(-std::max(a.strength, 0.0f) * dt);
                        break;
                    case kParticle::AffectorType::Vortex:
                    {
                        kVec3 axis = a.vector.length() > 1e-4f ? glm::normalize(a.vector) : kVec3(0.0f, 1.0f, 0.0f);
                        kVec3 radial = p.position - emitter.worldPosition;
                        const float dist = glm::length(radial);
                        if (a.radius > 0.0f && dist > a.radius)
                            break;
                        const float falloff = a.radius > 0.0f ? std::max(0.0f, 1.0f - dist / a.radius) : 1.0f;
                        kVec3 tangent = glm::cross(axis, radial);
                        if (tangent.length() > 1e-5f)
                            p.velocity += glm::normalize(tangent) * (a.strength * falloff * dt);
                        break;
                    }
                    case kParticle::AffectorType::Attractor:
                    case kParticle::AffectorType::Repulsor:
                    {
                        kVec3 delta = a.vector - p.position;
                        const float dist = glm::length(delta);
                        if (dist < 1e-5f)
                            break;
                        if (a.radius > 0.0f && dist > a.radius)
                            break;
                        const float falloff = a.radius > 0.0f ? std::max(0.0f, 1.0f - dist / a.radius) : 1.0f;
                        const kVec3 dir = delta / dist;
                        const float sign = (a.type == kParticle::AffectorType::Attractor) ? 1.0f : -1.0f;
                        p.velocity += dir * (sign * a.strength * falloff * dt);
                        break;
                    }
                    case kParticle::AffectorType::Turbulence:
                    {
                        const float f = std::max(a.frequency, 0.0001f);
                        const float tm = emitter.age + p.age;
                        kVec3 n(std::sin(p.position.y * f + tm * 1.7f),
                                std::sin(p.position.z * f * 1.3f + tm * 2.1f),
                                std::sin(p.position.x * f * 0.9f + tm * 1.3f));
                        p.velocity += n * (a.strength * dt);
                        break;
                    }
                }
            }

            const float speedMul = sampleCurve(desc.speedOverLifetime, t, 1.0f);
            p.position += p.velocity * (dt * speedMul);
            p.rotation += p.angularVelocity * dt;

            if (desc.collideGround && p.position.y < desc.groundY)
            {
                p.position.y = desc.groundY;
                if (p.velocity.y < 0.0f)
                    p.velocity.y = -p.velocity.y * bounce;
                p.velocity.x *= (1.0f - friction);
                p.velocity.z *= (1.0f - friction);
            }

            if (desc.renderMode == kParticle::RenderMode::Trail && desc.trailSegments > 1)
            {
                for (TrailPoint &tp : p.trail)
                    tp.age += dt;
                const float maxAge = std::max(desc.trailTime, 0.01f);
                while (!p.trail.empty() && p.trail.front().age > maxAge)
                    p.trail.erase(p.trail.begin());
                p.trail.push_back({p.position, 0.0f});
                const size_t maxPoints = (size_t)std::max(desc.trailSegments, 2);
                while (p.trail.size() > maxPoints)
                    p.trail.erase(p.trail.begin());
            }
        }
    }

    void kParticleManager::update(float dt)
    {
        // Retired audio clips finish fading on miniaudio's thread; reclaim them
        // once they stop playing.
        cleanupRetiredAudio();

        if (!initialized || paused)
            return;
        if (dt <= 0.0f)
            return;
        dt = std::min(dt, 0.25f);

        float remaining = dt;
        while (remaining > 1e-5f)
        {
            const float step = std::min(remaining, 0.05f);
            for (Emitter &emitter : emitters)
            {
                if (!emitter.desc.isActive)
                    continue;
                simulateEmitter(emitter, step);
            }
            remaining -= step;
        }
    }

    // -------------------------------------------------------------------------
    // Rendering
    // -------------------------------------------------------------------------

    void kParticleManager::renderBillboards(Emitter &emitter,
                                            const kMat4 &view, const kMat4 &projection,
                                            const kVec3 &cameraRight, const kVec3 &cameraUp)
    {
        kDriver *driver = kDriver::getCurrent();
        if (!driver || emitter.particles.empty())
            return;

        const kParticle &desc = emitter.desc;
        std::vector<ParticleInstanceData> instances;
        instances.reserve(emitter.particles.size());
        const float frames = (float)std::max(1, desc.spriteColumns * desc.spriteRows);

        for (const Particle &p : emitter.particles)
        {
            const float t = glm::clamp(p.age / std::max(p.maxLife, 0.0001f), 0.0f, 1.0f);
            const float size = (desc.sizeStart + (desc.sizeEnd - desc.sizeStart) * t) *
                               sampleCurve(desc.sizeOverLifetime, t, 1.0f);
            if (size <= 0.0f)
                continue;
            const kVec4 col = sampleColor(desc.colorOverLifetime, t,
                                          desc.colorStart + (desc.colorEnd - desc.colorStart) * t);
            if (col.a <= 0.002f)
                continue;
            ParticleInstanceData id;
            id.posX = p.position.x;
            id.posY = p.position.y;
            id.posZ = p.position.z;
            id.size = size;
            id.r = col.r;
            id.g = col.g;
            id.b = col.b;
            id.a = col.a;
            id.rotation = p.rotation;
            id.frame = (desc.spriteAnimate && desc.spriteFps > 0.0f)
                       ? std::fmod(p.startFrame + p.age * desc.spriteFps, frames)
                       : p.startFrame;
            id.pad0 = 0.0f;
            id.pad1 = 0.0f;
            instances.push_back(id);
        }

        if (instances.empty())
            return;

        const size_t bytes = instances.size() * sizeof(ParticleInstanceData);
        ensureBufferSize(instanceVbo, instanceCapacity, bytes);
        driver->updateBufferSubData(instanceVbo, instances.data(), bytes, 0);

        const uint32_t tex = getEmitterTexture(emitter);
        driver->bindShaderProgram(billboardShader);
        driver->setUniformMat4(billboardShader, "uView", view);
        driver->setUniformMat4(billboardShader, "uProjection", projection);
        driver->setUniformVec3(billboardShader, "uCameraRight", cameraRight);
        driver->setUniformVec3(billboardShader, "uCameraUp", cameraUp);
        driver->setUniformInt(billboardShader, "uUseTexture", tex ? 1 : 0);
        driver->setUniformInt(billboardShader, "uSoftCircle", tex ? 0 : 1);
        driver->setUniformInt(billboardShader, "uSpriteCols", std::max(1, desc.spriteColumns));
        driver->setUniformInt(billboardShader, "uSpriteRows", std::max(1, desc.spriteRows));
        kVec4 spriteCrop(0.0f, 0.0f, 1.0f, 1.0f);
        if (desc.spriteCropEnabled)
        {
            float u0 = glm::clamp(desc.spriteCropRect.x, 0.0f, 1.0f);
            float v0 = glm::clamp(desc.spriteCropRect.y, 0.0f, 1.0f);
            float u1 = glm::clamp(desc.spriteCropRect.z, 0.0f, 1.0f);
            float v1 = glm::clamp(desc.spriteCropRect.w, 0.0f, 1.0f);
            if (u1 < u0) std::swap(u0, u1);
            if (v1 < v0) std::swap(v0, v1);
            if (u1 - u0 > 0.0001f && v1 - v0 > 0.0001f)
                spriteCrop = kVec4(u0, v0, u1, v1);
        }
        driver->setUniformVec4(billboardShader, "uSpriteCrop", spriteCrop);
        driver->setUniformInt(billboardShader, "uTexture", 0);
        if (tex)
            driver->bindTexture2D(0, tex);

        driver->drawIndexedInstanced(quadVao, 6, (int)instances.size());
    }

    void kParticleManager::renderMeshes(Emitter &emitter, const kMat4 &view, const kMat4 &projection)
    {
        kDriver *driver = kDriver::getCurrent();
        if (!driver || emitter.particles.empty())
            return;

        const kParticle &desc = emitter.desc;
        kString path = desc.meshPath;
        if (path.empty() && !desc.meshUuid.empty())
            path = kString("Library/ImportedAssets/") + desc.meshUuid + ".glb";
        MeshGeometry *geo = getMeshGeometry(path);
        if (!geo || !geo->vao || geo->indexCount <= 0)
            return;

        std::vector<MeshInstanceData> instances;
        instances.reserve(emitter.particles.size());
        for (const Particle &p : emitter.particles)
        {
            const float t = glm::clamp(p.age / std::max(p.maxLife, 0.0001f), 0.0f, 1.0f);
            const float size = (desc.sizeStart + (desc.sizeEnd - desc.sizeStart) * t) *
                               sampleCurve(desc.sizeOverLifetime, t, 1.0f);
            if (size <= 0.0f)
                continue;
            const kVec4 col = sampleColor(desc.colorOverLifetime, t,
                                          desc.colorStart + (desc.colorEnd - desc.colorStart) * t);
            if (col.a <= 0.002f)
                continue;
            const float scale = size * desc.meshScale;
            kQuat rot = glm::angleAxis(p.rotation, kVec3(0.0f, 1.0f, 0.0f));
            kMat4 model = glm::translate(kMat4(1.0f), p.position) *
                          glm::mat4_cast(rot) *
                          glm::scale(kMat4(1.0f), kVec3(scale));
            MeshInstanceData id;
            id.model = model;
            id.color = col;
            instances.push_back(id);
        }
        if (instances.empty())
            return;

        if (driver->usesRowMajorMatrixAttributes())
            for (MeshInstanceData &id : instances)
                id.model = glm::transpose(id.model);

        const size_t bytes = instances.size() * sizeof(MeshInstanceData);
        ensureBufferSize(meshInstanceVbo, meshInstanceCapacity, bytes);
        driver->updateBufferSubData(meshInstanceVbo, instances.data(), bytes, 0);

        driver->bindVertexArray(geo->vao);
        for (int row = 0; row < 4; ++row)
        {
            driver->setVertexAttribFloat(8 + row, 4, sizeof(MeshInstanceData),
                                         (size_t)row * sizeof(float) * 4);
            driver->setVertexAttribDivisor(8 + row, 1);
        }
        driver->setVertexAttribFloat(12, 4, sizeof(MeshInstanceData), sizeof(kMat4));
        driver->setVertexAttribDivisor(12, 1);

        const uint32_t tex = getEmitterTexture(emitter);
        driver->bindShaderProgram(meshShader);
        driver->setUniformMat4(meshShader, "uView", view);
        driver->setUniformMat4(meshShader, "uProjection", projection);
        driver->setUniformInt(meshShader, "uUseTexture", (tex && geo->hasUV) ? 1 : 0);
        driver->setUniformInt(meshShader, "uTexture", 0);
        if (tex)
            driver->bindTexture2D(0, tex);

        driver->drawIndexedInstanced(geo->vao, geo->indexCount, (int)instances.size());
        driver->unbindVertexArray();
    }

    void kParticleManager::renderTrails(Emitter &emitter,
                                        const kMat4 &view, const kMat4 &projection,
                                        const kVec3 &cameraRight, const kVec3 &cameraUp)
    {
        kDriver *driver = kDriver::getCurrent();
        if (!driver || emitter.particles.empty())
            return;

        const kParticle &desc = emitter.desc;
        std::vector<TrailVertex> vertices;
        const float maxAge = std::max(desc.trailTime, 0.01f);
        const float halfWidth = std::max(desc.trailWidth, 0.0001f) * 0.5f;

        for (const Particle &p : emitter.particles)
        {
            if (p.trail.size() < 2)
                continue;
            const float t = glm::clamp(p.age / std::max(p.maxLife, 0.0001f), 0.0f, 1.0f);
            const kVec4 baseColor = sampleColor(desc.colorOverLifetime, t,
                                                desc.colorStart + (desc.colorEnd - desc.colorStart) * t);
            if (baseColor.a <= 0.002f)
                continue;

            for (size_t i = 0; i + 1 < p.trail.size(); ++i)
            {
                const TrailPoint &a = p.trail[i];
                const TrailPoint &b = p.trail[i + 1];
                kVec3 dir = b.position - a.position;
                const float len = glm::length(dir);
                if (len < 1e-5f)
                    continue;
                dir /= len;

                kVec3 side = cameraRight - dir * glm::dot(cameraRight, dir);
                if (glm::length(side) < 1e-4f)
                    side = cameraUp - dir * glm::dot(cameraUp, dir);
                if (glm::length(side) < 1e-4f)
                    continue;
                side = glm::normalize(side) * halfWidth;

                const float fadeA = 1.0f - glm::clamp(a.age / maxAge, 0.0f, 1.0f);
                const float fadeB = 1.0f - glm::clamp(b.age / maxAge, 0.0f, 1.0f);
                kVec4 colA = baseColor * fadeA;
                kVec4 colB = baseColor * fadeB;
                const float uA = 1.0f - glm::clamp(a.age / maxAge, 0.0f, 1.0f);
                const float uB = 1.0f - glm::clamp(b.age / maxAge, 0.0f, 1.0f);

                const kVec3 aL = a.position - side;
                const kVec3 aR = a.position + side;
                const kVec3 bL = b.position - side;
                const kVec3 bR = b.position + side;

                vertices.push_back({aL, colA, kVec2(uA, 0.0f)});
                vertices.push_back({aR, colA, kVec2(uA, 1.0f)});
                vertices.push_back({bR, colB, kVec2(uB, 1.0f)});
                vertices.push_back({aL, colA, kVec2(uA, 0.0f)});
                vertices.push_back({bR, colB, kVec2(uB, 1.0f)});
                vertices.push_back({bL, colB, kVec2(uB, 0.0f)});
            }
        }
        if (vertices.empty())
            return;

        const size_t bytes = vertices.size() * sizeof(TrailVertex);
        ensureBufferSize(trailVbo, trailCapacity, bytes);
        driver->updateBufferSubData(trailVbo, vertices.data(), bytes, 0);

        const uint32_t tex = getEmitterTexture(emitter);
        driver->bindShaderProgram(trailShader);
        driver->setUniformMat4(trailShader, "uView", view);
        driver->setUniformMat4(trailShader, "uProjection", projection);
        driver->setUniformInt(trailShader, "uUseTexture", tex ? 1 : 0);
        driver->setUniformInt(trailShader, "uTexture", 0);
        if (tex)
            driver->bindTexture2D(0, tex);

        driver->drawArrays(trailVao, kPrimitiveType::TRIANGLES, (int)vertices.size());
    }

    void kParticleManager::render(const kMat4 &viewMatrix,
                                  const kMat4 &projectionMatrix,
                                  const kVec3 &cameraRight,
                                  const kVec3 &cameraUp)
    {
        if (!initialized)
            return;

        kDriver *driver = kDriver::getCurrent();
        if (!driver)
            return;

        size_t totalCount = 0;
        for (const Emitter &e : emitters)
            totalCount += e.particles.size();
        if (totalCount == 0)
            return;

        driver->setBlend(true);
        driver->setDepthTest(true);
        driver->setDepthWrite(false);
        driver->setCullFace(false);

        for (Emitter &emitter : emitters)
        {
            if (!emitter.desc.isActive || emitter.particles.empty())
                continue;
            if (emitter.desc.blendMode == kParticle::BlendMode::Additive)
                driver->setBlendFunc(kBlendFactor::SRC_ALPHA, kBlendFactor::ONE);
            else
                driver->setBlendFunc(kBlendFactor::SRC_ALPHA, kBlendFactor::ONE_MINUS_SRC_ALPHA);

            switch (emitter.desc.renderMode)
            {
                case kParticle::RenderMode::Billboard:
                    renderBillboards(emitter, viewMatrix, projectionMatrix, cameraRight, cameraUp);
                    break;
                case kParticle::RenderMode::Mesh:
                    renderMeshes(emitter, viewMatrix, projectionMatrix);
                    break;
                case kParticle::RenderMode::Trail:
                    renderTrails(emitter, viewMatrix, projectionMatrix, cameraRight, cameraUp);
                    break;
            }
        }

        driver->setBlend(false);
        driver->setDepthWrite(true);
        driver->setCullFace(true);
    }

} // namespace kemena
