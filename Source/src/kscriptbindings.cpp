#include "kscriptbindings.h"
#include "kscriptgraph.h"
#include "kobject.h"
#include "kinputmanager.h"
#include "kaudio.h"
#include "kaudiomanager.h"
#include "kaudiosource.h"
#include "kanimator.h"
#include "kskelanimation.h"
#include "kmesh.h"
#include "kmaterial.h"
#include "kphysicsmanager.h"
#include "kphysicsobject.h"
#include "kcharactercontroller.h"
#include "kworld.h"
#include "kcamera.h"
#include "klight.h"
#include "kdecal.h"
#include "kcursor.h"
#include "kfilesystem.h"

#include <nlohmann/json.hpp>

#include <new>
#include <memory>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <atomic>
#include <exception>
#include <fstream>
#include <string>
#include <vector>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <functional>
#include <unordered_map>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

namespace kemena
{
    // The manager whose scripts are currently being driven. getSelf() and the
    // time accessors resolve through this. Each kWorld owns its own manager and
    // sets this in its constructor (registerScriptBindings); when several worlds
    // exist (e.g. editor previews), the world about to run scripts must reclaim
    // it via setActiveScriptContext() — see kWorld::updateScripts().
    static kScriptManager *g_boundManager = nullptr;

    // World whose scene objects receive cinematic playback transforms. Set by
    // kWorld at the start of every script-dispatch pass (setActiveScriptWorld),
    // same lifetime rules as g_boundManager above.
    static kWorld *g_boundWorld = nullptr;

    // Stable script handles for widgets inside in-game UI layouts. AngelScript
    // sees one handle type per widget kind (kUiText, kUiImage, ...); they all
    // wrap a kUiWidget. Handles are cached so repeated lookups share a pointer
    // and stay valid for the lifetime of the process.
    static std::vector<std::unique_ptr<kUiWidget>> g_uiWidgetHandles;

    kUiWidget *uiScriptWidgetHandle(const kString &objectUuid, int widgetId, int kind)
    {
        for (const auto &h : g_uiWidgetHandles)
            if (h && h->objectUuid == objectUuid && h->widgetId == widgetId && h->kind == kind)
                return h.get();
        auto h = std::make_unique<kUiWidget>();
        h->objectUuid = objectUuid;
        h->widgetId   = widgetId;
        h->kind       = kind;
        kUiWidget *raw = h.get();
        g_uiWidgetHandles.push_back(std::move(h));
        return raw;
    }

    // Read-only UI widget handle accessors.
    static int     uiWidgetGetWidgetId(kUiWidget *w)   { return w ? w->widgetId : -1; }
    static int     uiWidgetGetKind(kUiWidget *w)       { return w ? w->kind : -1; }
    static kString uiWidgetGetObjectUuid(kUiWidget *w) { return w ? w->objectUuid : kString(); }
    static bool    uiWidgetIsValid(kUiWidget *w)
    {
        return w != nullptr && !w->objectUuid.empty() && w->widgetId >= 0;
    }

    // -----------------------------------------------------------------------
    // kVec3 value type helpers
    // -----------------------------------------------------------------------

    static void vec3DefaultCtor(void *mem)                  { new (mem) kVec3(0.0f); }
    static void vec3InitCtor(float x, float y, float z, void *mem) { new (mem) kVec3(x, y, z); }
    static void vec3CopyCtor(const kVec3 &other, void *mem) { new (mem) kVec3(other); }

    static kVec3 vec3Add(const kVec3 &a, const kVec3 &b) { return a + b; }
    static kVec3 vec3Sub(const kVec3 &a, const kVec3 &b) { return a - b; }
    static kVec3 vec3MulF(const kVec3 &a, float s)       { return a * s; }
    static kVec3 vec3Neg(const kVec3 &a)                 { return -a; }
    static bool  vec3Equals(const kVec3 &a, const kVec3 &b) { return a == b; }
    static float vec3Length(const kVec3 &a)              { return glm::length(a); }
    static kVec3 vec3Normalized(const kVec3 &a)
    {
        float len = glm::length(a);
        return len > 0.0f ? a / len : kVec3(0.0f);
    }
    static float vec3Dot(const kVec3 &a, const kVec3 &b)   { return glm::dot(a, b); }
    static kVec3 vec3Cross(const kVec3 &a, const kVec3 &b) { return glm::cross(a, b); }

    // -----------------------------------------------------------------------
    // kObject method wrappers (object-first calling convention)
    // -----------------------------------------------------------------------

    static kString objGetName(kObject *o)                       { return o->getName(); }
    static void    objSetName(kObject *o, const kString &n)     { o->setName(n); }
    static kString objGetUuid(kObject *o)                       { return o->getUuid(); }

    static kString objGetTag(kObject *o)                        { return o->getTag(); }
    static void    objSetTag(kObject *o, const kString &t)      { o->setTag(t); }
    static bool    objCompareTag(kObject *o, const kString &t)  { return o->compareTag(t); }

    static kVec3 objGetPosition(kObject *o)                     { return o->getPosition(); }
    static void  objSetPosition(kObject *o, const kVec3 &v)     { o->setPosition(v); }
    static kVec3 objGetGlobalPosition(kObject *o)               { return o->getGlobalPosition(); }

    static kVec3 objGetScale(kObject *o)                        { return o->getScale(); }
    static void  objSetScale(kObject *o, const kVec3 &v)        { o->setScale(v); }

    // Rotation is exposed to scripts as Euler angles in degrees, which are far
    // friendlier than quaternions for gameplay code.
    static kVec3 objGetRotation(kObject *o)                     { return o->getRotationEuler(); }
    static void  objSetRotation(kObject *o, const kVec3 &deg)
    {
        o->setRotation(kQuat(glm::radians(deg)));
    }

    static kVec3 objForward(kObject *o)                         { return o->calculateForward(); }
    static kVec3 objRight(kObject *o)                           { return o->calculateRight(); }
    static kVec3 objUp(kObject *o)                              { return o->calculateUp(); }

    static void  objRotate(kObject *o, const kVec3 &axis, float spd) { o->rotate(axis, spd); }
    static void  objTranslate(kObject *o, const kVec3 &delta)
    {
        o->setPosition(o->getPosition() + delta);
    }

    static bool  objGetActive(kObject *o)                       { return o->getActive(); }
    static void  objSetActive(kObject *o, bool a)               { o->setActive(a); }
    static kObject *objGetParent(kObject *o)                    { return o->getParent(); }

    // -----------------------------------------------------------------------
    // Global functions
    // -----------------------------------------------------------------------

    static kObject *scriptGetSelf()
    {
        return g_boundManager ? g_boundManager->getActiveObject() : nullptr;
    }

    // Destroys a GameObject at runtime: releases its physics body (if any),
    // hides it, and flags it so the script/scene-graph walks skip it (its
    // scripts stop dispatching). The node stays parented so the editor can
    // restore it when Play stops.
    static void scriptDestroyObject(kObject *o)
    {
        if (o == nullptr)
            return;

        if (kPhysicsObject *body = o->getPhysicsObject())
        {
            if (g_boundManager != nullptr)
                if (kPhysicsManager *pm = g_boundManager->getPhysicsManager())
                    pm->destroyObject(body);
            o->detachPhysics();
        }

        o->setActive(false);
        o->setDestroyed(true);
    }

    static float scriptDeltaTime()
    {
        return g_boundManager ? g_boundManager->getDeltaTime() : 0.0f;
    }
    static float scriptFixedDeltaTime()
    {
        return g_boundManager ? g_boundManager->getFixedDeltaTime() : 0.0f;
    }
    static bool scriptGetAction(const kString &action)
    {
        kInputManager *im = g_boundManager ? g_boundManager->getInputManager() : nullptr;
        return im ? im->getAction(action) : false;
    }
    static bool scriptGetActionPressed(const kString &action)
    {
        kInputManager *im = g_boundManager ? g_boundManager->getInputManager() : nullptr;
        return im ? im->getActionPressed(action) : false;
    }
    static bool scriptGetActionReleased(const kString &action)
    {
        kInputManager *im = g_boundManager ? g_boundManager->getInputManager() : nullptr;
        return im ? im->getActionReleased(action) : false;
    }
    static float scriptGetAxis(const kString &action)
    {
        kInputManager *im = g_boundManager ? g_boundManager->getInputManager() : nullptr;
        return im ? im->getAxis(action) : 0.0f;
    }
    static void scriptSetCursor(const kString &name)
    {
        kCursor::set(name);
    }
    static void scriptResetCursor()
    {
        kCursor::reset();
    }
    static bool scriptHasCursor(const kString &name)
    {
        return kCursor::has(name);
    }
    static void scriptPrint(const kString &msg)
    {
        kScriptManager::handleScriptPrint(msg.c_str());
    }
    static bool particleGetActive(kObject *o)
    {
        auto &parts = o->getParticles();
        return !parts.empty() && parts[0].isActive;
    }
    static void particleSetActive(kObject *o, bool a)
    {
        auto &parts = o->getParticles();
        if (!parts.empty()) parts[0].isActive = a;
    }

    // -----------------------------------------------------------------------
    // Audio wrappers
    // -----------------------------------------------------------------------

    static kAudioManager *scriptAudioManager()
    {
        return g_boundManager ? g_boundManager->getAudioManager() : nullptr;
    }

    static kAudio *scriptLoadAudio(const kString &path)
    {
        kAudioManager *am = scriptAudioManager();
        return am ? am->loadAudio(path) : nullptr;
    }

    static void scriptUnloadAudio(kAudio *clip)
    {
        kAudioManager *am = scriptAudioManager();
        if (am)
            am->unloadAudio(clip);
    }

    static void scriptPlayAudio(const kString &path, bool loop, float volume, float pitch)
    {
        kAudio *clip = scriptLoadAudio(path);
        if (!clip)
            return;
        clip->setLooping(loop);
        clip->setVolume(volume);
        clip->setPitch(pitch);
        clip->play();
    }

    static void scriptStopAllAudio()
    {
        kAudioManager *am = scriptAudioManager();
        if (am)
            am->stopAll();
    }

    static void scriptSetMasterVolume(float volume)
    {
        kAudioManager *am = scriptAudioManager();
        if (am)
            am->setMasterVolume(volume);
    }

    static float scriptGetMasterVolume()
    {
        kAudioManager *am = scriptAudioManager();
        return am ? am->getMasterVolume() : 1.0f;
    }

    static void scriptSetListenerPosition(const kVec3 &pos)
    {
        kAudioManager *am = scriptAudioManager();
        if (am)
            am->setListenerPosition(pos);
    }

    static void scriptSetListenerDirection(const kVec3 &fwd, const kVec3 &up)
    {
        kAudioManager *am = scriptAudioManager();
        if (am)
            am->setListenerDirection(fwd, up);
    }

    static void scriptSetListenerVelocity(const kVec3 &vel)
    {
        kAudioManager *am = scriptAudioManager();
        if (am)
            am->setListenerVelocity(vel);
    }

    // kAudio methods.
    static void  audioPlay(kAudio *a)                       { if (a) a->play(); }
    static void  audioStop(kAudio *a)                       { if (a) a->stop(); }
    static void  audioPause(kAudio *a)                      { if (a) a->pause(); }
    static void  audioResume(kAudio *a)                     { if (a) a->resume(); }
    static void  audioSetLooping(kAudio *a, bool loop)      { if (a) a->setLooping(loop); }
    static void  audioSetVolume(kAudio *a, float v)         { if (a) a->setVolume(v); }
    static void  audioSetPitch(kAudio *a, float p)          { if (a) a->setPitch(p); }
    static void  audioSetPosition(kAudio *a, const kVec3 &v){ if (a) a->setPosition(v); }
    static void  audioSetVelocity(kAudio *a, const kVec3 &v){ if (a) a->setVelocity(v); }
    static void  audioSetSpatial(kAudio *a, bool s)         { if (a) a->setSpatialization(s); }
    static void  audioSetMinDist(kAudio *a, float d)        { if (a) a->setMinDistance(d); }
    static void  audioSetMaxDist(kAudio *a, float d)        { if (a) a->setMaxDistance(d); }
    static void  audioSetAttenuation(kAudio *a, int m)      { if (a) a->setAttenuationModel(m); }
    static void  audioSetRolloff(kAudio *a, float r)        { if (a) a->setRolloff(r); }
    static void  audioFadeIn(kAudio *a, float d, float target) { if (a) a->fadeIn(d, target); }
    static void  audioFadeOut(kAudio *a, float d, bool stop)   { if (a) a->fadeOut(d, stop); }
    static float audioGetVolume(kAudio *a)                  { return a ? a->getVolume() : 0.0f; }
    static float audioGetFadeVolume(kAudio *a)              { return a ? a->getFadeVolume() : 0.0f; }
    static bool  audioIsFading(kAudio *a)                   { return a ? a->isFading() : false; }
    static bool  audioIsPlaying(kAudio *a)                  { return a ? a->isPlaying() : false; }
    static bool  audioIsPaused(kAudio *a)                   { return a ? a->isPaused() : false; }
    static bool  audioIsLooping(kAudio *a)                  { return a ? a->isLooping() : false; }

    /** @brief Cross-fades from @p from to a new clip loaded from @p targetFile. */
    static kAudio *scriptCrossFadeAudio(kAudio *from, const kString &targetFile, float duration)
    {
        kAudioManager *am = scriptAudioManager();
        return am ? am->crossFade(from, targetFile, duration) : nullptr;
    }

    // -----------------------------------------------------------------------
    // Animation wrappers
    // -----------------------------------------------------------------------

    static kAnimator *scriptGetAnimator(kObject *o)
    {
        if (!o)
            return nullptr;

        // The animator controller is authored on the object that owns it, which
        // for a prefab/model instance is usually a container object with the
        // skinned mesh among its children (Manager::buildRuntimeAnimator() finds
        // the mesh with findFirstMeshInSubtree() and attaches the animator
        // there). Only checking the object itself would return null for such an
        // object, silently turning every SetAnimatorFloat()/PlayAnimation() call
        // into a no-op — input registers but no animation ever plays. Search the
        // object and its descendants for the first mesh that carries an animator.
        if (o->getType() == NODE_TYPE_MESH)
        {
            kMesh *mesh = static_cast<kMesh *>(o);
            if (mesh && mesh->getAnimator())
                return mesh->getAnimator();
        }

        for (kObject *child : o->getChildren())
        {
            if (kAnimator *animator = scriptGetAnimator(child))
                return animator;
        }
        return nullptr;
    }

    static void animatorSetSpeed(kAnimator *a, float speed)   { if (a) a->setSpeed(speed); }
    static float animatorGetSpeed(kAnimator *a)               { return a ? a->getSpeed() : 0.0f; }
    static void animatorSetTime(kAnimator *a, float time)     { if (a) a->setCurrentTime(time); }
    static float animatorGetTime(kAnimator *a)                { return a ? a->getCurrentTime() : 0.0f; }
    static int animatorGetClipCount(kAnimator *a)             { return a ? a->getAnimationCount() : 0; }
    static void animatorPlayIndex(kAnimator *a, float index)  { if (a) a->playAnimation((int)index); }
    static kSkeletalAnimation *animatorGetCurrent(kAnimator *a) { return a ? a->getCurrentAnimation() : nullptr; }
    static void animatorSetBool(kAnimator *a, const kString &name, bool value)    { if (a) a->setBool(name, value); }
    static void animatorSetFloat(kAnimator *a, const kString &name, float value)  { if (a) a->setFloat(name, value); }
    static void animatorSetInt(kAnimator *a, const kString &name, int value)      { if (a) a->setInt(name, value); }
    static void animatorSetIntFloat(kAnimator *a, const kString &name, float value) { if (a) a->setInt(name, (int)value); }
    static void animatorSetTrigger(kAnimator *a, const kString &name)             { if (a) a->setTrigger(name); }
    static float animatorGetFloat(kAnimator *a, const kString &name)              { return a ? a->getVariable(name) : 0.0f; }
    static bool  animatorGetBool(kAnimator *a, const kString &name)               { return a ? (a->getVariable(name) != 0.0f) : false; }
    static int   animatorGetInt(kAnimator *a, const kString &name)                { return a ? (int)a->getVariable(name) : 0; }

    // Blend shapes (morph targets): forwarded through the animator to the mesh
    // it drives, so a script animates a face without touching the mesh directly.
    static void  animatorSetMorphWeight(kAnimator *a, const kString &name, float w) { if (a) a->setMorphWeight(name, w); }
    static void  animatorSetMorphWeightSlot(kAnimator *a, int slot, float w)        { if (a) a->setMorphWeight(slot, w); }
    static float animatorGetMorphWeight(kAnimator *a, const kString &name)          { return a ? a->getMorphWeight(name) : 0.0f; }

    static float skeletalAnimGetDuration(kSkeletalAnimation *a)     { return a ? a->getDuration() : 0.0f; }
    static float skeletalAnimGetTicksPerSecond(kSkeletalAnimation *a) { return a ? a->getTicksPerSecond() : 0.0f; }
    static float skeletalAnimGetSpeed(kSkeletalAnimation *a)        { return a ? a->getSpeed() : 0.0f; }
    static void  skeletalAnimSetSpeed(kSkeletalAnimation *a, float s) { if (a) a->setSpeed(s); }

    // Root-motion extraction: the returned deltas are accumulated since the
    // last query and are consumed (reset) by the call, so scripts should read
    // them once per frame and apply them to the GameObject / physics object.
    static kVec3 animatorRootMotionDeltaPos(kAnimator *a)
    {
        return a ? a->getRootMotionDeltaPosition() : kVec3(0.0f);
    }
    static kVec3 animatorRootMotionDeltaRot(kAnimator *a)
    {
        return a ? a->getRootMotionDeltaRotation() : kVec3(0.0f);
    }
    static bool animatorRootMotionXZ(kAnimator *a)  { return a ? a->getRootMotionPositionXZ() : false; }
    static bool animatorRootMotionY(kAnimator *a)   { return a ? a->getRootMotionPositionY() : false; }
    static bool animatorRootMotionRot(kAnimator *a) { return a ? a->getRootMotionRotation() : false; }

    // -----------------------------------------------------------------------
    // Physics wrappers
    // -----------------------------------------------------------------------

    static kPhysicsManager *scriptPhysicsManager()
    {
        return g_boundManager ? g_boundManager->getPhysicsManager() : nullptr;
    }

    static kPhysicsObject *objGetPhysicsObject(kObject *o)
    {
        return o ? o->getPhysicsObject() : nullptr;
    }

    static kCharacterController *objGetCharacterController(kObject *o)
    {
        return o ? o->getCharacterController() : nullptr;
    }

    static void physicsSetGravity(const kVec3 &gravity)
    {
        kPhysicsManager *pm = scriptPhysicsManager();
        if (pm)
            pm->setGravity(gravity);
    }

    static kVec3 physicsGetGravity()
    {
        kPhysicsManager *pm = scriptPhysicsManager();
        return pm ? pm->getGravity() : kVec3(0.0f, -9.81f, 0.0f);
    }

    // kPhysicsObject methods.
    static void  physSetPosition(kPhysicsObject *p, const kVec3 &v)  { if (p) p->setPosition(v); }
    static kVec3 physGetPosition(kPhysicsObject *p)                  { return p ? p->getPosition() : kVec3(0.0f); }
    static void  physSetLinearVelocity(kPhysicsObject *p, const kVec3 &v) { if (p) p->setLinearVelocity(v); }
    static void  physSetAngularVelocity(kPhysicsObject *p, const kVec3 &v){ if (p) p->setAngularVelocity(v); }
    static kVec3 physGetLinearVelocity(kPhysicsObject *p)            { return p ? p->getLinearVelocity() : kVec3(0.0f); }
    static kVec3 physGetAngularVelocity(kPhysicsObject *p)           { return p ? p->getAngularVelocity() : kVec3(0.0f); }
    static void  physApplyForce(kPhysicsObject *p, const kVec3 &v)   { if (p) p->applyForce(v); }
    static void  physApplyImpulse(kPhysicsObject *p, const kVec3 &v) { if (p) p->applyImpulse(v); }
    static void  physApplyTorque(kPhysicsObject *p, const kVec3 &v)  { if (p) p->applyTorque(v); }
    static void  physSetMass(kPhysicsObject *p, float m)             { if (p) p->setMass(m); }
    static void  physSetFriction(kPhysicsObject *p, float f)         { if (p) p->setFriction(f); }
    static void  physSetRestitution(kPhysicsObject *p, float r)      { if (p) p->setRestitution(r); }
    static void  physSetLinearDamping(kPhysicsObject *p, float d)    { if (p) p->setLinearDamping(d); }
    static void  physSetAngularDamping(kPhysicsObject *p, float d)   { if (p) p->setAngularDamping(d); }
    static void  physSetGravityFactor(kPhysicsObject *p, float g)    { if (p) p->setGravityFactor(g); }
    static bool  physIsActive(kPhysicsObject *p)                     { return p ? p->isActive() : false; }
    static int   physGetObjectType(kPhysicsObject *p)                { return p ? (int)p->getObjectType() : 0; }
    static int   physGetShapeType(kPhysicsObject *p)                 { return p ? (int)p->getShapeType() : 0; }

    // kCharacterController methods.
    static void  ccSetLinearVelocity(kCharacterController *c, const kVec3 &v) { if (c) c->setLinearVelocity(v); }
    static void  ccMove(kCharacterController *c, const kVec3 &d)             { if (c) c->move(d); }

    // -----------------------------------------------------------------------
    // Cinematic playback
    //
    // Process-wide player for .cinematic documents. The Logic Graph's
    // "Cinematic" nodes and the script globals below drive it. A document can:
    //  - pose scene objects with Position/Rotation/Scale/LookAt tracks,
    //  - switch the render camera to a chosen camera object, with a start
    //    transition (cut / fade / blend / fade + blend),
    //  - call named script functions at event keyframes (resolved on the target
    //    object, its parents or its children),
    //  - end by holding the final frame (pause) or by returning to the game
    //    camera (optionally fading back).
    // The JSON layout mirrors the editor's AnimationDoc (the Cinematic panel's
    // save format).
    // -----------------------------------------------------------------------

    namespace
    {
        struct kCinematicKeyframe
        {
            float time   = 0.0f;
            kVec3 value  = kVec3(0.0f);
            int   easing = 0; ///< Index into the editor's AnimEasing enum.
        };

        enum class kCinematicProperty
        {
            Position = 0, Rotation, Scale, LookAt,
            UiX, UiY, UiScale, UiRotation, UiOpacity, UiFrame,
            ObjectProperty ///< Any object/component variable (see propertyPath).
        };

        bool cinematicPropertyIsUi(kCinematicProperty p)
        {
            return p == kCinematicProperty::UiX || p == kCinematicProperty::UiY ||
                   p == kCinematicProperty::UiScale || p == kCinematicProperty::UiRotation ||
                   p == kCinematicProperty::UiOpacity || p == kCinematicProperty::UiFrame;
        }

        /** @brief UI animation channel index (matches the editor's GuiWidgetChannel). */
        int cinematicUiChannel(kCinematicProperty p)
        {
            switch (p)
            {
                case kCinematicProperty::UiX:        return 0;
                case kCinematicProperty::UiY:        return 1;
                case kCinematicProperty::UiScale:    return 2;
                case kCinematicProperty::UiRotation: return 3;
                case kCinematicProperty::UiOpacity:  return 4;
                case kCinematicProperty::UiFrame:    return 5;
                default: return -1;
            }
        }

        struct kCinematicTrack
        {
            std::string                     objectUuid;
            kCinematicProperty              property = kCinematicProperty::Position;
            std::string                     propertyPath; ///< ObjectProperty: canonical variable path.
            int                             widgetId = -1; ///< UI track: target widget id.
            std::vector<kCinematicKeyframe> keyframes;
        };

        struct kCinematicEvent
        {
            float       time = 0.0f;
            std::string functionName;
            std::string objectUuid; ///< Empty = every object in the world.
            std::string params;     ///< JSON argument text (empty = no argument).
            bool        fired = false;
        };

        /** @brief A timed audio cue in a cinematic (fades + optional cross-fade). */
        struct kCinematicAudioCue
        {
            float       time = 0.0f;
            std::string audioUuid;
            std::string audioFile;
            std::string crossFadeTargetUuid;
            std::string crossFadeTargetFile;
            float       volume = 1.0f;
            bool        loop = false;
            float       fadeIn = 0.0f;
            float       fadeOut = 0.0f;
            float       crossFadeDuration = 0.0f;
            bool        fired = false;
        };

        /** @brief A live clip started by a cinematic audio cue. */
        struct kCinematicPlayingAudio
        {
            kAudio     *clip = nullptr;
            std::string crossFadeTargetUuid;
            std::string crossFadeTargetFile;
            float       volume = 1.0f;
            float       fadeOut = 0.0f;
            float       crossFadeDuration = 0.0f;
            bool        loop = false;
            bool        crossFaded = false;
        };

        enum class kCinematicPhase { Inactive = 0, TransitionIn, Playing, Ending, Held };

        struct kCinematicRuntime
        {
            bool        loaded   = false;
            bool        active   = false;
            bool        paused   = false;
            bool        endReached = false;
            float       time     = 0.0f;
            float       speed    = 1.0f;
            float       duration = 0.0f;
            std::string path;
            std::vector<kCinematicTrack> tracks;
            std::vector<kCinematicEvent> events;
            std::vector<kCinematicAudioCue> audioCues;
            std::vector<kCinematicPlayingAudio> playingAudio;
            std::vector<kAudio *> retiredAudio; ///< Clips fading out (reclaimed on update).
            std::vector<kCinematicUiValue> uiValues; ///< Sampled UI widget values (rebuilt per apply).

            std::string cameraUuid;
            int         transitionType = 0;      ///< 0 cut, 1 fade, 2 blend, 3 fade + blend.
            float       transitionDuration = 0.0f;
            int         endMode = 0;             ///< 0 hold at end, 1 return to game camera.
            float       endFade = 0.0f;
            kVec3       fadeColor = kVec3(0.0f);
            kVec3       endFadeColor = kVec3(0.0f);

            kCinematicPhase phase = kCinematicPhase::Inactive;
            float           phaseTime = 0.0f;

            kCamera    *camera = nullptr;
            bool        cameraActive = false;
            bool        cameraPoseOverridden = false;
            bool        cameraOriginalSaved = false;
            int         cameraOriginalType = 0;
            kVec3       cameraOriginalPosition = kVec3(0.0f);
            kQuat       cameraOriginalRotation = kQuat(1.0f, 0.0f, 0.0f, 0.0f);
            kVec3       cameraOriginalLookAt = kVec3(0.0f);

            bool        hasStartPose = false;
            kVec3       startPosition = kVec3(0.0f);
            kQuat       startRotation = kQuat(1.0f, 0.0f, 0.0f, 0.0f);
            kVec3       transitionTargetPosition = kVec3(0.0f);
            kQuat       transitionTargetRotation = kQuat(1.0f, 0.0f, 0.0f, 0.0f);

            float       fadeAlpha = 0.0f;
            kVec3       currentFadeColor = kVec3(0.0f);
        };

        kCinematicRuntime g_cinematic;
        kCamera          *g_cinematicGameCamera = nullptr;
        std::string       g_cinematicBasePath;

        float cinematicEase(float t, int e)
        {
            switch (e)
            {
                case 1:  return t < 1.0f ? 0.0f : 1.0f;                    // Step
                case 2:  return t * t;                                     // Ease In
                case 3:  return 1.0f - (1.0f - t) * (1.0f - t);            // Ease Out
                case 4:  return t < 0.5f ? 2.0f * t * t
                                         : 1.0f - std::pow(-2.0f * t + 2.0f, 2.0f) * 0.5f;
                case 5:  return t * t * t;                                 // Cubic In
                case 6:  return 1.0f - std::pow(1.0f - t, 3.0f);           // Cubic Out
                case 7:  return t < 0.5f ? 4.0f * t * t * t
                                         : 1.0f - std::pow(-2.0f * t + 2.0f, 3.0f) * 0.5f;
                case 8:  return 1.0f - std::cos(t * 3.14159265f * 0.5f);   // Sine In
                case 9:  return std::sin(t * 3.14159265f * 0.5f);          // Sine Out
                case 10: return -(std::cos(3.14159265f * t) - 1.0f) * 0.5f;// Sine In/Out
                default: return t;                                         // Linear
            }
        }

        int cinematicEasingIndex(const std::string &name)
        {
            if (name == "Step")        return 1;
            if (name == "Ease In")     return 2;
            if (name == "Ease Out")    return 3;
            if (name == "Ease In/Out") return 4;
            if (name == "Cubic In")    return 5;
            if (name == "Cubic Out")   return 6;
            if (name == "Cubic In/Out")return 7;
            if (name == "Sine In")     return 8;
            if (name == "Sine Out")    return 9;
            if (name == "Sine In/Out") return 10;
            return 0; // Linear
        }

        kVec3 cinematicSample(const kCinematicTrack &track, float time)
        {
            const auto &ks = track.keyframes;
            if (ks.empty())
                return kVec3(0.0f);
            if (time <= ks.front().time) return ks.front().value;
            if (time >= ks.back().time)  return ks.back().value;

            for (size_t i = 0; i + 1 < ks.size(); ++i)
            {
                const auto &a = ks[i];
                const auto &b = ks[i + 1];
                if (time >= a.time && time <= b.time)
                {
                    float dt = b.time - a.time;
                    if (dt < 0.0001f)
                        return a.value;
                    float t = cinematicEase((time - a.time) / dt, a.easing);
                    return a.value + (b.value - a.value) * t;
                }
            }
            return ks.back().value;
        }

        // -------------------------------------------------------------------
        // Camera helpers
        // -------------------------------------------------------------------

        kCamera *cinematicCameraCast(kObject *obj)
        {
            if (!obj || obj->getType() != NODE_TYPE_CAMERA)
                return nullptr;
            return static_cast<kCamera *>(obj);
        }

        /** @brief World-space orientation of a camera (locked cameras use look-at). */
        kQuat cinematicOrientation(kCamera *cam)
        {
            if (!cam)
                return kQuat(1.0f, 0.0f, 0.0f, 0.0f);
            if (cam->getCameraType() == kCameraType::CAMERA_TYPE_FREE)
                return cam->getGlobalRotation();

            const kVec3 eye = cam->getGlobalPosition();
            const kVec3 target = cam->getLookAt();
            if (glm::length(target - eye) < 1e-5f)
                return cam->getGlobalRotation();
            kMat4 view = glm::lookAt(eye, target, kVec3(0.0f, 1.0f, 0.0f));
            return glm::normalize(glm::quat_cast(glm::inverse(glm::mat3(view))));
        }

        kQuat cinematicQuatSlerp(kQuat a, kQuat b, float t)
        {
            float d = glm::dot(a, b);
            if (d < 0.0f)
            {
                b = -b;
                d = -d;
            }
            if (d > 0.9995f)
                return glm::normalize(a + (b - a) * t);
            const float theta0 = std::acos(glm::clamp(d, -1.0f, 1.0f));
            const float theta = theta0 * t;
            const kQuat c = glm::normalize(b - a * d);
            return a * std::cos(theta) + c * std::sin(theta);
        }

        /** @brief Forces the camera to a world pose by switching it to free mode. */
        void cinematicSetWorldPose(kCamera *cam, const kVec3 &worldPos, const kQuat &worldRot)
        {
            kVec3 localPos = worldPos;
            kQuat localRot = worldRot;
            if (kObject *parent = cam->getParent())
            {
                const kQuat parentRot = parent->getGlobalRotation();
                const kVec3 parentPos = parent->getGlobalPosition();
                localPos = glm::inverse(parentRot) * (worldPos - parentPos);
                localRot = glm::normalize(glm::inverse(parentRot) * worldRot);
            }
            cam->setCameraType(kCameraType::CAMERA_TYPE_FREE);
            cam->setPositionForced(localPos);
            cam->setRotationForced(localRot);
            g_cinematic.cameraPoseOverridden = true;
        }

        /** @brief Restores the camera's authored camera type after a blend. */
        void cinematicRestoreCameraType()
        {
            if (!g_cinematic.camera || !g_cinematic.cameraPoseOverridden)
                return;
            g_cinematic.camera->setCameraType((kCameraType)g_cinematic.cameraOriginalType);
            g_cinematic.cameraPoseOverridden = false;
        }

        /** @brief Restores the camera's authored pose + type (end of playback). */
        void cinematicRestoreCameraState()
        {
            kCamera *cam = g_cinematic.camera;
            if (!cam || !g_cinematic.cameraOriginalSaved)
                return;
            cam->setCameraType((kCameraType)g_cinematic.cameraOriginalType);
            cam->setPosition(g_cinematic.cameraOriginalPosition);
            if (cam->getCameraType() == kCameraType::CAMERA_TYPE_LOCKED)
                cam->setLookAt(g_cinematic.cameraOriginalLookAt);
            else
                cam->setRotation(g_cinematic.cameraOriginalRotation);
            g_cinematic.cameraPoseOverridden = false;
            g_cinematic.cameraOriginalSaved = false;
        }

        // -------------------------------------------------------------------
        // Cinematic audio (fade in/out + cross-fade cues)
        // -------------------------------------------------------------------

        /** @brief Resolves a cue's stored audio path (or asset UUID) to a playable file. */
        std::string cinematicResolveAudioFile(const std::string &file, const std::string &uuid)
        {
            auto existsPath = [](const std::string &p) -> bool
            {
                if (p.empty())
                    return false;
                std::error_code ec;
                return std::filesystem::exists(p, ec);
            };

            if (existsPath(file))
                return file;

            if (!g_cinematicBasePath.empty())
            {
                if (!file.empty())
                {
                    std::string cand = (std::filesystem::path(g_cinematicBasePath) / file).string();
                    if (existsPath(cand))
                        return cand;
                }
                if (!uuid.empty())
                {
                    static const char *exts[] = { ".wav", ".ogg", ".mp3", ".flac" };
                    for (const char *ext : exts)
                    {
                        std::string cand = (std::filesystem::path(g_cinematicBasePath) /
                                            "Library" / "ImportedAssets" / (uuid + ext)).string();
                        if (existsPath(cand))
                            return cand;
                    }
                }
            }

            // Standalone runtime / packaged game: resolve through the VFS.
            if (!file.empty())
            {
                kString osPath = kFileSystem::resolveOSPath(file);
                if (!osPath.empty())
                    return osPath;
            }
            if (!uuid.empty())
            {
                static const char *exts[] = { ".wav", ".ogg", ".mp3", ".flac" };
                for (const char *ext : exts)
                {
                    kString osPath = kFileSystem::resolveOSPath(
                        kString("Library/ImportedAssets/") + uuid + ext);
                    if (!osPath.empty())
                        return osPath;
                }
            }

            return {};
        }

        void cinematicStartAudioCue(const kCinematicAudioCue &cue)
        {
            kAudioManager *am = scriptAudioManager();
            if (!am)
                return;

            const std::string path = cinematicResolveAudioFile(cue.audioFile, cue.audioUuid);
            if (path.empty())
                return;

            kAudio *clip = am->loadAudio(path);
            if (!clip)
                return;

            clip->setLooping(cue.loop);
            clip->setVolume(cue.volume);
            clip->setSpatialization(false);
            if (cue.fadeIn > 0.0f)
                clip->fadeIn(cue.fadeIn, cue.volume);
            else
                clip->play();

            kCinematicPlayingAudio pa;
            pa.clip = clip;
            pa.crossFadeTargetUuid = cue.crossFadeTargetUuid;
            pa.crossFadeTargetFile = cue.crossFadeTargetFile;
            pa.volume = cue.volume;
            pa.fadeOut = cue.fadeOut;
            pa.crossFadeDuration = cue.crossFadeDuration;
            pa.loop = cue.loop;
            g_cinematic.playingAudio.push_back(pa);
        }

        void cinematicFireAudio()
        {
            for (auto &cue : g_cinematic.audioCues)
            {
                if (cue.fired)
                    continue;
                if (cue.time > g_cinematic.time + 1e-4f)
                    break; // sorted by time
                cue.fired = true;
                cinematicStartAudioCue(cue);
            }
        }

        void cinematicReclaimRetiredAudio()
        {
            if (g_cinematic.retiredAudio.empty())
                return;
            kAudioManager *am = scriptAudioManager();
            if (!am)
            {
                g_cinematic.retiredAudio.clear();
                return;
            }
            for (size_t i = 0; i < g_cinematic.retiredAudio.size();)
            {
                kAudio *clip = g_cinematic.retiredAudio[i];
                if (!clip || !clip->isPlaying())
                {
                    if (clip)
                        am->unloadAudio(clip);
                    g_cinematic.retiredAudio.erase(g_cinematic.retiredAudio.begin() + (ptrdiff_t)i);
                }
                else
                {
                    ++i;
                }
            }
        }

        void cinematicStopAllAudio()
        {
            kAudioManager *am = scriptAudioManager();
            for (auto &pa : g_cinematic.playingAudio)
            {
                if (!pa.clip)
                    continue;
                if (am && pa.fadeOut > 0.0f && pa.clip->isPlaying())
                {
                    pa.clip->fadeOut(pa.fadeOut, /*stopWhenDone*/ true);
                    g_cinematic.retiredAudio.push_back(pa.clip);
                }
                else if (am)
                {
                    pa.clip->stop();
                    am->unloadAudio(pa.clip);
                }
            }
            g_cinematic.playingAudio.clear();
            cinematicReclaimRetiredAudio();
        }

        void cinematicUpdateAudio()
        {
            kAudioManager *am = scriptAudioManager();
            if (!am)
                return;

            cinematicReclaimRetiredAudio();

            for (size_t i = 0; i < g_cinematic.playingAudio.size();)
            {
                kCinematicPlayingAudio &pa = g_cinematic.playingAudio[i];
                if (!pa.clip)
                {
                    g_cinematic.playingAudio.erase(g_cinematic.playingAudio.begin() + (ptrdiff_t)i);
                    continue;
                }

                // Cross-fade into the target clip once the primary clip ends.
                if (!pa.crossFaded && !pa.crossFadeTargetFile.empty() && pa.clip->isAtEnd())
                {
                    pa.crossFaded = true;
                    const std::string target = cinematicResolveAudioFile(pa.crossFadeTargetFile,
                                                                         pa.crossFadeTargetUuid);
                    if (!target.empty())
                    {
                        kAudio *oldClip = pa.clip;
                        kAudio *next = am->crossFade(oldClip, target, pa.crossFadeDuration);
                        if (next)
                        {
                            next->setLooping(pa.loop);
                            next->setVolume(pa.volume);
                            next->setSpatialization(false);
                            g_cinematic.retiredAudio.push_back(oldClip);
                            pa.clip = next;
                            ++i;
                            continue;
                        }
                    }
                }

                // Reclaim finished one-shots.
                if (pa.clip->isAtEnd())
                {
                    am->unloadAudio(pa.clip);
                    g_cinematic.playingAudio.erase(g_cinematic.playingAudio.begin() + (ptrdiff_t)i);
                    continue;
                }
                ++i;
            }
        }

        void cinematicResetSession()
        {
            cinematicRestoreCameraState();
            // Stop (or fade out) any audio cues started by the cinematic.
            cinematicStopAllAudio();
            g_cinematic.camera = nullptr;
            g_cinematic.cameraActive = false;
            g_cinematic.cameraPoseOverridden = false;
            g_cinematic.cameraOriginalSaved = false;
            g_cinematic.fadeAlpha = 0.0f;
            g_cinematic.phase = kCinematicPhase::Inactive;
            g_cinematic.phaseTime = 0.0f;
            g_cinematic.active = false;
            g_cinematic.paused = false;
            g_cinematic.endReached = false;
            g_cinematic.hasStartPose = false;
            // Drop UI overrides so the layouts snap back to their authored values.
            g_cinematic.uiValues.clear();
        }

        // -------------------------------------------------------------------
        // Track application
        // -------------------------------------------------------------------

        bool cinematicSplitPropertyPath(const std::string &path, std::string &group,
                                        int &index, std::string &field)
        {
            const size_t dot = path.find('.');
            if (dot == std::string::npos) return false;
            const std::string lhs = path.substr(0, dot);
            field = path.substr(dot + 1);
            index = -1;
            const size_t lb = lhs.find('[');
            if (lb != std::string::npos)
            {
                const size_t rb = lhs.find(']', lb);
                if (rb == std::string::npos) return false;
                index = std::atoi(lhs.substr(lb + 1, rb - lb - 1).c_str());
                group = lhs.substr(0, lb);
                return true;
            }
            group = lhs;
            return true;
        }

        /** @brief Applies a sampled value to an arbitrary object/component variable. */
        void cinematicApplyObjectProperty(kObject *obj, const std::string &path, const kVec3 &v)
        {
            if (!obj) return;

            if (path == "Position") { obj->setPositionForced(v); return; }
            if (path == "Rotation")
            {
                const float d2r = 3.14159265358979f / 180.0f;
                obj->setRotationForced(kQuat(kVec3(v.x * d2r, v.y * d2r, v.z * d2r)));
                return;
            }
            if (path == "Scale") { obj->setScaleForced(v); return; }
            if (path == "LookAt")
            {
                if (obj->getType() == NODE_TYPE_CAMERA)
                    static_cast<kCamera *>(obj)->setLookAt(v);
                return;
            }

            std::string group, field;
            int idx = -1;
            if (!cinematicSplitPropertyPath(path, group, idx, field)) return;
            const bool b = v.x >= 0.5f;

            if (group == "Object")
            {
                if (field == "Active") obj->setActive(b);
                return;
            }

            if (group == "Camera" && obj->getType() == NODE_TYPE_CAMERA)
            {
                kCamera *cam = static_cast<kCamera *>(obj);
                if (field == "FOV")              cam->setFOV(v.x);
                else if (field == "NearClip")    cam->setNearClip(v.x);
                else if (field == "FarClip")     cam->setFarClip(v.x);
                else if (field == "AspectRatio") cam->setAspectRatio(v.x);
                return;
            }

            if (group == "Light" && obj->getType() == NODE_TYPE_LIGHT)
            {
                kLight *light = static_cast<kLight *>(obj);
                if (field == "Power")               light->setPower(v.x);
                else if (field == "DiffuseColor")   light->setDiffuseColor(v);
                else if (field == "SpecularColor")  light->setSpecularColor(v);
                else if (field == "Direction")      light->setDirection(v);
                else if (field == "CutOff")         light->setCutOff(v.x);
                else if (field == "OuterCutOff")    light->setOuterCutOff(v.x);
                else if (field == "Distance")       light->setDistance(v.x);
                else if (field == "Constant")       light->setConstant(v.x);
                else if (field == "Linear")         light->setLinear(v.x);
                else if (field == "Quadratic")      light->setQuadratic(v.x);
                else if (field == "CastShadows")    light->setCastShadows(b);
                else if (field == "ShadowDistance") light->setShadowDistance(v.x);
                else if (field == "TextureScale")   light->setLightTextureScale(v.x);
                else if (field == "TextureScrollSpeed") light->setLightTextureScrollSpeed(v.x);
                else if (field == "TextureColored") light->setLightTextureColored(b);
                return;
            }

            if (group == "Mesh" && obj->getType() == NODE_TYPE_MESH)
            {
                kMesh *mesh = static_cast<kMesh *>(obj);
                if (field == "CastShadow")         mesh->setCastShadow(b);
                else if (field == "ReceiveShadow") mesh->setReceiveShadow(b);
                else if (field == "Visible")       mesh->setVisible(b);
                return;
            }

            if (group == "Decal" && obj->getType() == NODE_TYPE_DECAL)
            {
                kDecal *decal = static_cast<kDecal *>(obj);
                if (field == "SurfaceOffset")       decal->setSurfaceOffset(v.x);
                else if (field == "FadeByDistance") decal->setFadeByDistance(b);
                return;
            }

            if (group == "AudioSource")
            {
                auto &sources = obj->getAudioSources();
                if (idx < 0 || idx >= (int)sources.size()) return;
                kAudioSource &a = sources[idx];
                if (field == "Volume")           a.volume = v.x;
                else if (field == "Pitch")       a.pitch = v.x;
                else if (field == "MinDistance") a.minDistance = v.x;
                else if (field == "MaxDistance") a.maxDistance = v.x;
                else if (field == "FadeIn")      a.fadeIn = v.x;
                else if (field == "FadeOut")     a.fadeOut = v.x;
                else if (field == "Loop")        a.loop = b;
                else if (field == "IsActive")    a.isActive = b;
                else if (field == "Spatialize")  a.spatialize = b;
                return;
            }

            if (group == "Particle")
            {
                auto &particles = obj->getParticles();
                if (idx < 0 || idx >= (int)particles.size()) return;
                kParticle &p = particles[idx];
                if (field == "EmissionRate")      p.emissionRate = v.x;
                else if (field == "Lifetime")     p.lifetime = v.x;
                else if (field == "LifetimeVar")  p.lifetimeVar = v.x;
                else if (field == "GravityScale") p.gravityScale = v.x;
                else if (field == "StartSpeed")   p.startSpeed = v.x;
                else if (field == "SpeedVar")     p.speedVar = v.x;
                else if (field == "SizeStart")    p.sizeStart = v.x;
                else if (field == "SizeEnd")      p.sizeEnd = v.x;
                else if (field == "MaxParticles") p.maxParticles = std::max(0, (int)(v.x + 0.5f));
                else if (field == "Duration")     p.duration = v.x;
                else if (field == "StartTime")    p.startTime = v.x;
                else if (field == "EndTime")      p.endTime = v.x;
                else if (field == "Prewarm")      p.prewarm = v.x;
                else if (field == "StartRotation") p.startRotation = v.x;
                else if (field == "AngularVelocity") p.angularVelocity = v.x;
                else if (field == "IsActive")     p.isActive = b;
                else if (field == "Looping")      p.looping = b;
                else if (field == "StartVelocity") p.startVelocity = v;
                else if (field == "VelocityVariance") p.velocityVariance = v;
                else if (field == "ShapeSize")    p.shapeSize = v;
                else if (field == "PhysicsMass")  p.physicsMass = v.x;
                else if (field == "PhysicsDrag")  p.physicsDrag = v.x;
                else if (field == "GroundY")      p.groundY = v.x;
                else if (field == "Bounce")       p.bounce = v.x;
                else if (field == "Friction")     p.friction = v.x;
                else if (field == "MeshScale")    p.meshScale = v.x;
                else if (field == "TrailWidth")   p.trailWidth = v.x;
                else if (field == "TrailTime")    p.trailTime = v.x;
                return;
            }

            if (group == "Physics" && obj->getHasPhysicsDesc())
            {
                kPhysicsObjectDesc &d = obj->getPhysicsDesc();
                if (field == "Mass")               d.mass = v.x;
                else if (field == "Friction")      d.friction = v.x;
                else if (field == "Restitution")   d.restitution = v.x;
                else if (field == "LinearDamping") d.linearDamping = v.x;
                else if (field == "AngularDamping") d.angularDamping = v.x;
                else if (field == "GravityFactor") d.gravityFactor = v.x;
                else if (field == "ShapeRadius")   d.shape.radius = v.x;
                else if (field == "ShapeHeight")   d.shape.height = v.x;
                else if (field == "ShapeHalfExtents") d.shape.halfExtents = v;
                else if (field == "OffsetPosition")   d.offsetPosition = v;
                return;
            }

            if (group == "Character" && obj->getHasCharacterDesc())
            {
                kCharacterControllerDesc &d = obj->getCharacterDesc();
                if (field == "Radius")           d.radius = v.x;
                else if (field == "Height")      d.height = v.x;
                else if (field == "Mass")        d.mass = v.x;
                else if (field == "Friction")    d.friction = v.x;
                else if (field == "GravityFactor") d.gravityFactor = v.x;
                else if (field == "SlopeLimit")  d.slopeLimit = v.x;
                else if (field == "StepHeight")  d.stepHeight = v.x;
                return;
            }
        }

        void cinematicApply(float time)
        {
            // Rebuilt from scratch each sample so a changed/stopped cinematic
            // never leaves stale widget values behind.
            g_cinematic.uiValues.clear();
            if (!g_boundWorld)
                return;

            // Index the scene once instead of walking it per track.
            std::unordered_map<std::string, kObject *> byUuid;
            for (kObject *o : g_boundWorld->getAllObjects())
                if (o)
                    byUuid[o->getUuid()] = o;

            const float d2r = 3.14159265358979f / 180.0f;
            for (const auto &track : g_cinematic.tracks)
            {
                if (track.keyframes.empty())
                    continue;

                // UI widget tracks never move scene objects: the sampled scalar
                // is published to the UI renderer via getCinematicUiOverrides().
                if (cinematicPropertyIsUi(track.property))
                {
                    if (track.widgetId < 0)
                        continue;
                    const kVec3 v = cinematicSample(track, time);
                    kCinematicUiValue out;
                    out.objectUuid = track.objectUuid;
                    out.widgetId   = track.widgetId;
                    out.channel    = cinematicUiChannel(track.property);
                    out.value      = v.x;
                    g_cinematic.uiValues.push_back(out);
                    continue;
                }

                auto it = byUuid.find(track.objectUuid);
                if (it == byUuid.end() || !it->second)
                    continue;

                kObject *obj = it->second;
                kVec3 v = cinematicSample(track, time);
                if (track.property == kCinematicProperty::ObjectProperty)
                {
                    cinematicApplyObjectProperty(obj, track.propertyPath, v);
                    continue;
                }
                switch (track.property)
                {
                    case kCinematicProperty::Position:
                        obj->setPositionForced(v);
                        break;
                    case kCinematicProperty::Rotation:
                        // Stored in degrees; glm::quat expects radians.
                        obj->setRotationForced(
                            kQuat(kVec3(v.x * d2r, v.y * d2r, v.z * d2r)));
                        break;
                    case kCinematicProperty::Scale:
                        obj->setScaleForced(v);
                        break;
                    case kCinematicProperty::LookAt:
                        if (kCamera *cam = cinematicCameraCast(obj))
                            cam->setLookAt(v);
                        break;
                    default:
                        break;
                }
            }
        }

        // -------------------------------------------------------------------
        // Document loading
        // -------------------------------------------------------------------

        std::string cinematicReadText(const std::string &path)
        {
            auto readFile = [](const std::string &p) -> std::string
            {
                std::ifstream in(p, std::ios::binary);
                if (!in.is_open())
                    return {};
                return std::string((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            };

            // Absolute (or cwd-relative) path first — covers paths picked
            // outside the project and hand-written absolute references.
            std::string text = readFile(path);
            if (!text.empty())
                return text;

            // Project-relative reference candidates. Cinematic references are
            // authored either project-relative ("Assets/cinematic/Foo.cinematic")
            // or asset-relative ("cinematic/Foo.cinematic", which is what the
            // project asset registry reports), so try both forms against the
            // project root and the packaged VFS.
            std::vector<std::string> rels;
            rels.push_back(path);
            if (path.rfind("Assets/", 0) == 0)
                rels.push_back(path.substr(7));
            else
                rels.push_back("Assets/" + path);

            for (const std::string &rel : rels)
            {
                if (!g_cinematicBasePath.empty())
                {
                    text = readFile((std::filesystem::path(g_cinematicBasePath) / rel).string());
                    if (!text.empty())
                        return text;
                }
                kString vfs = kFileSystem::readFileString(rel);
                if (!vfs.empty())
                    return std::string(vfs);
            }
            return {};
        }

        kVec3 cinematicVec3FromJson(const nlohmann::json &j, const kVec3 &fallback = kVec3(0.0f))
        {
            if (j.is_array() && j.size() >= 3)
                return kVec3(j[0].get<float>(), j[1].get<float>(), j[2].get<float>());
            if (j.is_object() && j.contains("x") && j.contains("y") && j.contains("z"))
                return kVec3(j["x"].get<float>(), j["y"].get<float>(), j["z"].get<float>());
            return fallback;
        }

        void cinematicLoad(const std::string &path)
        {
            g_cinematic.loaded = false;
            g_cinematic.tracks.clear();
            g_cinematic.events.clear();
            g_cinematic.audioCues.clear();
            g_cinematic.path     = path;
            g_cinematic.duration = 0.0f;
            g_cinematic.cameraUuid.clear();
            g_cinematic.transitionType = 0;
            g_cinematic.transitionDuration = 0.0f;
            g_cinematic.endMode = 0;
            g_cinematic.endFade = 0.0f;
            g_cinematic.fadeColor = kVec3(0.0f);
            g_cinematic.endFadeColor = kVec3(0.0f);

            const std::string text = cinematicReadText(path);
            if (text.empty())
            {
                kScriptManager::handleScriptPrint(
                    ("playCinematic: cannot open " + path).c_str());
                return;
            }

            nlohmann::json j;
            try
            {
                j = nlohmann::json::parse(text);
            }
            catch (const std::exception &ex)
            {
                kScriptManager::handleScriptPrint(
                    ("playCinematic: invalid JSON in " + path + " (" + ex.what() + ")").c_str());
                return;
            }

            g_cinematic.duration = j.value("duration", 5.0f);

            // Camera object used for the cinematic (optional).
            if (j.contains("camera") && j["camera"].is_object())
                g_cinematic.cameraUuid = j["camera"].value("uuid", std::string());
            else
                g_cinematic.cameraUuid = j.value("cameraUuid", std::string());

            // Start transition.
            if (j.contains("transition") && j["transition"].is_object())
            {
                const auto &tr = j["transition"];
                const std::string type = tr.value("type", std::string("cut"));
                if (type == "fade")       g_cinematic.transitionType = 1;
                else if (type == "blend") g_cinematic.transitionType = 2;
                else if (type == "fade_blend" || type == "fadeBlend" || type == "fadefade")
                    g_cinematic.transitionType = 3;
                else                      g_cinematic.transitionType = 0;
                g_cinematic.transitionDuration = tr.value("duration", 1.0f);
                if (tr.contains("fadeColor"))
                    g_cinematic.fadeColor = cinematicVec3FromJson(tr["fadeColor"], kVec3(0.0f));
            }

            // End behavior.
            if (j.contains("end") && j["end"].is_object())
            {
                const auto &en = j["end"];
                const std::string mode = en.value("mode", std::string("pause"));
                g_cinematic.endMode = (mode == "return" || mode == "stop") ? 1 : 0;
                g_cinematic.endFade = en.value("fade", 0.0f);
                if (en.contains("fadeColor"))
                    g_cinematic.endFadeColor = cinematicVec3FromJson(en["fadeColor"], kVec3(0.0f));
            }

            if (j.contains("tracks") && j["tracks"].is_array())
            {
                for (const auto &tj : j["tracks"])
                {
                    kCinematicTrack track;
                    track.objectUuid = tj.value("objectUuid", std::string());
                    const std::string prop = tj.value("property", std::string("Position"));
                    if (prop == "Rotation")       track.property = kCinematicProperty::Rotation;
                    else if (prop == "Scale")     track.property = kCinematicProperty::Scale;
                    else if (prop == "LookAt")    track.property = kCinematicProperty::LookAt;
                    else if (prop == "UiX")       track.property = kCinematicProperty::UiX;
                    else if (prop == "UiY")       track.property = kCinematicProperty::UiY;
                    else if (prop == "UiScale")   track.property = kCinematicProperty::UiScale;
                    else if (prop == "UiRotation")track.property = kCinematicProperty::UiRotation;
                    else if (prop == "UiOpacity") track.property = kCinematicProperty::UiOpacity;
                    else if (prop == "UiFrame")   track.property = kCinematicProperty::UiFrame;
                    else if (prop == "Event")     continue; // events live in the global list
                    else
                    {
                        // Unknown names are object/component variable tracks.
                        track.property = kCinematicProperty::ObjectProperty;
                        track.propertyPath = prop;
                    }

                    if (cinematicPropertyIsUi(track.property))
                    {
                        track.widgetId = tj.value("widgetId", -1);
                        if (track.widgetId < 0)
                            continue; // malformed UI track: skip it
                    }

                    if (tj.contains("keyframes") && tj["keyframes"].is_array())
                    {
                        for (const auto &kj : tj["keyframes"])
                        {
                            kCinematicKeyframe k;
                            k.time   = kj.value("time", 0.0f);
                            k.easing = cinematicEasingIndex(kj.value("easing", std::string("Linear")));
                            if (kj.contains("value"))
                                k.value = cinematicVec3FromJson(kj["value"], kVec3(0.0f));
                            track.keyframes.push_back(k);
                        }
                    }

                    std::stable_sort(track.keyframes.begin(), track.keyframes.end(),
                        [](const kCinematicKeyframe &a, const kCinematicKeyframe &b) {
                            return a.time < b.time;
                        });
                    g_cinematic.tracks.push_back(std::move(track));
                }
            }

            if (j.contains("events") && j["events"].is_array())
            {
                for (const auto &ej : j["events"])
                {
                    kCinematicEvent ev;
                    ev.time         = ej.value("time", 0.0f);
                    ev.functionName = ej.value("functionName", std::string());
                    ev.objectUuid   = ej.value("objectUuid", std::string());
                    ev.params       = ej.value("params", std::string());
                    if (!ev.functionName.empty())
                        g_cinematic.events.push_back(std::move(ev));
                }
                std::stable_sort(g_cinematic.events.begin(), g_cinematic.events.end(),
                    [](const kCinematicEvent &a, const kCinematicEvent &b) {
                        return a.time < b.time;
                    });
            }

            if (j.contains("audio") && j["audio"].is_array())
            {
                for (const auto &aj : j["audio"])
                {
                    kCinematicAudioCue cue;
                    cue.time                = aj.value("time", 0.0f);
                    cue.audioUuid           = aj.value("audioUuid", std::string());
                    cue.audioFile           = aj.value("audioFile", std::string());
                    cue.volume              = aj.value("volume", 1.0f);
                    cue.loop                = aj.value("loop", false);
                    cue.fadeIn              = aj.value("fadeIn", 0.0f);
                    cue.fadeOut             = aj.value("fadeOut", 0.0f);
                    cue.crossFadeTargetUuid = aj.value("crossFadeTargetUuid", std::string());
                    cue.crossFadeTargetFile = aj.value("crossFadeTargetFile", std::string());
                    cue.crossFadeDuration   = aj.value("crossFadeDuration", 0.0f);
                    if (cue.audioFile.empty() && cue.audioUuid.empty() &&
                        cue.crossFadeTargetFile.empty())
                        continue;
                    g_cinematic.audioCues.push_back(std::move(cue));
                }
                std::stable_sort(g_cinematic.audioCues.begin(), g_cinematic.audioCues.end(),
                    [](const kCinematicAudioCue &a, const kCinematicAudioCue &b) {
                        return a.time < b.time;
                    });
            }

            g_cinematic.loaded = true;
        }

        // -------------------------------------------------------------------
        // Event dispatch (script functions on the target, its parents/children)
        // -------------------------------------------------------------------

        kObject *cinematicFindObject(kWorld *world, const std::string &id)
        {
            if (!world || id.empty())
                return nullptr;
            for (kObject *o : world->getAllObjects())
                if (o && (o->getUuid() == id || o->getName() == id))
                    return o;
            return nullptr;
        }

        void cinematicCollectEventTargets(kObject *target, std::vector<kObject *> &out)
        {
            if (!target)
                return;
            // 1. the target itself, 2. its parent chain, 3. its children (depth-first).
            out.push_back(target);
            for (kObject *p = target->getParent(); p; p = p->getParent())
                out.push_back(p);
            std::function<void(kObject *)> addChildren = [&](kObject *o)
            {
                for (kObject *c : o->getChildren())
                {
                    out.push_back(c);
                    addChildren(c);
                }
            };
            addChildren(target);
        }

        bool cinematicBuildEventArg(asIScriptEngine *engine, asIScriptFunction *fn,
                                    const nlohmann::json &j, kObject *target,
                                    kScriptManager::kScriptGlobalValue &arg)
        {
            if (!engine || !fn || fn->GetParamCount() != 1)
                return false;

            int typeId = 0;
            asDWORD flags = 0;
            fn->GetParam(0, &typeId, &flags);
            const bool isHandle = (typeId & asTYPEID_OBJHANDLE) != 0;
            const int base = typeId & ~(asTYPEID_OBJHANDLE | asTYPEID_HANDLETOCONST);
            arg = kScriptManager::kScriptGlobalValue();

            if (base == asTYPEID_BOOL)
            {
                if (!j.is_boolean() && !j.is_number())
                    return false;
                arg.typeName = "bool";
                arg.b = j.is_boolean() ? j.get<bool>() : (j.get<double>() != 0.0);
                return true;
            }
            if (base == asTYPEID_INT32 || base == asTYPEID_INT64)
            {
                if (!j.is_number())
                    return false;
                arg.typeName = "int";
                arg.i = j.get<int>();
                return true;
            }
            if (base == asTYPEID_FLOAT)
            {
                if (!j.is_number())
                    return false;
                arg.typeName = "float";
                arg.f = j.get<float>();
                return true;
            }
            if (base == asTYPEID_DOUBLE)
            {
                if (!j.is_number())
                    return false;
                arg.typeName = "double";
                arg.f = j.get<double>();
                return true;
            }

            asITypeInfo *ti = engine->GetTypeInfoById(typeId);
            if (!ti)
                return false;
            const char *tn = ti->GetName();

            if (isHandle)
            {
                if (std::strcmp(tn, "kObject") != 0)
                    return false;
                kObject *o = nullptr;
                if (j.is_string())
                    o = cinematicFindObject(g_boundWorld, j.get<std::string>());
                else if (j.is_null())
                    o = target;
                arg.typeName = "kObject@";
                arg.handle = o;
                return true;
            }
            if (std::strcmp(tn, "kVec3") == 0)
            {
                if (!j.is_array() && !j.is_object())
                    return false;
                if (j.is_array() && j.size() < 3)
                    return false;
                if (j.is_object() && !(j.contains("x") && j.contains("y") && j.contains("z")))
                    return false;
                const kVec3 v = cinematicVec3FromJson(j);
                arg.typeName = "kVec3";
                arg.vec[0] = v.x;
                arg.vec[1] = v.y;
                arg.vec[2] = v.z;
                return true;
            }
            if (std::strcmp(tn, "string") == 0)
            {
                if (!j.is_string())
                    return false;
                arg.typeName = "string";
                arg.str = j.get<std::string>();
                return true;
            }
            return false;
        }

        bool cinematicCallEvent(const kCinematicEvent &ev)
        {
            if (!g_boundManager || !g_boundManager->getEngine())
                return false;
            kWorld *world = g_boundWorld;
            kObject *target = world ? cinematicFindObject(world, ev.objectUuid) : nullptr;
            if (!ev.objectUuid.empty() && !target)
                return false;

            std::vector<kObject *> search;
            if (target)
                cinematicCollectEventTargets(target, search);
            else if (world)
                search = world->getAllObjects();

            nlohmann::json argJson;
            bool hasArgJson = false;
            if (!ev.params.empty())
            {
                try
                {
                    argJson = nlohmann::json::parse(ev.params);
                    hasArgJson = true;
                }
                catch (...)
                {
                    kScriptManager::handleScriptPrint(
                        ("cinematic event: invalid params JSON for " + ev.functionName).c_str());
                }
            }

            asIScriptEngine *engine = g_boundManager->getEngine();
            for (kObject *obj : search)
            {
                if (!obj)
                    continue;
                for (const kScript &comp : obj->getScripts())
                {
                    if (!comp.isActive)
                        continue;
                    kScriptInstance *inst = g_boundManager->getInstance(comp.uuid);
                    if (!inst || !inst->valid || !inst->module)
                        continue;
                    asIScriptFunction *fn = inst->module->GetFunctionByName(ev.functionName.c_str());
                    if (!fn)
                        continue;

                    kScriptManager::kScriptGlobalValue arg;
                    const int paramCount = fn->GetParamCount();
                    if (paramCount > 1)
                        continue;
                    if (paramCount == 1 && (!hasArgJson || !cinematicBuildEventArg(engine, fn, argJson, target, arg)))
                        continue;

                    g_boundManager->setActiveObject(obj);
                    const bool ok = g_boundManager->callFunction(
                        inst, ev.functionName.c_str(), paramCount == 1 ? &arg : nullptr);
                    if (ok)
                        return true;
                }
            }
            return false;
        }

        void cinematicFireEvents()
        {
            for (auto &ev : g_cinematic.events)
            {
                if (ev.fired)
                    continue;
                if (ev.time > g_cinematic.time + 1e-4f)
                    break; // sorted by time
                ev.fired = true;
                if (!cinematicCallEvent(ev))
                {
                    kScriptManager::handleScriptPrint(
                        ("cinematic event: '" + ev.functionName + "' failed or was not found").c_str());
                }
            }
        }

        void cinematicRefreshEventFlags()
        {
            for (auto &ev : g_cinematic.events)
                ev.fired = ev.time < g_cinematic.time - 1e-4f;
            for (auto &cue : g_cinematic.audioCues)
                cue.fired = cue.time < g_cinematic.time - 1e-4f;
        }

        // -------------------------------------------------------------------
        // State machine
        // -------------------------------------------------------------------

        void cinematicApplyCameraBlend(float alpha)
        {
            if (!g_cinematic.camera || !g_cinematic.hasStartPose)
                return;
            const float a = glm::clamp(alpha, 0.0f, 1.0f);
            const kVec3 pos = g_cinematic.startPosition +
                              (g_cinematic.transitionTargetPosition - g_cinematic.startPosition) * a;
            const kQuat rot = cinematicQuatSlerp(g_cinematic.startRotation,
                                                 g_cinematic.transitionTargetRotation, a);
            cinematicSetWorldPose(g_cinematic.camera, pos, rot);
        }

        void cinematicBegin()
        {
            g_cinematic.active = true;
            g_cinematic.paused = false;
            g_cinematic.endReached = false;
            g_cinematic.time = 0.0f;
            g_cinematic.phaseTime = 0.0f;
            g_cinematic.fadeAlpha = 0.0f;
            g_cinematic.currentFadeColor = g_cinematic.fadeColor;
            g_cinematic.camera = nullptr;
            g_cinematic.cameraActive = false;
            g_cinematic.cameraPoseOverridden = false;
            g_cinematic.cameraOriginalSaved = false;
            g_cinematic.hasStartPose = false;
            if (g_cinematic.speed < 0.0f)
                g_cinematic.speed = 1.0f;
            for (auto &ev : g_cinematic.events)
                ev.fired = false;
            for (auto &cue : g_cinematic.audioCues)
                cue.fired = false;

            kWorld *world = g_boundWorld;
            if (world && !g_cinematic.cameraUuid.empty())
            {
                for (kCamera *c : world->getCameras())
                {
                    if (c && c->getUuid() == g_cinematic.cameraUuid)
                    {
                        g_cinematic.camera = c;
                        break;
                    }
                }
                if (!g_cinematic.camera)
                {
                    std::string available;
                    for (kCamera *c : world->getCameras())
                    {
                        if (!c) continue;
                        if (!available.empty()) available += ", ";
                        available += c->getUuid() + "=" + c->getName();
                    }
                    kScriptManager::handleScriptPrint(
                        ("cinematic: camera " + g_cinematic.cameraUuid + " not found in world (" +
                         std::to_string(world->getCameras().size()) + " cameras: " + available + ")").c_str());
                }
            }

            // The editor Game panel registers its game camera; the standalone
            // runtime falls back to the world's main camera.
            kCamera *gameCam = g_cinematicGameCamera;
            if (world)
            {
                if (!gameCam)
                    gameCam = world->getMainCamera();
                if (gameCam)
                {
                    bool found = false;
                    for (kCamera *c : world->getCameras())
                        if (c == gameCam) { found = true; break; }
                    if (!found)
                        gameCam = nullptr;
                }
            }
            else
                gameCam = nullptr;

            if (g_cinematic.camera)
            {
                // Save the authored camera state before the tracks move it.
                g_cinematic.cameraOriginalType = (int)g_cinematic.camera->getCameraType();
                g_cinematic.cameraOriginalPosition = g_cinematic.camera->getPosition();
                g_cinematic.cameraOriginalRotation = g_cinematic.camera->getRotation();
                g_cinematic.cameraOriginalLookAt = g_cinematic.camera->getLookAt();
                g_cinematic.cameraOriginalSaved = true;

                if (gameCam && gameCam != g_cinematic.camera)
                {
                    g_cinematic.hasStartPose = true;
                    g_cinematic.startPosition = gameCam->getGlobalPosition();
                    g_cinematic.startRotation = cinematicOrientation(gameCam);
                }
            }

            // Pose time 0 and capture the blend target pose.
            cinematicApply(0.0f);
            if (g_cinematic.camera && g_cinematic.hasStartPose)
            {
                g_cinematic.transitionTargetPosition = g_cinematic.camera->getGlobalPosition();
                g_cinematic.transitionTargetRotation = cinematicOrientation(g_cinematic.camera);
            }

            const bool hasCamera = (g_cinematic.camera != nullptr);
            const int type = g_cinematic.transitionType;
            if (type == 0 || g_cinematic.transitionDuration <= 0.001f)
            {
                g_cinematic.phase = kCinematicPhase::Playing;
                g_cinematic.cameraActive = hasCamera;
                g_cinematic.cameraPoseOverridden = false;
                return;
            }

            g_cinematic.phase = kCinematicPhase::TransitionIn;
            if (type == 1)
            {
                // Fade: the game camera stays up while the screen fades out; the
                // cinematic camera appears on the fade-in half.
                g_cinematic.cameraActive = false;
            }
            else
            {
                // Blend / fade+blend: the cinematic camera is live immediately and
                // blended from the game camera's pose.
                g_cinematic.cameraActive = hasCamera;
                if (hasCamera && g_cinematic.hasStartPose)
                    cinematicSetWorldPose(g_cinematic.camera, g_cinematic.startPosition,
                                          g_cinematic.startRotation);
            }
        }

        void cinematicUpdateTransition(float dt)
        {
            g_cinematic.phaseTime += dt;
            const float dur = std::max(g_cinematic.transitionDuration, 0.001f);
            const float t = std::min(g_cinematic.phaseTime / dur, 1.0f);
            const bool hasCamera = (g_cinematic.camera != nullptr);

            switch (g_cinematic.transitionType)
            {
                case 1: // fade out, switch camera, fade in
                    g_cinematic.fadeAlpha = 1.0f - std::fabs(2.0f * t - 1.0f);
                    if (hasCamera && t >= 0.5f)
                        g_cinematic.cameraActive = true;
                    break;
                case 2: // blend
                    cinematicApplyCameraBlend(t);
                    break;
                case 3: // fade out (0..0.25), blend (0.25..0.75), fade in (0.75..1)
                    if (t < 0.25f)
                        g_cinematic.fadeAlpha = t / 0.25f;
                    else if (t < 0.75f)
                        g_cinematic.fadeAlpha = 1.0f;
                    else
                        g_cinematic.fadeAlpha = (1.0f - t) / 0.25f;
                    if (t > 0.25f)
                        cinematicApplyCameraBlend(std::min((t - 0.25f) / 0.5f, 1.0f));
                    break;
                default:
                    break;
            }

            if (g_cinematic.phaseTime >= dur)
            {
                g_cinematic.fadeAlpha = 0.0f;
                g_cinematic.cameraActive = hasCamera;
                cinematicRestoreCameraType();
                g_cinematic.phase = kCinematicPhase::Playing;
                g_cinematic.phaseTime = 0.0f;
            }
        }

        void cinematicReachEnd()
        {
            if (g_cinematic.endReached)
                return;
            g_cinematic.endReached = true;

            // Fade out / stop every audio cue initiated by this cinematic.
            cinematicStopAllAudio();

            if (g_cinematic.endMode == 1 && g_cinematic.endFade > 0.001f)
            {
                g_cinematic.phase = kCinematicPhase::Ending;
                g_cinematic.phaseTime = 0.0f;
                g_cinematic.paused = false;
                g_cinematic.currentFadeColor = g_cinematic.endFadeColor;
                g_cinematic.fadeAlpha = 0.0f;
                return;
            }

            if (g_cinematic.endMode == 0)
            {
                // Hold on the final frame: keep the cinematic camera and pose.
                g_cinematic.phase = kCinematicPhase::Held;
                g_cinematic.paused = true;
                g_cinematic.fadeAlpha = 0.0f;
                g_cinematic.cameraActive = (g_cinematic.camera != nullptr);
                return;
            }

            // Return to the game camera immediately.
            cinematicRestoreCameraState();
            g_cinematic.cameraActive = false;
            g_cinematic.active = false;
            g_cinematic.phase = kCinematicPhase::Inactive;
            g_cinematic.fadeAlpha = 0.0f;
            g_cinematic.uiValues.clear();
        }

        void cinematicUpdatePlaying(float dt)
        {
            const float duration = g_cinematic.duration;
            if (!g_cinematic.paused)
            {
                g_cinematic.time += dt * g_cinematic.speed;
                if (g_cinematic.time < 0.0f)
                    g_cinematic.time = 0.0f;
                if (duration > 0.0f && g_cinematic.time >= duration)
                    g_cinematic.time = duration;
                cinematicApply(g_cinematic.time);
                cinematicFireEvents();
                cinematicFireAudio();
                cinematicUpdateAudio();
            }
            else
            {
                cinematicApply(g_cinematic.time);
                cinematicUpdateAudio();
            }

            if (duration > 0.0f && g_cinematic.time >= duration - 1e-5f)
                cinematicReachEnd();
        }

        void cinematicUpdateEnding(float dt)
        {
            g_cinematic.phaseTime += dt;
            const float fade = std::max(g_cinematic.endFade, 0.001f);
            const float t = g_cinematic.phaseTime;
            if (t < fade)
            {
                g_cinematic.fadeAlpha = t / fade;
                g_cinematic.cameraActive = (g_cinematic.camera != nullptr);
            }
            else if (t < fade * 2.0f)
            {
                if (g_cinematic.cameraActive)
                {
                    cinematicRestoreCameraState();
                    g_cinematic.cameraActive = false;
                }
                g_cinematic.fadeAlpha = 1.0f - (t - fade) / fade;
            }
            else
            {
                g_cinematic.fadeAlpha = 0.0f;
                g_cinematic.cameraActive = false;
                g_cinematic.active = false;
                g_cinematic.phase = kCinematicPhase::Inactive;
                g_cinematic.uiValues.clear();
            }
        }

        // -------------------------------------------------------------------
        // Script-callable controls
        // -------------------------------------------------------------------

        void scriptPlayCinematic(const kString &path)
        {
            if (path.empty())
                return;
            cinematicResetSession();
            cinematicLoad(path);
            if (!g_cinematic.loaded)
                return;
            cinematicBegin();
        }

        void scriptPauseCinematic()
        {
            if (g_cinematic.active)
                g_cinematic.paused = true;
        }

        void scriptResumeCinematic()
        {
            if (g_cinematic.active && g_cinematic.phase != kCinematicPhase::Held)
                g_cinematic.paused = false;
        }

        void scriptStopCinematic()
        {
            cinematicResetSession();
            g_cinematic.time = 0.0f;
        }

        void scriptSetCinematicTime(float time)
        {
            if (!g_cinematic.loaded)
                return;
            if (time < 0.0f)
                time = 0.0f;
            if (g_cinematic.duration > 0.0f && time > g_cinematic.duration)
                time = g_cinematic.duration;
            g_cinematic.time = time;

            if (g_cinematic.active)
            {
                if (g_cinematic.phase == kCinematicPhase::Held)
                {
                    g_cinematic.phase = kCinematicPhase::Playing;
                    g_cinematic.paused = false;
                    g_cinematic.endReached = false;
                }
                else if (g_cinematic.phase == kCinematicPhase::Inactive)
                {
                    g_cinematic.phase = kCinematicPhase::Playing;
                }
                else if (g_cinematic.phase == kCinematicPhase::TransitionIn)
                {
                    // Seeking past the transition finishes it immediately.
                    g_cinematic.phase = kCinematicPhase::Playing;
                    g_cinematic.fadeAlpha = 0.0f;
                    g_cinematic.cameraActive = (g_cinematic.camera != nullptr);
                    cinematicRestoreCameraType();
                }
            }

            cinematicRefreshEventFlags();
            cinematicApply(time);
        }

        float scriptGetCinematicTime()
        {
            return g_cinematic.time;
        }

        bool scriptIsCinematicPlaying()
        {
            return g_cinematic.active && !g_cinematic.paused &&
                   (g_cinematic.phase == kCinematicPhase::TransitionIn ||
                    g_cinematic.phase == kCinematicPhase::Playing);
        }

        bool scriptIsCinematicPaused()
        {
            return g_cinematic.active && g_cinematic.paused;
        }

        bool scriptIsCinematicEnded()
        {
            return g_cinematic.endReached;
        }

        void scriptSetCinematicSpeed(float speed)
        {
            g_cinematic.speed = speed < 0.0f ? 0.0f : speed;
        }

        float scriptGetCinematicSpeed()
        {
            return g_cinematic.speed;
        }

        void scriptSetCinematicEndMode(int mode)
        {
            g_cinematic.endMode = mode != 0 ? 1 : 0;
        }

        int scriptGetCinematicEndMode()
        {
            return g_cinematic.endMode;
        }
    }

    // -----------------------------------------------------------------------
    // Registration
    // -----------------------------------------------------------------------

    void setActiveScriptContext(kScriptManager *manager)
    {
        // Lightweight: only repoints the host-API context. No engine work.
        g_boundManager = manager;
    }

    void setActiveScriptWorld(kWorld *world)
    {
        // Lightweight: only repoints the cinematic target world.
        g_boundWorld = world;
    }

    void updateCinematicPlayback(float deltaTime)
    {
        // Retired audio clips finish fading on miniaudio's thread; reclaim them
        // even while no cinematic is active.
        cinematicReclaimRetiredAudio();

        if (!g_cinematic.active)
            return;
        if (g_cinematic.paused && g_cinematic.phase != kCinematicPhase::Ending)
        {
            // Keep cinematic audio in sync with the frozen timeline.
            for (auto &pa : g_cinematic.playingAudio)
                if (pa.clip && pa.clip->isPlaying())
                    pa.clip->pause();
            return;
        }
        // Resume any clips paused by the pause above.
        for (auto &pa : g_cinematic.playingAudio)
            if (pa.clip && pa.clip->isPaused())
                pa.clip->resume();

        switch (g_cinematic.phase)
        {
            case kCinematicPhase::TransitionIn:
                cinematicUpdateTransition(deltaTime);
                break;
            case kCinematicPhase::Playing:
                cinematicUpdatePlaying(deltaTime);
                break;
            case kCinematicPhase::Ending:
                cinematicUpdateEnding(deltaTime);
                break;
            default:
                break;
        }
    }

    void resetCinematicPlayback()
    {
        cinematicResetSession();
        g_cinematic.time = 0.0f;
    }

    // -----------------------------------------------------------------------
    // Runtime world / game control (logic graph + AngelScript)
    // -----------------------------------------------------------------------

    /** @brief Set by exitGame(), consumed by the host loop. */
    static std::atomic<bool> g_exitGameRequested{ false };

    void requestExitGame()
    {
        g_exitGameRequested.store(true);
    }

    bool consumeExitGameRequest()
    {
        return g_exitGameRequested.exchange(false);
    }

    static void scriptExitGame()
    {
        requestExitGame();
    }

    // World functions resolve through the world that is currently dispatching
    // scripts (g_boundWorld, repointed by kWorld every frame), so a preview
    // world can never hijack the running game.
    static float scriptOpenWorld(const kString &path)
    {
        if (!g_boundWorld)
            return 0.0f;
        g_boundWorld->openWorldAsync(path, kWorld::kWorldOpenMode::Replace);
        return g_boundWorld->getWorldLoadProgress();
    }

    static float scriptMergeWorld(const kString &path)
    {
        if (!g_boundWorld)
            return 0.0f;
        g_boundWorld->openWorldAsync(path, kWorld::kWorldOpenMode::Merge);
        return g_boundWorld->getWorldLoadProgress();
    }

    static float scriptGetWorldLoadProgress()
    {
        return g_boundWorld ? g_boundWorld->getWorldLoadProgress() : 1.0f;
    }

    static bool scriptIsWorldLoading()
    {
        return g_boundWorld && g_boundWorld->isWorldLoading();
    }

    static bool scriptHasWorldLoadFailed()
    {
        return g_boundWorld && g_boundWorld->hasWorldLoadFailed();
    }

    static kString scriptGetWorldLoadError()
    {
        return g_boundWorld ? g_boundWorld->getWorldLoadError() : kString();
    }

    static void scriptClearWorld()
    {
        if (g_boundWorld)
            g_boundWorld->requestClearWorld();
    }

    static void scriptClearScene()
    {
        if (g_boundWorld)
            g_boundWorld->requestClearScene();
    }

    static kString scriptGetScene()
    {
        if (!g_boundWorld)
            return kString();
        kScene *scene = g_boundWorld->getActiveScene();
        return scene ? scene->getName() : kString();
    }

    static kString scriptGetWorld()
    {
        if (!g_boundWorld)
            return kString();
        // World files are named after their file stem; fall back to the UUID
        // for worlds that were never loaded from a file.
        return g_boundWorld->getName().empty() ? g_boundWorld->getUuid()
                                               : g_boundWorld->getName();
    }

    // -----------------------------------------------------------------------
    // Exported control API (editor MCP + engine integrations)
    // -----------------------------------------------------------------------

    void getCinematicStatus(kCinematicStatus &out)
    {
        out.loaded = g_cinematic.loaded;
        out.active = g_cinematic.active;
        out.paused = g_cinematic.paused;
        out.endReached = g_cinematic.endReached;
        out.phase = (int)g_cinematic.phase;
        out.time = g_cinematic.time;
        out.duration = g_cinematic.duration;
        out.speed = g_cinematic.speed;
        out.endMode = g_cinematic.endMode;
        out.transitionType = g_cinematic.transitionType;
        out.transitionDuration = g_cinematic.transitionDuration;
        out.cameraActive = g_cinematic.cameraActive;
        out.cameraUuid = g_cinematic.cameraUuid;
        out.fadeAlpha = g_cinematic.fadeAlpha;
        out.fadeColor = g_cinematic.currentFadeColor;
    }

    void getCinematicUiOverrides(std::vector<kCinematicUiValue> &out)
    {
        out = g_cinematic.uiValues;
    }

    bool playCinematicFile(kWorld *world, const kString &path)
    {
        if (!world)
            return false;
        g_boundWorld = world;
        scriptPlayCinematic(path);
        return g_cinematic.active;
    }

    void pauseCinematicPlayback(bool paused)
    {
        if (!g_cinematic.active)
            return;
        if (!paused && g_cinematic.phase == kCinematicPhase::Held)
            return;
        g_cinematic.paused = paused;
    }

    void stopCinematicPlayback()
    {
        cinematicResetSession();
        g_cinematic.time = 0.0f;
    }

    void seekCinematicPlayback(float time)
    {
        scriptSetCinematicTime(time);
    }

    void setCinematicPlaybackSpeed(float speed)
    {
        scriptSetCinematicSpeed(speed);
    }

    void setCinematicPlaybackEndMode(int mode)
    {
        g_cinematic.endMode = mode != 0 ? 1 : 0;
    }

    void setCinematicGameCamera(kCamera *camera)
    {
        g_cinematicGameCamera = camera;
    }

    void setCinematicBasePath(const kString &root)
    {
        g_cinematicBasePath = root;
    }

    void registerScriptBindings(kScriptManager *manager)
    {
        if (!manager)
            return;
        g_boundManager = manager;

        asIScriptEngine *e = manager->getEngine();
        if (!e)
            return;

        int r = 0;
        (void)r;

        // --- kVec3 -----------------------------------------------------------
        // asGetTypeTraits<>() supplies the required asOBJ_APP_CLASS kind bit plus
        // the correct constructor/copy traits for glm::vec3; ALLFLOATS is the
        // register-passing hint. (asOBJ_APP_CLASS_ALLFLOATS alone is rejected
        // with asINVALID_ARG because the app-class kind bit is missing.)
        r = e->RegisterObjectType("kVec3", sizeof(kVec3),
                                  asOBJ_VALUE | asOBJ_POD | asOBJ_APP_CLASS_ALLFLOATS |
                                  asGetTypeTraits<kVec3>());
        assert(r >= 0);

        r = e->RegisterObjectBehaviour("kVec3", asBEHAVE_CONSTRUCT, "void f()",
                                       asFUNCTION(vec3DefaultCtor), asCALL_CDECL_OBJLAST);
        assert(r >= 0);
        r = e->RegisterObjectBehaviour("kVec3", asBEHAVE_CONSTRUCT, "void f(float, float, float)",
                                       asFUNCTION(vec3InitCtor), asCALL_CDECL_OBJLAST);
        assert(r >= 0);
        r = e->RegisterObjectBehaviour("kVec3", asBEHAVE_CONSTRUCT, "void f(const kVec3 &in)",
                                       asFUNCTION(vec3CopyCtor), asCALL_CDECL_OBJLAST);
        assert(r >= 0);

        r = e->RegisterObjectProperty("kVec3", "float x", asOFFSET(kVec3, x)); assert(r >= 0);
        r = e->RegisterObjectProperty("kVec3", "float y", asOFFSET(kVec3, y)); assert(r >= 0);
        r = e->RegisterObjectProperty("kVec3", "float z", asOFFSET(kVec3, z)); assert(r >= 0);

        r = e->RegisterObjectMethod("kVec3", "kVec3 opAdd(const kVec3 &in) const",
                                    asFUNCTION(vec3Add), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kVec3", "kVec3 opSub(const kVec3 &in) const",
                                    asFUNCTION(vec3Sub), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kVec3", "kVec3 opMul(float) const",
                                    asFUNCTION(vec3MulF), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kVec3", "kVec3 opNeg() const",
                                    asFUNCTION(vec3Neg), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kVec3", "bool opEquals(const kVec3 &in) const",
                                    asFUNCTION(vec3Equals), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kVec3", "float length() const",
                                    asFUNCTION(vec3Length), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kVec3", "kVec3 normalized() const",
                                    asFUNCTION(vec3Normalized), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kVec3", "float dot(const kVec3 &in) const",
                                    asFUNCTION(vec3Dot), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kVec3", "kVec3 cross(const kVec3 &in) const",
                                    asFUNCTION(vec3Cross), asCALL_CDECL_OBJFIRST); assert(r >= 0);



        // --- kObject ---------------------------------------------------------
        // Engine-owned: no reference counting — AngelScript only holds handles.
        r = e->RegisterObjectType("kObject", 0, asOBJ_REF | asOBJ_NOCOUNT);
        assert(r >= 0);

        r = e->RegisterObjectMethod("kObject", "string getName() const",
                                    asFUNCTION(objGetName), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kObject", "void setName(const string &in)",
                                    asFUNCTION(objSetName), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kObject", "string getUuid() const",
                                    asFUNCTION(objGetUuid), asCALL_CDECL_OBJFIRST); assert(r >= 0);

        r = e->RegisterObjectMethod("kObject", "string getTag() const",
                                    asFUNCTION(objGetTag), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kObject", "void setTag(const string &in)",
                                    asFUNCTION(objSetTag), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kObject", "bool compareTag(const string &in)",
                                    asFUNCTION(objCompareTag), asCALL_CDECL_OBJFIRST); assert(r >= 0);

        r = e->RegisterObjectMethod("kObject", "kVec3 getPosition() const",
                                    asFUNCTION(objGetPosition), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kObject", "void setPosition(const kVec3 &in)",
                                    asFUNCTION(objSetPosition), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kObject", "kVec3 getGlobalPosition() const",
                                    asFUNCTION(objGetGlobalPosition), asCALL_CDECL_OBJFIRST); assert(r >= 0);

        r = e->RegisterObjectMethod("kObject", "kVec3 getScale() const",
                                    asFUNCTION(objGetScale), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kObject", "void setScale(const kVec3 &in)",
                                    asFUNCTION(objSetScale), asCALL_CDECL_OBJFIRST); assert(r >= 0);

        r = e->RegisterObjectMethod("kObject", "kVec3 getRotation() const",
                                    asFUNCTION(objGetRotation), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kObject", "void setRotation(const kVec3 &in)",
                                    asFUNCTION(objSetRotation), asCALL_CDECL_OBJFIRST); assert(r >= 0);

        r = e->RegisterObjectMethod("kObject", "kVec3 forward() const",
                                    asFUNCTION(objForward), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kObject", "kVec3 right() const",
                                    asFUNCTION(objRight), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kObject", "kVec3 up() const",
                                    asFUNCTION(objUp), asCALL_CDECL_OBJFIRST); assert(r >= 0);

        r = e->RegisterObjectMethod("kObject", "void rotate(const kVec3 &in, float)",
                                    asFUNCTION(objRotate), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kObject", "void translate(const kVec3 &in)",
                                    asFUNCTION(objTranslate), asCALL_CDECL_OBJFIRST); assert(r >= 0);

        r = e->RegisterObjectMethod("kObject", "bool getActive() const",
                                    asFUNCTION(objGetActive), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kObject", "void setActive(bool)",
                                    asFUNCTION(objSetActive), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kObject", "void destroy()",
                                    asFUNCTION(scriptDestroyObject), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kObject", "kObject@ getParent() const",
                                    asFUNCTION(objGetParent), asCALL_CDECL_OBJFIRST); assert(r >= 0);

        // --- Particle system access on kObject --------------------------------
        // Expose the first active particle system's isActive toggle so scripts
        // can turn their own particles on/off at runtime.
        r = e->RegisterObjectMethod("kObject", "bool getParticleActive() const",
                                    asFUNCTION(particleGetActive), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kObject", "void setParticleActive(bool)",
                                    asFUNCTION(particleSetActive), asCALL_CDECL_OBJFIRST); assert(r >= 0);

        // Register the physics-body type before the kObject method that returns it.
        r = e->RegisterObjectType("kPhysicsObject", 0, asOBJ_REF | asOBJ_NOCOUNT);
        assert(r >= 0);

        // Character-controller type (manager-owned; scripts hold handles).
        r = e->RegisterObjectType("kCharacterController", 0, asOBJ_REF | asOBJ_NOCOUNT);
        assert(r >= 0);

        // --- kObject physics access -------------------------------------------
        r = e->RegisterObjectMethod("kObject", "kPhysicsObject@ getPhysicsObject() const",
                                    asFUNCTION(objGetPhysicsObject), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kObject", "kCharacterController@ getCharacterController() const",
                                    asFUNCTION(objGetCharacterController), asCALL_CDECL_OBJFIRST); assert(r >= 0);

        // --- kAudio -----------------------------------------------------------
        // Manager-owned clips: no reference counting; scripts hold handles.
        r = e->RegisterObjectType("kAudio", 0, asOBJ_REF | asOBJ_NOCOUNT);
        assert(r >= 0);

        r = e->RegisterObjectMethod("kAudio", "void play()",
                                    asFUNCTION(audioPlay), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "void stop()",
                                    asFUNCTION(audioStop), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "void pause()",
                                    asFUNCTION(audioPause), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "void resume()",
                                    asFUNCTION(audioResume), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "void setLooping(bool)",
                                    asFUNCTION(audioSetLooping), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "void setVolume(float)",
                                    asFUNCTION(audioSetVolume), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "void setPitch(float)",
                                    asFUNCTION(audioSetPitch), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "void setPosition(const kVec3 &in)",
                                    asFUNCTION(audioSetPosition), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "void setVelocity(const kVec3 &in)",
                                    asFUNCTION(audioSetVelocity), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "void setSpatialization(bool)",
                                    asFUNCTION(audioSetSpatial), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "void setMinDistance(float)",
                                    asFUNCTION(audioSetMinDist), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "void setMaxDistance(float)",
                                    asFUNCTION(audioSetMaxDist), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "void setAttenuationModel(int)",
                                    asFUNCTION(audioSetAttenuation), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "void setRolloff(float)",
                                    asFUNCTION(audioSetRolloff), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "void fadeIn(float, float)",
                                    asFUNCTION(audioFadeIn), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "void fadeOut(float, bool)",
                                    asFUNCTION(audioFadeOut), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "float getVolume() const",
                                    asFUNCTION(audioGetVolume), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "float getFadeVolume() const",
                                    asFUNCTION(audioGetFadeVolume), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "bool isFading() const",
                                    asFUNCTION(audioIsFading), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "bool isPlaying() const",
                                    asFUNCTION(audioIsPlaying), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "bool isPaused() const",
                                    asFUNCTION(audioIsPaused), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAudio", "bool isLooping() const",
                                    asFUNCTION(audioIsLooping), asCALL_CDECL_OBJFIRST); assert(r >= 0);

        // --- kAnimator / kSkeletalAnimation -----------------------------------
        r = e->RegisterObjectType("kAnimator", 0, asOBJ_REF | asOBJ_NOCOUNT);
        assert(r >= 0);
        r = e->RegisterObjectType("kSkeletalAnimation", 0, asOBJ_REF | asOBJ_NOCOUNT);
        assert(r >= 0);

        // --- Editor-asset handle types (opaque to scripts) --------------------
        // Registered so logic-graph variables of these types can be declared and
        // cast to/from generic object handles in generated AngelScript.
        r = e->RegisterObjectType("kAudioSource", 0, asOBJ_REF | asOBJ_NOCOUNT);
        assert(r >= 0);
        r = e->RegisterObjectType("kMaterial", 0, asOBJ_REF | asOBJ_NOCOUNT);
        assert(r >= 0);

        // --- UI widget handles ------------------------------------------------
        // Logic-graph "UI -> Text / Image / Panel ..." variables compile to
        // handles of these types. Each is an opaque, engine-owned handle that
        // shares the kUiWidget backing record, so scripts can hold, compare and
        // pass UI widgets around even before the UI runtime binds a real one.
        for (kScriptVarType uit : kScriptUiVarTypes())
        {
            const char *uiTypeName = kScriptVarTypeUiHandleName(uit);
            r = e->RegisterObjectType(uiTypeName, 0, asOBJ_REF | asOBJ_NOCOUNT);
            assert(r >= 0);

            r = e->RegisterObjectMethod(uiTypeName, "int getWidgetId() const",
                                        asFUNCTION(uiWidgetGetWidgetId), asCALL_CDECL_OBJFIRST); assert(r >= 0);
            r = e->RegisterObjectMethod(uiTypeName, "int getKind() const",
                                        asFUNCTION(uiWidgetGetKind), asCALL_CDECL_OBJFIRST); assert(r >= 0);
            r = e->RegisterObjectMethod(uiTypeName, "string getObjectUuid() const",
                                        asFUNCTION(uiWidgetGetObjectUuid), asCALL_CDECL_OBJFIRST); assert(r >= 0);
            r = e->RegisterObjectMethod(uiTypeName, "bool isValid() const",
                                        asFUNCTION(uiWidgetIsValid), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        }

        r = e->RegisterObjectMethod("kAnimator", "void setSpeed(float)",
                                    asFUNCTION(animatorSetSpeed), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "float getSpeed() const",
                                    asFUNCTION(animatorGetSpeed), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "void setCurrentTime(float)",
                                    asFUNCTION(animatorSetTime), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "float getCurrentTime() const",
                                    asFUNCTION(animatorGetTime), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "int getAnimationCount() const",
                                    asFUNCTION(animatorGetClipCount), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "void playAnimation(float index)",
                                    asFUNCTION(animatorPlayIndex), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "kSkeletalAnimation@ getCurrentAnimation() const",
                                    asFUNCTION(animatorGetCurrent), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "void setBool(const string &in, bool)",
                                    asFUNCTION(animatorSetBool), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "void setFloat(const string &in, float)",
                                    asFUNCTION(animatorSetFloat), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "void setInt(const string &in, int)",
                                    asFUNCTION(animatorSetInt), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "void setInt(const string &in, float)",
                                    asFUNCTION(animatorSetIntFloat), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "void setTrigger(const string &in)",
                                    asFUNCTION(animatorSetTrigger), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "float getFloat(const string &in)",
                                    asFUNCTION(animatorGetFloat), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "bool getBool(const string &in)",
                                    asFUNCTION(animatorGetBool), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "int getInt(const string &in)",
                                    asFUNCTION(animatorGetInt), asCALL_CDECL_OBJFIRST); assert(r >= 0);

        // --- Blend shapes (morph targets) -------------------------------------
        r = e->RegisterObjectMethod("kAnimator", "void setMorphWeight(const string &in, float)",
                                    asFUNCTION(animatorSetMorphWeight), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "void setMorphWeightByIndex(int, float)",
                                    asFUNCTION(animatorSetMorphWeightSlot), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "float getMorphWeight(const string &in) const",
                                    asFUNCTION(animatorGetMorphWeight), asCALL_CDECL_OBJFIRST); assert(r >= 0);

        r = e->RegisterObjectMethod("kSkeletalAnimation", "float getDuration() const",
                                    asFUNCTION(skeletalAnimGetDuration), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kSkeletalAnimation", "float getTicksPerSecond() const",
                                    asFUNCTION(skeletalAnimGetTicksPerSecond), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kSkeletalAnimation", "float getSpeed() const",
                                    asFUNCTION(skeletalAnimGetSpeed), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kSkeletalAnimation", "void setSpeed(float)",
                                    asFUNCTION(skeletalAnimSetSpeed), asCALL_CDECL_OBJFIRST); assert(r >= 0);

        // Root-motion extraction deltas (kVec3, consumed by the call). Rotation
        // is returned as euler degrees (XYZ) to match kObject.getRotation().
        r = e->RegisterObjectMethod("kAnimator", "kVec3 getRootMotionDeltaPosition()",
                                    asFUNCTION(animatorRootMotionDeltaPos), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "kVec3 getRootMotionDeltaRotation()",
                                    asFUNCTION(animatorRootMotionDeltaRot), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "bool getRootMotionPositionXZ() const",
                                    asFUNCTION(animatorRootMotionXZ), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "bool getRootMotionPositionY() const",
                                    asFUNCTION(animatorRootMotionY), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kAnimator", "bool getRootMotionRotation() const",
                                    asFUNCTION(animatorRootMotionRot), asCALL_CDECL_OBJFIRST); assert(r >= 0);

        // --- kPhysicsObject ---------------------------------------------------
        r = e->RegisterObjectMethod("kPhysicsObject", "void setPosition(const kVec3 &in)",
                                    asFUNCTION(physSetPosition), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kPhysicsObject", "kVec3 getPosition() const",
                                    asFUNCTION(physGetPosition), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kPhysicsObject", "void setLinearVelocity(const kVec3 &in)",
                                    asFUNCTION(physSetLinearVelocity), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kPhysicsObject", "void setAngularVelocity(const kVec3 &in)",
                                    asFUNCTION(physSetAngularVelocity), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kPhysicsObject", "kVec3 getLinearVelocity() const",
                                    asFUNCTION(physGetLinearVelocity), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kPhysicsObject", "kVec3 getAngularVelocity() const",
                                    asFUNCTION(physGetAngularVelocity), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kPhysicsObject", "void applyForce(const kVec3 &in)",
                                    asFUNCTION(physApplyForce), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kPhysicsObject", "void applyImpulse(const kVec3 &in)",
                                    asFUNCTION(physApplyImpulse), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kPhysicsObject", "void applyTorque(const kVec3 &in)",
                                    asFUNCTION(physApplyTorque), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kPhysicsObject", "void setMass(float)",
                                    asFUNCTION(physSetMass), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kPhysicsObject", "void setFriction(float)",
                                    asFUNCTION(physSetFriction), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kPhysicsObject", "void setRestitution(float)",
                                    asFUNCTION(physSetRestitution), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kPhysicsObject", "void setLinearDamping(float)",
                                    asFUNCTION(physSetLinearDamping), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kPhysicsObject", "void setAngularDamping(float)",
                                    asFUNCTION(physSetAngularDamping), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kPhysicsObject", "void setGravityFactor(float)",
                                    asFUNCTION(physSetGravityFactor), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kPhysicsObject", "bool isActive() const",
                                    asFUNCTION(physIsActive), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kPhysicsObject", "int getObjectType() const",
                                    asFUNCTION(physGetObjectType), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kPhysicsObject", "int getShapeType() const",
                                    asFUNCTION(physGetShapeType), asCALL_CDECL_OBJFIRST); assert(r >= 0);

        // --- kCharacterController ---------------------------------------------
        r = e->RegisterObjectMethod("kCharacterController", "void setLinearVelocity(const kVec3 &in)",
                                    asFUNCTION(ccSetLinearVelocity), asCALL_CDECL_OBJFIRST); assert(r >= 0);
        r = e->RegisterObjectMethod("kCharacterController", "void move(const kVec3 &in)",
                                    asFUNCTION(ccMove), asCALL_CDECL_OBJFIRST); assert(r >= 0);

        // --- Global functions ------------------------------------------------
        r = e->RegisterGlobalFunction("kObject@ getSelf()",
                                      asFUNCTION(scriptGetSelf), asCALL_CDECL); assert(r >= 0);
        // --- World / game control (logic graph) ------------------------------
        r = e->RegisterGlobalFunction("void exitGame()",
                                      asFUNCTION(scriptExitGame), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("float openWorld(const string &in)",
                                      asFUNCTION(scriptOpenWorld), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("float mergeWorld(const string &in)",
                                      asFUNCTION(scriptMergeWorld), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("float getWorldLoadProgress()",
                                      asFUNCTION(scriptGetWorldLoadProgress), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("bool isWorldLoading()",
                                      asFUNCTION(scriptIsWorldLoading), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("bool hasWorldLoadFailed()",
                                      asFUNCTION(scriptHasWorldLoadFailed), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("string getWorldLoadError()",
                                      asFUNCTION(scriptGetWorldLoadError), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void clearWorld()",
                                      asFUNCTION(scriptClearWorld), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void clearScene()",
                                      asFUNCTION(scriptClearScene), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("string getScene()",
                                      asFUNCTION(scriptGetScene), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("string getWorld()",
                                      asFUNCTION(scriptGetWorld), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void destroyObject(kObject@)",
                                      asFUNCTION(scriptDestroyObject), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("float getDeltaTime()",
                                      asFUNCTION(scriptDeltaTime), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("float getFixedDeltaTime()",
                                      asFUNCTION(scriptFixedDeltaTime), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void print(const string &in)",
                                      asFUNCTION(scriptPrint), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void log(const string &in)",
                                      asFUNCTION(scriptPrint), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void printConsole(const string &in)",
                                      asFUNCTION(scriptPrint), asCALL_CDECL); assert(r >= 0);
        // --- Native OS cursor (rendered by the OS, not the engine) -------------
        r = e->RegisterGlobalFunction("void setCursor(const string &in)",
                                      asFUNCTION(scriptSetCursor), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void resetCursor()",
                                      asFUNCTION(scriptResetCursor), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("bool hasCursor(const string &in)",
                                      asFUNCTION(scriptHasCursor), asCALL_CDECL); assert(r >= 0);
        // --- Named input ------------------------------------------------------
        r = e->RegisterGlobalFunction("bool getAction(const string &in)",
                                      asFUNCTION(scriptGetAction), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("bool getActionPressed(const string &in)",
                                      asFUNCTION(scriptGetActionPressed), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("bool getActionReleased(const string &in)",
                                      asFUNCTION(scriptGetActionReleased), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("float getAxis(const string &in)",
                                      asFUNCTION(scriptGetAxis), asCALL_CDECL); assert(r >= 0);

        // --- Audio ------------------------------------------------------------
        r = e->RegisterGlobalFunction("kAudio@ loadAudio(const string &in)",
                                      asFUNCTION(scriptLoadAudio), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void unloadAudio(kAudio@)",
                                      asFUNCTION(scriptUnloadAudio), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void playAudio(const string &in, bool, float, float)",
                                      asFUNCTION(scriptPlayAudio), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("kAudio@ crossFadeAudio(kAudio@, const string &in, float)",
                                      asFUNCTION(scriptCrossFadeAudio), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void stopAllAudio()",
                                      asFUNCTION(scriptStopAllAudio), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void setMasterVolume(float)",
                                      asFUNCTION(scriptSetMasterVolume), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("float getMasterVolume()",
                                      asFUNCTION(scriptGetMasterVolume), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void setListenerPosition(const kVec3 &in)",
                                      asFUNCTION(scriptSetListenerPosition), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void setListenerDirection(const kVec3 &in, const kVec3 &in)",
                                      asFUNCTION(scriptSetListenerDirection), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void setListenerVelocity(const kVec3 &in)",
                                      asFUNCTION(scriptSetListenerVelocity), asCALL_CDECL); assert(r >= 0);

        // --- Animation --------------------------------------------------------
        r = e->RegisterGlobalFunction("kAnimator@ getAnimator(kObject@)",
                                      asFUNCTION(scriptGetAnimator), asCALL_CDECL); assert(r >= 0);

        // --- Cinematic playback -----------------------------------------------
        r = e->RegisterGlobalFunction("void playCinematic(const string &in)",
                                      asFUNCTION(scriptPlayCinematic), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void pauseCinematic()",
                                      asFUNCTION(scriptPauseCinematic), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void stopCinematic()",
                                      asFUNCTION(scriptStopCinematic), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void setCinematicTime(float)",
                                      asFUNCTION(scriptSetCinematicTime), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("float getCinematicTime()",
                                      asFUNCTION(scriptGetCinematicTime), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("bool isCinematicPlaying()",
                                      asFUNCTION(scriptIsCinematicPlaying), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void setCinematicSpeed(float)",
                                      asFUNCTION(scriptSetCinematicSpeed), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("float getCinematicSpeed()",
                                      asFUNCTION(scriptGetCinematicSpeed), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void resumeCinematic()",
                                      asFUNCTION(scriptResumeCinematic), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("bool isCinematicPaused()",
                                      asFUNCTION(scriptIsCinematicPaused), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("bool isCinematicEnded()",
                                      asFUNCTION(scriptIsCinematicEnded), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("void setCinematicEndMode(int)",
                                      asFUNCTION(scriptSetCinematicEndMode), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("int getCinematicEndMode()",
                                      asFUNCTION(scriptGetCinematicEndMode), asCALL_CDECL); assert(r >= 0);

        // --- Physics ----------------------------------------------------------
        r = e->RegisterGlobalFunction("void setPhysicsGravity(const kVec3 &in)",
                                      asFUNCTION(physicsSetGravity), asCALL_CDECL); assert(r >= 0);
        r = e->RegisterGlobalFunction("kVec3 getPhysicsGravity()",
                                      asFUNCTION(physicsGetGravity), asCALL_CDECL); assert(r >= 0);
    }
}
