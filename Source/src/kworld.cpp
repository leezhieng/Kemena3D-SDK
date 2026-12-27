#include "kworld.h"
#include "kscriptbindings.h"
#include "kscriptgraph.h"
#include "kphysicsmanager.h"
#include "kaudiomanager.h"
#include "kmesh.h"
#include "klight.h"
#include "kcamera.h"
#include "kfilesystem.h"
#include "kdecal.h"
#include "kspline.h"
#include "kcursor.h"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <filesystem>
#include <cstdio>
#include <chrono>

#include <glm/gtc/quaternion.hpp>

namespace kemena
{
    kWorld::kWorld()
    {
        // Create a default UUID until it gets replaced (if any)
        uuid = generateUuid();

        // The world owns the AngelScript manager so scripts work with or
        // without the editor (e.g. in a standalone exported game).
        scriptManager = new kScriptManager();
        registerScriptBindings(scriptManager);
    }

    kWorld::~kWorld()
    {
        // A background parse worker must be joined before any member it writes
        // to is destroyed.
        if (worldLoadParseThread.joinable())
            worldLoadParseThread.join();

        // Tear down particles first: their audio clips are unloaded through the
        // audio manager, which may be owned by this world.
        if (particleManager)
        {
            delete particleManager;
            particleManager = nullptr;
        }
        if (ownsAudioManager && audioManager)
        {
            audioManager->shutdown();
            delete audioManager;
        }
        audioManager = nullptr;
        ownsAudioManager = false;

        if (scriptManager)
        {
            scriptManager->destroy();
            delete scriptManager;
            scriptManager = nullptr;
        }
    }

    kString kWorld::getUuid()
    {
        return uuid;
    }

    void kWorld::setUuid(kString newUuid)
    {
        uuid = newUuid;
    }

    kScene *kWorld::createScene(kString sceneName, kString sceneUuid)
    {
        kScene *newScene = new kScene();
        newScene->setAssetManager(assetManager);
        newScene->setWorld(this);
        newScene->setName(sceneName);

        addScene(newScene, sceneUuid);

        return newScene;
    }

    void kWorld::addScene(kScene *scene, kString sceneUuid)
    {
        if (sceneUuid.empty())
            scene->setUuid(generateUuid());
        else
            scene->setUuid(sceneUuid);

        scene->setWorld(this);
        scenes.push_back(scene);
    }
	
	kCamera *kWorld::addCamera(kVec3 position, kVec3 lookAt, kCameraType type, kString objectUuid)
    {
        kCamera *camera = new kCamera();
        camera->setCameraType(type);
        camera->setPosition(position);
        camera->setLookAt(lookAt);
        //camera->setParent(rootNode);

        if (objectUuid.empty())
            camera->setUuid(generateUuid());
        else
            camera->setUuid(objectUuid);

        cameras.push_back(camera);

        // Set it as main camera if there is no main camera
        if (mainCamera == nullptr)
            mainCamera = camera;

        return camera;
    }

    void kWorld::addCamera(kCamera *camera, kString objectUuid)
    {
        //camera->setParent(rootNode);

        if (objectUuid.empty())
            camera->setUuid(generateUuid());
        else
            camera->setUuid(objectUuid);

        cameras.push_back(camera);

        // Set it as main camera if there is no main camera
        if (mainCamera == nullptr)
            mainCamera = camera;
    }

    kCamera *kWorld::getMainCamera()
    {
        return mainCamera;
    }

    void kWorld::setMainCamera(kCamera *camera)
    {
        mainCamera = camera;
    }

    void kWorld::setAssetManager(kAssetManager *manager)
    {
        assetManager = manager;
    }

    kAssetManager *kWorld::getAssetManager()
    {
        return assetManager;
    }

    void kWorld::setInputManager(kInputManager *manager)
    {
        inputManager = manager;
        if (scriptManager)
            scriptManager->setInputManager(manager);
    }

    kInputManager *kWorld::getInputManager()
    {
        return inputManager;
    }

    void kWorld::setAudioManager(kAudioManager *manager)
    {
        if (audioManager == manager)
        {
            if (particleManager)
                particleManager->setAudioManager(manager);
            return;
        }
        // Detach the particle manager before tearing down an owned manager so
        // it never keeps pointers to unloaded clips.
        if (particleManager)
            particleManager->setAudioManager(manager);
        if (ownsAudioManager && audioManager)
        {
            audioManager->shutdown();
            delete audioManager;
        }
        audioManager = manager;
        ownsAudioManager = false;
    }

    kAudioManager *kWorld::getAudioManager()
    {
        if (!audioManager)
        {
            kAudioManager *manager = new kAudioManager();
            if (!manager->init())
            {
                printf("kWorld::getAudioManager: audio manager init failed.\n");
                delete manager;
                return nullptr;
            }
            audioManager = manager;
            ownsAudioManager = true;
        }
        return audioManager;
    }

    void kWorld::removeCamera(kCamera *camera)
    {
        cameras.erase(std::remove(cameras.begin(), cameras.end(), camera), cameras.end());
        if (mainCamera == camera)
            mainCamera = cameras.empty() ? nullptr : cameras[0];
    }

    void kWorld::removeScene(kScene *scene)
    {
        scenes.erase(std::remove(scenes.begin(), scenes.end(), scene), scenes.end());
    }

    std::vector<kScene *> kWorld::getScenes()
    {
        return scenes;
    }
	
	std::vector<kCamera *> kWorld::getCameras()
    {
        return cameras;
    }

    void kWorld::setPhysicsLayers(const std::vector<std::string> &names)
    {
        physicsLayers.clear();
        physicsLayers.push_back("Default");
        for (const std::string &n : names)
        {
            if (n.empty() || n == "Default")
                continue;
            if (static_cast<int>(physicsLayers.size()) >= kMaxPhysicsLayers)
                break;
            physicsLayers.push_back(n);
        }
    }

    std::vector<std::string> kWorld::getPhysicsLayers() const
    {
        return physicsLayers;
    }

    json kWorld::serialize(int startScene)
    {
        json scenesData = json::array();

        if (scenes.size() > 0)
        {
            // startScene is for skipping scene which you don't want to be serialized (eg. scene used internally by editor)
            for (size_t i = startScene; i < scenes.size(); ++i)
            {
                scenesData.push_back(scenes.at(i)->serialize());
            }
        }

        json layersData = json::array();
        for (const std::string &l : physicsLayers)
            layersData.push_back(l);

        json data =
            {
                {"uuid", getUuid()},
                {"scenes", scenesData},
                {"physics_layers", layersData},
            };

        return data;
    }

    void kWorld::deserialize(json data)
    {
    }

    // -----------------------------------------------------------------------
    // Scripting
    // -----------------------------------------------------------------------

    kScriptManager *kWorld::getScriptManager()
    {
        return scriptManager;
    }

    // Recursively flattens a scene-graph subtree into out. Destroyed nodes (and
    // their subtrees) are skipped so their scripts stop dispatching.
    static void collectSubtree(kObject *node, std::vector<kObject *> &out)
    {
        if (!node || node->isDestroyed())
            return;
        out.push_back(node);
        for (kObject *child : node->getChildren())
            collectSubtree(child, out);
    }

    // Particle emission reads getGlobalPosition()/getGlobalRotation(), which use
    // the cached worldTransform. Refresh the object and its ancestors first so a
    // transform edited this frame (or a freshly created/attached object) emits
    // from the right place even if the scene has not been rendered yet.
    static void refreshParticleObjectTransforms(kObject *object)
    {
        if (!object)
            return;
        refreshParticleObjectTransforms(object->getParent());
        object->calculateModelMatrix();
    }

    // Finds the first animator in an object's subtree. The editor attaches an
    // animator to the skinned (bone) meshes inside the animated object, so the
    // referenced object itself may not be the mesh that holds the kAnimator.
    static kAnimator *findAnimatorInSubtree(kObject *node)
    {
        if (!node)
            return nullptr;
        if (node->getType() == NODE_TYPE_MESH)
        {
            if (kAnimator *a = static_cast<kMesh *>(node)->getAnimator())
                return a;
        }
        for (kObject *child : node->getChildren())
        {
            if (kAnimator *a = findAnimatorInSubtree(child))
                return a;
        }
        return nullptr;
    }

    std::vector<kObject *> kWorld::collectAllObjects()
    {
        std::vector<kObject *> out;
        for (kScene *scene : scenes)
        {
            if (scene && scene->getActive())
                collectSubtree(scene->getRootNode(), out);
        }
        return out;
    }

    std::vector<kObject *> kWorld::getAllObjects()
    {
        return collectAllObjects();
    }

    kString kWorld::resolveScriptAsset(kScript &component)
    {
        // The editor populates scriptUuid; in its absence (engine-only use) the
        // component's own UUID doubles as an ad-hoc script-asset identifier.
        kString sid = component.scriptUuid.empty() ? component.uuid : component.scriptUuid;
        if (sid.empty())
            return "";

        if (!scriptManager->getScriptAsset(sid))
        {
            if (component.fileName.empty())
                return "";
            // No bytecode path known here — the asset compiles from source text.
            scriptManager->registerScriptAsset(sid, component.fileName);
        }
        return sid;
    }

    void kWorld::startScripts()
    {
        if (scriptsRunning || !scriptManager)
            return;

        // Reclaim the global host-API context: a secondary world (e.g. an editor
        // material/mesh preview) may have repointed getSelf() at its own manager.
        setActiveScriptContext(scriptManager);
        // Cinematic playback poses scene objects of the world that is running.
        setActiveScriptWorld(this);

        // Make an audio manager available to scripts and the cinematic player.
        // The editor assigns its game audio manager before this call; a
        // standalone runtime gets a private one on demand.
        if (!scriptManager->getAudioManager())
        {
            if (kAudioManager *am = getAudioManager())
                scriptManager->setAudioManager(am);
        }

        std::vector<kObject *> objects = collectAllObjects();

        // UUID -> object map used to resolve handle-type variable bindings.
        std::map<kString, kObject *> byUuid;
        for (kObject *o : objects)
            if (o && !o->getUuid().empty())
                byUuid[o->getUuid()] = o;

        // Pass 1 — build every instance, then dispatch Awake().
        for (kObject *obj : objects)
        {
            for (kScript &comp : obj->getScripts())
            {
                if (!comp.isActive)
                    continue;

                kString sid = resolveScriptAsset(comp);
                if (sid.empty())
                    continue;

                kScriptInstance *inst = scriptManager->createInstance(comp.uuid, sid);
                if (!inst)
                    continue;

                inst->owner = obj;

                // Apply user-assigned script-global values before Awake() so
                // the first frame of gameplay already sees them.
                for (const auto &binding : comp.variableBindings)
                {
                    if (!binding.assigned)
                        continue;

                    kScriptManager::kScriptGlobalValue gv;
                    gv.name     = binding.name;
                    gv.typeName = binding.typeName;
                    gv.i        = (int)binding.valueFloat[0];
                    gv.f        = binding.valueFloat[0];
                    gv.b        = binding.valueBool;
                    gv.vec[0]   = binding.valueFloat[0];
                    gv.vec[1]   = binding.valueFloat[1];
                    gv.vec[2]   = binding.valueFloat[2];
                    // "string" values and cinematic asset paths are stored as
                    // text, not in the numeric slots above.
                    gv.str      = binding.valueStr;

                    if (binding.typeName == "kObject@")
                    {
                        auto it = byUuid.find(binding.valueStr);
                        gv.handle = (it != byUuid.end()) ? (void *)it->second : nullptr;
                    }
                    else if (binding.typeName == "kAnimator@")
                    {
                        auto it = byUuid.find(binding.valueStr);
                        if (it != byUuid.end())
                            gv.handle = (void *)findAnimatorInSubtree(it->second);
                    }
                    else if (binding.typeName == "kAudioSource@")
                    {
                        auto it = byUuid.find(binding.valueStr);
                        if (it != byUuid.end() && !it->second->getAudioSources().empty())
                            gv.handle = (void *)&it->second->getAudioSources()[0];
                    }
                    else if (kScriptVarType uiType; kScriptUiVarTypeFromHandleName(binding.typeName, uiType))
                    {
                        // UI widget handle: valueStr holds the scene-object UUID
                        // displaying the .ui layout, valueFloat[0] the widget id.
                        if (!binding.valueStr.empty())
                            gv.handle = (void *)uiScriptWidgetHandle(
                                binding.valueStr, (int)binding.valueFloat[0], (int)uiType);
                    }
                    // kMaterial@ is asset-side; left null unless resolved elsewhere.

                    scriptManager->applyGlobalVariable(inst, gv);
                }

                scriptManager->setActiveObject(obj);
                scriptManager->callEvent(inst, K_SCRIPT_AWAKE);
                inst->awakeCalled = true;
            }
        }

        // Pass 2 — dispatch Start() once every Awake() has run (Unity order).
        for (kObject *obj : objects)
        {
            for (kScript &comp : obj->getScripts())
            {
                kScriptInstance *inst = scriptManager->getInstance(comp.uuid);
                if (!inst || !inst->valid)
                    continue;

                scriptManager->setActiveObject(obj);
                scriptManager->callEvent(inst, K_SCRIPT_START);
                inst->startCalled = true;
            }
        }

        scriptsRunning = true;
    }

    void kWorld::stopScripts()
    {
        if (!scriptsRunning || !scriptManager)
            return;

        // Reclaim the host-API context so OnDestroy()'s getSelf() resolves here.
        setActiveScriptContext(scriptManager);
        setActiveScriptWorld(this);

        for (kObject *obj : collectAllObjects())
        {
            for (kScript &comp : obj->getScripts())
            {
                kScriptInstance *inst = scriptManager->getInstance(comp.uuid);
                if (!inst)
                    continue;
                scriptManager->setActiveObject(obj);
                scriptManager->callEvent(inst, K_SCRIPT_ON_DESTROY);
            }
        }

        scriptManager->destroyAllInstances();
        scriptManager->setActiveObject(nullptr);
        // End any cinematic the scripts started so it does not leak into the
        // next play session through the process-wide player.
        resetCinematicPlayback();
        // Give the OS cursor back to the editor / shell when gameplay stops.
        kCursor::reset();
        scriptsRunning = false;
    }

    void kWorld::updateScripts(float deltaTime)
    {
        // Pump queued world operations / async world loading first. This runs at
        // a frame boundary (no script call stack is live), so stopping scripts,
        // tearing the scene graph down or streaming a new world in is safe.
        updateWorldLoad();

        if (!scriptsRunning || !scriptManager)
            return;

        // Reclaim the host-API context in case another world (preview/thumbnail)
        // hijacked it since the last frame — otherwise getSelf() returns null.
        setActiveScriptContext(scriptManager);
        setActiveScriptWorld(this);

        scriptManager->setDeltaTime(deltaTime);
        std::vector<kObject *> objects = collectAllObjects();

        // Update()
        for (kObject *obj : objects)
        {
            if (!obj->getActive())
                continue;
            for (kScript &comp : obj->getScripts())
            {
                if (!comp.isActive)
                    continue;
                kScriptInstance *inst = scriptManager->getInstance(comp.uuid);
                if (!inst || !inst->valid)
                    continue;
                scriptManager->setActiveObject(obj);
                scriptManager->callEvent(inst, K_SCRIPT_UPDATE);
            }
        }

        // LateUpdate() — separate pass so it runs after every Update().
        for (kObject *obj : objects)
        {
            if (!obj->getActive())
                continue;
            for (kScript &comp : obj->getScripts())
            {
                if (!comp.isActive)
                    continue;
                kScriptInstance *inst = scriptManager->getInstance(comp.uuid);
                if (!inst || !inst->valid)
                    continue;
                scriptManager->setActiveObject(obj);
                scriptManager->callEvent(inst, K_SCRIPT_LATE_UPDATE);
            }
        }

        // Advance the active cinematic after the scripts ran, so a cinematic
        // started this frame has its first pose applied before rendering.
        updateCinematicPlayback(deltaTime);

        // Advance camera-owned presentation effects (fade / shake). Ticked with
        // simulation time so they pause and resume with the game.
        updateCameraEffects(deltaTime);
    }

    void kWorld::updateCameraEffects(float deltaTime)
    {
        for (kCamera *cam : cameras)
        {
            if (cam != nullptr)
                cam->update(deltaTime);
        }
    }

    void kWorld::fixedUpdateScripts(float fixedDeltaTime)
    {
        if (!scriptsRunning || !scriptManager)
            return;

        // Reclaim the host-API context (see updateScripts).
        setActiveScriptContext(scriptManager);

        scriptManager->setFixedDeltaTime(fixedDeltaTime);

        for (kObject *obj : collectAllObjects())
        {
            if (!obj->getActive())
                continue;
            for (kScript &comp : obj->getScripts())
            {
                if (!comp.isActive)
                    continue;
                kScriptInstance *inst = scriptManager->getInstance(comp.uuid);
                if (!inst || !inst->valid)
                    continue;
                scriptManager->setActiveObject(obj);
                scriptManager->callEvent(inst, K_SCRIPT_FIXED_UPDATE);
            }
        }
    }

    // -----------------------------------------------------------------------
    // Physics lifecycle (standalone runtime)
    // -----------------------------------------------------------------------

    void kWorld::startPhysics()
    {
        if (physicsRunning)
            return;

        if (!physicsManager)
        {
            physicsManager = new kPhysicsManager();
            if (!physicsManager->init())
            {
                printf("kWorld::startPhysics: physics init failed.\n");
                delete physicsManager;
                physicsManager = nullptr;
                return;
            }
            // Restore the world's named physics layers before creating bodies.
            physicsManager->setLayerNames(physicsLayers);
        }

        if (scriptManager)
            scriptManager->setPhysicsManager(physicsManager);

        physicsBodies.clear();
        characterBodies.clear();

        for (kObject *node : collectAllObjects())
        {
            if (node->getHasPhysicsDesc())
            {
                kPhysicsObjectDesc desc = node->getPhysicsDesc();
                // Compose the collider offset into the body transform so the
                // collider sits at its authored offset from the object's pivot.
                kQuat worldRot = node->getGlobalRotation();
                desc.position = node->getGlobalPosition() + worldRot * desc.offsetPosition;
                desc.rotation = worldRot * desc.offsetRotation;

                // Mesh / ConvexHull shapes pull their geometry from the
                // owning kMesh. Not serialised — re-fetched on every Play.
                if (desc.shape.type == kPhysicsShapeType::Mesh ||
                    desc.shape.type == kPhysicsShapeType::ConvexHull)
                {
                    if (node->getType() == NODE_TYPE_MESH)
                    {
                        kMesh *m = static_cast<kMesh *>(node);
                        desc.shape.meshVertices = m->getVertices();
                        if (desc.shape.type == kPhysicsShapeType::Mesh)
                            desc.shape.meshIndices = m->getIndices();
                    }
                    else
                    {
                        printf("kWorld::startPhysics: %s shape on non-mesh node '%s' — skipped.\n",
                               desc.shape.type == kPhysicsShapeType::Mesh ? "Mesh" : "ConvexHull",
                               node->getName().c_str());
                        continue;
                    }
                }
                // HeightField (terrain): build the sample grid from the tile mesh's
                // vertex Y values. Works at any LOD because the grid side is derived
                // from the (square) vertex count rather than assumed to be full-res.
                // The descriptor may request a different collider resolution
                // (shape.heightSampleCount, written by the editor): the grid is then
                // bilinearly resampled to it, so a higher value gives a finer — and
                // more accurate — collision mesh.
                else if (desc.shape.type == kPhysicsShapeType::HeightField)
                {
                    if (node->getType() == NODE_TYPE_MESH)
                    {
                        kMesh *m = static_cast<kMesh *>(node);
                        std::vector<kVec3> verts = m->getVertices();
                        size_t n = verts.size();
                        int g = static_cast<int>(std::lround(std::sqrt(static_cast<double>(n))));
                        if (g >= 2 && static_cast<size_t>(g) * g == n)
                        {
                            int target = desc.shape.heightSampleCount;
                            if (target < 2 || target > 4096)
                                target = g;

                            desc.shape.heightSamples.resize(static_cast<size_t>(target) * target);
                            for (int z = 0; z < target; ++z)
                            {
                                const float fz = (target > 1)
                                                     ? (static_cast<float>(z) / (target - 1)) * (g - 1)
                                                     : 0.0f;
                                const int z0 = static_cast<int>(fz);
                                const int z1 = (std::min)(z0 + 1, g - 1);
                                const float tz = fz - static_cast<float>(z0);
                                for (int x = 0; x < target; ++x)
                                {
                                    const float fx = (target > 1)
                                                         ? (static_cast<float>(x) / (target - 1)) * (g - 1)
                                                         : 0.0f;
                                    const int x0 = static_cast<int>(fx);
                                    const int x1 = (std::min)(x0 + 1, g - 1);
                                    const float tx = fx - static_cast<float>(x0);

                                    const float h00 = verts[static_cast<size_t>(z0) * g + x0].y;
                                    const float h10 = verts[static_cast<size_t>(z0) * g + x1].y;
                                    const float h01 = verts[static_cast<size_t>(z1) * g + x0].y;
                                    const float h11 = verts[static_cast<size_t>(z1) * g + x1].y;
                                    const float h0 = h00 + (h10 - h00) * tx;
                                    const float h1 = h01 + (h11 - h01) * tx;
                                    desc.shape.heightSamples[static_cast<size_t>(z) * target + x] =
                                        h0 + (h1 - h0) * tz;
                                }
                            }
                            desc.shape.heightSampleCount = target;

                            float world = m->getTerrainWorldSize();
                            if (world <= 0.0f)
                                world = 256.0f;
                            float spacing = world / static_cast<float>(target - 1);
                            float half = world * 0.5f;
                            desc.shape.heightScale = kVec3(spacing, 1.0f, spacing);
                            // The mesh is centred on the tile origin, so sample (0,0)
                            // sits at the (-half, -half) corner in local space.
                            desc.shape.offset = kVec3(-half, 0.0f, -half);
                        }
                        else
                        {
                            printf("kWorld::startPhysics: HeightField grid not square on '%s' — skipped.\n",
                                   node->getName().c_str());
                            continue;
                        }
                    }
                    else
                    {
                        printf("kWorld::startPhysics: HeightField on non-mesh node '%s' — skipped.\n",
                               node->getName().c_str());
                        continue;
                    }
                }

                if (kPhysicsObject *body = physicsManager->createObject(desc))
                {
                    node->attachPhysics(body);
                    physicsBodies.push_back(node);
                }
            }
            if (node->getHasCharacterDesc())
            {
                kCharacterControllerDesc cd = node->getCharacterDesc();
                cd.position = node->getGlobalPosition();
                cd.rotation = node->getGlobalRotation();
                if (kCharacterController *cc = physicsManager->createCharacter(cd))
                {
                    node->attachCharacter(cc);
                    characterBodies.push_back(node);
                }
                else
                {
                    printf("kWorld::startPhysics: createCharacter failed for '%s'\n", node->getName().c_str());
                }
            }
        }

        physicsRunning = true;
    }

    void kWorld::updatePhysics(float deltaTime)
    {
        if (!physicsRunning || !physicsManager || deltaTime <= 0.0f)
            return;

        physicsManager->update(deltaTime);

        for (kObject *obj : physicsBodies)
            if (obj->getPhysicsObject())
                obj->syncFromPhysics();
        for (kObject *obj : characterBodies)
            if (obj->getCharacterController())
                obj->syncFromCharacter();

        // Fire OnCollision*/OnTrigger* events captured during the step.
        dispatchPhysicsContactEvents(physicsManager, physicsBodies, characterBodies);
    }

    // -----------------------------------------------------------------------
    // Physics contact -> script event dispatch
    // -----------------------------------------------------------------------

    void kWorld::dispatchPhysicsContactEvents(kPhysicsManager *pm,
                                              const std::vector<kObject *> &bodyNodes,
                                              const std::vector<kObject *> &charNodes)
    {
        if (!pm || !scriptManager || !scriptsRunning)
            return;

        std::vector<kPhysicsContactEvent> events = pm->takeContactEvents();
        if (events.empty())
            return;

        // Map live Jolt body ids back to the scene nodes that own them.
        std::map<uint32_t, kObject *> owner;
        for (kObject *n : bodyNodes)
            if (n && n->getPhysicsObject())
                owner[n->getPhysicsObject()->getBodyId()] = n;
        for (kObject *n : charNodes)
            if (n && n->getCharacterController())
                owner[n->getCharacterController()->getBodyId()] = n;
        if (owner.empty())
            return;

        // Fires a collision/trigger event on @p obj, passing @p other (the
        // counterpart in the contact/overlap) as the function's kObject@ other.
        auto dispatchTo = [&](kObject *obj, kScriptEvent evt, kObject *other)
        {
            if (!obj || !obj->getActive())
                return;
            for (kScript &comp : obj->getScripts())
            {
                if (!comp.isActive)
                    continue;
                kScriptInstance *inst = scriptManager->getInstance(comp.uuid);
                if (!inst || !inst->valid)
                    continue;
                scriptManager->setActiveObject(obj);
                scriptManager->callEventWithObject(inst, evt, other);
            }
        };

        for (const kPhysicsContactEvent &ev : events)
        {
            auto itA = owner.find(ev.bodyA);
            auto itB = owner.find(ev.bodyB);
            kObject *objA = (itA != owner.end()) ? itA->second : nullptr;
            kObject *objB = (itB != owner.end()) ? itB->second : nullptr;
            if (!objA && !objB)
                continue;

            kScriptEvent evt;
            if (ev.isTrigger)
            {
                evt = ev.action == kPhysicsContactEvent::Action::Enter ? K_SCRIPT_ON_TRIGGER_ENTER
                    : ev.action == kPhysicsContactEvent::Action::Stay  ? K_SCRIPT_ON_TRIGGER_STAY
                    : K_SCRIPT_ON_TRIGGER_EXIT;
            }
            else
            {
                evt = ev.action == kPhysicsContactEvent::Action::Enter ? K_SCRIPT_ON_COLLISION_ENTER
                    : ev.action == kPhysicsContactEvent::Action::Stay  ? K_SCRIPT_ON_COLLISION_STAY
                    : K_SCRIPT_ON_COLLISION_EXIT;
            }

            // Each participant sees the other participant as its "other" object.
            dispatchTo(objA, evt, objB);
            if (objB != objA)
                dispatchTo(objB, evt, objA);
        }
    }

    void kWorld::stopPhysics()
    {
        if (!physicsManager)
        {
            physicsRunning = false;
            return;
        }

        for (kObject *obj : physicsBodies)
            obj->detachPhysics();
        for (kObject *obj : characterBodies)
            obj->detachCharacter();
        physicsBodies.clear();
        characterBodies.clear();

        // shutdown() destroys all bodies/characters the manager created.
        physicsManager->shutdown();
        delete physicsManager;
        physicsManager = nullptr;
        physicsRunning = false;

        if (scriptManager)
            scriptManager->setPhysicsManager(nullptr);
    }

    // -----------------------------------------------------------------------
    // Particle system lifecycle (standalone runtime)
    // -----------------------------------------------------------------------

    kParticleManager *kWorld::getParticleManager()
    {
        if (!particleManager)
            particleManager = new kParticleManager();
        return particleManager;
    }

    void kWorld::startParticles()
    {
        if (particlesRunning)
            return;

        kParticleManager *pm = getParticleManager();
        pm->setAssetManager(assetManager);
        if (!pm->isInitialized())
        {
            if (!pm->init())
            {
                printf("kWorld::startParticles: particle manager init failed.\n");
                return;
            }
        }

        // Particle emitters may carry a sound effect; route it through this
        // world's (or the assigned game) audio manager.
        pm->setAudioManager(getAudioManager());

        // Register every particle descriptor from every object in every scene.
        // Descriptors that start inactive (or sit on an inactive object) are
        // registered too, with emission disabled: the emitter is already live,
        // so a script, cinematic track or re-activated object that switches the
        // particle on has something to enable instead of having been skipped at
        // start-up. updateParticles() drives the real emitting flag every frame.
        for (kObject *obj : collectAllObjects())
        {
            refreshParticleObjectTransforms(obj);
            const bool objectActive = obj->getActive();
            for (kParticle &pdesc : obj->getParticles())
            {
                if (pm->hasEmitter(pdesc.uuid))
                    continue;
                pm->addEmitter(pdesc, obj->getGlobalPosition(), obj->getGlobalRotation(),
                               obj->getGlobalScale(), objectActive && pdesc.isActive);
            }
        }

        particlesRunning = true;
    }

    void kWorld::updateParticles(float deltaTime)
    {
        if (!particlesRunning || !particleManager)
            return;

        // Update emitter transforms from their owning objects before stepping.
        // The object's Active flag drives emission: an inactive object stops
        // spawning new particles while the live ones finish their lifetime.
        std::unordered_set<kString> liveEmitterUuids;
        for (kObject *obj : collectAllObjects())
        {
            refreshParticleObjectTransforms(obj);
            const bool objectActive = obj->getActive();
            for (kParticle &pdesc : obj->getParticles())
            {
                liveEmitterUuids.insert(pdesc.uuid);

                // Descriptors can appear or change while the world runs (new
                // objects, scripts, cinematic tracks): register lazily so
                // enabling a particle at runtime actually spawns.
                if (pdesc.isActive && !particleManager->hasEmitter(pdesc.uuid))
                {
                    particleManager->addEmitter(pdesc, obj->getGlobalPosition(),
                                                obj->getGlobalRotation(),
                                                obj->getGlobalScale(), objectActive);
                    continue;
                }
                // Push the live descriptor into the emitter copy so animated /
                // scripted parameters (IsActive, emission rate, lifetime, size,
                // ...) take effect while the emitter is already running.
                particleManager->syncEmitterDesc(pdesc.uuid, pdesc);
                particleManager->setEmitterTransform(pdesc.uuid, obj->getGlobalPosition(),
                                                     obj->getGlobalRotation(), obj->getGlobalScale());
                particleManager->setEmitterEmitting(pdesc.uuid, objectActive && pdesc.isActive);
            }
        }

        // Drop emitters whose descriptor no longer exists on any object (a
        // .particle reload replaces the descriptors, an object was deleted, or
        // its particle list was cleared). Without this the old emitter kept
        // simulating next to the freshly registered one, duplicating the effect.
        particleManager->pruneEmitters(liveEmitterUuids);

        particleManager->update(deltaTime);
    }

    void kWorld::stopParticles()
    {
        if (!particleManager)
        {
            particlesRunning = false;
            return;
        }

        particleManager->clear();
        particlesRunning = false;
    }

    // -----------------------------------------------------------------------
    // Standalone project loading (built game / runtime)
    // -----------------------------------------------------------------------

    namespace
    {
        kVec3 jvec3xyz(const json &j, const char *key, kVec3 def)
        {
            if (!j.contains(key)) return def;
            const auto &v = j[key];
            return kVec3(v.value("x", def.x), v.value("y", def.y), v.value("z", def.z));
        }
        kVec3 jvec3rgb(const json &j, const char *key, kVec3 def)
        {
            if (!j.contains(key)) return def;
            const auto &v = j[key];
            return kVec3(v.value("r", def.x), v.value("g", def.y), v.value("b", def.z));
        }
    }

    static kObject *loadRuntimeObject(const json &obj, kScene *scene, kWorld *world,
                                      kAssetManager *am, const std::filesystem::path &dataRoot,
                                      kObject *parent)
    {
        namespace fs = std::filesystem;
        std::string type = obj.value("type", "object");
        std::string uuid = obj.value("uuid", "");
        std::string name = obj.value("name", "");
        bool active      = obj.value("active", true);
        bool topLevel    = (parent == nullptr);

        kVec3 pos   = jvec3xyz(obj, "position", kVec3(0.0f));
        kVec3 rotEu = jvec3xyz(obj, "rotation", kVec3(0.0f));
        kVec3 scl   = jvec3xyz(obj, "scale",    kVec3(1.0f));

        kObject *result = nullptr;

        if (type == "mesh")
        {
            std::string refName  = obj.value("reference", "");
            std::string fileName = obj.value("file_name", "");
            fs::path meshPath;
            if (!refName.empty())
                meshPath = dataRoot / "Library" / "ImportedAssets" / (refName + ".glb");
            else if (!fileName.empty())
                meshPath = fs::path(fileName);

            kMesh *mesh = nullptr;
            std::error_code ec;
            if (!meshPath.empty() && fs::exists(meshPath, ec))
                mesh = am->loadMesh(meshPath.string());
            if (!mesh)
                mesh = new kMesh();

            mesh->setName(name);
            mesh->setActive(active);
            mesh->setStatic(obj.value("static", false));
            mesh->setCastShadow(obj.value("cast_shadow", true));
            mesh->setReceiveShadow(obj.value("receive_shadow", true));
            if (topLevel) scene->addMesh(mesh, uuid);
            else { mesh->setUuid(uuid.empty() ? generateUuid() : uuid); mesh->setParent(parent); }
            result = mesh;
        }
        else if (type == "light")
        {
            std::string lt = obj.value("light_type", "sun");
            kVec3 diff = jvec3rgb(obj, "diffuse",  kVec3(1.0f));
            kVec3 spec = jvec3rgb(obj, "specular", kVec3(1.0f));
            kVec3 dir  = jvec3xyz(obj, "direction", kVec3(0.0f, -1.0f, 0.0f));

            kLight *light = nullptr;
            if (topLevel)
            {
                if (lt == "point")     light = scene->addPointLight(pos, diff, spec, uuid);
                else if (lt == "spot") light = scene->addSpotLight(pos, diff, spec, uuid);
                else                   light = scene->addSunLight(pos, dir, diff, spec, uuid);
            }
            else
            {
                light = new kLight();
                if (lt == "point")     light->setLightType(kLightType::LIGHT_TYPE_POINT);
                else if (lt == "spot") light->setLightType(kLightType::LIGHT_TYPE_SPOT);
                else                   light->setLightType(kLightType::LIGHT_TYPE_SUN);
                light->setDiffuseColor(diff);
                light->setSpecularColor(spec);
                light->setUuid(uuid.empty() ? generateUuid() : uuid);
                light->setParent(parent);
            }
            light->setName(name);
            light->setActive(active);
            light->setPower(obj.value("power", 1.0f));
            light->setConstant(obj.value("constant", 1.0f));
            light->setLinear(obj.value("linear", 0.7f));
            light->setQuadratic(obj.value("quadratic", 1.8f));
            light->setDirection(dir);
            light->setCutOff(obj.value("cut_off", glm::cos(glm::radians(15.0f))));
            light->setOuterCutOff(obj.value("outer_cut_off", glm::cos(glm::radians(20.0f))));
            light->setDistance(obj.value("distance", 0.0f));
            result = light;
        }
        else if (type == "camera")
        {
            std::string camTypeStr = obj.value("camera_type", "free");
            kCameraType camType = (camTypeStr == "locked") ? kCameraType::CAMERA_TYPE_LOCKED
                                                           : kCameraType::CAMERA_TYPE_FREE;
            kCamera *cam = new kCamera();
            cam->setName(name);
            cam->setActive(active);
            cam->setCameraType(camType);
            cam->setLookAt(jvec3xyz(obj, "look_at", kVec3(0.0f)));
            cam->setFOV(obj.value("fov", 60.0f));
            cam->setNearClip(obj.value("near_clip", 0.1f));
            cam->setFarClip(obj.value("far_clip", 1000.0f));
            cam->setPlanarReflection(obj.value("planar_reflection", false));
            cam->setPlanarReflectStatic(obj.value("planar_reflect_static", true));
            cam->setPlanarReflectDynamic(obj.value("planar_reflect_dynamic", true));
            cam->setPlanarReflectorDirection(
                jvec3xyz(obj, "planar_reflector_direction", kVec3(0.0f, 1.0f, 0.0f)));
            cam->setPlanarReflectorDistance(obj.value("planar_reflector_distance", 1.0f));
            cam->setPlanarClip(obj.value("planar_clip", 0.05f));
            if (obj.contains("screen_effects") && obj["screen_effects"].is_object())
            {
                const auto &fx = obj["screen_effects"];
                kCamera::kScreenEffects effects;
                effects.hdr = fx.value("hdr", false);
                effects.exposure = fx.value("exposure", 1.0f);
                effects.ssao = fx.value("ssao", false);
                effects.ssaoRadius = fx.value("ssao_radius", 0.6f);
                effects.ssaoIntensity = fx.value("ssao_intensity", 1.2f);
                effects.ssr = fx.value("ssr", false);
                effects.ssrPlanarReflection = fx.value("ssr_planar_reflection", false);
                effects.ssrMaxDistance = fx.value("ssr_max_distance", 25.0f);
                effects.ssrSteps = fx.value("ssr_steps", 32);
                effects.ssgi = fx.value("ssgi", false);
                effects.ssgiRadius = fx.value("ssgi_radius", 2.0f);
                effects.ssgiIntensity = fx.value("ssgi_intensity", 1.0f);
                effects.ssaoResolution = fx.value("ssao_resolution", 1.0f);
                effects.ssaoBlur = fx.value("ssao_blur", 1);
                effects.ssgiResolution = fx.value("ssgi_resolution", 0.5f);
                effects.ssgiBlur = fx.value("ssgi_blur", 1);
                effects.ssgiRays = fx.value("ssgi_rays", 24);
                effects.ssgiSteps = fx.value("ssgi_steps", 8);
                effects.ssrResolution = fx.value("ssr_resolution", 1.0f);
                effects.ssrBlur = fx.value("ssr_blur", 1);
                effects.ssrIntensity = fx.value("ssr_intensity", 0.15f);
                effects.ssrThickness = fx.value("ssr_thickness", 1.5f);
                effects.ssrEdgeFade = fx.value("ssr_edge_fade", 0.05f);
                effects.contactShadows = fx.value("contact_shadows", false);
                effects.contactShadowDistance = fx.value("contact_shadow_distance", 0.4f);
                effects.contactShadowIntensity = fx.value("contact_shadow_intensity", 0.5f);
                effects.contactShadowThickness = fx.value("contact_shadow_thickness", 0.25f);
                effects.contactShadowSteps = fx.value("contact_shadow_steps", 12);
                effects.bloom = fx.value("bloom", false);
                effects.bloomThreshold = fx.value("bloom_threshold", 0.8f);
                effects.bloomIntensity = fx.value("bloom_intensity", 0.5f);
                effects.bloomRadius = fx.value("bloom_radius", 2.0f);
                effects.bloomResolution = fx.value("bloom_resolution", 0.5f);
                effects.lensFlare = fx.value("lens_flare", false);
                effects.lensFlareIntensity = fx.value("lens_flare_intensity", 0.4f);
                effects.lensFlareGhosts = fx.value("lens_flare_ghosts", 4);
                effects.lensFlareSpread = fx.value("lens_flare_spread", 1.0f);
                effects.lensDirt = fx.value("lens_dirt", false);
                effects.lensDirtIntensity = fx.value("lens_dirt_intensity", 0.5f);
                effects.lensDirtScale = fx.value("lens_dirt_scale", 1.0f);
                effects.waterDrops = fx.value("water_drops", false);
                effects.waterDropIntensity = fx.value("water_drop_intensity", 1.0f);
                effects.waterDropDensity = fx.value("water_drop_density", 1.0f);
                effects.waterDropSpeed = fx.value("water_drop_speed", 1.0f);
                effects.waterRain = fx.value("water_rain", 0.6f);
                effects.depthOfField = fx.value("depth_of_field", false);
                effects.dofFocusDistance = fx.value("dof_focus_distance", 8.0f);
                effects.dofFocusRange = fx.value("dof_focus_range", 4.0f);
                effects.dofIntensity = fx.value("dof_intensity", 12.0f);
                effects.dofSamples = fx.value("dof_samples", 16);
                effects.motionBlur = fx.value("motion_blur", false);
                effects.motionBlurStrength = fx.value("motion_blur_strength", 1.0f);
                effects.motionBlurSamples = fx.value("motion_blur_samples", 8);
                effects.fogScattering = fx.value("fog_scattering", false);
                effects.fogDensity = fx.value("fog_density", 0.02f);
                effects.fogStart = fx.value("fog_start", 2.0f);
                effects.fogIntensity = fx.value("fog_intensity", 0.6f);
                effects.fogAnisotropy = fx.value("fog_anisotropy", 0.5f);
                effects.fogSunStrength = fx.value("fog_sun_strength", 0.6f);
                effects.refraction = fx.value("refraction", false);
                effects.refractionStrength = fx.value("refraction_strength", 0.5f);
                effects.refractionScale = fx.value("refraction_scale", 6.0f);
                effects.refractionSpeed = fx.value("refraction_speed", 0.5f);
                effects.subsurface = fx.value("subsurface", false);
                effects.sssStrength = fx.value("sss_strength", 0.35f);
                effects.sssRadius = fx.value("sss_radius", 8.0f);
                effects.sssSamples = fx.value("sss_samples", 12);
                effects.vignette = fx.value("vignette", false);
                effects.vignetteStrength = fx.value("vignette_strength", 0.5f);
                effects.vignetteRadius = fx.value("vignette_radius", 0.7f);
                effects.vignetteSoftness = fx.value("vignette_softness", 0.3f);
                effects.fisheye = fx.value("fisheye", false);
                effects.fisheyeStrength = fx.value("fisheye_strength", 0.35f);
                effects.fxaa = fx.value("fxaa", false);
                effects.taa = fx.value("taa", false);
                effects.taaBlend = fx.value("taa_blend", 0.85f);
                effects.chromaticAberration = fx.value("chromatic_aberration", false);
                effects.chromaticAberrationIntensity =
                    fx.value("chromatic_aberration_intensity", 0.25f);
                effects.filmGrain = fx.value("film_grain", false);
                effects.filmGrainIntensity = fx.value("film_grain_intensity", 0.15f);
                effects.filmGrainSize = fx.value("film_grain_size", 1.0f);
                effects.filmGrainSpeed = fx.value("film_grain_speed", 1.0f);
                effects.godRays = fx.value("god_rays", false);
                effects.godRayIntensity = fx.value("god_ray_intensity", 0.2f);
                effects.godRayThreshold = fx.value("god_ray_threshold", 0.9f);
                effects.godRayDecay = fx.value("god_ray_decay", 0.95f);
                effects.godRaySamples = fx.value("god_ray_samples", 24);
                effects.godRayResolution = fx.value("god_ray_resolution", 0.5f);
                effects.autoExposure = fx.value("auto_exposure", false);
                effects.autoExposureKey = fx.value("auto_exposure_key", 0.18f);
                effects.autoExposureMin = fx.value("auto_exposure_min", 0.1f);
                effects.autoExposureMax = fx.value("auto_exposure_max", 8.0f);
                effects.autoExposureSpeed = fx.value("auto_exposure_speed", 2.0f);
                effects.toneMap = fx.value("tone_map", false);
                effects.toneMapBrightness = fx.value("tone_map_brightness", 1.0f);
                effects.toneMapContrast = fx.value("tone_map_contrast", 1.0f);
                effects.toneMapSaturation = fx.value("tone_map_saturation", 1.0f);
                effects.toneMapHue = fx.value("tone_map_hue", 0.0f);
                effects.toneMapGamma = fx.value("tone_map_gamma", 1.0f);
                effects.toneMapBlack = fx.value("tone_map_black", 0.0f);
                effects.toneMapWhite = fx.value("tone_map_white", 1.0f);
                if (fx.contains("tone_map_color") && fx["tone_map_color"].is_array() &&
                    fx["tone_map_color"].size() >= 3)
                {
                    effects.toneMapColorR = fx["tone_map_color"][0].get<float>();
                    effects.toneMapColorG = fx["tone_map_color"][1].get<float>();
                    effects.toneMapColorB = fx["tone_map_color"][2].get<float>();
                }                if (fx.contains("fog_color") && fx["fog_color"].is_array() &&
                    fx["fog_color"].size() >= 3)
                {
                    effects.fogColorR = fx["fog_color"][0].get<float>();
                    effects.fogColorG = fx["fog_color"][1].get<float>();
                    effects.fogColorB = fx["fog_color"][2].get<float>();
                }
                if (fx.contains("sss_color") && fx["sss_color"].is_array() &&
                    fx["sss_color"].size() >= 3)
                {
                    effects.sssColorR = fx["sss_color"][0].get<float>();
                    effects.sssColorG = fx["sss_color"][1].get<float>();
                    effects.sssColorB = fx["sss_color"][2].get<float>();
                }
                cam->setScreenEffects(effects);
            }
            if (topLevel) scene->addObject(cam, uuid);
            else { cam->setUuid(uuid.empty() ? generateUuid() : uuid); cam->setParent(parent); }
            world->addCamera(cam, cam->getUuid());
            result = cam;
        }
        else if (type == "audio")
        {
            kObject *audioObj = new kObject();
            audioObj->setType(NODE_TYPE_AUDIO);
            audioObj->setName(name);
            audioObj->setActive(active);
            if (topLevel) scene->addObject(audioObj, uuid);
            else { audioObj->setUuid(uuid.empty() ? generateUuid() : uuid); audioObj->setParent(parent); }
            result = audioObj;
        }
        else if (type == "decal")
        {
            kDecal *decal = new kDecal();
            decal->setName(name);
            decal->setActive(active);
            decal->setStatic(obj.value("static", false));
            decal->setShaderType(obj.value("decal_shader", std::string("flat")));
            decal->setSurfaceOffset(obj.value("decal_offset", 0.01f));
            // Projection-depth fade is opt-in; older files omit it and stay
            // fully opaque across the whole projection volume.
            decal->setFadeByDistance(obj.value("decal_fade", false));
            // The projection volume is derived from the object's transform, so
            // the legacy decal_dir / decal_distance / decal_size keys are ignored.
            // Projection layer mask — which object layers this decal projects
            // onto. Older files omit it and fall back to all layers.
            decal->setProjectionLayerMask(
                static_cast<uint32_t>(obj.value("decal_layers", 4294967295u)));
            if (topLevel) scene->addObject(decal, uuid);
            else { decal->setUuid(uuid.empty() ? generateUuid() : uuid); decal->setParent(parent); }
            result = decal;
        }
        else if (type == "spline")
        {
            kSpline *spline = new kSpline();
            spline->setName(name);
            spline->setActive(active);
            spline->setStatic(obj.value("static", false));

            if (obj.contains("spline") && obj["spline"].is_object())
            {
                const json &sj = obj["spline"];
                std::vector<kVec3> pts;
                if (sj.contains("points") && sj["points"].is_array())
                {
                    for (const auto &pj : sj["points"])
                    {
                        pts.push_back(kVec3(pj.value("x", 0.0f),
                                            pj.value("y", 0.0f),
                                            pj.value("z", 0.0f)));
                    }
                }
                spline->setPoints(pts);
                spline->setClosedLoop(sj.value("closed", false));
                spline->setThickness(sj.value("thickness", 0.2f));
                spline->setSmoothness(sj.value("smoothness", 8));
                // Toggled last so the generated mesh is built once, with every
                // option already applied.
                spline->setGeneratePolygon(sj.value("generate_polygon", false));
            }

            if (topLevel) scene->addObject(spline, uuid);
            else { spline->setUuid(uuid.empty() ? generateUuid() : uuid); spline->setParent(parent); }

            // The extruded polygon needs a drawable material. Prefer the
            // spline's own material; when none was restored build a default one
            // so the tube is visible out of the box.
            if (am && spline->getGeneratePolygon() && spline->getMaterial() == nullptr)
            {
                kShader *shader = am->loadGlslFromResource("SHADER_MESH_PHONG");
                if (shader != nullptr)
                {
                    kMaterial *mat = am->createMaterial(shader);
                    if (mat != nullptr)
                    {
                        mat->setAmbientColor(kVec3(1.0f, 1.0f, 1.0f));
                        mat->setDiffuseColor(kVec3(0.5f, 0.5f, 0.5f));
                        spline->setMaterial(mat, /*setChildren*/ false);
                        spline->syncGeneratedMaterial();
                    }
                }
            }
            result = spline;
        }
        else
        {
            kObject *empty = new kObject();
            empty->setName(name);
            empty->setActive(active);
            if (topLevel) scene->addObject(empty, uuid);
            else { empty->setUuid(uuid.empty() ? generateUuid() : uuid); empty->setParent(parent); }
            result = empty;
        }

        if (!result) return nullptr;

        result->setPosition(pos);
        result->setRotation(kQuat(glm::radians(rotEu)));
        result->setScale(scl);
        // Tags: prefer the multi-tag array, falling back to the legacy single
        // "tag" string for files written by older builds.
        if (obj.contains("tags") && obj["tags"].is_array())
        {
            std::vector<kString> loadedTags;
            for (const auto &t : obj["tags"])
                if (t.is_string())
                    loadedTags.push_back(t.get<std::string>());
            result->setTags(loadedTags);
        }
        else
        {
            result->setTag(obj.value("tag", std::string("")));
        }
        // Layer bitmask (defaults to the "Default" layer).
        result->setLayerMask(obj.value("layer_mask", 1u));

        // Physics descriptor
        if (obj.contains("physics") && obj["physics"].is_object())
        {
            const json &phys = obj["physics"];
            kPhysicsObjectDesc &d = result->getPhysicsDesc();
            d.shape.type = (kPhysicsShapeType)phys.value("shape_type", 0);
            if (phys.contains("half_extents"))
            {
                const auto &he = phys["half_extents"];
                d.shape.halfExtents = kVec3(he.value("x", 0.5f), he.value("y", 0.5f), he.value("z", 0.5f));
            }
            d.shape.radius   = phys.value("radius", 0.5f);
            d.shape.height   = phys.value("height", 1.0f);
            // HeightField collider resolution requested by the editor (0 = auto).
            d.shape.heightSampleCount = phys.value("collision_resolution", 0);
            d.type           = (kPhysicsObjectType)phys.value("body_type", 0);
            d.mass           = phys.value("mass", 1.0f);
            d.friction       = phys.value("friction", 0.5f);
            d.restitution    = phys.value("restitution", 0.0f);
            d.linearDamping  = phys.value("linear_damping", 0.05f);
            d.angularDamping = phys.value("angular_damping", 0.05f);
            d.gravityFactor  = phys.value("gravity_factor", 1.0f);
            d.layer          = phys.value("layer", "Default");
            // Collider offset from the object's pivot (older files omit these).
            if (phys.contains("offset_position") && phys["offset_position"].is_object())
            {
                const auto &op = phys["offset_position"];
                d.offsetPosition = kVec3(op.value("x", 0.0f), op.value("y", 0.0f),
                                         op.value("z", 0.0f));
            }
            if (phys.contains("offset_rotation") && phys["offset_rotation"].is_object())
            {
                const auto &orr = phys["offset_rotation"];
                d.offsetRotation = kQuat(orr.value("w", 1.0f), orr.value("x", 0.0f),
                                         orr.value("y", 0.0f), orr.value("z", 0.0f));
            }
            result->setHasPhysicsDesc(true);
        }

        // Character controller descriptor
        if (obj.contains("character") && obj["character"].is_object())
        {
            const json &ch = obj["character"];
            kCharacterControllerDesc &cd = result->getCharacterDesc();
            cd.radius        = ch.value("radius", 0.3f);
            cd.height        = ch.value("height", 1.8f);
            cd.mass          = ch.value("mass", 80.0f);
            cd.friction      = ch.value("friction", 0.5f);
            cd.gravityFactor = ch.value("gravity_factor", 1.0f);
            cd.slopeLimit    = ch.value("slope_limit", 45.0f);
            cd.stepHeight    = ch.value("step_height", 0.3f);
            cd.layer         = ch.value("layer", "Default");
            result->setHasCharacterDesc(true);
        }

        // Navigation surface descriptor
        if (obj.contains("navmesh_surface") && obj["navmesh_surface"].is_object())
        {
            const json &nm = obj["navmesh_surface"];
            kNavMeshDesc &nd = result->getNavMeshDesc();
            nd.useArea = nm.value("use_area", false);
            if (nm.contains("area_size"))
            {
                const auto &as = nm["area_size"];
                nd.areaSize = kVec3(as.value("x", 20.0f), as.value("y", 10.0f), as.value("z", 20.0f));
            }
            nd.config.cellSize      = nm.value("cell_size", 0.3f);
            nd.config.cellHeight    = nm.value("cell_height", 0.2f);
            nd.config.agentHeight   = nm.value("agent_height", 2.0f);
            nd.config.agentRadius   = nm.value("agent_radius", 0.6f);
            nd.config.agentMaxClimb = nm.value("agent_max_climb", 0.9f);
            nd.config.agentMaxSlope = nm.value("agent_max_slope", 45.0f);
            nd.config.tileSize      = nm.value("tile_size", 48.0f);
            result->setHasNavMeshDesc(true);
        }

        // Scripts — register the compiled bytecode so startScripts() runs them.
        if (obj.contains("script") && obj["script"].is_array())
        {
            for (const auto &sj : obj["script"])
            {
                kScript s;
                s.uuid       = sj.value("uuid", generateUuid());
                s.scriptUuid = sj.value("script_uuid", std::string(""));
                s.fileName   = sj.value("file_name", std::string(""));
                s.checksum   = sj.value("checksum", std::string(""));
                s.isActive   = sj.value("active", true);

                if (sj.contains("variables") && sj["variables"].is_array())
                {
                    for (const auto &vj : sj["variables"])
                    {
                        kScriptVarBinding vb;
                        vb.name      = vj.value("name", std::string(""));
                        vb.typeName  = vj.value("type", std::string(""));
                        vb.valueStr  = vj.value("value_str", std::string(""));
                        vb.valueBool = vj.value("value_bool", false);
                        vb.assigned  = vj.value("assigned", false);
                        if (vj.contains("value") && vj["value"].is_array() &&
                            vj["value"].size() == 3)
                            for (int i = 0; i < 3; ++i)
                                vb.valueFloat[i] = vj["value"][i].get<float>();
                        s.variableBindings.push_back(vb);
                    }
                }

                kString sid = s.scriptUuid.empty() ? s.uuid : s.scriptUuid;
                if (!sid.empty() && world->getScriptManager())
                {
                    fs::path kbc = dataRoot / "Library" / "Scripts" / (sid + ".kbc");
                    world->getScriptManager()->registerScriptAsset(
                        sid, "", K_SCRIPT_TEXT, kbc.string());
                }
                result->addScript(s);
            }
        }

        // Audio sources
        if (obj.contains("audio_sources") && obj["audio_sources"].is_array())
        {
            for (const auto &aj : obj["audio_sources"])
            {
                kAudioSource as;
                as.uuid         = aj.value("uuid", generateUuid());
                as.name         = aj.value("name", std::string("Audio Source"));
                as.audioFile    = aj.value("audio_file", std::string(""));
                as.isActive     = aj.value("active", true);
                as.playOnAwake  = aj.value("play_on_awake", false);
                as.loop         = aj.value("loop", false);
                as.volume       = aj.value("volume", 1.0f);
                as.pitch        = aj.value("pitch", 1.0f);
                as.spatialize   = aj.value("spatialize", true);
                as.attenuationModel = aj.value("attenuation_model", 2);
                as.minDistance  = aj.value("min_distance", 1.0f);
                as.maxDistance  = aj.value("max_distance", 100.0f);
                as.fadeIn       = aj.value("fade_in", 0.0f);
                as.fadeOut      = aj.value("fade_out", 0.0f);
                as.crossFadeTarget = aj.value("cross_fade_target", std::string(""));
                as.crossFadeDuration = aj.value("cross_fade_duration", 0.0f);
                result->addAudioSource(as);
            }
        }

        // Audio listeners
        if (obj.contains("audio_listeners") && obj["audio_listeners"].is_array())
        {
            for (const auto &lj : obj["audio_listeners"])
            {
                kAudioListener al;
                al.uuid    = lj.value("uuid", generateUuid());
                al.isActive = lj.value("active", true);
                result->addAudioListener(al);
            }
        }

        // Particle systems
        if (obj.contains("particle") && obj["particle"].is_array())
        {
            for (const auto &pj : obj["particle"])
            {
                kParticle p;
                p.fromJson(pj);
                if (p.uuid.empty())
                    p.uuid = generateUuid();
                result->addParticle(p);
            }
        }
        // Children
        if (obj.contains("children") && obj["children"].is_array())
            for (const auto &child : obj["children"])
                loadRuntimeObject(child, scene, world, am, dataRoot, result);

        return result;
    }

    bool kWorld::loadFromFile(const kString &path)
    {
        namespace fs = std::filesystem;

        if (!assetManager)
        {
            printf("kWorld::loadFromFile: no asset manager set.\n");
            return false;
        }

        json data;

        // When running from a package, read the world JSON from the VFS.
        if (kFileSystem::isPackaged())
        {
            kString worldJson = kFileSystem::readFileString("scene.world");
            if (worldJson.empty())
            {
                // Try the path as-is (may be a relative path)
                worldJson = kFileSystem::readFileString(path);
            }
            if (worldJson.empty())
            {
                printf("kWorld::loadFromFile: cannot read '%s' from package.\n", path.c_str());
                return false;
            }
            try { data = json::parse(worldJson); }
            catch (const std::exception &e)
            {
                printf("kWorld::loadFromFile: parse error: %s\n", e.what());
                return false;
            }
        }
        else
        {
            std::ifstream f(path);
            if (!f.is_open())
            {
                printf("kWorld::loadFromFile: cannot open '%s'.\n", path.c_str());
                return false;
            }

            try { data = json::parse(f); }
            catch (const std::exception &e)
            {
                printf("kWorld::loadFromFile: parse error: %s\n", e.what());
                return false;
            }
        }

        fs::path dataRoot = kFileSystem::isPackaged()
            ? fs::path()
            : fs::path(path).parent_path();

        if (!data.contains("scenes") || !data["scenes"].is_array())
            return false;

        // Restore named physics layers (default is just "Default").
        if (data.contains("physics_layers") && data["physics_layers"].is_array())
        {
            std::vector<std::string> layers;
            for (const auto &l : data["physics_layers"])
                if (l.is_string())
                    layers.push_back(l.get<std::string>());
            if (!layers.empty())
                setPhysicsLayers(layers);
        }

        for (const auto &sceneJson : data["scenes"])
        {
            std::string sceneUuid = sceneJson.value("uuid", "");
            std::string sceneName = sceneJson.value("name", "Scene");
            kScene *scene = createScene(sceneName, sceneUuid);
            scene->setActive(sceneJson.value("active", true));

            if (sceneJson.contains("ambient_light"))
            {
                const auto &al = sceneJson["ambient_light"];
                scene->setAmbientLightColor(kVec3(al.value("r", 0.1f), al.value("g", 0.1f), al.value("b", 0.1f)));
            }
            scene->setShadowsEnabled(sceneJson.value("shadows_enabled", true));
            scene->setShadowBias(sceneJson.value("shadow_bias", 0.0f));
            scene->setShadowNormalBias(sceneJson.value("shadow_normal_bias", 0.0003f));
            scene->setShadowNormalOffset(sceneJson.value("shadow_normal_offset", 1.5f));
            scene->setShadowMapResolution(sceneJson.value("shadow_map_resolution", 2048));
            scene->setShadowSoftness(sceneJson.value("shadow_softness", 1.5f));
            scene->setSkyboxAmbientEnabled(sceneJson.value("skybox_ambient_enabled", false));
            scene->setSkyboxAmbientStrength(sceneJson.value("skybox_ambient_strength", 1.0f));

            if (sceneJson.contains("objects") && sceneJson["objects"].is_array())
                for (const auto &objJson : sceneJson["objects"])
                    loadRuntimeObject(objJson, scene, this, assetManager, dataRoot, nullptr);
        }

        // Use the first registered camera as the main render camera.
        if (!cameras.empty())
            mainCamera = cameras.front();

        // The file stem doubles as the world's display name (see getName()).
        name = fs::path(path).stem().string();

        return true;
    }

    // -----------------------------------------------------------------------
    // Runtime world operations (async open world / clear world / clear scene)
    // -----------------------------------------------------------------------

    kScene *kWorld::getActiveScene()
    {
        for (kScene *scene : scenes)
            if (scene && scene->getActive())
                return scene;
        return scenes.empty() ? nullptr : scenes.front();
    }

    bool kWorld::openWorldAsync(const kString &path, kWorldOpenMode mode)
    {
        if (path.empty())
            return false;
        if (worldLoadActive || pendingOp != kWorldOp::None)
            return false;

        pendingOp         = (mode == kWorldOpenMode::Merge) ? kWorldOp::OpenMerge : kWorldOp::OpenReplace;
        pendingOpPath     = path;
        worldLoadFailed   = false;
        worldLoadError.clear();
        worldLoadProgress = 0.0f;
        return true;
    }

    void kWorld::requestClearWorld()
    {
        if (worldLoadActive || pendingOp != kWorldOp::None || scenes.empty())
            return;
        pendingOp     = kWorldOp::ClearWorld;
        pendingOpPath.clear();
    }

    void kWorld::requestClearScene()
    {
        if (worldLoadActive || pendingOp != kWorldOp::None || !getActiveScene())
            return;
        pendingOp     = kWorldOp::ClearScene;
        pendingOpPath.clear();
    }

    kWorld::kWorldOp kWorld::takePendingWorldOp(kString &outPath)
    {
        const kWorldOp op = pendingOp;
        outPath   = pendingOpPath;
        pendingOp = kWorldOp::None;
        pendingOpPath.clear();
        return op;
    }

    namespace
    {
        // Deletes @p node and its whole subtree. The top-level node must already
        // have been unlinked from its scene (see clearSceneObjects).
        void deleteNodeTree(kObject *node)
        {
            if (!node)
                return;
            const std::vector<kObject *> kids = node->getChildren();
            for (kObject *child : kids)
                deleteNodeTree(child);
            node->getChildren().clear();
            delete node;
        }

        // Removes and deletes every top-level object of @p scene while keeping
        // the scene (and its root node) alive.
        void clearSceneObjects(kWorld *world, kScene *scene)
        {
            if (!world || !scene || !scene->getRootNode())
                return;

            kObject *root = scene->getRootNode();
            const std::vector<kObject *> kids = root->getChildren();
            for (kObject *child : kids)
            {
                if (!child)
                    continue;
                switch (child->getType())
                {
                    case NODE_TYPE_LIGHT:
                        scene->removeLight(static_cast<kLight *>(child));
                        break;
                    case NODE_TYPE_MESH:
                        scene->removeMesh(static_cast<kMesh *>(child));
                        break;
                    default:
                        // Cameras are registered with the world as well.
                        if (child->getType() == NODE_TYPE_CAMERA)
                            world->removeCamera(static_cast<kCamera *>(child));
                        scene->removeObject(child);
                        break;
                }
                deleteNodeTree(child);
            }
            root->getChildren().clear();
        }
    }

    void kWorld::suspendSimulationForSceneChange()
    {
        worldLoadResumeScripts   = scriptsRunning;
        worldLoadResumePhysics   = physicsRunning;
        worldLoadResumeParticles = particlesRunning;

        if (scriptsRunning)
            stopScripts();   // dispatches OnDestroy(), releases the instances
        if (physicsRunning)
            stopPhysics();
        if (particlesRunning)
            stopParticles();
    }

    void kWorld::resumeSimulationAfterSceneChange()
    {
        const bool scripts   = worldLoadResumeScripts;
        const bool physics   = worldLoadResumePhysics;
        const bool particles = worldLoadResumeParticles;
        worldLoadResumeScripts = worldLoadResumePhysics = worldLoadResumeParticles = false;

        if (particles)
            startParticles();
        if (physics)
            startPhysics();
        if (scripts)
            startScripts();  // Awake() + Start() across the new object set
    }

    void kWorld::failWorldLoad(const kString &message)
    {
        if (worldLoadParseThread.joinable())
            worldLoadParseThread.join();

        worldLoadFailed   = true;
        worldLoadError    = message;
        worldLoadActive   = false;
        worldLoadPhase    = 0;
        worldLoadProgress = 1.0f;
        printf("kWorld::openWorld: %s\n", message.c_str());

        worldLoadData = json();
        worldLoadOldScenes.clear();
        worldLoadNewScenes.clear();
        worldLoadSceneIndex = worldLoadObjectIndex = 0;
        worldLoadTotalObjects = worldLoadLoadedObjects = 0;

        // Resumes only if the simulation had already been suspended.
        resumeSimulationAfterSceneChange();
    }

    void kWorld::beginWorldLoad(const kString &path)
    {
        if (!assetManager)
        {
            worldLoadFailed   = true;
            worldLoadError    = "no asset manager set";
            worldLoadProgress = 1.0f;
            return;
        }

        if (worldLoadParseThread.joinable())
            worldLoadParseThread.join();

        worldLoadActive       = true;
        worldLoadPhase        = 1;
        worldLoadProgress     = 0.0f;
        worldLoadFailed       = false;
        worldLoadError.clear();
        worldLoadPath         = path;
        worldLoadData         = json();
        worldLoadParseError.clear();
        {
            std::lock_guard<std::mutex> lock(worldLoadParseMutex);
            worldLoadParseDone = false;
        }
        worldLoadOldScenes.clear();
        worldLoadOldSceneIndex = 0;
        worldLoadNewScenes.clear();
        worldLoadSceneIndex = 0;
        worldLoadObjectIndex = 0;
        worldLoadTotalObjects = 0;
        worldLoadLoadedObjects = 0;

        // Read + parse the (potentially large) JSON on a worker thread. Pure
        // CPU work, never touches the scene graph or GL; the main thread joins
        // it in updateWorldLoad() once it reports done.
        worldLoadParseThread = std::thread([this, path]() {
            json data;
            kString err;
            try
            {
                kString text;
                if (kFileSystem::isPackaged())
                    text = kFileSystem::readFileString(path);
                if (text.empty())
                {
                    std::ifstream f(path);
                    if (f.is_open())
                    {
                        std::stringstream ss;
                        ss << f.rdbuf();
                        text = ss.str();
                    }
                }
                if (text.empty())
                    text = kFileSystem::readFileString(path);
                if (text.empty())
                    throw std::runtime_error("cannot open file: " + path);
                data = json::parse(text);
            }
            catch (const std::exception &e)
            {
                err = e.what();
            }
            std::lock_guard<std::mutex> lock(worldLoadParseMutex);
            worldLoadData       = std::move(data);
            worldLoadParseError = err;
            worldLoadParseDone  = true;
        });
    }

    void kWorld::updateWorldLoad()
    {
        using Clock = std::chrono::steady_clock;
        const Clock::time_point start = Clock::now();
        const auto overBudget = [&start]() {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       Clock::now() - start).count() >= 8;
        };

        // --- Start a queued operation at this frame boundary -----------------
        // Hosts that manage the scene graph themselves (the editor) disable
        // auto-processing and take queued ops via takePendingWorldOp().
        if (!worldLoadActive && autoProcessWorldOps && pendingOp != kWorldOp::None)
        {
            const kWorldOp op   = pendingOp;
            const kString  path = pendingOpPath;
            pendingOp     = kWorldOp::None;
            pendingOpPath.clear();

            if (op == kWorldOp::ClearWorld)
            {
                suspendSimulationForSceneChange();
                for (kScene *scene : scenes)
                    clearSceneObjects(this, scene);
                mainCamera = cameras.empty() ? nullptr : cameras.front();
                resumeSimulationAfterSceneChange();
                return;
            }
            if (op == kWorldOp::ClearScene)
            {
                suspendSimulationForSceneChange();
                clearSceneObjects(this, getActiveScene());
                if (!cameras.empty())
                {
                    const bool stillRegistered =
                        std::find(cameras.begin(), cameras.end(), mainCamera) != cameras.end();
                    if (!stillRegistered)
                        mainCamera = cameras.front();
                }
                else
                {
                    mainCamera = nullptr;
                }
                resumeSimulationAfterSceneChange();
                return;
            }

            worldLoadMode = (op == kWorldOp::OpenMerge) ? kWorldOpenMode::Merge
                                                        : kWorldOpenMode::Replace;
            beginWorldLoad(path);
            if (!worldLoadActive)
                return;
        }

        if (!worldLoadActive)
            return;

        while (worldLoadActive)
        {
            switch (worldLoadPhase)
            {
            case 1: // Parse (worker thread) and tear the simulation down.
            {
                {
                    std::lock_guard<std::mutex> lock(worldLoadParseMutex);
                    if (!worldLoadParseDone)
                        return;
                }
                if (worldLoadParseThread.joinable())
                    worldLoadParseThread.join();

                kString err;
                {
                    std::lock_guard<std::mutex> lock(worldLoadParseMutex);
                    err = worldLoadParseError;
                }
                if (!err.empty())
                {
                    failWorldLoad("failed to load '" + worldLoadPath + "': " + err);
                    return;
                }
                if (!worldLoadData.contains("scenes") || !worldLoadData["scenes"].is_array())
                {
                    failWorldLoad("failed to load '" + worldLoadPath + "': no scenes array");
                    return;
                }

                worldLoadTotalObjects = 0;
                for (const auto &sceneJson : worldLoadData["scenes"])
                    if (sceneJson.contains("objects") && sceneJson["objects"].is_array())
                        worldLoadTotalObjects += sceneJson["objects"].size();
                worldLoadLoadedObjects = 0;

                const std::filesystem::path p(worldLoadPath);
                worldLoadDataRoot = kFileSystem::isPackaged()
                                        ? kString()
                                        : p.parent_path().string();

                // The current simulation drives the scene graph that is about
                // to be replaced/extended: suspend it while the load streams.
                suspendSimulationForSceneChange();

                worldLoadOldScenes.clear();
                worldLoadOldSceneIndex = 0;
                worldLoadNewScenes.clear();
                worldLoadSceneIndex = 0;
                worldLoadObjectIndex = 0;

                if (worldLoadMode == kWorldOpenMode::Replace)
                {
                    worldLoadOldScenes = scenes; // copy: the vector is mutated below
                    worldLoadOldSceneIndex = 0;
                    worldLoadProgress = 0.05f;
                    worldLoadPhase = 2;
                }
                else
                {
                    worldLoadProgress = 0.1f;
                    worldLoadPhase = 3;
                }
                break;
            }
            case 2: // Replace: delete the previous scenes (cameras first).
            {
                while (!cameras.empty())
                {
                    kCamera *cam = cameras.back();
                    removeCamera(cam);
                    delete cam;
                    if (overBudget())
                        return;
                }
                while (worldLoadOldSceneIndex < worldLoadOldScenes.size())
                {
                    kScene *oldScene = worldLoadOldScenes[worldLoadOldSceneIndex];
                    if (oldScene)
                    {
                        clearSceneObjects(this, oldScene);
                        removeScene(oldScene);
                        if (oldScene->getRootNode())
                            delete oldScene->getRootNode();
                        delete oldScene;
                    }
                    ++worldLoadOldSceneIndex;
                    if (overBudget())
                        return;
                }
                worldLoadOldScenes.clear();
                worldLoadOldSceneIndex = 0;
                worldLoadProgress = 0.1f;
                worldLoadPhase = 3;
                break;
            }
            case 3: // Create the new scenes with their per-scene settings.
            {
                const auto &scenesJson = worldLoadData["scenes"];
                while (worldLoadSceneIndex < scenesJson.size())
                {
                    const auto &sj = scenesJson[worldLoadSceneIndex];
                    kString sceneUuid = sj.value("uuid", "");
                    kString sceneName = sj.value("name", "Scene");
                    kScene *scene = createScene(sceneName, sceneUuid);
                    scene->setActive(sj.value("active", true));

                    if (sj.contains("ambient_light") && sj["ambient_light"].is_object())
                    {
                        const auto &al = sj["ambient_light"];
                        scene->setAmbientLightColor(kVec3(al.value("r", 0.1f),
                                                          al.value("g", 0.1f),
                                                          al.value("b", 0.1f)));
                    }
                    scene->setShadowsEnabled(sj.value("shadows_enabled", true));
                    scene->setShadowBias(sj.value("shadow_bias", 0.0f));
                    scene->setShadowNormalBias(sj.value("shadow_normal_bias", 0.0003f));
                    scene->setShadowNormalOffset(sj.value("shadow_normal_offset", 1.5f));
                    scene->setShadowMapResolution(sj.value("shadow_map_resolution", 2048));
                    scene->setShadowSoftness(sj.value("shadow_softness", 1.5f));
                    scene->setSkyboxAmbientEnabled(sj.value("skybox_ambient_enabled", false));
                    scene->setSkyboxAmbientStrength(sj.value("skybox_ambient_strength", 1.0f));

                    worldLoadNewScenes.push_back(scene);
                    ++worldLoadSceneIndex;
                    if (overBudget())
                        return;
                }
                worldLoadSceneIndex = 0;
                worldLoadObjectIndex = 0;
                worldLoadProgress = 0.15f;
                worldLoadPhase = 4;
                break;
            }
            case 4: // Stream objects in, budgeted per frame.
            {
                const auto &scenesJson = worldLoadData["scenes"];
                const std::filesystem::path dataRoot =
                    worldLoadDataRoot.empty() ? std::filesystem::path()
                                              : std::filesystem::path(worldLoadDataRoot);
                while (worldLoadSceneIndex < scenesJson.size())
                {
                    const auto &sj = scenesJson[worldLoadSceneIndex];
                    kScene *target = (worldLoadSceneIndex < worldLoadNewScenes.size())
                                         ? worldLoadNewScenes[worldLoadSceneIndex]
                                         : nullptr;
                    if (!target || !sj.contains("objects") || !sj["objects"].is_array())
                    {
                        ++worldLoadSceneIndex;
                        worldLoadObjectIndex = 0;
                        continue;
                    }
                    const auto &objects = sj["objects"];
                    while (worldLoadObjectIndex < objects.size())
                    {
                        loadRuntimeObject(objects[worldLoadObjectIndex], target, this,
                                          assetManager, dataRoot, nullptr);
                        ++worldLoadObjectIndex;
                        ++worldLoadLoadedObjects;
                        if (worldLoadTotalObjects > 0)
                            worldLoadProgress = 0.15f + 0.8f *
                                ((float)worldLoadLoadedObjects / (float)worldLoadTotalObjects);
                        if (overBudget())
                            return;
                    }
                    ++worldLoadSceneIndex;
                    worldLoadObjectIndex = 0;
                }
                worldLoadProgress = 0.95f;
                worldLoadPhase = 5;
                break;
            }
            case 5: // Finalize: camera, identity, physics layers, resume.
            {
                if (mainCamera == nullptr && !cameras.empty())
                    mainCamera = cameras.front();

                if (worldLoadMode == kWorldOpenMode::Replace)
                {
                    if (worldLoadData.contains("uuid") && worldLoadData["uuid"].is_string())
                    {
                        const kString loadedUuid = worldLoadData["uuid"].get<std::string>();
                        if (!loadedUuid.empty())
                            setUuid(loadedUuid);
                    }
                    name = std::filesystem::path(worldLoadPath).stem().string();

                    if (worldLoadData.contains("physics_layers") &&
                        worldLoadData["physics_layers"].is_array())
                    {
                        std::vector<std::string> layers;
                        for (const auto &l : worldLoadData["physics_layers"])
                            if (l.is_string())
                                layers.push_back(l.get<std::string>());
                        if (!layers.empty())
                            setPhysicsLayers(layers);
                    }
                }

                worldLoadData = json();
                worldLoadOldScenes.clear();
                worldLoadNewScenes.clear();
                worldLoadSceneIndex = worldLoadObjectIndex = 0;
                worldLoadTotalObjects = worldLoadLoadedObjects = 0;
                worldLoadActive   = false;
                worldLoadPhase    = 0;
                worldLoadProgress = 1.0f;
                worldLoadFailed   = false;
                worldLoadError.clear();
                resumeSimulationAfterSceneChange();
                return;
            }
            default:
                worldLoadActive = false;
                worldLoadPhase = 0;
                worldLoadProgress = 1.0f;
                return;
            }
        }
    }
}
