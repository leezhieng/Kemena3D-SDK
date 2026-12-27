/**
 * @file kscriptgraph.h
 * @brief Visual-scripting node graph: data model, JSON serialisation, and
 *        AngelScript code generation.
 *
 * A kScriptGraph is the editable form of a node-graph script. The editor saves
 * it as a @c .logic JSON file; kScriptGraphCompiler::compile() turns it into
 * AngelScript @c .as text that flows through the normal script pipeline
 * (kScriptManager compiles that text to bytecode).
 *
 * The graph mixes two wire kinds, Unreal-Blueprint style:
 *  - @b Execution wires (kScriptPinType::Exec) sequence the statements.
 *  - @b Data wires (Float/Bool/String/Vec3/Object) feed values into pins.
 */

#ifndef KSCRIPTGRAPH_H
#define KSCRIPTGRAPH_H

#include "kexport.h"

#include <vector>
#include <string>

#include <nlohmann/json.hpp>

#include "kdatatype.h"

namespace kemena
{
    using kJson = nlohmann::json;

    /**
     * @brief Kind/type of a node pin. Exec pins carry control flow; the rest
     *        carry typed data values.
     */
    enum class kScriptPinType
    {
        Exec = 0, ///< Execution (control-flow) wire.
        Float,    ///< Floating-point value.
        Bool,     ///< Boolean value.
        String,   ///< Text value.
        Vec3,     ///< 3-component vector value.
        Object,   ///< kObject handle.
        Int,      ///< Integer value.
        Cinematic,///< Reference to a .cinematic asset (path-carrying value).
        UiWidget, ///< Handle to a widget inside an in-game UI (.ui) layout.
    };

    /**
     * @brief Type of a graph-scope variable.
     *
     * The editor lets the user create variables of each of these types. Object
     * handle types (Object / Animator / AudioSource / Material) are stored as
     * AngelScript @ handles; the primitive/value types map directly onto
     * AngelScript value types.
     */
    enum class kScriptVarType
    {
        Int = 0,         ///< Signed integer.
        Float,           ///< Floating-point value.
        Bool,            ///< Boolean value.
        Vec3,            ///< 3-component vector value.
        String,          ///< Text value.
        Object,          ///< Generic kObject handle.
        Animator,        ///< kAnimator handle.
        AudioSource,     ///< kAudioSource handle.
        Material,        ///< kMaterial handle.
        Cinematic,       ///< Reference to a .cinematic asset (stored as its path).
        // --- UI widget handles (kept last to preserve serialised ids) --------
        // One variable type per in-game UI widget kind, so a graph variable can
        // select "UI -> Text / Image / Panel ...". Each maps to its own
        // AngelScript handle type (kUiText, kUiImage, kUiPanel, ...).
        UiText,          ///< Handle to a .ui Text widget.
        UiImage,         ///< Handle to a .ui Image widget.
        UiPanel,         ///< Handle to a .ui Panel widget.
        UiButton,        ///< Handle to a .ui Button widget.
        UiSpacer,        ///< Handle to a .ui Spacer widget.
        UiLine,          ///< Handle to a .ui Line widget.
        UiScrollView,    ///< Handle to a .ui Scroll View widget.
        UiProgressBar,   ///< Handle to a .ui Progress Bar widget.
        UiToggle,        ///< Handle to a .ui Toggle widget.
        UiSlider,        ///< Handle to a .ui Slider widget.
        UiInputField,    ///< Handle to a .ui Input Field widget.
        UiParticle,      ///< Handle to a .ui Particle widget.
    };

    /**
     * @brief Every node kind the visual scripting graph supports.
     */
    enum class kScriptNodeType
    {
        // --- Events (entry points; one exec output) -------------------------
        EventAwake = 0,   ///< Emits the @c Awake lifecycle function.
        EventStart,       ///< Emits the @c Start lifecycle function.
        EventUpdate,      ///< Emits the @c Update lifecycle function.
        EventFixedUpdate, ///< Emits the @c FixedUpdate lifecycle function.
        EventLateUpdate,  ///< Emits the @c LateUpdate lifecycle function.
        EventOnDestroy,   ///< Emits the @c OnDestroy lifecycle function.

        // --- Flow ------------------------------------------------------------
        Branch, ///< if/else on a Bool condition.

        // --- Actions (exec in + exec out) -----------------------------------
        Print,       ///< Logs a value to the console.
        SetPosition, ///< Sets the object's world position.
        SetRotation, ///< Sets the object's rotation.
        SetScale,    ///< Sets the object's scale.
        Translate,   ///< Offsets the object's position by a vector.
        Rotate,      ///< Rotates the object by a vector.
        SetActive,   ///< Enables/disables the object.
        SetVariable, ///< Assigns a graph variable.

        // --- Getters (pure data) --------------------------------------------
        GetSelf,      ///< The object the script is attached to.
        GetPosition,  ///< Reads the object's world position.
        GetRotation,  ///< Reads the object's rotation.
        GetScale,     ///< Reads the object's scale.
        GetForward,   ///< The object's forward axis.
        GetRight,     ///< The object's right axis.
        GetUp,        ///< The object's up axis.
        GetDeltaTime, ///< Frame delta time.
        GetVariable,  ///< Reads a graph variable.

        // --- Literals --------------------------------------------------------
        LiteralFloat,  ///< Constant float value.
        LiteralBool,   ///< Constant bool value.
        LiteralString, ///< Constant string value.
        LiteralVec3,   ///< Constant Vec3 value.

        // --- Math ------------------------------------------------------------
        Add,      ///< a + b.
        Subtract, ///< a - b.
        Multiply, ///< a * b.
        Divide,   ///< a / b.

        // --- Vector ----------------------------------------------------------
        MakeVec3,  ///< Combines three floats into a Vec3.
        BreakVec3, ///< Splits a Vec3 into three floats.
        ScaleVec3, ///< Vec3 * Float.

        // --- Compare / logic -------------------------------------------------
        Greater,    ///< a > b.
        Less,       ///< a < b.
        EqualFloat, ///< a == b (float).
        And,        ///< Logical AND.
        Or,         ///< Logical OR.
        Not,        ///< Logical negation.

        // --- Named input (resolved through the kInputManager) ---------------
        // Each node sits in the exec chain: its exec input polls the action each
        // frame, a data "Value" output exposes the value, and the "triggered"
        // exec output fires the next node only while the action/axis is active.
        GetAction,         ///< Named action is currently held (bool).
        GetActionPressed,  ///< Named action was pressed this frame (bool).
        GetActionReleased, ///< Named action was released this frame (bool).
        GetAxis,           ///< Named axis value (float, -1..1).

        // --- Audio -----------------------------------------------------------
        PlaySound,            ///< Plays an audio clip from a file path.
        StopAllSounds,        ///< Stops every playing audio clip.
        SetMasterVolume,      ///< Sets the global audio volume.
        GetMasterVolume,      ///< Reads the global audio volume.
        SetListenerPosition,  ///< Moves the audio listener.
        SetListenerDirection, ///< Orients the audio listener.

        // --- Animation -------------------------------------------------------
        GetAnimator,       ///< Returns the animator attached to a mesh object.
        PlayAnimation,     ///< Plays an animation clip by index.
        SetAnimatorSpeed,  ///< Sets animation playback speed.
        SetAnimatorTime,   ///< Seeks the active animation.
        GetAnimatorSpeed,  ///< Reads animation playback speed.

        // --- Physics ---------------------------------------------------------
        GetPhysicsObject,   ///< Returns the physics body attached to an object.
        ApplyForce,         ///< Applies a force to a physics body.
        ApplyImpulse,       ///< Applies an impulse to a physics body.
        ApplyTorque,        ///< Applies a torque to a physics body.
        SetLinearVelocity,  ///< Sets the linear velocity of a physics body.
        SetAngularVelocity, ///< Sets the angular velocity of a physics body.
        GetPhysicsVelocity, ///< Reads a physics body's linear velocity.
        GetPhysicsPosition, ///< Reads a physics body's position.
        SetPhysicsGravity,  ///< Sets global physics gravity.
        GetPhysicsGravity,  ///< Reads global physics gravity.
        IsPhysicsActive,    ///< True if the physics body is simulated.

        SetAnimatorBool,   ///< Sets an animator Bool variable.
        SetAnimatorFloat,  ///< Sets an animator Float variable.
        SetAnimatorInt,    ///< Sets an animator Int variable.
        SetAnimatorTrigger,///< Fires an animator Trigger variable.

        // --- Editor utility nodes (no generated code) ------------------------
        Anchor,  ///< Pass-through reroute node used to tidy connection lines.
        Comment, ///< Resizable background comment box with editable text.

        // --- Flow control (kept after Comment to preserve serialised ids) ----
        Sequence, ///< Runs its exec outputs in order; outputs can be added/removed.

        // --- Animation root motion (kept last to preserve serialised ids) ----
        GetAnimatorRootMotionPosition, ///< Accumulated root-motion position delta since last query (Vec3).
        GetAnimatorRootMotionRotation, ///< Accumulated root-motion rotation delta since last query (Vec3, degrees).

        // --- Typed equality (kept after root motion to preserve serialised ids)
        EqualBool,   ///< a == b (bool).
        EqualInt,    ///< a == b (int).
        EqualString, ///< a == b (string).

        // --- Tag compare (kept after typed equality to preserve serialised ids)
        CompareTag,  ///< Object's tag == string (like Unity's CompareTag).

        // --- Character controller move (kept last to preserve serialised ids)
        MoveCharacter, ///< Drives a character controller's linear velocity toward a target each frame.

        // --- Collision / trigger events (kept last to preserve serialised ids)
        // Each emits the matching AngelScript function. They are entry points
        // only — runtime physics dispatch is wired up separately.
        EventCollisionEnter, ///< Emits the @c OnCollisionEnter function.
        EventCollisionStay,  ///< Emits the @c OnCollisionStay function.
        EventCollisionExit,  ///< Emits the @c OnCollisionExit function.
        EventTriggerEnter,   ///< Emits the @c OnTriggerEnter function.
        EventTriggerStay,    ///< Emits the @c OnTriggerStay function.
        EventTriggerExit,    ///< Emits the @c OnTriggerExit function.

        // --- Tag / int / string helpers (kept last to preserve serialised ids)
        GetTag,       ///< Reads an object's tag string.
        LiteralInt,   ///< Constant int value.
        ConcatString, ///< Concatenates two strings.

        // --- Animator variable getters (kept last to preserve serialised ids) --
        GetAnimatorBool,  ///< Reads an animator Bool variable.
        GetAnimatorFloat, ///< Reads an animator Float variable.
        GetAnimatorInt,   ///< Reads an animator Int variable.

        // --- Interpolation (kept last to preserve serialised ids) --------------
        Lerp, ///< Moves a stored float toward a target over time at a set speed.

        // --- Object lifecycle (kept last to preserve serialised ids) ----------
        DestroyObject, ///< Destroys a GameObject: removes it from the scene.

        // --- Cinematic playback (kept last to preserve serialised ids) --------
        // These drive a runtime .cinematic document (scene-object transform
        // tracks). The player is process-wide; a second Play starts from zero.
        PlayCinematic,      ///< Starts playing a .cinematic file from its beginning.
        PauseCinematic,     ///< Freezes the active cinematic at its current time.
        StopCinematic,      ///< Stops the active cinematic and rewinds it to 0.
        SetCinematicTime,   ///< Seeks the active cinematic to a time in seconds.
        GetCinematicTime,   ///< Reads the active cinematic's playback time (seconds).
        IsCinematicPlaying, ///< True while a cinematic is playing (not paused/stopped).
        SetCinematicSpeed,  ///< Sets cinematic playback speed (1.0 = normal).
        GetCinematicSpeed,  ///< Reads cinematic playback speed.

        // --- Native OS cursor (kept last to preserve serialised ids) ----------
        SetCursor, ///< Selects the active native OS cursor by name.

        // --- Runtime world / game control (kept last to preserve serialised ids)
        // Mirrors the AngelScript host API (exitGame / openWorld / mergeWorld /
        // clearWorld / clearScene / getScene / getWorld). OpenWorld/MergeWorld
        // are asynchronous: their Progress output (and the load-progress getter)
        // is a 0..1 fraction that reaches 1 when the load has finished.
        ExitGame,             ///< Requests the host to exit the running game.
        OpenWorld,            ///< Async load of a .world file, replacing the whole world.
        MergeWorld,           ///< Async load of a .world file, appended as new scene(s).
        ClearWorld,           ///< Removes every object from every scene.
        ClearScene,           ///< Removes every object from the active scene.
        GetWorldLoadProgress, ///< Progress of the current/last world load (0..1).
        IsWorldLoading,       ///< True while an async world load is streaming in.
        GetScene,             ///< Name of the active scene.
        GetWorld,             ///< Name of the active world.

        // --- UI events (kept last to preserve serialised ids) -----------------
        // Entry points that emit the matching zero-argument AngelScript
        // function. Each one corresponds to a UI widget interaction:
        //  - Pressed:   mouse click and touch press.
        //  - Released:  mouse release and touch release.
        //  - MouseOver: pointer hover (mouse only).
        //  - Focus:     UI navigation focus (game controller only).
        EventUiPressed,   ///< Emits the @c OnPressed function (mouse click / touch press).
        EventUiReleased,  ///< Emits the @c OnReleased function (mouse / touch release).
        EventUiMouseOver, ///< Emits the @c OnMouseOver function (mouse hover only).
        EventUiFocus,     ///< Emits the @c OnFocus function (game controller focus only).

        Count ///< Sentinel (number of node types).
    };

    /**
     * @brief Human-readable label for a node type (used by the editor menu).
     * @param type Node type to name.
     * @return A static, null-terminated display string (e.g. "On Update").
     */
    KEMENA3D_API const char *kScriptNodeTypeName(kScriptNodeType type);

    /**
     * @brief Human-readable label for a graph variable type.
     * @param type Variable type to name.
     * @return A static, null-terminated display string (e.g. "audio source").
     */
    KEMENA3D_API const char *kScriptVarTypeName(kScriptVarType type);

    /**
     * @brief Maps a graph variable type to the pin type used by get/set nodes.
     *
     * All object-handle variable types share the Object pin type so they can
     * interoperate with the existing object-producing/getting nodes.
     *
     * @param type Variable type to map.
     * @return The kScriptPinType used by Get Variable / Set Variable nodes.
     */
    KEMENA3D_API kScriptPinType kScriptVarTypePin(kScriptVarType type);

    /**
     * @brief True when @p type is one of the UI widget variable types.
     *
     * UI variables reference a single widget inside an in-game UI (.ui) layout;
     * they are stored as AngelScript handles (kUiText@, kUiImage@, ...).
     */
    KEMENA3D_API bool kScriptVarTypeIsUi(kScriptVarType type);

    /**
     * @brief Human-readable widget-kind name for a UI variable type.
     *
     * Returns "Text", "Image", "Panel", ... for UI types and an empty string
     * for every non-UI type.
     */
    KEMENA3D_API const char *kScriptVarTypeUiKindName(kScriptVarType type);

    /**
     * @brief Maps a widget-kind name ("Text", "Image", ...) to a UI variable type.
     * @param name Kind name (case-insensitive), e.g. as written by toJson().
     * @param out  Receives the matching UI variable type on success.
     * @return true when @p name matched a UI widget kind.
     */
    KEMENA3D_API bool kScriptUiVarTypeFromKindName(const kString &name, kScriptVarType &out);

    /**
     * @brief AngelScript handle type name for a UI variable type (no trailing '@').
     *
     * e.g. kScriptVarType::UiText -> "kUiText". Returns "" for non-UI types.
     */
    KEMENA3D_API const char *kScriptVarTypeUiHandleName(kScriptVarType type);

    /**
     * @brief Maps an AngelScript UI handle type name back to a UI variable type.
     *
     * Accepts names with or without the trailing '@' (e.g. "kUiText" or
     * "kUiText@"). Used by the binding layer to route per-object UI widget
     * handles into the matching script global.
     *
     * @param decl AngelScript type name to test.
     * @param out  Receives the matching UI variable type on success.
     * @return true when @p decl names a UI widget handle type.
     */
    KEMENA3D_API bool kScriptUiVarTypeFromHandleName(const kString &decl, kScriptVarType &out);

    /**
     * @brief Ordered list of the UI widget variable types (menu order).
     */
    KEMENA3D_API const std::vector<kScriptVarType> &kScriptUiVarTypes();

    /**
     * @brief A connection point on a node.
     */
    struct KEMENA3D_API kScriptGraphPin
    {
        int            id   = 0;                       ///< Graph-unique pin id.
        kString        name;                           ///< Display label.
        kScriptPinType type = kScriptPinType::Float;    ///< Wire kind.
        bool           isOutput = false;                ///< Output vs input.

        // Inline default used when an input data pin is left unconnected.
        float   defFloat  = 0.0f;                       ///< Default for unconnected Float inputs.
        int     defInt    = 0;                          ///< Default for unconnected Int inputs.
        float   defVec[3] = { 0.0f, 0.0f, 0.0f };       ///< Default for unconnected Vec3 inputs.
        bool    defBool   = false;                      ///< Default for unconnected Bool inputs.
        kString defStr;                                 ///< Default for unconnected String inputs.

        // Cached screen position, refreshed by the editor each frame.
        float uiX = 0.0f, uiY = 0.0f;                   ///< Cached pin screen position (editor only).
    };

    /**
     * @brief A single graph node with its input/output pins and payload.
     */
    struct KEMENA3D_API kScriptGraphNode
    {
        int             id   = 0;                           ///< Graph-unique node id.
        kScriptNodeType type = kScriptNodeType::EventUpdate; ///< Node kind.
        kString         name;                                ///< Display label.
        float           posX = 0.0f, posY = 0.0f;            ///< Canvas position (editor only).

        std::vector<kScriptGraphPin> inputs;  ///< Input pins (exec + data).
        std::vector<kScriptGraphPin> outputs; ///< Output pins (exec + data).

        // Payload for literal and variable nodes.
        float   valueFloat[3] = { 0.0f, 0.0f, 0.0f }; ///< Literal numeric value.
        bool    valueBool     = false;                ///< Literal boolean value.
        kString valueStr;                             ///< Literal string OR variable name.

        // Comment-box payload (used only when type == kScriptNodeType::Comment).
        float   sizeX = 300.0f;                       ///< Comment box width (canvas units).
        float   sizeY = 200.0f;                       ///< Comment box height (canvas units).
        kString comment;                              ///< Comment text shown on the box.
    };

    /**
     * @brief A directed wire from an output pin to an input pin.
     */
    struct KEMENA3D_API kScriptGraphLink
    {
        int id       = 0;              ///< Graph-unique link id.
        int fromNode = 0, fromPin = 0; ///< Source node + output pin.
        int toNode   = 0, toPin   = 0; ///< Destination node + input pin.
    };

    /**
     * @brief A graph-scope variable, emitted as an AngelScript global.
     *
     * Variables carry a type so the editor can offer int, float, bool, vector3,
     * string and object-handle globals, and so Get/Set Variable nodes can pin
     * themselves to the matching type.
     */
    struct KEMENA3D_API kScriptGraphVar
    {
        kString name;                                ///< Identifier (must be a valid AngelScript name).
        kScriptVarType type = kScriptVarType::Float; ///< Variable value type.
        float   defValue = 0.0f;                     ///< Initial float value.
        int     defInt   = 0;                        ///< Initial int value (UI variables: default widget id, -1 = none).
        bool    defBool  = false;                    ///< Initial bool value.
        float   defVec[3] = { 0.0f, 0.0f, 0.0f };    ///< Initial Vec3 value.
        kString defStr;                              ///< Initial string value.
    };

    /**
     * @brief The complete editable node graph for one script.
     */
    struct KEMENA3D_API kScriptGraph
    {
        kString uuid;  ///< Stable script-asset UUID.
        kString name;  ///< Display name.

        std::vector<kScriptGraphNode> nodes;     ///< All nodes in the graph.
        std::vector<kScriptGraphLink> links;     ///< All wires between pins.
        std::vector<kScriptGraphVar>  variables; ///< Graph-scope variables.

        int  nextId = 1;       ///< Monotonic id source.
        bool dirty  = false;   ///< Unsaved-changes flag (editor only).

        /**
         * @brief Returns the next graph-unique id and advances the counter.
         * @return A fresh id never previously handed out by this graph.
         */
        int newId() { return nextId++; }

        /**
         * @brief Finds a node by id, or nullptr.
         * @param id Graph-unique node id to look up.
         * @return Pointer to the matching node, or nullptr if none.
         */
        kScriptGraphNode *findNode(int id);

        /**
         * @brief Const overload: finds a node by id, or nullptr.
         * @param id Graph-unique node id to look up.
         * @return Pointer to the matching node, or nullptr if none.
         */
        const kScriptGraphNode *findNode(int id) const;

        /**
         * @brief Returns the link feeding an input pin, or nullptr.
         * @param nodeId Destination node id.
         * @param pinId  Destination input pin id.
         * @return The incoming link, or nullptr if the pin is unconnected.
         */
        const kScriptGraphLink *incomingLink(int nodeId, int pinId) const;

        /**
         * @brief Returns the first link leaving an output pin, or nullptr.
         * @param nodeId Source node id.
         * @param pinId  Source output pin id.
         * @return The first outgoing link, or nullptr if none.
         */
        const kScriptGraphLink *outgoingLink(int nodeId, int pinId) const;

        /**
         * @brief True if any link touches the given pin.
         * @param nodeId Owning node id.
         * @param pinId  Pin id to test.
         * @return True when at least one link references the pin.
         */
        bool isPinConnected(int nodeId, int pinId) const;

        /**
         * @brief Removes every link attached to a node.
         * @param nodeId Node whose links are removed.
         */
        void removeLinksByNode(int nodeId);

        /**
         * @brief Removes every link attached to a specific pin.
         * @param nodeId Owning node id.
         * @param pinId  Pin whose links are removed.
         */
        void removeLinksByPin(int nodeId, int pinId);

        /**
         * @brief Removes a node and all of its links.
         * @param nodeId Node to delete.
         */
        void removeNode(int nodeId);

        /**
         * @brief Builds a fully-pinned node of the given type at (x, y).
         *
         * Pin ids are drawn from newId(); the node id is assigned too.
         *
         * @param type Node kind to construct.
         * @param x    Initial canvas X position.
         * @param y    Initial canvas Y position.
         * @return The newly built node (not yet added to @ref nodes).
         */
        kScriptGraphNode makeNode(kScriptNodeType type, float x, float y);

        /**
         * @brief Serialises the whole graph to JSON.
         * @return A JSON object holding nodes, links, variables and metadata.
         */
        kJson toJson() const;

        /**
         * @brief Restores a graph from JSON produced by toJson().
         * @param j JSON object previously emitted by toJson().
         */
        void fromJson(const kJson &j);
    };

    /**
     * @brief Result of compiling a graph to AngelScript text.
     */
    struct KEMENA3D_API kScriptGraphResult
    {
        bool    success = false; ///< True if code was generated.
        kString error;           ///< Human-readable failure reason.
        kString code;            ///< Generated AngelScript source.
    };

    /**
     * @brief Compiles a node graph into AngelScript source text.
     *
     * Each event node becomes a lifecycle function; graph variables become
     * file-scope globals; exec wires sequence statements and data wires are
     * inlined as expressions.
     */
    namespace kScriptGraphCompiler
    {
        /**
         * @brief Compiles a node graph into AngelScript source text.
         * @param graph The node graph to translate.
         * @return Result carrying the generated code, or an error on failure.
         */
        KEMENA3D_API kScriptGraphResult compile(const kScriptGraph &graph);
    }
}

#endif // KSCRIPTGRAPH_H
