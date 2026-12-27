#include "kspline.h"

#include <algorithm>
#include <cmath>

namespace kemena
{
    namespace
    {
        constexpr float kSplinePi = 3.14159265358979323846f;
        constexpr int kTubeSides = 10; // Cross-section resolution of the extruded tube.
    }

    kSpline::kSpline(kObject *parentNode)
    {
        if (parentNode != nullptr)
            setParent(parentNode);
        setType(kNodeType::NODE_TYPE_SPLINE);
    }

    kSpline::~kSpline()
    {
        // The generated mesh is owned by the spline, but generic scene
        // destroyers (Manager::deleteObjectRecursive, kWorld::deleteNodeTree)
        // delete the children first and then clear the children list. Only
        // free the mesh here when it is still attached to us; otherwise it was
        // already destroyed by the caller.
        if (generatedMesh != nullptr)
        {
            bool stillChild = false;
            for (kObject *c : getChildren())
            {
                if (c == generatedMesh)
                {
                    stillChild = true;
                    break;
                }
            }
            if (stillChild)
            {
                generatedMesh->detachFromParent();
                delete generatedMesh;
            }
            generatedMesh = nullptr;
        }
    }

    // -----------------------------------------------------------------------
    // Control points
    // -----------------------------------------------------------------------

    void kSpline::setPoints(const std::vector<kVec3> &newPoints)
    {
        points = newPoints;
        rebuildMesh();
    }

    kVec3 kSpline::getPoint(int index) const
    {
        if (index < 0 || index >= (int)points.size())
            return kVec3(0.0f);
        return points[(size_t)index];
    }

    void kSpline::setPoint(int index, const kVec3 &point)
    {
        if (index < 0 || index >= (int)points.size())
            return;
        points[(size_t)index] = point;
        rebuildMesh();
    }

    void kSpline::addPoint(const kVec3 &point)
    {
        points.push_back(point);
        rebuildMesh();
    }

    void kSpline::insertPoint(int index, const kVec3 &point)
    {
        index = std::clamp(index, 0, (int)points.size());
        points.insert(points.begin() + index, point);
        rebuildMesh();
    }

    void kSpline::removePoint(int index)
    {
        if (index < 0 || index >= (int)points.size())
            return;
        points.erase(points.begin() + index);
        rebuildMesh();
    }

    // -----------------------------------------------------------------------
    // Options
    // -----------------------------------------------------------------------

    void kSpline::setClosedLoop(bool closed)
    {
        if (closedLoop == closed)
            return;
        closedLoop = closed;
        rebuildMesh();
    }

    void kSpline::setGeneratePolygon(bool generate)
    {
        if (generatePolygon == generate)
            return;
        generatePolygon = generate;
        rebuildMesh();
    }

    void kSpline::setThickness(float newThickness)
    {
        newThickness = std::max(0.001f, newThickness);
        if (std::abs(thickness - newThickness) < 1e-6f)
            return;
        thickness = newThickness;
        rebuildMesh();
    }

    void kSpline::setSmoothness(int newSmoothness)
    {
        newSmoothness = std::clamp(newSmoothness, 1, 128);
        if (smoothness == newSmoothness)
            return;
        smoothness = newSmoothness;
        rebuildMesh();
    }

    // -----------------------------------------------------------------------
    // Curve evaluation
    // -----------------------------------------------------------------------

    bool kSpline::isLoop() const
    {
        return closedLoop && points.size() >= 3;
    }

    int kSpline::spanCount() const
    {
        const int n = (int)points.size();
        if (n < 2)
            return 0;
        return isLoop() ? n : (n - 1);
    }

    kVec3 kSpline::evaluateSpan(int span, float u) const
    {
        const int n = (int)points.size();
        if (n == 0)
            return kVec3(0.0f);
        if (n == 1)
            return points[0];

        kVec3 p0, p1, p2, p3;
        if (isLoop())
        {
            const int i1 = span % n;
            const int i2 = (i1 + 1) % n;
            p1 = points[(size_t)i1];
            p2 = points[(size_t)i2];
            p0 = points[(size_t)((i1 - 1 + n) % n)];
            p3 = points[(size_t)((i2 + 1) % n)];
        }
        else
        {
            const int i1 = std::clamp(span, 0, n - 2);
            const int i2 = i1 + 1;
            p1 = points[(size_t)i1];
            p2 = points[(size_t)i2];
            p0 = points[(size_t)std::max(i1 - 1, 0)];
            p3 = points[(size_t)std::min(i2 + 1, n - 1)];
        }

        const float u2 = u * u;
        const float u3 = u2 * u;
        return 0.5f * ((2.0f * p1) +
                       (-p0 + p2) * u +
                       (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3) * u2 +
                       (-p0 + 3.0f * p1 - 3.0f * p2 + p3) * u3);
    }

    kVec3 kSpline::evaluateLocal(float t) const
    {
        const int n = (int)points.size();
        if (n == 0)
            return kVec3(0.0f);
        if (n == 1)
            return points[0];

        const int spans = spanCount();
        if (spans <= 0)
            return points[0];

        if (isLoop())
        {
            // Wrap around the closed path (t = 1 lands on the first point).
            t = t - std::floor(t);
            if (t >= 1.0f)
                t = 0.0f;
        }
        else
        {
            t = std::clamp(t, 0.0f, 1.0f);
        }

        const float scaled = t * (float)spans;
        int span = (int)std::floor(scaled);
        if (span >= spans)
            span = spans - 1;
        const float u = scaled - (float)span;
        return evaluateSpan(span, u);
    }

    kVec3 kSpline::evaluateTangentLocal(float t) const
    {
        if (points.size() < 2)
            return kVec3(0.0f, 0.0f, 1.0f);

        const float dt = 0.001f;
        kVec3 a = evaluateLocal(t - dt);
        kVec3 b = evaluateLocal(t + dt);
        kVec3 tangent = b - a;
        if (glm::length(tangent) < 1e-6f)
        {
            // Degenerate (coincident samples) — fall back to a finite step.
            a = evaluateLocal(t);
            b = evaluateLocal(t + 0.05f);
            tangent = b - a;
        }
        const float len = glm::length(tangent);
        if (len < 1e-6f)
            return kVec3(0.0f, 0.0f, 1.0f);
        return tangent / len;
    }

    std::vector<kVec3> kSpline::sampleCurveLocal(int samplesPerSpan) const
    {
        std::vector<kVec3> out;
        const int n = (int)points.size();
        if (n == 0)
            return out;

        const int perSpan = std::max(1, samplesPerSpan > 0 ? samplesPerSpan : smoothness);
        if (n == 1)
        {
            out.push_back(points[0]);
            return out;
        }

        const int spans = spanCount();
        if (spans <= 0)
        {
            out.push_back(points[0]);
            return out;
        }

        out.reserve((size_t)spans * (size_t)perSpan + 1);
        for (int s = 0; s < spans; ++s)
        {
            for (int k = 0; k < perSpan; ++k)
            {
                const float u = (float)k / (float)perSpan;
                out.push_back(evaluateSpan(s, u));
            }
        }

        // Open paths include the final control point. Closed loops wrap back to
        // the first ring, so the first point is not duplicated.
        if (!isLoop())
            out.push_back(points.back());
        return out;
    }

    float kSpline::getLength() const
    {
        std::vector<kVec3> samples = sampleCurveLocal(16);
        if (samples.size() < 2)
            return 0.0f;

        float len = 0.0f;
        for (size_t i = 1; i < samples.size(); ++i)
            len += glm::length(samples[i] - samples[i - 1]);
        if (isLoop())
            len += glm::length(samples.front() - samples.back());
        return len;
    }

    float kSpline::findClosestT(const kVec3 &localPoint, int samples) const
    {
        if (points.size() < 2)
            return 0.0f;

        samples = std::max(8, samples);
        const bool loop = isLoop();

        float bestT = 0.0f;
        float bestDistSq = 3.4e38f;
        for (int i = 0; i < samples; ++i)
        {
            // For a loop the sample range is [0, 1) (1 wraps to 0); for an open
            // path it is [0, 1] so the last point is included.
            const float t = loop ? ((float)i / (float)samples)
                                 : ((float)i / (float)(samples - 1));
            const kVec3 p = evaluateLocal(t);
            const kVec3 d = p - localPoint;
            const float distSq = glm::dot(d, d);
            if (distSq < bestDistSq)
            {
                bestDistSq = distSq;
                bestT = t;
            }
        }
        return bestT;
    }

    kVec3 kSpline::getWorldPositionAt(float t)
    {
        calculateModelMatrix();
        const kMat4 world = getModelMatrixWorld();
        return kVec3(world * kVec4(evaluateLocal(t), 1.0f));
    }

    kVec3 kSpline::getWorldTangentAt(float t)
    {
        calculateModelMatrix();
        const kMat4 world = getModelMatrixWorld();
        // Transform the local tangent as a direction (w = 0) so translation is
        // not applied.
        kVec3 tangent = kVec3(world * kVec4(evaluateTangentLocal(t), 0.0f));
        const float len = glm::length(tangent);
        if (len < 1e-6f)
            return kVec3(0.0f, 0.0f, 1.0f);
        return tangent / len;
    }

    // -----------------------------------------------------------------------
    // Optional polygon (tube) geometry
    // -----------------------------------------------------------------------

    void kSpline::destroyGeneratedMesh()
    {
        if (generatedMesh != nullptr)
        {
            generatedMesh->detachFromParent();
            delete generatedMesh;
            generatedMesh = nullptr;
        }
    }

    void kSpline::syncGeneratedMaterial()
    {
        if (generatedMesh != nullptr)
            generatedMesh->setMaterial(getMaterial(), /*setChildren*/ false);
    }

    void kSpline::rebuildMesh()
    {
        destroyGeneratedMesh();
        if (!generatePolygon || points.size() < 2)
            return;

        std::vector<kVec3> centers = sampleCurveLocal(smoothness);
        if (centers.size() < 2)
            return;

        const bool loop = isLoop();
        const int ringCount = (int)centers.size();

        // Per-ring tangent (finite difference over the sampled centres).
        std::vector<kVec3> tangents((size_t)ringCount);
        for (int i = 0; i < ringCount; ++i)
        {
            int prev = loop ? (i - 1 + ringCount) % ringCount : std::max(i - 1, 0);
            int next = loop ? (i + 1) % ringCount : std::min(i + 1, ringCount - 1);
            kVec3 tangent = centers[(size_t)next] - centers[(size_t)prev];
            float len = glm::length(tangent);
            if (len < 1e-6f && next != i)
            {
                tangent = centers[(size_t)next] - centers[(size_t)i];
                len = glm::length(tangent);
            }
            if (len < 1e-6f && prev != i)
            {
                tangent = centers[(size_t)i] - centers[(size_t)prev];
                len = glm::length(tangent);
            }
            tangents[(size_t)i] = (len > 1e-6f) ? (tangent / len) : kVec3(0.0f, 0.0f, 1.0f);
        }

        // Cumulative arc length drives the U coordinate so a material maps
        // evenly along the tube.
        std::vector<float> cumulative((size_t)ringCount, 0.0f);
        for (int i = 1; i < ringCount; ++i)
            cumulative[(size_t)i] = cumulative[(size_t)i - 1] +
                                    glm::length(centers[(size_t)i] - centers[(size_t)i - 1]);
        float totalLength = cumulative.back();
        if (loop)
            totalLength += glm::length(centers.front() - centers.back());
        if (totalLength < 1e-6f)
            totalLength = 1.0f;

        const float radius = std::max(0.0005f, thickness * 0.5f);

        kMesh *mesh = new kMesh();
        mesh->setName("_SplineMesh_");
        mesh->setPrimitiveType("spline");
        mesh->setActive(true);
        mesh->setStatic(false);
        mesh->setVisible(true);

        // Parallel-transport (rotation-minimising) frame along the curve.
        // The per-ring frames are kept so the end caps can reuse the exact
        // same cross-section orientation as the last side rings.
        std::vector<kVec3> ringNormals((size_t)ringCount);
        std::vector<kVec3> ringBinormals((size_t)ringCount);
        kVec3 prevNormal(0.0f);
        for (int i = 0; i < ringCount; ++i)
        {
            const kVec3 &t = tangents[(size_t)i];

            kVec3 normal;
            if (i == 0)
            {
                const kVec3 up = (std::abs(t.y) < 0.99f) ? kVec3(0.0f, 1.0f, 0.0f)
                                                         : kVec3(1.0f, 0.0f, 0.0f);
                normal = up - t * glm::dot(up, t);
            }
            else
            {
                normal = prevNormal - t * glm::dot(prevNormal, t);
            }
            float nLen = glm::length(normal);
            if (nLen < 1e-6f)
            {
                const kVec3 up = (std::abs(t.y) < 0.99f) ? kVec3(0.0f, 1.0f, 0.0f)
                                                         : kVec3(1.0f, 0.0f, 0.0f);
                normal = up - t * glm::dot(up, t);
                nLen = glm::length(normal);
                if (nLen < 1e-6f)
                    normal = kVec3(1.0f, 0.0f, 0.0f);
                else
                    normal /= nLen;
            }
            else
            {
                normal /= nLen;
            }
            prevNormal = normal;
            const kVec3 binormal = glm::normalize(glm::cross(t, normal));
            ringNormals[(size_t)i] = normal;
            ringBinormals[(size_t)i] = binormal;

            const float u = cumulative[(size_t)i] / totalLength;
            const kVec3 &center = centers[(size_t)i];

            for (int j = 0; j <= kTubeSides; ++j)
            {
                const float angle = 2.0f * kSplinePi * (float)j / (float)kTubeSides;
                const kVec3 dir = normal * std::cos(angle) + binormal * std::sin(angle);
                mesh->addVertex(center + dir * radius);
                mesh->addNormal(dir);
                mesh->addUV(kVec2(u, (float)j / (float)kTubeSides));
            }
        }

        // Connect consecutive rings. A closed loop connects the last ring back
        // to the first; an open path stops at the last ring.
        const int connections = loop ? ringCount : ringCount - 1;
        const int stride = kTubeSides + 1;
        for (int i = 0; i < connections; ++i)
        {
            const int next = (i + 1) % ringCount;
            for (int j = 0; j < kTubeSides; ++j)
            {
                const uint32_t a = (uint32_t)(i * stride + j);
                const uint32_t b = a + 1;
                const uint32_t c = (uint32_t)(next * stride + j);
                const uint32_t d = c + 1;
                // Outward-facing winding (see the frame derivation in the header
                // comments): (a, b, c) and (b, d, c).
                mesh->addIndex(a); mesh->addIndex(b); mesh->addIndex(c);
                mesh->addIndex(b); mesh->addIndex(d); mesh->addIndex(c);
            }
        }

        // End caps for open paths so the tube is not hollow.
        if (!loop)
        {
            auto addCap = [&](int ringIndex, bool startCap)
            {
                const kVec3 &center = centers[(size_t)ringIndex];
                const kVec3 &t = tangents[(size_t)ringIndex];
                const kVec3 capNormal = startCap ? -t : t;

                // Reuse the side ring's frame so the cap boundary matches the
                // tube's first/last ring exactly.
                const kVec3 normal = ringNormals[(size_t)ringIndex];
                const kVec3 binormal = ringBinormals[(size_t)ringIndex];

                const uint32_t centerIdx = (uint32_t)mesh->getVertexCount();
                mesh->addVertex(center);
                mesh->addNormal(capNormal);
                mesh->addUV(kVec2(0.5f, 0.5f));

                const uint32_t ringStart = (uint32_t)mesh->getVertexCount();
                for (int j = 0; j < kTubeSides; ++j)
                {
                    const float angle = 2.0f * kSplinePi * (float)j / (float)kTubeSides;
                    const kVec3 dir = normal * std::cos(angle) + binormal * std::sin(angle);
                    mesh->addVertex(center + dir * radius);
                    mesh->addNormal(capNormal);
                    mesh->addUV(kVec2(0.5f + std::cos(angle) * 0.5f,
                                      0.5f + std::sin(angle) * 0.5f));
                }

                for (int j = 0; j < kTubeSides; ++j)
                {
                    const uint32_t a = ringStart + (uint32_t)j;
                    const uint32_t b = ringStart + (uint32_t)((j + 1) % kTubeSides);
                    if (startCap)
                    {
                        mesh->addIndex(centerIdx); mesh->addIndex(b); mesh->addIndex(a);
                    }
                    else
                    {
                        mesh->addIndex(centerIdx); mesh->addIndex(a); mesh->addIndex(b);
                    }
                }
            };

            addCap(0, true);
            addCap(ringCount - 1, false);
        }

        mesh->generateTangents();
        mesh->generateVbo();
        mesh->setLoaded(true);
        mesh->setMaterial(getMaterial(), /*setChildren*/ false);

        generatedMesh = mesh;
        generatedMesh->setParent(this);
    }

    // -----------------------------------------------------------------------
    // Editor visualization
    // -----------------------------------------------------------------------

    void kSpline::appendDebugLines(std::vector<kVec3> &out, int samplesPerSpan)
    {
        calculateModelMatrix();
        const kMat4 world = getModelMatrixWorld();

        std::vector<kVec3> samples = sampleCurveLocal(samplesPerSpan);
        if (samples.size() < 2)
            return;

        const bool loop = isLoop();
        const size_t count = samples.size();
        const size_t segCount = loop ? count : count - 1;
        out.reserve(out.size() + segCount * 2);
        for (size_t i = 0; i < segCount; ++i)
        {
            const kVec3 a = kVec3(world * kVec4(samples[i], 1.0f));
            const kVec3 b = kVec3(world * kVec4(samples[(i + 1) % count], 1.0f));
            out.push_back(a);
            out.push_back(b);
        }
    }

    // -----------------------------------------------------------------------
    // Serialization
    // -----------------------------------------------------------------------

    json kSpline::serialize()
    {
        json data = kObject::serialize();
        data["type"] = "spline";

        json pointsData = json::array();
        for (const kVec3 &p : points)
        {
            pointsData.push_back({
                {"x", p.x},
                {"y", p.y},
                {"z", p.z},
            });
        }

        data["spline"] = {
            {"points", pointsData},
            {"closed", closedLoop},
            {"generate_polygon", generatePolygon},
            {"thickness", thickness},
            {"smoothness", smoothness},
        };
        return data;
    }
}
