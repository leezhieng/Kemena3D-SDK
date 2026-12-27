/**
 * @file kspline.h
 * @brief Spline path scene node: control points, curve evaluation and an
 *        optional polygon (tube) mesh.
 *
 * A kSpline is a scene-graph node that stores a list of control points in its
 * local space. The points are connected by a Catmull-Rom curve which can either
 * be an open path or a closed loop. By default the spline is invisible at
 * runtime: it is a pure path other objects can be attached to and moved along.
 *
 * Optionally the curve can be extruded into a polygon mesh (a tube following
 * the curve) with an adjustable thickness, smoothness (samples per span) and
 * material. When enabled, a generated kMesh child (owned by the spline, hidden
 * from the hierarchy and excluded from serialization) renders the tube in both
 * the editor and the game view.
 *
 * The spline itself exposes position/tangent lookup helpers so scripts or
 * gameplay code can place objects along the path.
 */
#ifndef KSPLINE_H
#define KSPLINE_H

#include "kexport.h"
#include "kobject.h"
#include "kmesh.h"

#include <vector>

namespace kemena
{
    /**
     * @brief Scene-graph node describing a spline path through control points.
     *
     * Control points are stored in local space (the spline's own transform is
     * applied on top). The curve is a Catmull-Rom spline passing through every
     * control point. See the file header for the editor/game visibility rules
     * and the optional polygon extrusion.
     */
    class KEMENA3D_API kSpline : public kObject
    {
    public:
        /**
         * @brief Constructs an empty spline node.
         * @param parentNode Optional parent scene-graph node.
         */
        explicit kSpline(kObject *parentNode = nullptr);

        /** @brief Destroys the spline and its generated polygon mesh child. */
        ~kSpline() override;

        // --- Control points (local space) ----------------------------------

        /** @brief Returns the controlled copy of the control-point list. */
        const std::vector<kVec3> &getPoints() const { return points; }

        /**
         * @brief Replaces every control point and rebuilds the polygon mesh.
         * @param newPoints New control points in local space.
         */
        void setPoints(const std::vector<kVec3> &newPoints);

        /** @brief Returns the number of control points. */
        int getPointCount() const { return (int)points.size(); }

        /**
         * @brief Returns one control point in local space.
         * @param index Zero-based point index (out-of-range returns origin).
         */
        kVec3 getPoint(int index) const;

        /**
         * @brief Moves a control point and rebuilds the polygon mesh.
         * @param index Zero-based point index (out-of-range is ignored).
         * @param point New local-space position.
         */
        void setPoint(int index, const kVec3 &point);

        /**
         * @brief Appends a control point and rebuilds the polygon mesh.
         * @param point New local-space position.
         */
        void addPoint(const kVec3 &point);

        /**
         * @brief Inserts a control point before @p index and rebuilds.
         * @param index Insert position (clamped to [0, pointCount]).
         * @param point New local-space position.
         */
        void insertPoint(int index, const kVec3 &point);

        /**
         * @brief Removes a control point and rebuilds the polygon mesh.
         * @param index Zero-based point index (out-of-range is ignored).
         */
        void removePoint(int index);

        // --- Options ---------------------------------------------------------

        /**
         * @brief Returns whether the start and end points are linked in a loop.
         */
        bool getClosedLoop() const { return closedLoop; }

        /**
         * @brief Enables/disables the closed loop and rebuilds the mesh.
         *
         * A loop needs at least three points to produce a non-degenerate curve;
         * with fewer points it behaves like an open path.
         */
        void setClosedLoop(bool closed);

        /**
         * @brief Returns whether the optional polygon mesh is generated.
         */
        bool getGeneratePolygon() const { return generatePolygon; }

        /**
         * @brief Enables/disables the optional polygon extrusion.
         *
         * When disabled the spline leaves no generated geometry behind, so it
         * does not render in the game view (editor-only path display).
         */
        void setGeneratePolygon(bool generate);

        /** @brief Returns the extrusion thickness (tube diameter). */
        float getThickness() const { return thickness; }

        /**
         * @brief Sets the extrusion thickness (tube diameter) and rebuilds.
         * @param newThickness Diameter in local units (clamped to a minimum).
         */
        void setThickness(float newThickness);

        /** @brief Returns the curve smoothness (samples per span). */
        int getSmoothness() const { return smoothness; }

        /**
         * @brief Sets the curve smoothness (samples per span) and rebuilds.
         * @param newSmoothness Samples generated per curve span.
         */
        void setSmoothness(int newSmoothness);

        // --- Curve evaluation (local space) --------------------------------

        /**
         * @brief Evaluates the curve at a normalized parameter.
         *
         * @param t Position along the whole curve. 0 is the first point, 1 is
         *          the last point (or the first again for a closed loop).
         * @return Interpolated position in local space.
         */
        kVec3 evaluateLocal(float t) const;

        /**
         * @brief Returns the normalized tangent of the curve at @p t.
         * @param t Normalized parameter along the curve.
         */
        kVec3 evaluateTangentLocal(float t) const;

        /**
         * @brief Samples the curve into a local-space polyline.
         * @param samplesPerSpan Samples generated per curve span (0 = use the
         *                       spline's smoothness setting).
         * @return Sampled points. For a closed loop the final point is not
         *         duplicated (connect the last point back to the first).
         */
        std::vector<kVec3> sampleCurveLocal(int samplesPerSpan = 0) const;

        /** @brief Approximate total length of the curve in local space. */
        float getLength() const;

        /**
         * @brief Finds the curve parameter closest to a local-space position.
         *
         * Used by the editor to place attached objects along the spline. The
         * result is a coarse brute-force sample search; sufficient for placing
         * objects interactively.
         *
         * @param localPoint Position in the spline's local space.
         * @param samples    Number of samples evaluated along the curve.
         * @return Normalized parameter in [0, 1].
         */
        float findClosestT(const kVec3 &localPoint, int samples = 256) const;

        // --- World-space helpers --------------------------------------------

        /** @brief Returns the world-space position on the curve at @p t. */
        kVec3 getWorldPositionAt(float t);

        /** @brief Returns the world-space tangent on the curve at @p t. */
        kVec3 getWorldTangentAt(float t);

        // --- Optional polygon (tube) geometry ------------------------------

        /**
         * @brief (Re)builds the generated tube mesh from the current settings.
         *
         * Deletes any previous generated mesh and creates a new kMesh child when
         * polygon generation is enabled and at least two control points exist.
         * The generated mesh copies the spline's material.
         */
        void rebuildMesh();

        /** @brief Returns the generated polygon mesh, or nullptr when disabled. */
        kMesh *getGeneratedMesh() const { return generatedMesh; }

        /**
         * @brief Copies the spline's material onto the generated polygon mesh.
         *
         * Call after assigning a new material to the spline so the extruded
         * geometry updates immediately without rebuilding it.
         */
        void syncGeneratedMaterial();

        /** @brief Destroys the generated polygon mesh child, if any. */
        void destroyGeneratedMesh();

        /**
         * @brief Appends the sampled curve to a debug line list (world space).
         *
         * The list receives line-list vertex pairs suitable for
         * kRenderer::renderDebugLines(). Used by the editor viewport to draw
         * the path without generating any renderable geometry.
         *
         * @param out            Receives endpoint pairs (two kVec3 per segment).
         * @param samplesPerSpan Samples generated per span (0 = smoothness).
         */
        void appendDebugLines(std::vector<kVec3> &out, int samplesPerSpan = 0);

        /**
         * @brief Serializes the spline (base object data + spline payload).
         * @return JSON with "type": "spline" and a "spline" object.
         */
        json serialize() override;

    private:
        std::vector<kVec3> points;       ///< Control points in local space.
        bool closedLoop = false;         ///< Link the start and end point.
        bool generatePolygon = false;    ///< Extrude the optional tube mesh.
        float thickness = 0.2f;          ///< Tube diameter (local units).
        int smoothness = 8;              ///< Samples generated per curve span.
        kMesh *generatedMesh = nullptr;  ///< Owned polygon mesh child (or null).

        /** @brief True when the curve should wrap (closed with >= 3 points). */
        bool isLoop() const;

        /** @brief Number of curve spans (n for a loop, n-1 for an open path). */
        int spanCount() const;

        /** @brief Evaluates one Catmull-Rom span at u in [0, 1]. */
        kVec3 evaluateSpan(int span, float u) const;
    };
}

#endif // KSPLINE_H
