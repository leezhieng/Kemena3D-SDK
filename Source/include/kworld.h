/**
 * @file kworld.h
 * @brief Top-level container holding scenes and cameras.
 */

#ifndef KWORLD_H
#define KWORLD_H

#include <string>
#include <iostream>
#include <vector>
#include <thread>
#include <mutex>

#include "kdatatype.h"
#include "kassetmanager.h"
#include "kscene.h"
#include "kcamera.h"
#include "kscriptmanager.h"
#include "kparticle.h"

// Export macro
#ifdef _WIN32
#ifdef KEMENA3D_STATIC
#define KEMENA3D_API
#elif defined(KEMENA3D_EXPORTS)
#define KEMENA3D_API __declspec(dllexport)
#else
#define KEMENA3D_API __declspec(dllimport)
#endif
#else
#define KEMENA3D_API
#endif

namespace kemena
{
    class kScene;
    class kPhysicsManager;
    class kInputManager;
    class kAudioManager;

    /**
     * @brief Root container for the entire simulation environment.
     *
     * A kWorld owns one or more kScene instances and a camera list.
     * The renderer iterates over active scenes and draws them through the
     * main camera returned by getMainCamera().
     *
     * Typical setup:
     * @code
     *   kWorld world;
     *   world.setAssetManager(&assetMgr);
     *   kScene *scene = world.createScene("Main");
     *   kCamera *cam  = world.addCamera(kVec3(0,0,5));
     *   world.setMainCamera(cam);
     * @endcode
     */
    class KEMENA3D_API kWorld
    {
    public:
        /**
         * @brief Replaces the ordered list of named physics layers.
         *
         * Serialized with the world so the standalone runtime can restore the
         * layer configuration and enforce same-layer-only collision.
         *
         * @param names Layer names; "Default" is always kept at index 0.
         */
        void setPhysicsLayers(const std::vector<std::string> &names);

        /** @brief Returns the ordered list of named physics layers. */
        std::vector<std::string> getPhysicsLayers() const;

        /** @brief Constructs an empty world and creates its script manager. */
        kWorld();

        /** @brief Destroys the world, releasing owned scenes, cameras, and managers. */
        virtual ~kWorld();

        /**
         * @brief Returns the UUID of this world.
         * @return UUID v4 kString.
         */
        kString getUuid();

        /**
         * @brief Sets the UUID of this world.
         * @param newUuid UUID v4 kString.
         */
        void setUuid(kString newUuid);

        /**
         * @brief Creates a new scene and registers it in this world.
         * @param sceneName Human-readable name for the scene.
         * @param sceneUuid Optional UUID; auto-generated if empty.
         * @return Pointer to the newly created kScene.
         */
        kScene *createScene(kString sceneName, kString sceneUuid = "");

        /**
         * @brief Registers an existing scene in this world.
         * @param scene     Pre-constructed scene to add.
         * @param sceneUuid Optional UUID override.
         */
        void addScene(kScene *scene, kString sceneUuid = "");

        /**
         * @brief Creates and registers a camera in this world.
         * @param position   World-space initial position.
         * @param lookAt     Initial look-at target (for locked cameras).
         * @param type       Camera mode (free or locked).
         * @param objectUuid Optional UUID for the camera node.
         * @return Pointer to the newly created kCamera.
         */
        kCamera *addCamera(kVec3 position = kVec3(0.0f, 0.0f, 0.0f), kVec3 lookAt = kVec3(0.0f, 0.0f, 0.0f), kCameraType type = kCameraType::CAMERA_TYPE_FREE, kString objectUuid = "");

        /**
         * @brief Registers an existing camera in this world.
         * @param camera     Pre-constructed camera to add.
         * @param objectUuid Optional UUID override.
         */
        void addCamera(kCamera *camera, kString objectUuid = "");

        /**
         * @brief Returns the camera used by the renderer for the main view.
         * @return Pointer to the main camera, or nullptr if not set.
         */
        kCamera *getMainCamera();

        /**
         * @brief Sets the main camera used by the renderer.
         * @param camera Pointer to the desired camera.
         */
        void setMainCamera(kCamera *camera);

        /**
         * @brief Assigns the asset manager used by scenes in this world.
         * @param manager Asset manager instance; must outlive the world.
         */
        void setAssetManager(kAssetManager *manager);

        /**
         * @brief Returns the asset manager.
         * @return Pointer to the asset manager, or nullptr if not set.
         */
        kAssetManager *getAssetManager();

        /**
         * @brief Assigns the named input manager used by scripts (getAction/getAxis).
         *
         * The pointer is forwarded to this world's script manager so AngelScript
         * and logic-graph scripts can query named input. The input manager must
         * outlive the world (it is not owned here).
         *
         * @param manager Input manager instance, or nullptr to disable input queries.
         */
        void setInputManager(kInputManager *manager);

        /**
         * @brief Returns the named input manager assigned to this world.
         * @return Pointer to the input manager, or nullptr if not set.
         */
        kInputManager *getInputManager();

        /**
         * @brief Assigns a borrowed audio manager used by particles, scripts
         *        and the cinematic player.
         *
         * The editor hands its game audio manager to the world during Play so
         * everything shares one audio device.  The pointer is not owned.
         *
         * @param manager Audio manager instance, or nullptr to detach.
         */
        void setAudioManager(kAudioManager *manager);

        /**
         * @brief Returns this world's audio manager, creating a private one on
         *        first use when no borrowed manager was assigned.
         */
        kAudioManager *getAudioManager();

        /**
         * @brief Removes a camera from this world's camera list.
         * @param camera Camera to remove.
         */
        void removeCamera(kCamera *camera);

        /**
         * @brief Removes a scene from this world's scene list.
         * @param scene Scene to remove.
         */
        void removeScene(kScene *scene);

        /**
         * @brief Returns all scenes registered in this world.
         * @return Copy of the internal scene vector.
         */
        std::vector<kScene *> getScenes();

        /**
         * @brief Returns all cameras registered in this world.
         * @return Copy of the internal camera vector.
         */
        std::vector<kCamera *> getCameras();

        /**
         * @brief Returns every object across all active scenes as a flat list.
         *
         * Editor-side convenience (e.g. the Inspector's object-reference picker);
         * runtime code uses the private collectAllObjects() helper directly.
         * @return All objects in every active scene.
         */
        std::vector<kObject *> getAllObjects();

        // --- Scripting -------------------------------------------------------

        /**
         * @brief Returns the world's AngelScript manager.
         *
         * Created automatically with the world; used to register script assets,
         * compile bytecode, and dispatch lifecycle events.
         */
        kScriptManager *getScriptManager();

        /**
         * @brief Starts script execution across every active scene.
         *
         * Builds a private module instance for each active script component
         * (preferring compiled bytecode), then dispatches Awake() to all
         * instances followed by Start(). Call once when gameplay begins.
         */
        void startScripts();

        /**
         * @brief Stops script execution: dispatches OnDestroy() and releases
         *        every script instance. Call when gameplay ends.
         */
        void stopScripts();

        /**
         * @brief Dispatches Update() then LateUpdate() to all running scripts.
         * @param deltaTime Seconds since the last frame.
         */
        void updateScripts(float deltaTime);

        /**
         * @brief Advances per-camera presentation effects (fade / shake).
         *
         * Calls kCamera::update() on every camera registered in the world so
         * fadeIn()/fadeOut()/shake() transitions advance for the rendered
         * camera. updateScripts() calls this automatically; call it directly
         * from a custom game loop that does not dispatch scripts.
         *
         * @param deltaTime Seconds since the last frame.
         */
        void updateCameraEffects(float deltaTime);

        /**
         * @brief Dispatches FixedUpdate() to all running scripts.
         * @param fixedDeltaTime Seconds of the fixed (physics) step.
         */
        void fixedUpdateScripts(float fixedDeltaTime);

        /**
         * @brief Dispatches physics collision/trigger events to running scripts.
         *
         * Reads the contact events captured by @p pm during its most recent
         * update() and fires OnCollision* / OnTrigger* on the script components
         * of every object that owns one of the participating bodies/characters.
         *
         * @param pm        Physics manager whose events are consumed.
         * @param bodyNodes Scene nodes with live rigid bodies owned by @p pm.
         * @param charNodes Scene nodes with live characters owned by @p pm.
         */
        void dispatchPhysicsContactEvents(kPhysicsManager *pm,
                                          const std::vector<kObject *> &bodyNodes,
                                          const std::vector<kObject *> &charNodes);

        /** @brief Returns true between startScripts() and stopScripts(). */
        bool getScriptsRunning() const { return scriptsRunning; }

        // --- Physics lifecycle (standalone runtime) -------------------------

        /**
         * @brief Spawns physics bodies and character controllers from every
         *        object's editor-authored descriptor, seeded at its current
         *        world transform. Call once when gameplay begins.
         *
         * The editor drives physics itself; this is for a built game running
         * the world directly.
         */
        void startPhysics();

        /** @brief Steps the simulation and syncs transforms back into nodes. */
        void updatePhysics(float deltaTime);

        /** @brief Destroys all bodies/characters and shuts the simulation down. */
        void stopPhysics();

        /** @brief Returns true between startPhysics() and stopPhysics(). */
        bool getPhysicsRunning() const { return physicsRunning; }

        // --- Particle system lifecycle (standalone runtime) ------------------

        /**
         * @brief Returns the particle manager owned by this world.
         *
         * Created automatically; call init() on it after a driver is current
         * before calling startParticles().
         */
        kParticleManager *getParticleManager();

        /**
         * @brief Registers every particle descriptor from scene objects with
         *        the particle manager and begins simulation. Call once when
         *        gameplay begins, after the particle manager is initialised.
         */
        void startParticles();

        /** @brief Steps the particle simulation by @p deltaTime seconds. */
        void updateParticles(float deltaTime);

        /** @brief Stops simulation and clears all live particles. */
        void stopParticles();

        /** @brief Returns true between startParticles() and stopParticles(). */
        bool getParticlesRunning() const { return particlesRunning; }

        /**
         * @brief Serialises the world to JSON.
         * @param startScene Index of the first scene to include (default 0).
         * @return JSON object with UUID, scenes, and cameras.
         */
        virtual json serialize(int startScene = 0);

        /**
         * @brief Restores the world from a JSON object.
         * @param data JSON produced by serialize().
         */
        virtual void deserialize(json data);

        /**
         * @brief Loads a world from a serialized @c scene.world file, standalone.
         *
         * Reconstructs every scene and object (meshes, lights, cameras, empties)
         * with their transforms and components (physics, character, navigation,
         * scripts), resolving mesh references and script bytecode relative to the
         * file's folder. Designed for a built game running without the editor.
         *
         * Requires setAssetManager() to have been called first. Picks the first
         * camera found as the main camera.
         *
         * @param path Path to @c scene.world; asset data is resolved relative to
         *             its parent folder (Library/ImportedAssets, Library/Scripts).
         * @return true on success.
         */
        bool loadFromFile(const kString &path);

        // --- World identity --------------------------------------------------

        /** @brief Returns the world's display name (world file stem; "" when unnamed). */
        kString getName() const { return name; }

        /** @brief Sets the world's display name. */
        void setName(const kString &newName) { name = newName; }

        /**
         * @brief Returns the scene scripts should treat as "the current scene".
         *
         * The first active scene, or the first registered scene when none is
         * active. nullptr when the world has no scenes.
         */
        kScene *getActiveScene();

        // --- Runtime world operations (logic graph / AngelScript) ------------

        /** @brief How an asynchronous world open treats the current contents. */
        enum class kWorldOpenMode
        {
            Replace = 0, ///< Unload the current scenes and replace them with the file's scenes.
            Merge,       ///< Keep the current scenes and append the file's scenes as new scenes.
        };

        /** @brief Scene-changing operations a script can queue for the next frame. */
        enum class kWorldOp
        {
            None = 0,
            OpenReplace, ///< Full world replace from a .world file.
            OpenMerge,   ///< Append a .world file's scenes to this world.
            ClearWorld,  ///< Remove every object from every scene (scene containers stay).
            ClearScene,  ///< Remove every object from the active scene.
        };

        /**
         * @brief Queues an asynchronous load of a .world file.
         *
         * Safe to call from a running script: the current world is not touched
         * yet. On the next frame boundary updateWorldLoad() suspends the
         * simulation, streams the file in (JSON parsing on a worker thread,
         * scene/object creation budgeted per frame) and resumes the simulation.
         * Poll getWorldLoadProgress() (0..1, 1 = finished) / isWorldLoading().
         *
         * @param path Path to the .world file (disk path, or VFS path when packaged).
         * @param mode Replace or Merge.
         * @return false when @p path is empty or an operation is already pending/running.
         */
        bool openWorldAsync(const kString &path, kWorldOpenMode mode);

        /** @brief Queues removal of every object from every scene (scenes stay alive). */
        void requestClearWorld();

        /** @brief Queues removal of every object from the active scene. */
        void requestClearScene();

        /** @brief True while an asynchronous world load is streaming in. */
        bool isWorldLoading() const { return worldLoadActive; }

        /** @brief Progress of the current/last async load, 0..1 (1 when idle/finished). */
        float getWorldLoadProgress() const { return worldLoadProgress; }

        /** @brief True when the last async load failed (see getWorldLoadError()). */
        bool hasWorldLoadFailed() const { return worldLoadFailed; }

        /** @brief Reason for the last failed async load ("" when none). */
        kString getWorldLoadError() const { return worldLoadError; }

        /**
         * @brief Advances queued world operations and any active async load.
         *
         * Called from updateScripts() every frame before lifecycle dispatch, so
         * ordinary hosts need not call it. Hosts that drive scripts themselves
         * (the editor's play loop) may also call it directly.
         */
        void updateWorldLoad();

        /** @brief True while a script-queued world op is waiting to be processed. */
        bool hasPendingWorldOp() const { return pendingOp != kWorldOp::None; }

        /** @brief Returns the queued world op without consuming it. */
        kWorldOp getPendingWorldOp() const { return pendingOp; }

        /** @brief Returns the path carried by the queued op (open ops only). */
        kString getPendingWorldOpPath() const { return pendingOpPath; }

        /**
         * @brief Consumes the queued world op so a host can handle it itself.
         *
         * The editor takes open/clear requests this way instead of letting the
         * world mutate the scene graph behind the editor's back.
         *
         * @param outPath Receives the path for OpenReplace/OpenMerge ops.
         * @return The consumed op (None when nothing was queued).
         */
        kWorldOp takePendingWorldOp(kString &outPath);

        /**
         * @brief Enables/disables automatic processing of script-queued world ops.
         *
         * Defaults to true: updateWorldLoad() consumes queued ops (and starts the
         * async load) on the next frame boundary. The editor turns this off and
         * takes the queued ops itself via takePendingWorldOp(), routing them
         * through its own safe world/selection handling.
         */
        void setAutoProcessWorldOps(bool enabled) { autoProcessWorldOps = enabled; }

    protected:
    private:
        /// Collects every object across all active scenes into a flat list.
        std::vector<kObject *> collectAllObjects();
        /// Ensures the component's script asset is registered; returns its UUID.
        kString resolveScriptAsset(kScript &component);

        // --- Async world loading / queued world-op state ---------------------
        kString name; ///< Display name (world file stem).
        kWorldOp pendingOp = kWorldOp::None; ///< Script-queued op awaiting a frame boundary.
        kString  pendingOpPath;              ///< Path for queued open ops.
        bool     autoProcessWorldOps = true; ///< False when a host (editor) handles ops itself.

        bool     worldLoadActive = false;    ///< True while an async load is streaming in.
        int      worldLoadPhase = 0;         ///< Load state machine phase (0 = idle).
        float    worldLoadProgress = 1.0f;   ///< 0..1 (1 = idle/finished).
        bool     worldLoadFailed = false;    ///< True when the last load failed.
        kString  worldLoadError;             ///< Failure reason for the last load.
        kWorldOpenMode worldLoadMode = kWorldOpenMode::Replace;
        kString  worldLoadPath;              ///< File being loaded.
        kString  worldLoadDataRoot;          ///< Folder assets in the file are relative to.

        std::thread worldLoadParseThread;    ///< Worker thread that parses the JSON.
        std::mutex  worldLoadParseMutex;     ///< Guards the fields below.
        bool        worldLoadParseDone = false;
        kString     worldLoadParseError;
        json        worldLoadData;

        std::vector<kScene *> worldLoadOldScenes; ///< Scenes removed by a Replace load.
        size_t worldLoadOldSceneIndex = 0;
        std::vector<kScene *> worldLoadNewScenes; ///< Scenes created by the running load.
        size_t worldLoadSceneIndex = 0;
        size_t worldLoadObjectIndex = 0;
        size_t worldLoadTotalObjects = 0;
        size_t worldLoadLoadedObjects = 0;
        bool   worldLoadResumeScripts = false;
        bool   worldLoadResumePhysics = false;
        bool   worldLoadResumeParticles = false;

        /// Starts the async parse of @p path for the current load mode.
        void beginWorldLoad(const kString &path);
        /// Suspends script/physics/particle simulation before a scene change.
        void suspendSimulationForSceneChange();
        /// Restarts the simulation suspended by suspendSimulationForSceneChange().
        void resumeSimulationAfterSceneChange();
        /// Fails the active load with @p message and resumes the simulation.
        void failWorldLoad(const kString &message);

        kAssetManager *assetManager = nullptr; ///< Asset loader reference.
        kInputManager *inputManager = nullptr; ///< Named input manager (borrowed, not owned).
        kAudioManager *audioManager  = nullptr; ///< Audio manager used by particles/scripts/cinematics.
        bool           ownsAudioManager = false; ///< True when audioManager was created by this world.

        std::vector<kScene *>  scenes;  ///< Registered scenes.
        std::vector<kCamera *> cameras; ///< Registered cameras.

        kCamera *mainCamera = nullptr; ///< Active render camera.

        kScriptManager *scriptManager  = nullptr; ///< AngelScript manager (world-owned).
        bool            scriptsRunning = false;   ///< True while scripts are executing.

        kPhysicsManager       *physicsManager  = nullptr; ///< Physics world (runtime-owned).
        bool                   physicsRunning  = false;   ///< True while physics is stepping.
        std::vector<kObject *> physicsBodies;             ///< Nodes with a live rigid body.
        std::vector<kObject *> characterBodies;           ///< Nodes with a live character.
        std::vector<std::string> physicsLayers{ "Default" }; ///< Named physics layers (serialized with the world).

        kParticleManager *particleManager  = nullptr; ///< Particle system manager (world-owned).
        bool              particlesRunning = false;   ///< True while particles are simulating.

        kString uuid; ///< World UUID.
    };
}

#endif // KWORLD_H
