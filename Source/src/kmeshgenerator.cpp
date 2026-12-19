#include "kmeshgenerator.h"
#include <cmath>

namespace kemena
{
    static constexpr float K_PI = 3.14159265358979323846f;

    // Map a local [0,1]² UV into an atlas chart rectangle. Used to author the
    // second (lightmap) UV channel with non-overlapping, gutter-padded charts.
    static inline kVec2 atlasUV(const kVec2 &local, float x0, float y0, float x1, float y1)
    {
        return kVec2(x0 + local.x * (x1 - x0), y0 + local.y * (y1 - y0));
    }

    // -----------------------------------------------------------------------
    // Plane  —  1×1 quad in XZ, normal = +Y
    // -----------------------------------------------------------------------
    kMesh *kMeshGenerator::generatePlane(float size)
    {
        kMesh *mesh = new kMesh();
        mesh->setPrimitiveType("plane");
        float h = size * 0.5f;

        //  v2 ---- v3
        //  |  \     |
        //  |    \   |
        //  v0 ---- v1
        mesh->addVertex(kVec3(-h, 0.0f, -h));
        mesh->addVertex(kVec3( h, 0.0f, -h));
        mesh->addVertex(kVec3(-h, 0.0f,  h));
        mesh->addVertex(kVec3( h, 0.0f,  h));

        for (int i = 0; i < 4; i++)
            mesh->addNormal(kVec3(0.0f, 1.0f, 0.0f));

        static const kVec2 planeUVs[4] = {
            kVec2(0.0f, 0.0f), kVec2(1.0f, 0.0f),
            kVec2(0.0f, 1.0f), kVec2(1.0f, 1.0f)
        };
        for (int i = 0; i < 4; i++)
        {
            mesh->addUV(planeUVs[i]);
            // Single-quad chart: inset slightly so lightmap filtering can't
            // bleed across the atlas border.
            mesh->addLightmapUV(atlasUV(planeUVs[i], 0.02f, 0.02f, 0.98f, 0.98f));
        }

        mesh->addIndex(0); mesh->addIndex(2); mesh->addIndex(1);
        mesh->addIndex(1); mesh->addIndex(2); mesh->addIndex(3);

        mesh->generateTangents();
        mesh->generateVbo();
        mesh->setLoaded(true);
        return mesh;
    }

    // -----------------------------------------------------------------------
    // Cube  —  axis-aligned unit cube, 24 hard-normal vertices, 36 indices
    // -----------------------------------------------------------------------
    kMesh *kMeshGenerator::generateCube(float size)
    {
        kMesh *mesh = new kMesh();
        mesh->setPrimitiveType("cube");
        float h = size * 0.5f;

        struct Face { kVec3 n, r, u; };
        static const Face faces[6] = {
            { kVec3( 0, 0, 1), kVec3( 1, 0, 0), kVec3(0, 1, 0) }, // +Z front
            { kVec3( 0, 0,-1), kVec3(-1, 0, 0), kVec3(0, 1, 0) }, // -Z back
            { kVec3(-1, 0, 0), kVec3( 0, 0, 1), kVec3(0, 1, 0) }, // -X left
            { kVec3( 1, 0, 0), kVec3( 0, 0,-1), kVec3(0, 1, 0) }, // +X right
            { kVec3( 0, 1, 0), kVec3( 1, 0, 0), kVec3(0, 0,-1) }, // +Y top
            { kVec3( 0,-1, 0), kVec3( 1, 0, 0), kVec3(0, 0, 1) }, // -Y bottom
        };
        static const kVec2 uvs[4] = {
            kVec2(0,0), kVec2(1,0), kVec2(0,1), kVec2(1,1)
        };

        for (int f = 0; f < 6; f++)
        {
            kVec3 c = faces[f].n * h;
            mesh->addVertex(c - faces[f].r * h - faces[f].u * h);
            mesh->addVertex(c + faces[f].r * h - faces[f].u * h);
            mesh->addVertex(c - faces[f].r * h + faces[f].u * h);
            mesh->addVertex(c + faces[f].r * h + faces[f].u * h);

            for (int i = 0; i < 4; i++) mesh->addNormal(faces[f].n);
            for (int i = 0; i < 4; i++) mesh->addUV(uvs[i]);

            // Lightmap UV2: 3×2 atlas, one chart per cube face with gutters.
            const int   col   = f % 3;
            const int   row   = f / 3;
            const float pad   = 0.02f;
            const float cellW = 1.0f / 3.0f;
            const float cellH = 1.0f / 2.0f;
            const float x0    = col * cellW + pad;
            const float x1    = (col + 1) * cellW - pad;
            const float y0    = row * cellH + pad;
            const float y1    = (row + 1) * cellH - pad;
            for (int i = 0; i < 4; i++)
                mesh->addLightmapUV(atlasUV(uvs[i], x0, y0, x1, y1));

            uint32_t b = (uint32_t)(f * 4);
            mesh->addIndex(b+0); mesh->addIndex(b+1); mesh->addIndex(b+2);
            mesh->addIndex(b+1); mesh->addIndex(b+3); mesh->addIndex(b+2);
        }

        mesh->generateTangents();
        mesh->generateVbo();
        mesh->setLoaded(true);
        return mesh;
    }

    // -----------------------------------------------------------------------
    // Sphere  —  UV sphere
    // -----------------------------------------------------------------------
    kMesh *kMeshGenerator::generateSphere(float radius, int stacks, int slices)
    {
        kMesh *mesh = new kMesh();
        mesh->setPrimitiveType("sphere");

        for (int s = 0; s <= stacks; s++)
        {
            float phi = K_PI * s / stacks;
            float y   = std::cos(phi);
            float r   = std::sin(phi);

            for (int l = 0; l <= slices; l++)
            {
                float theta = 2.0f * K_PI * l / slices;
                float nx = r * std::cos(theta);
                float ny = y;
                float nz = r * std::sin(theta);

                mesh->addVertex(kVec3(nx * radius, ny * radius, nz * radius));
                mesh->addNormal(kVec3(nx, ny, nz));
                const kVec2 uv((float)l / slices, (float)s / stacks);
                mesh->addUV(uv);
                // Lat-long chart is already non-overlapping (the seam column is
                // duplicated); reuse it as the lightmap chart with an inset.
                mesh->addLightmapUV(atlasUV(uv, 0.02f, 0.02f, 0.98f, 0.98f));
            }
        }

        for (int s = 0; s < stacks; s++)
        {
            for (int l = 0; l < slices; l++)
            {
                uint32_t a = (uint32_t)(s * (slices+1) + l);
                uint32_t b = a + 1;
                uint32_t c = (uint32_t)((s+1) * (slices+1) + l);
                uint32_t d = c + 1;

                mesh->addIndex(a); mesh->addIndex(b); mesh->addIndex(c);
                mesh->addIndex(b); mesh->addIndex(d); mesh->addIndex(c);
            }
        }

        mesh->generateTangents();
        mesh->generateVbo();
        mesh->setLoaded(true);
        return mesh;
    }

    // -----------------------------------------------------------------------
    // Cylinder  —  side strip + top/bottom caps
    // -----------------------------------------------------------------------
    kMesh *kMeshGenerator::generateCylinder(float radius, float height, int slices)
    {
        kMesh *mesh = new kMesh();
        mesh->setPrimitiveType("cylinder");
        float halfH = height * 0.5f;

        // Side: pairs (bottom, top) per slice column
        for (int i = 0; i <= slices; i++)
        {
            float theta = 2.0f * K_PI * i / slices;
            float nx = std::cos(theta);
            float nz = std::sin(theta);
            float u  = (float)i / slices;

            mesh->addVertex(kVec3(nx * radius, -halfH, nz * radius));
            mesh->addNormal(kVec3(nx, 0.0f, nz));
            mesh->addUV(kVec2(u, 0.0f));
            // Lightmap UV2: side strip occupies the left portion of the atlas.
            mesh->addLightmapUV(atlasUV(kVec2(u, 0.0f), 0.02f, 0.02f, 0.46f, 0.98f));

            mesh->addVertex(kVec3(nx * radius, halfH, nz * radius));
            mesh->addNormal(kVec3(nx, 0.0f, nz));
            mesh->addUV(kVec2(u, 1.0f));
            mesh->addLightmapUV(atlasUV(kVec2(u, 1.0f), 0.02f, 0.02f, 0.46f, 0.98f));
        }
        for (int i = 0; i < slices; i++)
        {
            uint32_t b0 = (uint32_t)(i * 2);
            uint32_t t0 = b0 + 1;
            uint32_t b1 = b0 + 2;
            uint32_t t1 = b0 + 3;
            mesh->addIndex(b0); mesh->addIndex(t0); mesh->addIndex(b1);
            mesh->addIndex(t0); mesh->addIndex(t1); mesh->addIndex(b1);
        }

        // Cap helper: adds center + rim verts and fan indices
        auto addCap = [&](float y, float normalY, bool flipWinding,
                          float lmX0, float lmY0, float lmX1, float lmY1)
        {
            uint32_t centerIdx = (uint32_t)mesh->getVertexCount();
            mesh->addVertex(kVec3(0.0f, y, 0.0f));
            mesh->addNormal(kVec3(0.0f, normalY, 0.0f));
            mesh->addUV(kVec2(0.5f, 0.5f));
            // Lightmap UV2: each cap gets its own square chart on the right.
            mesh->addLightmapUV(atlasUV(kVec2(0.5f, 0.5f), lmX0, lmY0, lmX1, lmY1));

            for (int i = 0; i <= slices; i++)
            {
                float theta = 2.0f * K_PI * i / slices;
                float cx = std::cos(theta);
                float cz = std::sin(theta);
                mesh->addVertex(kVec3(cx * radius, y, cz * radius));
                mesh->addNormal(kVec3(0.0f, normalY, 0.0f));
                const kVec2 capUV(cx * 0.5f + 0.5f, cz * 0.5f + 0.5f);
                mesh->addUV(capUV);
                mesh->addLightmapUV(atlasUV(capUV, lmX0, lmY0, lmX1, lmY1));
            }

            for (int i = 0; i < slices; i++)
            {
                uint32_t a = centerIdx + 1 + (uint32_t)i;
                uint32_t b = a + 1;
                if (flipWinding) { mesh->addIndex(centerIdx); mesh->addIndex(b); mesh->addIndex(a); }
                else             { mesh->addIndex(centerIdx); mesh->addIndex(a); mesh->addIndex(b); }
            }
        };

        // Lightmap UV2 atlas: side strip on the left, two cap squares stacked
        // on the right (bottom cap lower, top cap upper) — no overlaps.
        addCap(-halfH, -1.0f, false, 0.50f, 0.02f, 0.96f, 0.48f); // bottom — (center,a,b) cross product → -Y ✓
        addCap( halfH,  1.0f, true,  0.50f, 0.52f, 0.96f, 0.98f); // top   — needs flip for (center,b,a) → +Y ✓

        mesh->generateTangents();
        mesh->generateVbo();
        mesh->setLoaded(true);
        return mesh;
    }

    // -----------------------------------------------------------------------
    // Capsule  —  hemisphere rings separated by a cylinder wall
    //
    // Ring layout (top → bottom):
    //   0 .. hemiStacks        : top hemisphere  (phi 0 → π/2, offset +halfH)
    //   hemiStacks+1 .. 2*hemiStacks+1 : bottom hemisphere (phi π/2 → π, offset -halfH)
    //
    // The quads between ring[hemiStacks] and ring[hemiStacks+1] form the
    // cylinder wall.  Total cylinder length = height.
    // -----------------------------------------------------------------------
    kMesh *kMeshGenerator::generateCapsule(float radius, float height,
                                           int slices, int hemiStacks)
    {
        kMesh *mesh = new kMesh();
        mesh->setPrimitiveType("capsule");
        float halfH = height * 0.5f;

        int totalRings = 2 * hemiStacks + 2; // two equator rings (top + bottom)

        for (int s = 0; s < totalRings; s++)
        {
            float phi, yOffset;
            if (s <= hemiStacks)
            {
                phi     = (K_PI * 0.5f) * s / hemiStacks; // 0 → π/2
                yOffset = halfH;
            }
            else
            {
                int bs  = s - hemiStacks - 1;              // 0 → hemiStacks
                phi     = (K_PI * 0.5f) + (K_PI * 0.5f) * bs / hemiStacks; // π/2 → π
                yOffset = -halfH;
            }

            float sinPhi = std::sin(phi);
            float cosPhi = std::cos(phi);

            for (int l = 0; l <= slices; l++)
            {
                float theta = 2.0f * K_PI * l / slices;
                float nx = sinPhi * std::cos(theta);
                float ny = cosPhi;
                float nz = sinPhi * std::sin(theta);

                mesh->addVertex(kVec3(nx * radius, yOffset + ny * radius, nz * radius));
                mesh->addNormal(kVec3(nx, ny, nz));
                const kVec2 uv((float)l / slices, (float)s / (totalRings - 1));
                mesh->addUV(uv);
                // Lat-long chart (seam column duplicated) reused as lightmap UV2.
                mesh->addLightmapUV(atlasUV(uv, 0.02f, 0.02f, 0.98f, 0.98f));
            }
        }

        for (int s = 0; s < totalRings - 1; s++)
        {
            for (int l = 0; l < slices; l++)
            {
                uint32_t a = (uint32_t)(s * (slices+1) + l);
                uint32_t b = a + 1;
                uint32_t c = (uint32_t)((s+1) * (slices+1) + l);
                uint32_t d = c + 1;

                mesh->addIndex(a); mesh->addIndex(b); mesh->addIndex(c);
                mesh->addIndex(b); mesh->addIndex(d); mesh->addIndex(c);
            }
        }

        mesh->generateTangents();
        mesh->generateVbo();
        mesh->setLoaded(true);
        return mesh;
    }
}
