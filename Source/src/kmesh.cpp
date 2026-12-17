#include "kmesh.h"
#include "ktexture2d.h"

#include <algorithm>

namespace kemena
{
    kMesh::kMesh(kObject *parentNode)
    {
        if (parentNode != nullptr)
            setParent(parentNode);
        setType(kNodeType::NODE_TYPE_MESH);

        calculateNormalMatrix();
    }

    kMesh::~kMesh()
    {
        if (lightmapTexture)
        {
            delete lightmapTexture;
            lightmapTexture = nullptr;
        }

        kDriver *driver = kDriver::getCurrent();
        if (driver == nullptr)
            return;

        if (vao)
            driver->deleteVertexArray(vao);
        if (indicesEbo)
            driver->deleteBuffer(indicesEbo);
        if (vertexBuffer)
            driver->deleteBuffer(vertexBuffer);
        if (vertexColorBuffer)
            driver->deleteBuffer(vertexColorBuffer);
        if (uvBuffer)
            driver->deleteBuffer(uvBuffer);
        if (lightmapUvBuffer)
            driver->deleteBuffer(lightmapUvBuffer);
        if (normalBuffer)
            driver->deleteBuffer(normalBuffer);
        if (tangentBuffer)
            driver->deleteBuffer(tangentBuffer);
        if (bitangentBuffer)
            driver->deleteBuffer(bitangentBuffer);
        if (boneIDBuffer)
            driver->deleteBuffer(boneIDBuffer);
        if (weightBuffer)
            driver->deleteBuffer(weightBuffer);
        if (instanceMatrixBuffer)
            driver->deleteBuffer(instanceMatrixBuffer);

        for (uint32_t b : morphPositionBuffers)
            if (b)
                driver->deleteBuffer(b);
        for (uint32_t b : morphNormalBuffers)
            if (b)
                driver->deleteBuffer(b);
    }

    void kMesh::setLoaded(bool newLoaded)
    {
        loaded = newLoaded;
    }

    bool kMesh::getLoaded()
    {
        return loaded;
    }

    void kMesh::setFileName(kString newFileName)
    {
        fileName = newFileName;
    }

    kString kMesh::getFileName()
    {
        return fileName;
    }

    void kMesh::setRefName(kString newRefName)
    {
        refName = newRefName;
    }

    kString kMesh::getRefName()
    {
        return refName;
    }

    void kMesh::setPrimitiveType(kString type)
    {
        primitiveType = type;
    }

    kString kMesh::getPrimitiveType() const
    {
        return primitiveType;
    }

    void kMesh::setPosition(kVec3 newPosition)
    {
        kObject::setPosition(newPosition);
        calculateNormalMatrix();
    }

    void kMesh::setRotation(kQuat newRotation)
    {
        kObject::setRotation(newRotation);
        calculateNormalMatrix();
    }

    void kMesh::setScale(kVec3 newScale)
    {
        kObject::setScale(newScale);
        calculateNormalMatrix();
    }

    void kMesh::setPositionForced(kVec3 newPosition)
    {
        kObject::setPositionForced(newPosition);
        calculateNormalMatrix();
    }

    void kMesh::setRotationForced(kQuat newRotation)
    {
        kObject::setRotationForced(newRotation);
        calculateNormalMatrix();
    }

    void kMesh::setScaleForced(kVec3 newScale)
    {
        kObject::setScaleForced(newScale);
        calculateNormalMatrix();
    }

    void kMesh::reserveBoneData(size_t vertexCount)
    {
        // Reserve space for bone IDs and weights
        boneIDs.reserve(vertexCount);
        weights.reserve(vertexCount);
    }

    void kMesh::reserveSpace(size_t vertexCount)
    {
        // Reserve space for vertices, normals, and UVs
        vertices.reserve(vertexCount);
        normals.reserve(vertexCount);
        uvs.reserve(vertexCount);
        lightmapUVs.reserve(vertexCount);

        // Reserve space for bone IDs and weights
        boneIDs.reserve(vertexCount);
        weights.reserve(vertexCount);

        // Reserve space for indices (if needed)
        indices.reserve(vertexCount * 3); // Assuming 3 indices per face (triangles)
    }

    void kMesh::setBoneInfoMap(std::map<kString, kBoneInfo> newBoneInfoMap)
    {
        boneInfoMap = newBoneInfoMap;
    }

    std::map<kString, kBoneInfo> &kMesh::getBoneInfoMap()
    {
        return boneInfoMap;
    }

    int &kMesh::getBoneCount()
    {
        return boneCount;
    }

    void kMesh::setBoneCount(int newBoneCount)
    {
        boneCount = newBoneCount;
    }

    void kMesh::addIndex(uint32_t index)
    {
        indices.push_back(index);
    }

    std::vector<uint32_t> kMesh::getIndices()
    {
        return indices;
    }

    void kMesh::addVertex(kVec3 vertex)
    {
        vertices.push_back(vertex);
    }

    std::vector<kVec3> kMesh::getVertices()
    {
        return vertices;
    }

    std::vector<kVec3> &kMesh::getVerticesRef()
    {
        return vertices;
    }

    void kMesh::addUV(kVec2 uv)
    {
        uvs.push_back(uv);
    }

    std::vector<kVec2> kMesh::getUVs()
    {
        return uvs;
    }

    void kMesh::addLightmapUV(kVec2 uv)
    {
        lightmapUVs.push_back(uv);
    }

    std::vector<kVec2> kMesh::getLightmapUVs()
    {
        return lightmapUVs;
    }

    std::vector<kVec2> &kMesh::getLightmapUVsRef()
    {
        return lightmapUVs;
    }

    void kMesh::setLightmapTexture(kTexture2D *texture)
    {
        if (lightmapTexture == texture)
            return;
        delete lightmapTexture;
        lightmapTexture = texture;
    }

    void kMesh::clearLightmap()
    {
        delete lightmapTexture;
        lightmapTexture = nullptr;
        lightmapFile.clear();
        lightmapScale = 1.0f;
        lightmapUVScale = kVec2(1.0f, 1.0f);
        lightmapUVOffset = kVec2(0.0f, 0.0f);
        lightmapUsePrimaryUV = false;
    }

    void kMesh::addVertexColor(kVec3 color)
    {
        vertexColors.push_back(color);
    }

    std::vector<kVec3> kMesh::getVertexColors()
    {
        return vertexColors;
    }

    void kMesh::addNormal(kVec3 normal)
    {
        normals.push_back(normal);
    }

    std::vector<kVec3> kMesh::getNormals()
    {
        return normals;
    }

    std::vector<kVec3> &kMesh::getNormalsRef()
    {
        return normals;
    }

    void kMesh::addTangent(kVec3 tangent)
    {
        tangents.push_back(tangent);
    }

    std::vector<kVec3> kMesh::getTangents()
    {
        return tangents;
    }

    void kMesh::addBitangent(kVec3 bitangent)
    {
        bitangents.push_back(bitangent);
    }

    std::vector<kVec3> kMesh::getBitangents()
    {
        return bitangents;
    }

    void kMesh::addBoneID(const kIvec4 &boneID)
    {
        boneIDs.push_back(boneID);
    }

    void kMesh::setBoneID(size_t vertexIndex, const kIvec4 &boneID)
    {
        if (vertexIndex < boneIDs.size())
        {
            boneIDs[vertexIndex] = boneID;
        }
        else
        {
            throw std::out_of_range("Vertex index out of range in getBoneID.");
        }
    }

    kIvec4 kMesh::getBoneID(size_t vertexIndex)
    {
        if (vertexIndex < boneIDs.size())
        {
            return boneIDs[vertexIndex];
        }
        else
        {
            throw std::out_of_range("Vertex index out of range in getBoneID.");
        }
    }

    std::vector<kIvec4> kMesh::getBoneIDs()
    {
        return boneIDs;
    }

    void kMesh::setBoneIDs(std::vector<kIvec4> newBoneIDs)
    {
        boneIDs = newBoneIDs;
    }

    void kMesh::addWeight(const kVec4 &weight)
    {
        weights.push_back(weight);
    }

    void kMesh::setWeight(size_t vertexIndex, const kVec4 &weight)
    {
        if (vertexIndex < weights.size())
        {
            weights[vertexIndex] = weight;
        }
        else
        {
            throw std::out_of_range("Vertex index out of range in getWeight.");
        }
    }

    kVec4 kMesh::getWeight(size_t vertexIndex)
    {
        if (vertexIndex < weights.size())
        {
            return weights[vertexIndex];
        }
        else
        {
            throw std::out_of_range("Vertex index out of range in getWeight.");
        }
    }

    std::vector<kVec4> kMesh::getWeights()
    {
        return weights;
    }

    void kMesh::setWeights(std::vector<kVec4> newWeights)
    {
        weights = newWeights;
    }

    int kMesh::getVertexCount()
    {
        return vertices.size();
    }

    uint32_t kMesh::getVertexArrayObject()
    {
        return vao;
    }

    uint32_t kMesh::getVertexBuffer()
    {
        return vertexBuffer;
    }

    uint32_t kMesh::getVertexColorBuffer()
    {
        return vertexColorBuffer;
    }

    void kMesh::setNormalMatrix(kMat4 newNormalMatrix)
    {
        normalMatrix = newNormalMatrix;
    }

    kMat4 kMesh::getNormalMatrix()
    {
        return normalMatrix;
    }

    void kMesh::generateTangents()
    {
        if (vertices.empty() || uvs.empty() || indices.empty())
            return;

        tangents.assign(vertices.size(), kVec3(0.0f));
        bitangents.assign(vertices.size(), kVec3(0.0f));

        for (size_t i = 0; i + 2 < indices.size(); i += 3)
        {
            uint32_t i0 = indices[i], i1 = indices[i + 1], i2 = indices[i + 2];
            kVec3 edge1 = vertices[i1] - vertices[i0];
            kVec3 edge2 = vertices[i2] - vertices[i0];
            kVec2 dUV1 = uvs[i1] - uvs[i0];
            kVec2 dUV2 = uvs[i2] - uvs[i0];

            float denom = dUV1.x * dUV2.y - dUV2.x * dUV1.y;
            if (std::abs(denom) < 1e-6f)
                continue;
            float f = 1.0f / denom;

            kVec3 t = f * (dUV2.y * edge1 - dUV1.y * edge2);
            kVec3 b = f * (-dUV2.x * edge1 + dUV1.x * edge2);

            tangents[i0] += t;
            tangents[i1] += t;
            tangents[i2] += t;
            bitangents[i0] += b;
            bitangents[i1] += b;
            bitangents[i2] += b;
        }

        for (size_t i = 0; i < tangents.size(); ++i)
        {
            float tlen = glm::length(tangents[i]);
            float blen = glm::length(bitangents[i]);
            if (tlen > 1e-6f)
                tangents[i] = tangents[i] / tlen;
            if (blen > 1e-6f)
                bitangents[i] = bitangents[i] / blen;
        }
    }

    void kMesh::generateVbo()
    {
        assert(vertices.size() == normals.size());
        assert(vertices.size() == uvs.size());

        // Auto-fill default bone data so non-skinned meshes don't pick up
        // OpenGL's generic attribute defaults (weights[3] = 1.0 would cause
        // a spurious bone-0 transform to be applied).
        if (boneIDs.empty() && !vertices.empty())
            boneIDs.assign(vertices.size(), kIvec4(-1, -1, -1, -1));
        if (weights.empty() && !vertices.empty())
            weights.assign(vertices.size(), kVec4(0.0f, 0.0f, 0.0f, 0.0f));

        assert(vertices.size() == boneIDs.size());
        assert(vertices.size() == weights.size());

        kDriver *driver = kDriver::getCurrent();

        vao = driver->createVertexArray();
        driver->bindVertexArray(vao);

        // Index buffer
        if (!indices.empty())
        {
            indicesEbo = driver->createBuffer();
            driver->uploadIndexBuffer(indicesEbo, indices.data(), indices.size() * sizeof(uint32_t));
        }

        // Vertex position (location 0)
        if (!vertices.empty())
        {
            vertexBuffer = driver->createBuffer();
            driver->uploadVertexBuffer(vertexBuffer, vertices.data(), vertices.size() * sizeof(kVec3));
            driver->setVertexAttribFloat(0, 3, sizeof(kVec3), 0);
        }

        // Vertex color (location 1)
        if (!vertexColors.empty())
        {
            vertexColorBuffer = driver->createBuffer();
            driver->uploadVertexBuffer(vertexColorBuffer, vertexColors.data(), vertexColors.size() * sizeof(kVec3));
            driver->setVertexAttribFloat(1, 3, sizeof(kVec3), 0);
        }

        // UV (location 2)
        if (!uvs.empty())
        {
            uvBuffer = driver->createBuffer();
            driver->uploadVertexBuffer(uvBuffer, uvs.data(), uvs.size() * sizeof(kVec2));
            driver->setVertexAttribFloat(2, 2, sizeof(kVec2), 0);
        }

        // Normals (location 3)
        if (!normals.empty())
        {
            normalBuffer = driver->createBuffer();
            driver->uploadVertexBuffer(normalBuffer, normals.data(), normals.size() * sizeof(kVec3));
            driver->setVertexAttribFloat(3, 3, sizeof(kVec3), 0);
        }

        // Tangents (location 4)
        if (!tangents.empty())
        {
            tangentBuffer = driver->createBuffer();
            driver->uploadVertexBuffer(tangentBuffer, tangents.data(), tangents.size() * sizeof(kVec3));
            driver->setVertexAttribFloat(4, 3, sizeof(kVec3), 0);
        }

        // Bitangents (location 5)
        if (!bitangents.empty())
        {
            bitangentBuffer = driver->createBuffer();
            driver->uploadVertexBuffer(bitangentBuffer, bitangents.data(), bitangents.size() * sizeof(kVec3));
            driver->setVertexAttribFloat(5, 3, sizeof(kVec3), 0);
        }

        // Bone IDs (location 6) — integer attrib
        if (!boneIDs.empty())
        {
            boneIDBuffer = driver->createBuffer();
            driver->uploadVertexBuffer(boneIDBuffer, boneIDs.data(), boneIDs.size() * sizeof(kIvec4));
            driver->setVertexAttribInt(6, 4, sizeof(kIvec4), 0);
        }

        // Weights (location 7)
        if (!weights.empty())
        {
            weightBuffer = driver->createBuffer();
            driver->uploadVertexBuffer(weightBuffer, weights.data(), weights.size() * sizeof(kVec4));
            driver->setVertexAttribFloat(7, 4, sizeof(kVec4), 0);
        }

        // Morph targets. Positions land in locations 8..11 and normal deltas in
        // 12..15 (one stream per target, mirroring the one-buffer-per-attribute
        // layout used above). A target with no normal deltas simply skips its
        // normal stream; the vertex shader treats a missing stream as zeros.
        {
            const size_t morphCount =
                (morphTargets.size() < (size_t)MAX_MORPH_TARGETS)
                    ? morphTargets.size()
                    : (size_t)MAX_MORPH_TARGETS;

            morphPositionBuffers.assign(morphCount, 0);
            morphNormalBuffers.assign(morphCount, 0);

            for (size_t t = 0; t < morphCount; ++t)
            {
                const kMorphTarget &mt = morphTargets[t];

                if (!mt.positionDeltas.empty() &&
                    mt.positionDeltas.size() == vertices.size())
                {
                    uint32_t buf = driver->createBuffer();
                    driver->uploadVertexBuffer(buf, mt.positionDeltas.data(),
                                               mt.positionDeltas.size() * sizeof(kVec3));
                    driver->setVertexAttribFloat(8 + (int)t, 3, sizeof(kVec3), 0);
                    morphPositionBuffers[t] = buf;
                }

                if (!mt.normalDeltas.empty() &&
                    mt.normalDeltas.size() == vertices.size())
                {
                    uint32_t buf = driver->createBuffer();
                    driver->uploadVertexBuffer(buf, mt.normalDeltas.data(),
                                               mt.normalDeltas.size() * sizeof(kVec3));
                    driver->setVertexAttribFloat(12 + (int)t, 3, sizeof(kVec3), 0);
                    morphNormalBuffers[t] = buf;
                }
            }
        }

        // Second (lightmap) UVs. Location 12 is used because instancing occupies
        // 8..11 in the lit mesh shaders. (The engine's main lit shaders do not
        // currently consume the morph-target streams at 8..15; lightmapped
        // static meshes are not morph targets.) Upload the stream last so it
        // wins if a mesh happens to have both.
        if (!lightmapUVs.empty() && lightmapUVs.size() == vertices.size())
        {
            lightmapUvBuffer = driver->createBuffer();
            driver->uploadVertexBuffer(lightmapUvBuffer, lightmapUVs.data(),
                                       lightmapUVs.size() * sizeof(kVec2));
            driver->setVertexAttribFloat(12, 2, sizeof(kVec2), 0);
        }

        driver->unbindVertexArray();

        computeLocalAABB();
        calculateModelMatrix();
        calculateNormalMatrix();
    }

    void kMesh::computeLocalAABB()
    {
        localAABB = kAABB(); // reset to invalid state
        for (const kVec3 &v : vertices)
            localAABB.expandBy(v);
    }

    kAABB kMesh::getLocalAABB() const
    {
        return localAABB;
    }

    kAABB kMesh::getWorldAABB()
    {
        if (!localAABB.isValid())
            return kAABB(getPosition(), getPosition());

        kMat4 world = getModelMatrixWorld();

        // Transform all 8 corners and compute enclosing AABB
        kVec3 corners[8] = {
            {localAABB.min.x, localAABB.min.y, localAABB.min.z},
            {localAABB.max.x, localAABB.min.y, localAABB.min.z},
            {localAABB.min.x, localAABB.max.y, localAABB.min.z},
            {localAABB.max.x, localAABB.max.y, localAABB.min.z},
            {localAABB.min.x, localAABB.min.y, localAABB.max.z},
            {localAABB.max.x, localAABB.min.y, localAABB.max.z},
            {localAABB.min.x, localAABB.max.y, localAABB.max.z},
            {localAABB.max.x, localAABB.max.y, localAABB.max.z},
        };

        kAABB result;
        for (const kVec3 &c : corners)
            result.expandBy(kVec3(world * kVec4(c, 1.0f)));
        return result;
    }

    void kMesh::updatePositions()
    {
        if (vertexBuffer == 0 || vertices.empty())
            return;
        kDriver::getCurrent()->updateBufferSubData(
            vertexBuffer, vertices.data(), vertices.size() * sizeof(kVec3), 0);
    }

    void kMesh::updateNormals()
    {
        if (normalBuffer == 0 || normals.empty())
            return;
        kDriver::getCurrent()->updateBufferSubData(
            normalBuffer, normals.data(), normals.size() * sizeof(kVec3), 0);
    }

    void kMesh::updateTangents()
    {
        generateTangents();
        if (tangentBuffer != 0 && !tangents.empty())
            kDriver::getCurrent()->updateBufferSubData(
                tangentBuffer, tangents.data(), tangents.size() * sizeof(kVec3), 0);
        if (bitangentBuffer != 0 && !bitangents.empty())
            kDriver::getCurrent()->updateBufferSubData(
                bitangentBuffer, bitangents.data(), bitangents.size() * sizeof(kVec3), 0);
    }

    void kMesh::calculateNormalMatrix()
    {
        setNormalMatrix(glm::transpose(glm::inverse(getModelMatrixWorld())));
    }

    void kMesh::draw()
    {
        if (vao == 0 || indices.empty())
            return;

        kDriver::getCurrent()->drawIndexed(vao, (int)indices.size());
    }

    void kMesh::setHardwareInstanced(bool enabled, const kString &key)
    {
        hwInstanced = enabled;
        instanceKey = enabled ? key : kString();
    }

    void kMesh::drawInstanced(const std::vector<kMat4> &instanceMatrices)
    {
        if (vao == 0 || indices.empty() || instanceMatrices.empty())
            return;

        kDriver *driver = kDriver::getCurrent();
        if (driver == nullptr)
            return;

        // D3D11 consumes row-major matrices while GLM stores column-major, so
        // the per-instance stream must be transposed for the D3D backend.
        const kMat4 *uploadData = instanceMatrices.data();
        std::vector<kMat4> transposed;
        if (driver->usesRowMajorMatrixAttributes())
        {
            transposed.resize(instanceMatrices.size());
            for (size_t i = 0; i < instanceMatrices.size(); ++i)
                transposed[i] = glm::transpose(instanceMatrices[i]);
            uploadData = transposed.data();
        }

        const size_t bytes = instanceMatrices.size() * sizeof(kMat4);
        if (instanceMatrixBuffer == 0)
            instanceMatrixBuffer = driver->createBuffer();

        if (bytes > instanceMatrixCapacity)
        {
            driver->uploadVertexBuffer(instanceMatrixBuffer, uploadData, bytes);
            instanceMatrixCapacity = bytes;
        }
        else
        {
            driver->updateBufferSubData(instanceMatrixBuffer, uploadData, bytes, 0);
        }

        // Locations 8..11 hold the four columns of the per-instance model matrix.
        // They must stay inside 0..15: OpenGL only guarantees 16 vertex attribute
        // slots, and enabling location 16+ is invalid on drivers that report 16 —
        // which silently turned every instance matrix into the generic default and
        // made all hardware-instanced meshes (e.g. prefab characters) disappear.
        driver->bindVertexArray(vao);
        for (int row = 0; row < 4; ++row)
        {
            const int location = 8 + row;
            driver->setVertexAttribFloat(location, 4, sizeof(kMat4),
                                         (size_t)row * sizeof(float) * 4);
            driver->setVertexAttribDivisor(location, 1);
        }
        driver->unbindVertexArray();

        driver->drawIndexedInstanced(vao, (int)indices.size(),
                                     (int)instanceMatrices.size());
    }

    json kMesh::serialize()
    {
        // Delegate to the base so transform, children, scripts (full format),
        // physics, character controller and navigation components are all
        // emitted consistently, then add mesh-specific fields on top.
        json data = kObject::serialize();
        // Use type override (e.g. "terrain") if set, otherwise default "mesh"
        data["type"] = m_serializeType.empty() ? "mesh" : m_serializeType;
        data["visible"] = getVisible();
        data["static"] = getStatic();
        // Referenced assets are resolved by UUID relative to the project
        // (Library/ImportedAssets/<uuid>.glb), so never serialize the absolute
        // machine-specific path for them — it breaks the world file when the
        // project is cloned to another computer. Only keep file_name for raw,
        // non-referenced mesh files.
        if (getRefName().empty())
            data["file_name"] = getFileName();
        else
            data["file_name"] = "";
        data["reference"] = getRefName();
        data["cast_shadow"] = getCastShadow();
        data["receive_shadow"] = getReceiveShadow();
        if (hwInstanced)
        {
            data["hardware_instanced"] = true;
            data["instance_key"] = instanceKey;
        }
        if (!primitiveType.empty())
            data["primitive"] = primitiveType;
        if (!lightmapFile.empty())
        {
            data["lightmap_file"] = lightmapFile;
            data["lightmap_scale"] = lightmapScale;
            data["lightmap_uv_scale"] = {lightmapUVScale.x, lightmapUVScale.y};
            data["lightmap_uv_offset"] = {lightmapUVOffset.x, lightmapUVOffset.y};
            data["lightmap_use_primary_uv"] = lightmapUsePrimaryUV;
        }
        // Terrain tiles embed their metadata so loadObjectFromJson can
        // recreate the kTerrain object with the correct grid/data references.
        if (m_serializeType == "terrain")
        {
            const kString terrainBase = getUuid().empty()
                ? ("terrain_" + std::to_string(m_terrainGridX) + "_" + std::to_string(m_terrainGridZ))
                : getUuid();
            data["gridX"] = m_terrainGridX;
            data["gridZ"] = m_terrainGridZ;
            data["worldSize"] = m_terrainWorldSize;
            data["heightRes"] = m_terrainHeightRes;
            data["heightFile"] = m_terrainHeightFile.empty() ? (terrainBase + ".height") : m_terrainHeightFile;
            data["splatFile"] = m_terrainSplatFile.empty() ? (terrainBase + ".splat") : m_terrainSplatFile;
            // The effect-layer descriptor/offset payload and the tile material
            // are owned assets named after the same UUID. Record them so a load
            // can always locate them instead of relying on the asset directory
            // being configured before the tile is created.
            data["heightLayersFile"] = terrainBase + ".hlayers";
            data["materialFile"] = terrainBase + ".mat";
        }
        return data;
    }

    void kMesh::setTerrainData(int gridX, int gridZ, float worldSize, int heightRes,
                               const kString &heightFile, const kString &splatFile)
    {
        m_terrainGridX = gridX;
        m_terrainGridZ = gridZ;
        m_terrainWorldSize = worldSize;
        m_terrainHeightRes = heightRes;
        m_terrainHeightFile = heightFile;
        m_terrainSplatFile = splatFile;
    }

    int kMesh::getTerrainShadowResolution() const
    {
        if (m_terrainWorldSize <= 0.0f)
            return 0;

        // Terrain owns its shadow detail: 8 shadow texels per world unit keeps
        // the PCF footprint proportional to the tile's size (a default 256-unit
        // tile lands on 2048, a 512-unit tile on 4096). Power-of-two for the GPU
        // format and clamped so a huge streaming terrain can't ask for an
        // unbounded allocation.
        const float wanted = m_terrainWorldSize * 8.0f;
        int resolution = 1024;
        while (static_cast<float>(resolution) < wanted && resolution < 4096)
            resolution <<= 1;
        return (std::max)(1024, (std::min)(resolution, 4096));
    }

    void kMesh::setSerializeType(const kString &type)
    {
        m_serializeType = type;
    }

    const kString &kMesh::getSerializeType() const
    {
        return m_serializeType;
    }

    void kMesh::deserialize(json data)
    {
    }

    void kMesh::setVisible(bool newVisible)
    {
        isVisible = newVisible;
    }

    bool kMesh::getVisible()
    {
        return isVisible;
    }

    void kMesh::setCastShadow(bool newCastShadow)
    {
        isCastShadow = newCastShadow;
    }

    bool kMesh::getCastShadow()
    {
        return isCastShadow;
    }

    void kMesh::setReceiveShadow(bool newReceiveShadow)
    {
        isReceiveShadow = newReceiveShadow;
    }

    bool kMesh::getReceiveShadow()
    {
        return isReceiveShadow;
    }

    void kMesh::setVertexBoneData(size_t vertexID, int boneID, float weight)
    {
        if (vertexID >= boneIDs.size() || vertexID >= weights.size())
        {
            throw std::out_of_range("Vertex ID out of range in setVertexBoneData.");
        }

        // Find the first empty slot in the bone IDs and weights for this vertex
        for (int i = 0; i < MAX_BONE_INFLUENCE; ++i)
        {
            if (boneIDs[vertexID][i] == -1)
            {
                boneIDs[vertexID][i] = boneID;
                weights[vertexID][i] = weight;
                return;
            }
        }

        // If no empty slot is found, throw an error
        throw std::runtime_error("Vertex already reached maximum bone influences.");
    }

    void kMesh::setAnimator(kAnimator *newAnimator)
    {
        animator = newAnimator;
        setSkinned(true);

        // Let the animator drive this mesh's blend shapes: it forwards
        // setMorphWeight() calls into the mesh's own weight array, which is
        // what the renderer uploads each frame.
        if (animator != nullptr)
            animator->setMorphMesh(this);

        if (getChildren().size() > 0)
        {
            for (size_t i = 0; i < getChildren().size(); ++i)
            {
                if (getChildren().at(i)->getType() == NODE_TYPE_MESH)
                {
                    kMesh *childMesh = (kMesh *)getChildren().at(i);

                    // childMesh->setAnimator(animator);
                    childMesh->setSkinned(true);
                }
            }
        }
    }

    kAnimator *kMesh::getAnimator()
    {
        return animator;
    }

    void kMesh::setSkinned(bool newSkinned)
    {
        isSkinned = newSkinned;
    }

    bool kMesh::getSkinned()
    {
        return isSkinned;
    }

    // --- Morph targets (blend shapes) ----------------------------------------

    int kMesh::addMorphTarget(const kMorphTarget &target)
    {
        if ((int)morphTargets.size() >= MAX_MORPH_TARGETS)
            return -1;

        // Deltas must be one-per-vertex, otherwise the per-vertex attribute
        // stream would desync from the base geometry. Reject malformed targets
        // so a partial/failed import cannot corrupt the draw.
        if (!vertices.empty() && target.positionDeltas.size() != vertices.size())
            return -1;

        morphTargets.push_back(target);
        morphWeights.push_back(0.0f);
        return (int)morphTargets.size() - 1;
    }

    void kMesh::setMorphTargets(const std::vector<kMorphTarget> &targets)
    {
        morphTargets.clear();
        morphWeights.clear();
        for (const kMorphTarget &t : targets)
            addMorphTarget(t);
        morphWeights.assign(morphTargets.size(), 0.0f);
    }

    int kMesh::findMorphTarget(const kString &name) const
    {
        for (size_t i = 0; i < morphTargets.size(); ++i)
            if (morphTargets[i].name == name)
                return (int)i;
        return -1;
    }

    void kMesh::setMorphWeight(int slot, float w)
    {
        if (slot < 0 || slot >= (int)morphWeights.size())
            return;
        morphWeights[slot] = (w < 0.0f) ? 0.0f : w;
    }

    void kMesh::setMorphWeight(const kString &name, float w)
    {
        setMorphWeight(findMorphTarget(name), w);
    }

    float kMesh::getMorphWeight(int slot) const
    {
        if (slot < 0 || slot >= (int)morphWeights.size())
            return 0.0f;
        return morphWeights[slot];
    }

    float kMesh::getMorphWeight(const kString &name) const
    {
        return getMorphWeight(findMorphTarget(name));
    }

    void kMesh::setMorphWeights(const std::vector<float> &weights)
    {
        morphWeights.assign(morphTargets.size(), 0.0f);
        for (size_t i = 0; i < weights.size() && i < morphWeights.size(); ++i)
            morphWeights[i] = (weights[i] < 0.0f) ? 0.0f : weights[i];
    }

    void kMesh::resetMorphWeights()
    {
        morphWeights.assign(morphTargets.size(), 0.0f);
    }
}
