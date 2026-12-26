/**
 * @file kscriptbindings.h
 * @brief Registers the engine's host API with an AngelScript engine.
 *
 * The binding layer exposes a minimal but useful surface to scripts:
 *  - @c kVec3            — 3-component float vector value type.
 *  - @c kObject          — scene node handle (transform, name, hierarchy).
 *  - @c getSelf()        — returns the kObject the running script is attached to.
 *  - @c getDeltaTime()   — frame delta time in seconds.
 *  - @c getFixedDeltaTime() — fixed-step delta time in seconds.
 *  - @c print() / log()  — console logging.
 */

#ifndef KSCRIPTBINDINGS_H
#define KSCRIPTBINDINGS_H

#include "kexport.h"
#include "kdatatype.h"
#include "kscriptmanager.h"
#include <vector>

namespace kemena
{
    class kWorld;
    class kCamera;

    /**
     * @brief Registers all host types and functions on @p manager's engine.
     *
     * Call once, right after the kScriptManager is created and before any
     * script is compiled. Safe to call again only if the previous engine was
     * destroyed (AngelScript rejects duplicate registrations).
     *
     * @param manager The script manager whose engine receives the bindings.
     */
    KEMENA3D_API void registerScriptBindings(kScriptManager *manager);

    /**
     * @brief Routes the global host-API context (getSelf/getDeltaTime/etc.) to
     *        @p manager without re-registering anything on its engine.
     *
     * @c getSelf() and the time accessors resolve through a single global
     * pointer. Because every kWorld owns its own kScriptManager and calls
     * registerScriptBindings() in its constructor, the last world constructed
     * would otherwise "win" that global — so a secondary world (e.g. an editor
     * material/mesh preview) silently hijacks the running game's getSelf().
     * Call this at the top of each script-dispatch pass so the world about to
     * run scripts reclaims the context. Cheap: it only assigns the pointer.
     *
     * @param manager The script manager that should back the host API now.
     */
    KEMENA3D_API void setActiveScriptContext(kScriptManager *manager);

    /**
     * @brief Routes the cinematic playback API at @p world.
     *
     * The global cinematic functions (playCinematic/pauseCinematic/...) pose the
     * scene objects of the world whose scripts are currently running, matched
     * by object UUID. kWorld calls this alongside setActiveScriptContext() at
     * the top of each script-dispatch pass so a preview world cannot steal the
     * running game's cinematic target.
     *
     * @param world World whose scene objects receive cinematic transforms.
     */
    KEMENA3D_API void setActiveScriptWorld(kWorld *world);

    /**
     * @brief Advances the active cinematic by @p deltaTime and poses the scene.
     *
     * No-op when no cinematic is playing or it is paused. Called by
     * kWorld::updateScripts() after script dispatch so a cinematic started this
     * frame is applied immediately.
     *
     * @param deltaTime Seconds since the previous frame.
     */
    KEMENA3D_API void updateCinematicPlayback(float deltaTime);

    /**
     * @brief Stops the active cinematic (if any) and rewinds it to time 0.
     *
     * Called by kWorld::stopScripts() so ending play does not leave a cinematic
     * running in the shared process-wide player.
     */
    KEMENA3D_API void resetCinematicPlayback();

    /**
     * @brief Live state of the process-wide cinematic player.
     *
     * Consumed by the editor Game panel and the standalone runtime to select
     * the cinematic camera and draw fade-in/out overlays. The cinematic camera
     * is only the render camera while @c cameraActive is true; the runtime
     * restores the saved camera pose when playback returns to the game view.
     */
    struct kCinematicStatus
    {
        bool loaded = false;            ///< A .cinematic document is loaded.
        bool active = false;            ///< Playback session running (including the held end frame).
        bool paused = false;            ///< Playback time is frozen.
        bool endReached = false;        ///< The last frame has been reached.
        int phase = 0;                  ///< 0 inactive, 1 transition-in, 2 playing, 3 ending, 4 held.
        float time = 0.0f;              ///< Playback time in seconds.
        float duration = 0.0f;          ///< Document duration in seconds.
        float speed = 1.0f;             ///< Playback speed multiplier.
        int endMode = 0;                ///< 0 = hold final frame & camera, 1 = return to game camera.
        int transitionType = 0;         ///< 0 cut, 1 fade, 2 blend, 3 fade + blend.
        float transitionDuration = 0.0f;
        bool cameraActive = false;      ///< The cinematic camera should be rendered.
        kString cameraUuid;             ///< UUID of the cinematic camera (empty when not set).
        float fadeAlpha = 0.0f;         ///< Screen fade overlay (0..1).
        kVec3 fadeColor = {0.0f, 0.0f, 0.0f}; ///< Screen fade colour.
    };

    /**
     * @brief One evaluated UI-widget value from the active cinematic.
     *
     * Cinematic documents may carry tracks that animate widgets inside the .ui
     * layout displayed by a scene object. The cinematic player evaluates those
     * tracks alongside the scene-object transforms and publishes the sampled
     * values through getCinematicUiOverrides(); the UI renderer applies them on
     * top of the static layout without mutating the .ui document.
     */
    struct kCinematicUiValue
    {
        kString objectUuid; ///< Scene object that displays the .ui layout.
        int     widgetId = -1; ///< Target widget id inside the layout.
        int     channel = 0;   ///< 0 = X, 1 = Y, 2 = Scale, 3 = Rotation (deg), 4 = Opacity, 5 = Frame.
        float   value = 0.0f;  ///< Sampled channel value.
    };

    /** @brief Returns the cinematic player state (always succeeds). */
    KEMENA3D_API void getCinematicStatus(kCinematicStatus &out);

    /**
     * @brief Copies the UI-widget values sampled at the current cinematic time.
     *
     * Empty when no cinematic is active. The vector is rebuilt every time the
     * player poses the scene and cleared when playback stops or returns to the
     * game camera, so the UI snaps back to its authored values afterwards.
     */
    KEMENA3D_API void getCinematicUiOverrides(std::vector<kCinematicUiValue> &out);

    /** @brief Loads and starts a .cinematic document in @p world from time 0. */
    KEMENA3D_API bool playCinematicFile(kWorld *world, const kString &path);

    /** @brief Freezes/unfreezes the active cinematic (no-op when not active). */
    KEMENA3D_API void pauseCinematicPlayback(bool paused);

    /** @brief Immediately ends the active cinematic and returns to the game camera. */
    KEMENA3D_API void stopCinematicPlayback();

    /** @brief Seeks the active cinematic, posing the scene at @p time (seconds). */
    KEMENA3D_API void seekCinematicPlayback(float time);

    /** @brief Sets playback speed (negative values clamp to 0). */
    KEMENA3D_API void setCinematicPlaybackSpeed(float speed);

    /**
     * @brief Overrides the end behavior for the current/next playback.
     * @param mode 0 = hold (pause on the final frame and stay on the cinematic
     *             camera), 1 = end and return to the game camera.
     */
    KEMENA3D_API void setCinematicPlaybackEndMode(int mode);

    // --- Runtime world / game control API (logic graph + AngelScript) --------

    /**
     * @brief Requests the host to exit the running game.
     *
     * AngelScript's @c exitGame() sets this flag; the host (the standalone
     * runtime or the editor's play loop) polls consumeExitGameRequest() and
     * shuts the game down. Safe to call at any time.
     */
    KEMENA3D_API void requestExitGame();

    /**
     * @brief Consumes the pending exit request and resets the flag.
     * @return true when exitGame() was called since the last consume.
     */
    KEMENA3D_API bool consumeExitGameRequest();

    /**
     * @brief Tells the player which camera is the current game camera.
     *
     * The editor Game panel calls this so "blend" transitions start from the
     * Game view's camera. The standalone runtime leaves it unset and the world's
     * main camera is used instead.
     */
    KEMENA3D_API void setCinematicGameCamera(kCamera *camera);

    /**
     * @brief Sets the project root used to resolve relative .cinematic paths.
     *
     * The editor sets this to the project directory on project open. Paths such
     * as "Assets/Animations/X.cinematic" are resolved against it; a leading
     * "Assets/" is also stripped when reading through kFileSystem so published
     * packages (whose root is the Assets folder) work too.
     */
    KEMENA3D_API void setCinematicBasePath(const kString &root);

    /**
     * @brief Script-side handle to a single widget inside an in-game UI (.ui) layout.
     *
     * Logic-graph variables typed "UI -> Text / Image / Panel ..." compile to
     * AngelScript handles named @c kUiText@, @c kUiImage@, @c kUiPanel@ ... All of
     * them share this backing record: the scene object displaying the layout and
     * the widget id inside it. The live widget is owned by the UI renderer; the
     * handle is only the reference scripts pass around.
     */
    struct KEMENA3D_API kUiWidget
    {
        kString objectUuid;    ///< Scene object displaying the .ui layout ("" = unresolved).
        int     widgetId = -1; ///< Widget id inside that layout.
        int     kind     = -1; ///< UI widget variable type index (kScriptVarType), -1 = unknown.
    };

    /**
     * @brief Returns a stable script handle for the given UI widget.
     *
     * Handles are cached per (objectUuid, widgetId, kind) so repeated lookups
     * hand back the same pointer. They live for the lifetime of the process —
     * the UI system owns the widgets themselves, so the handle never frees one.
     *
     * @param objectUuid Scene object displaying the .ui layout.
     * @param widgetId   Widget id inside that layout.
     * @param kind       UI widget variable type index (kScriptVarType) or -1.
     * @return The cached handle pointer.
     */
    KEMENA3D_API kUiWidget *uiScriptWidgetHandle(const kString &objectUuid,
                                                 int widgetId, int kind = -1);
}

#endif // KSCRIPTBINDINGS_H
