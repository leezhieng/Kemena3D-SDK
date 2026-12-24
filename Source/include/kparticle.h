/**
 * @file kparticle.h
 * @brief Particle system component and manager.
 */

#ifndef KPARTICLE_H
#define KPARTICLE_H

#include "kexport.h"
#include "kdatatype.h"

#include <nlohmann/json.hpp>

#include <vector>
#include <string>
#include <random>
#include <unordered_map>
#include <unordered_set>

namespace kemena
{
    // Forward declarations
    class kDriver;
    class kAssetManager;
    class kMesh;
    class kAudioManager;
    class kAudio;

    // =========================================================================
    // kParticle — Editor/runtime descriptor for a particle emitter
    // =========================================================================

    /**
     * @brief Data descriptor for a single particle emitter attached to a scene object.
     *
     * Store instances in kObject via addParticle() / removeParticle().
     * At game-start the runtime reads these descriptors and spawns live emitters.
     *
     * A descriptor controls emission timing (start/end/loop, pre-warm, pre-emit
     * and bursts), the emission shape, simulation space (world or local),
     * modules/curves, physics, affectors and the render style (billboard with
     * optional spritesheet, instanced mesh, or ribbon trail).
     */
    struct KEMENA3D_API kParticle
    {
        kString uuid;                         ///< Unique identifier for this particle system.
        kString name     = "Particle System"; ///< Human-readable display name.
        bool    isActive = true;              ///< Whether this system emits/simulates particles.
        bool    looping  = true;              ///< Whether emission restarts after one cycle.
        float   duration = 0.0f;              ///< Cycle length in seconds (0 = no cycle / continuous).

        // ---- Emission timing -------------------------------------------------
        float startTime = 0.0f; ///< Seconds into the cycle when emission starts.
        float endTime   = 0.0f; ///< Seconds into the cycle when emission stops (used when !forever).
        bool  forever   = true; ///< Emit indefinitely (ignores endTime / cycle end for emission).
        float prewarm   = 0.0f; ///< Seconds simulated at startup so the system starts pre-loaded.
        int   preEmitCount = 0; ///< Particles spawned instantly when the emitter starts.
        struct Burst
        {
            float time  = 0.0f; ///< Seconds into the cycle.
            int   count = 1;    ///< Particles spawned at once.
        };
        std::vector<Burst> bursts; ///< One-shot bursts fired once per cycle.

        // ---- Emission --------------------------------------------------------
        int   maxParticles  = 100;      ///< Maximum number of live particles at once.
        float emissionRate  = 10.0f;    ///< Particles spawned per second.
        float lifetime      = 2.0f;     ///< Each particle's lifespan in seconds.
        float lifetimeVar   = 0.0f;     ///< Random +/- lifetime variance in seconds.
        float gravityScale  = 1.0f;     ///< Multiplier applied to world gravity acting on particles.

        // ---- Velocity --------------------------------------------------------
        kVec3 startVelocity    = kVec3(0.0f, 1.0f, 0.0f); ///< Base initial velocity direction/magnitude.
        float startSpeed       = 1.0f;                     ///< Scalar speed applied to the start velocity.
        float speedVar         = 0.0f;                     ///< Random +/- speed multiplier (0.1 = +/-10%).
        kVec3 velocityVariance = kVec3(0.1f, 0.1f, 0.1f);  ///< Per-axis random spread added to start velocity.

        // ---- Visual ----------------------------------------------------------
        kVec4 colorStart = kVec4(1.0f, 1.0f, 1.0f, 1.0f); ///< Particle color (RGBA) at birth.
        kVec4 colorEnd   = kVec4(1.0f, 1.0f, 1.0f, 0.0f); ///< Particle color (RGBA) at death.
        float sizeStart  = 0.1f;                           ///< Particle size at birth.
        float sizeEnd    = 0.0f;                           ///< Particle size at death.
        float startRotation = 0.0f;                        ///< Initial billboard/particle rotation (degrees).
        float rotationVar   = 0.0f;                        ///< Random +/- initial rotation (degrees).
        float angularVelocity = 0.0f;                      ///< Rotation speed (degrees/second).
        float angularVelocityVar = 0.0f;                   ///< Random +/- rotation speed (degrees/second).

        // ---- Emission shape --------------------------------------------------
        enum EmissionShape
        {
            SHAPE_POINT,        ///< Emit from a single point.
            SHAPE_SPHERE,       ///< Emit from within a sphere volume/surface.
            SHAPE_CONE,         ///< Emit from within a cone volume.
            SHAPE_BOX,          ///< Emit from within a box volume/surface.
            SHAPE_HEMISPHERE,   ///< Emit from the upper half of a sphere.
            SHAPE_CIRCLE,       ///< Emit from a disc in the XZ plane.
            SHAPE_RING,         ///< Emit from a ring in the XZ plane.
            SHAPE_LINE,         ///< Emit from a line segment along X.
            SHAPE_CYLINDER      ///< Emit from a cylinder around Y.
        };
        EmissionShape emissionShape = SHAPE_POINT; ///< Shape of the emission volume.
        kVec3 shapeSize = kVec3(0.5f, 0.5f, 0.5f); ///< Radius / half-extents / height of the shape.
        bool  shapeSurface = false;                ///< Emit from the shape surface instead of its volume.

        // ---- Simulation ------------------------------------------------------
        bool localSpace = false; ///< true = particles follow the emitter's transform; false = world space.

        // ---- Physics ---------------------------------------------------------
        bool  physicsEnabled = false; ///< Enable gravity/drag/ground collision handling.
        float physicsMass    = 0.1f;  ///< Particle mass (reserved for force-based affectors).
        float physicsDrag    = 0.0f;  ///< Linear drag (1/s) applied to velocity.
        bool  collideGround  = false; ///< Collide with a horizontal ground plane.
        float groundY        = 0.0f;  ///< World-space Y of the collision plane.
        float bounce         = 0.5f;  ///< Velocity retained after a ground collision (0..1).
        float friction       = 0.2f;  ///< Horizontal velocity removed on ground collision (0..1).

        // ---- Affectors -------------------------------------------------------
        enum class AffectorType
        {
            Gravity,    ///< Constant acceleration in vector direction.
            Drag,       ///< Velocity damping (strength = damping per second).
            Wind,       ///< Constant acceleration in vector direction.
            Vortex,     ///< Swirl around the emitter's local Y axis (or vector axis).
            Attractor,  ///< Pull toward vector position.
            Repulsor,   ///< Push away from vector position.
            Turbulence  ///< Smooth pseudo-random acceleration.
        };
        struct Affector
        {
            bool         enabled  = true;
            AffectorType type     = AffectorType::Gravity;
            float        strength = 1.0f;
            kVec3        vector   = kVec3(0.0f, -9.81f, 0.0f); ///< Direction / position / axis depending on type.
            float        radius   = 2.0f;                      ///< Influence radius (Attractor/Repulsor/Vortex).
            float        frequency = 1.0f;                     ///< Turbulence frequency.
        };
        std::vector<Affector> affectors; ///< Field affectors applied every simulation step.

        // ---- Curves over lifetime (normalised 0..1) --------------------------
        struct CurveKey
        {
            float time  = 0.0f;
            float value = 1.0f;
        };
        struct ColorKey
        {
            float time  = 0.0f;
            kVec4 value = kVec4(1.0f, 1.0f, 1.0f, 1.0f);
        };
        std::vector<CurveKey>  sizeOverLifetime;  ///< Multiplier on the start/end size curve.
        std::vector<CurveKey>  speedOverLifetime; ///< Multiplier on movement speed.
        std::vector<ColorKey>  colorOverLifetime; ///< Overrides start/end colour when present.

        // ---- Rendering -------------------------------------------------------
        enum class RenderMode
        {
            Billboard, ///< Camera-facing quad (texture / soft circle).
            Mesh,      ///< Instanced mesh geometry.
            Trail      ///< Ribbon trail following each particle.
        };
        enum class BlendMode
        {
            Alpha,    ///< Standard alpha blending.
            Additive  ///< Additive blending.
        };
        RenderMode renderMode = RenderMode::Billboard;
        BlendMode  blendMode  = BlendMode::Alpha;
        kString texturePath;         ///< Sprite/sheet texture path (billboard and trail).
        int     spriteColumns = 1;   ///< Spritesheet columns.
        int     spriteRows    = 1;   ///< Spritesheet rows.
        float   spriteFps     = 0.0f;///< Frames per second (0 = static frame).
        bool    spriteAnimate = true;///< Advance frames over particle age.
        bool    spriteRandomFrame = true; ///< Start at a random frame.
        bool    spriteCropEnabled = false; ///< Use spriteCropRect instead of the whole texture.
        kVec4   spriteCropRect = kVec4(0.0f, 0.0f, 1.0f, 1.0f); ///< Normalized (u0, v0, u1, v1) sprite-sheet region.

        kString meshUuid;            ///< Mesh asset UUID (mesh particle mode).
        kString meshPath;            ///< Resolved mesh file path (preferred at runtime).
        kString materialUuid;        ///< Optional material UUID.
        float   meshScale = 1.0f;    ///< Uniform mesh scale multiplier.

        float trailWidth   = 0.05f;  ///< Trail ribbon width (world units).
        float trailTime    = 0.3f;   ///< Trail length in seconds.
        int   trailSegments = 8;     ///< Maximum trail sample count.

        // ---- Audio -----------------------------------------------------------
        kString audioUuid;           ///< Audio asset UUID (editor authoring).
        kString audioFile;           ///< Resolved audio file played when the emitter starts.
        float   audioVolume  = 1.0f; ///< Sound effect volume (0 = silent, 1 = full).
        bool    audioLoop    = false;///< Loop the sound effect while the emitter runs.
        float   audioFadeIn  = 0.0f; ///< Fade-in duration in seconds on start.
        float   audioFadeOut = 0.0f; ///< Fade-out duration in seconds on stop.

        // ---- Serialisation ---------------------------------------------------
        nlohmann::json toJson() const;
        void fromJson(const nlohmann::json &j);
    };

    /**
     * @brief Sets a project root used to resolve relative particle texture/mesh paths.
     *
     * The editor calls this when a project opens. The standalone runtime leaves it
     * unset and relies on kFileSystem's data root instead.
     */
    KEMENA3D_API void setParticleAssetBasePath(const kString &root);

    // =========================================================================
    // kParticleManager — Runtime particle simulation and rendering
    // =========================================================================

    /**
     * @brief Manages active particle emitters at runtime.
     *
     * Create one per world. Register particle descriptors with addEmitter() at
     * game-start, then call update() every frame to advance simulation, and
     * render() to draw all live particles.
     */
    class KEMENA3D_API kParticleManager
    {
    public:
        /** @brief Constructs an empty particle manager. */
        kParticleManager();

        /** @brief Destroys the manager and all GPU resources. */
        ~kParticleManager();

        // --- Lifecycle --------------------------------------------------------

        /** @brief Initialises GPU resources (shaders, buffers). @return true on success. */
        bool init();

        /** @brief Releases all GPU resources held by the manager. */
        void destroy();

        /** @brief Advances all active emitters by @p dt seconds. */
        void update(float dt);

        /** @brief Renders all live particles (billboards, meshes and trails). */
        void render(const kMat4 &viewMatrix,
                    const kMat4 &projectionMatrix,
                    const kVec3 &cameraRight,
                    const kVec3 &cameraUp);

        // --- Asset helpers ----------------------------------------------------
        /** @brief Asset manager used to load mesh particles (may be null). */
        void setAssetManager(kAssetManager *manager);
        /** @brief Optional project root used to resolve relative texture/mesh paths. */
        void setAssetBasePath(const kString &path);

        /**
         * @brief Audio manager used to play emitter sound effects (may be null).
         *
         * The manager is borrowed, not owned.  Set this before addEmitter() for
         * particle audio to play.
         */
        void setAudioManager(kAudioManager *manager);

        // --- Emitter registration ---------------------------------------------
        void addEmitter(const kParticle &particle, const kVec3 &worldPosition);
        void addEmitter(const kParticle &particle,
                        const kVec3 &worldPosition,
                        const kQuat &worldRotation,
                        const kVec3 &worldScale = kVec3(1.0f),
                        bool emitting = true);
        void removeEmitter(const kString &uuid);
        void clear();

        void setEmitterPosition(const kString &uuid, const kVec3 &worldPosition);
        void setEmitterTransform(const kString &uuid,
                                 const kVec3 &worldPosition,
                                 const kQuat &worldRotation,
                                 const kVec3 &worldScale = kVec3(1.0f));

        /**
         * @brief Enables or disables new particle spawning for one emitter.
         *
         * Disabling stops emission rate, bursts and pre-emit, but particles
         * already alive keep simulating and rendering until their lifetime
         * ends. Used to honour a scene object's Active flag: an inactive
         * object stops spawning while its live particles finish.
         */
        void setEmitterEmitting(const kString &uuid, bool emitting);

        /** @brief True while the emitter is allowed to spawn new particles. */
        bool isEmitterEmitting(const kString &uuid) const;

        /** @brief True when a descriptor with @p uuid is already registered. */
        bool hasEmitter(const kString &uuid) const;

        /**
         * @brief Refreshes a registered emitter's descriptor from its live one.
         *
         * Emitters store a copy of the kParticle descriptor at registration, so
         * without this the runtime would keep the values captured at start-up.
         * Called every frame with the owning object's descriptor so animated or
         * scripted parameters (IsActive, emission rate, lifetime, size, ...)
         * take effect while the emitter is already running.
         */
        void syncEmitterDesc(const kString &uuid, const kParticle &particle);

        /**
         * @brief Removes every registered emitter whose uuid is not in @p keepUuids.
         *
         * Called by the world once per frame with the uuids of the descriptors
         * that still exist on scene objects, so emitters belonging to removed or
         * replaced descriptors (saved .particle reload, deleted object, cleared
         * particle list) stop simulating instead of lingering as ghost effects.
         */
        void pruneEmitters(const std::unordered_set<kString> &keepUuids);

        /** @brief Simulates every emitter from scratch (pre-warm included). */
        void restart();
        /** @brief Pauses/resumes simulation time and any emitter audio. */
        void setPaused(bool paused);
        bool isPaused() const { return paused; }

        int getLiveParticleCount() const;
        int getEmitterCount() const;
        bool isInitialized() const { return initialized; }

    private:
        struct TrailPoint
        {
            kVec3 position;
            float age = 0.0f;
        };

        /** @brief A single live particle on the CPU side. */
        struct Particle
        {
            kVec3 position;
            kVec3 velocity;
            float life;          ///< Remaining lifetime in seconds.
            float maxLife;
            float age = 0.0f;    ///< Elapsed lifetime (for spritesheets).
            float initialSpeed = 0.0f;
            float rotation = 0.0f;      ///< Current rotation (radians).
            float angularVelocity = 0.0f; ///< Current angular velocity (radians/s).
            float startFrame = 0.0f;    ///< Spritesheet starting frame.
            std::vector<TrailPoint> trail; ///< Recent world positions for trail mode.
        };

        /** @brief Per-instance billboard data uploaded to the GPU each frame. */
        struct ParticleInstanceData
        {
            float posX, posY, posZ; ///< World-space position.
            float size;             ///< Current size.
            float r, g, b, a;       ///< Current colour.
            float rotation;         ///< Billboard rotation (radians).
            float frame;            ///< Spritesheet frame index.
            float pad0, pad1;       ///< Keep 16-byte alignment.
        };

        struct MeshInstanceData
        {
            kMat4 model;
            kVec4 color;
        };

        struct TrailVertex
        {
            kVec3 position;
            kVec4 color;
            kVec2 uv;
        };

        /** @brief Cached mesh geometry (copied CPU buffers, own GPU buffers). */
        struct MeshGeometry
        {
            uint32_t vao = 0;
            uint32_t vbo = 0;
            uint32_t uvVbo = 0;
            uint32_t ebo = 0;
            int indexCount = 0;
            int vertexCount = 0;
            bool hasUV = false;
        };

        /** @brief Internal runtime emitter tracking one kParticle descriptor. */
        struct Emitter
        {
            kParticle desc;
            kVec3     worldPosition;
            kQuat     worldRotation = kQuat(1.0f, 0.0f, 0.0f, 0.0f);
            kVec3     worldScale    = kVec3(1.0f);
            kMat4     worldMatrix   = kMat4(1.0f);
            kMat4     lastWorldMatrix = kMat4(1.0f);
            float     emissionAccum = 0.0f;
            float     age = 0.0f;              ///< Seconds since this emitter's cycle started.
            bool      emitting = true;         ///< False = stop spawning, let live particles expire.
            bool      started = false;
            bool      prewarmDone = false;
            bool      finished = false;
            std::vector<bool> burstFired;
            std::vector<Particle> particles;
            std::mt19937 rng;
            std::uniform_real_distribution<float> dist01;
            kString loadedTexturePath;
            uint32_t textureId = 0;
            bool meshLoaded = false;
            kString meshGeometryKey;

            // Audio triggered when this emitter starts a cycle.
            kAudio *audioClip = nullptr;
        };

        // --- Simulation helpers
        void spawnParticle(Emitter &emitter, int count = 1);
        void simulateEmitter(Emitter &emitter, float dt);
        void applySpawnShape(Emitter &emitter, Particle &p) const;
        float sampleCurve(const std::vector<kParticle::CurveKey> &curve, float t, float fallback) const;
        kVec4 sampleColor(const std::vector<kParticle::ColorKey> &curve, float t, kVec4 fallback) const;

        // --- Emitter audio helpers
        void startEmitterAudio(Emitter &emitter);
        void stopEmitterAudio(Emitter &emitter, bool fade);
        void cleanupRetiredAudio();
        void releaseAllAudio();

        // --- Rendering helpers
        void renderBillboards(Emitter &emitter,
                              const kMat4 &view, const kMat4 &projection,
                              const kVec3 &cameraRight, const kVec3 &cameraUp);
        void renderMeshes(Emitter &emitter, const kMat4 &view, const kMat4 &projection);
        void renderTrails(Emitter &emitter, const kMat4 &view, const kMat4 &projection,
                          const kVec3 &cameraRight, const kVec3 &cameraUp);
        uint32_t getEmitterTexture(Emitter &emitter);
        uint32_t loadTextureFile(const kString &path);
        kString resolveAssetPath(const kString &path) const;
        MeshGeometry *getMeshGeometry(const kString &path);
        void ensureBufferSize(uint32_t buffer, size_t &capacity, size_t bytes);

        // --- GPU resources
        bool initialized = false;
        bool paused = false;
        kAssetManager *assetManager = nullptr;
        kAudioManager *audioManager  = nullptr;
        std::vector<kAudio *> retiredAudio; ///< Clips fading out (reclaimed later).
        kString assetBasePath;

        uint32_t billboardShader = 0;
        uint32_t quadVao = 0, quadVbo = 0, quadEbo = 0, instanceVbo = 0;
        size_t instanceCapacity = 0;
        uint32_t meshShader = 0;
        uint32_t meshInstanceVbo = 0;
        size_t meshInstanceCapacity = 0;
        uint32_t trailShader = 0;
        uint32_t trailVao = 0, trailVbo = 0;
        size_t trailCapacity = 0;

        std::unordered_map<std::string, uint32_t> textureCache;
        std::unordered_map<std::string, MeshGeometry> meshCache;
        std::vector<kMesh *> loadedMeshes; ///< Not owned; kept for lifetime clarity.

        std::vector<Emitter> emitters;
    };

} // namespace kemena

#endif // KPARTICLE_H
