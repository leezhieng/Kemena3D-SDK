#include "koffscreenrenderer.h"
// Only the abstract kDriver interface and raw GL entry points are used here;
// the concrete desktop driver is never referenced.  Its header is skipped on
// ES platforms, where <GL/glew.h> does not exist.  kgl_internal.h resolves the
// correct GL header set (GLEW on desktop, GLES3/gl3.h on mobile).
#ifndef KEMENA_GLES
#include "kopengldriver.h"
#endif
#include "kgl_internal.h"
#include "kdriver.h"
#include "kmesh.h"
#include "kscene.h"
#include "kworld.h"
#include "klight.h"
#include "kmaterial.h"
#include "ktexture.h"
#include "ktexturecube.h"
#include "kshader.h"
#include "kobject.h"
#include "klightingprobe.h"
#include "kassetmanager.h"

#include "stb_image_write.h"

#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <functional>

namespace kemena
{
    namespace
    {
        // A mesh is effectively static when it or an ancestor node is marked
        // static — the same rule kRenderer uses for lightmap eligibility.
        bool meshIsEffectivelyStatic(kObject *node)
        {
            for (kObject *n = node; n != nullptr; n = n->getParent())
            {
                if (n->getStatic())
                    return true;
            }
            return false;
        }

        // World-space AABB of a reflection probe group's authored volume
        // (local [-0.5, 0.5]^3 transformed by the group). Mirrors kRenderer.
        void reflectionProbeGroupWorldBox(kObject *group, kVec3 &bmin, kVec3 &bmax)
        {
            bmin = kVec3(1e30f);
            bmax = kVec3(-1e30f);
            if (group == nullptr)
            {
                bmin = bmax = kVec3(0.0f);
                return;
            }
            group->calculateModelMatrix();
            const kMat4 world = group->getModelMatrixWorld();
            for (int ix = 0; ix < 2; ++ix)
                for (int iy = 0; iy < 2; ++iy)
                    for (int iz = 0; iz < 2; ++iz)
                    {
                        const kVec3 local(ix ? 0.5f : -0.5f,
                                          iy ? 0.5f : -0.5f,
                                          iz ? 0.5f : -0.5f);
                        const kVec4 wp = world * kVec4(local, 1.0f);
                        bmin = glm::min(bmin, kVec3(wp.x, wp.y, wp.z));
                        bmax = glm::max(bmax, kVec3(wp.x, wp.y, wp.z));
                    }
        }

        // Oblique near-plane clipping (Lengyel) for OpenGL clip space.
        // worldPlane: xyz = plane normal pointing into the visible half-space,
        // w = plane offset with equation dot(n, p) + w = 0.
        kMat4 obliqueProjectionMatrix(const kMat4 &proj, const kMat4 &view,
                                      const kVec4 &worldPlane)
        {
            const kVec3 nRaw(worldPlane.x, worldPlane.y, worldPlane.z);
            const float nLen = glm::length(nRaw);
            if (nLen < 1e-6f)
                return proj;
            const kVec3 nWorld = nRaw / nLen;
            const float dWorld = worldPlane.w / nLen;
            const kVec3 planePointWorld = -nWorld * dWorld;

            // View matrix is rigid, so the upper 3x3 is the inverse-transpose
            // needed to move a normal into view space.
            const kMat3 viewRot(view);
            const kVec3 nView = glm::normalize(viewRot * nWorld);
            const kVec3 pView = kVec3(view * kVec4(planePointWorld, 1.0f));
            const kVec4 planeView(nView, -glm::dot(nView, pView));

            const float fx = proj[0][0];
            const float fy = proj[1][1];
            // GL perspective: proj[2][2] = -(f+n)/(f-n), proj[3][2] = -2fn/(f-n).
            const float f = proj[3][2] / (proj[2][2] + 1.0f);
            if (std::abs(fx) < 1e-8f || std::abs(fy) < 1e-8f ||
                !std::isfinite(f) || f <= 0.0f)
                return proj;

            const float sx = (planeView.x > 0.0f) ? 1.0f
                           : ((planeView.x < 0.0f) ? -1.0f : 0.0f);
            const float sy = (planeView.y > 0.0f) ? 1.0f
                           : ((planeView.y < 0.0f) ? -1.0f : 0.0f);
            const kVec4 q(sx / fx, sy / fy, -1.0f, 1.0f / f);
            const float denom = glm::dot(planeView, q);
            if (!(denom > 1e-6f))
                return proj;

            const float k = 2.0f / denom;
            kMat4 out = proj;
            out[0][2] = k * planeView.x;
            out[1][2] = k * planeView.y;
            out[2][2] = k * planeView.z + 1.0f;
            out[3][2] = k * planeView.w;
            return out;
        }

        // Whether a mesh's world bounds overlap an axis-aligned box.
        bool meshOverlapsBox(kMesh *mesh, const kVec3 &bmin, const kVec3 &bmax)
        {
            const kAABB mb = mesh->getWorldAABB();
            if (mb.isValid())
            {
                return !(mb.max.x < bmin.x || mb.min.x > bmax.x ||
                         mb.max.y < bmin.y || mb.min.y > bmax.y ||
                         mb.max.z < bmin.z || mb.min.z > bmax.z);
            }
            const kVec3 c = mesh->getGlobalPosition();
            return c.x >= bmin.x && c.x <= bmax.x &&
                   c.y >= bmin.y && c.y <= bmax.y &&
                   c.z >= bmin.z && c.z <= bmax.z;
        }
    }

    // -----------------------------------------------------------------------
    // Minimal inline white shader — fallback when no asset manager is set.
    // Once setAssetManager() is called the real shaders are loaded from
    // embedded resources (SHADER_OFFSCREEN_PREVIEW, SHADER_OFFSCREEN_SHADOW).
    // -----------------------------------------------------------------------

    static const char *kWhiteVS = R"(
        #version 330 core
        layout(location = 0) in vec3 aPosition;
        layout(location = 6) in ivec4 boneIDs;
        layout(location = 7) in vec4 weights;
        layout(location = 8)  in vec3 morphPosition0;
        layout(location = 9)  in vec3 morphPosition1;
        layout(location = 10) in vec3 morphPosition2;
        layout(location = 11) in vec3 morphPosition3;
        uniform mat4 modelMatrix;
        uniform mat4 viewMatrix;
        uniform mat4 projectionMatrix;
        const int MAX_BONES          = 128;
        const int MAX_BONE_INFLUENCE = 4;
        const int MAX_MORPH_TARGETS  = 4;
        uniform mat4 finalBoneMatrices[MAX_BONES];
        uniform float morphWeights[MAX_MORPH_TARGETS];
        void main() {
            vec3 morphedPosition = aPosition;
            morphedPosition += morphWeights[0] * morphPosition0;
            morphedPosition += morphWeights[1] * morphPosition1;
            morphedPosition += morphWeights[2] * morphPosition2;
            morphedPosition += morphWeights[3] * morphPosition3;

            vec4 totalPosition = vec4(morphedPosition, 1.0);
            float totalWeight = 0.0;
            for (int i = 0; i < MAX_BONE_INFLUENCE; i++)
            {
                int boneID = boneIDs[i];
                float weight = weights[i];
                if (boneID == -1 || weight <= 0.0) continue;
                if (boneID >= MAX_BONES) { totalPosition = vec4(morphedPosition, 1.0); break; }
                totalPosition += (finalBoneMatrices[boneID] * vec4(morphedPosition, 1.0)) * weight;
                totalWeight += weight;
            }
            if (totalWeight == 0.0) totalPosition = vec4(morphedPosition, 1.0);
            gl_Position = projectionMatrix * viewMatrix * modelMatrix * totalPosition;
        }
    )";

    static const char *kWhiteFS = R"(
        #version 330 core
        out vec4 fragColor;
        void main() { fragColor = vec4(1.0, 1.0, 1.0, 1.0); }
    )";

    static const char *kShadowFS = R"(#version 330 core
void main() {}
)";

    // -----------------------------------------------------------------------
    // Construction / destruction
    // -----------------------------------------------------------------------

    kOffscreenRenderer::kOffscreenRenderer(int width, int height, int supersampling)
        : width(width), height(height), ssaaScale(std::clamp(supersampling, 1, 4))
    {
        driver = kDriver::getCurrent();
        createFBO();
    }

    kOffscreenRenderer::~kOffscreenRenderer()
    {
        if (planarMirrorRenderer)
        {
            delete planarMirrorRenderer;
            planarMirrorRenderer = nullptr;
        }
        destroyFBO();
        if (shadowTexArray) { driver->deleteFBOTexture(shadowTexArray); shadowTexArray = 0; }
        if (shadowFbo)      { driver->deleteFramebuffer(shadowFbo);     shadowFbo      = 0; }
        if (shadowShader)   { delete shadowShader;  shadowShader  = nullptr; }
        if (builtinShader)  { delete builtinShader; builtinShader = nullptr; }
    }

    void kOffscreenRenderer::setAssetManager(kAssetManager *am)
    {
        assetManager = am;
    }

    void kOffscreenRenderer::setSupersampling(int scale)
    {
        const int clamped = std::clamp(scale, 1, 4);
        if (clamped == ssaaScale)
            return;
        ssaaScale = clamped;
        if (driver != nullptr && fbo != 0)
        {
            destroyFBO();
            createFBO();
        }
    }

    void kOffscreenRenderer::ensureBuiltinShader()
    {
        if (builtinShader) return;

        // Prefer loading from embedded resources via the asset manager;
        // fall back to the inline white shader when none is available.
        if (assetManager)
        {
            builtinShader = assetManager->loadGlslFromResource("SHADER_OFFSCREEN_PREVIEW");
            if (builtinShader) return;
        }

        builtinShader = new kShader();
        builtinShader->loadShadersCode(kWhiteVS, kWhiteFS);
    }

    // -----------------------------------------------------------------------
    // FBO lifecycle
    // -----------------------------------------------------------------------

    void kOffscreenRenderer::createFBO()
    {
        if (!driver) return;

        int rw = width  * ssaaScale;
        int rh = height * ssaaScale;

        fbo      = driver->createFramebuffer();
        colorTex = driver->createFBOColorTexture(rw, rh);
        driver->attachFBOColorTexture(fbo, colorTex);

        depthRbo = driver->createRenderbuffer();
        driver->setupRenderbuffer(depthRbo, rw, rh);
        driver->attachRenderbufferDepthStencil(fbo, depthRbo);

        driver->bindFramebuffer(fbo);
        driver->setFramebufferDrawBuffer();
        driver->unbindFramebuffer();
    }

    void kOffscreenRenderer::destroyFBO()
    {
        if (!driver) return;
        if (colorTex) { driver->deleteFBOTexture(colorTex); colorTex = 0; }
        if (depthRbo) { driver->deleteRenderbuffer(depthRbo); depthRbo = 0; }
        if (fbo)      { driver->deleteFramebuffer(fbo);       fbo      = 0; }
    }

    void kOffscreenRenderer::resize(int newWidth, int newHeight)
    {
        width  = newWidth;
        height = newHeight;
        destroyFBO();
        createFBO();
    }

    // -----------------------------------------------------------------------
    // Shadow pass — lazy alloc + per-frame depth pass into a texture array
    // -----------------------------------------------------------------------

    void kOffscreenRenderer::ensureShadowResources()
    {
        if (shadowTexArray != 0) return;
        shadowTexArray = driver->createFBODepthTextureArray(
            shadowResolution, shadowResolution, kMaxShadowCascades);
        shadowFbo = driver->createFramebuffer();
        driver->attachFBODepthTextureLayer(shadowFbo, shadowTexArray, 0);
        driver->unbindFramebuffer();

        // Prefer loading from embedded resources; fall back to inline.
        if (assetManager)
        {
            shadowShader = assetManager->loadGlslFromResource("SHADER_OFFSCREEN_SHADOW");
            if (shadowShader) return;
        }

        static const char *shadowVS = R"(#version 330 core
layout (location = 0) in vec3 vertexPosition;
layout (location = 6) in ivec4 boneIDs;
layout (location = 7) in vec4 weights;
layout (location = 8)  in vec3 morphPosition0;
layout (location = 9)  in vec3 morphPosition1;
layout (location = 10) in vec3 morphPosition2;
layout (location = 11) in vec3 morphPosition3;
uniform mat4 lightSpaceMatrix;
uniform mat4 modelMatrix;
const int MAX_BONES          = 128;
const int MAX_BONE_INFLUENCE = 4;
const int MAX_MORPH_TARGETS  = 4;
uniform mat4 finalBonesMatrices[MAX_BONES];
uniform float morphWeights[MAX_MORPH_TARGETS];
void main()
{
    vec3 morphedPosition = vertexPosition;
    morphedPosition += morphWeights[0] * morphPosition0;
    morphedPosition += morphWeights[1] * morphPosition1;
    morphedPosition += morphWeights[2] * morphPosition2;
    morphedPosition += morphWeights[3] * morphPosition3;

    vec4 totalPosition = vec4(0.0);
    float totalWeight = 0.0;
    for(int i = 0; i < MAX_BONE_INFLUENCE; i++)
    {
        int boneID = boneIDs[i];
        float weight = weights[i];
        if(boneID == -1 || weight <= 0.0) continue;
        if(boneID >= MAX_BONES) { totalPosition = vec4(0.0); break; }
        totalPosition += (finalBonesMatrices[boneID] * vec4(morphedPosition, 1.0)) * weight;
        totalWeight += weight;
    }
    if (totalWeight == 0.0) totalPosition = vec4(morphedPosition, 1.0);
    gl_Position = lightSpaceMatrix * (modelMatrix * totalPosition);
})";
        shadowShader = new kShader();
        shadowShader->loadShadersCode(shadowVS, kShadowFS);
    }

    void kOffscreenRenderer::applyShadowResolution(int resolution)
    {
        if (resolution <= 0 || resolution == shadowResolution)
            return;
        shadowResolution = resolution;

        // Rebuild the cascade array at the new size if it was already allocated;
        // otherwise ensureShadowResources() will create it on first use.
        if (shadowTexArray != 0)
        {
            driver->deleteFBOTexture(shadowTexArray);
            shadowTexArray = driver->createFBODepthTextureArray(
                shadowResolution, shadowResolution, kMaxShadowCascades);
            driver->attachFBODepthTextureLayer(shadowFbo, shadowTexArray, 0);
            driver->unbindFramebuffer();
        }
    }

    void kOffscreenRenderer::renderShadowNode(kObject *node, const kMat4 &lightSpace, kShader *shader)
    {
        if (!node || !node->getActive()) return;
        node->calculateModelMatrix();

        if (node->getType() == kNodeType::NODE_TYPE_MESH)
        {
            kMesh *mesh = static_cast<kMesh *>(node);
            if (mesh->getLoaded() && mesh->getVisible() && mesh->getCastShadow() &&
                meshPassesCaptureFilter(node))
            {
                shader->setValue("lightSpaceMatrix", lightSpace);
                shader->setValue("modelMatrix",      mesh->getModelMatrixWorld());
                // Bone transforms: identity by default; populated from animator
                // when the mesh is skinned (mirrors kRenderer::renderSceneGraphShadow).
                std::vector<kMat4> bones(128, kMat4(1.0f));
                if (mesh->getSkinned() && mesh->getAnimator() != nullptr)
                    bones = mesh->getAnimator()->getFinalBoneMatrices();
                shader->setValue("finalBonesMatrices", bones);

                {
                    std::vector<float> morphWeights((size_t)kMesh::MAX_MORPH_TARGETS, 0.0f);
                    const std::vector<float> &mw = mesh->getMorphWeights();
                    for (size_t m = 0; m < mw.size() && m < morphWeights.size(); ++m)
                        morphWeights[m] = mw[m];
                    if (!mw.empty())
                        shader->setValue("morphWeights", morphWeights);
                }

                mesh->draw();
            }
        }

        for (kObject *child : node->getChildren())
            renderShadowNode(child, lightSpace, shader);
    }

    void kOffscreenRenderer::renderShadowPass(kWorld *world, kScene *scene, kCamera *camera)
    {
        if (!scene || !camera) return;

        // Find the first active sun light — same convention as kRenderer.
        kVec3 lightDir(0.0f, -1.0f, 0.0f);
        bool  hasSun = false;
        for (kLight *lt : scene->getLights())
        {
            if (lt && lt->getActive() && lt->getLightType() == kLightType::LIGHT_TYPE_SUN)
            {
                // Refresh the sun's world transform so a nested sun light
                // inherits its parent chain's rotation.
                lt->calculateModelMatrix();
                lightDir = glm::normalize(lt->getGlobalRotation() * kVec3(0.0f, -1.0f, 0.0f));
                hasSun = true;
                break;
            }
        }
        if (!hasSun) return;

        ensureShadowResources();

        float camNear = camera->getNearClip();
        float camFar  = camera->getFarClip();
        kMat4 camView = camera->getViewMatrix();

        const int   cascCount = std::max(1, std::min(shadowCascadeCount, kMaxShadowCascades));
        const float lambda    = shadowSplitLambda;
        for (int i = 0; i < cascCount; ++i)
        {
            float ratio = (float)(i + 1) / (float)cascCount;
            float cLog  = camNear * std::pow(camFar / camNear, ratio);
            float cUni  = camNear + (camFar - camNear) * ratio;
            cascadeSplits[i] = lambda * cLog + (1.0f - lambda) * cUni;
        }

        kVec3 up = (std::abs(glm::dot(lightDir, kVec3(0, 1, 0))) > 0.99f)
                   ? kVec3(1, 0, 0) : kVec3(0, 1, 0);

        driver->bindFramebuffer(shadowFbo);
        driver->setDepthTest(true);
        driver->setDepthWrite(true);

        shadowShader->use();
        for (int cascade = 0; cascade < cascCount; ++cascade)
        {
            float splitNear = (cascade == 0) ? camNear : cascadeSplits[cascade - 1];
            float splitFar  = cascadeSplits[cascade];

            kMat4 subProj = glm::perspective(
                glm::radians(camera->getFOV()),
                camera->getAspectRatio(),
                splitNear, splitFar);
            kMat4 invPV = glm::inverse(subProj * camView);

            kVec3 corners[8];
            int idx = 0;
            for (int ix = 0; ix < 2; ++ix)
            for (int iy = 0; iy < 2; ++iy)
            for (int iz = 0; iz < 2; ++iz)
            {
                kVec4 pt = invPV * kVec4(ix * 2.0f - 1.0f, iy * 2.0f - 1.0f, iz * 2.0f - 1.0f, 1.0f);
                corners[idx++] = kVec3(pt / pt.w);
            }

            // Bounding sphere for the depth range; the projection is fit to the
            // slice's light-space box instead, filling the shadow map in both axes.
            kVec3 center(0.0f);
            for (int c = 0; c < 8; ++c) center += corners[c];
            center /= 8.0f;
            float radius = 0.0f;
            for (int c = 0; c < 8; ++c)
                radius = std::max(radius, glm::length(corners[c] - center));
            radius = std::ceil(radius * 16.0f) / 16.0f;

            const int mapResolution = std::max(1, shadowResolution);
            const kMat4 lightRot = glm::lookAt(kVec3(0.0f), lightDir, up);
            const kMat4 lightRotInv = glm::inverse(lightRot);
            float minX = 1e30f, maxX = -1e30f;
            float minY = 1e30f, maxY = -1e30f;
            for (int c = 0; c < 8; ++c)
            {
                const kVec3 pLS = kVec3(lightRot * kVec4(corners[c], 1.0f));
                minX = std::min(minX, pLS.x);
                maxX = std::max(maxX, pLS.x);
                minY = std::min(minY, pLS.y);
                maxY = std::max(maxY, pLS.y);
            }

            const float quantum = 1.0f / 16.0f;
            float width = std::ceil(std::max(maxX - minX, quantum) / quantum) * quantum;
            float height = std::ceil(std::max(maxY - minY, quantum) / quantum) * quantum;
            const float resMargin = (mapResolution > 1)
                ? (float)mapResolution / (float)(mapResolution - 1)
                : 2.0f;
            width *= resMargin;
            height *= resMargin;

            const float texelX = width / (float)mapResolution;
            const float texelY = height / (float)mapResolution;
            const float snappedX =
                std::round(((minX + maxX) * 0.5f) / texelX) * texelX;
            const float snappedY =
                std::round(((minY + maxY) * 0.5f) / texelY) * texelY;

            const kVec3 centerLS = kVec3(lightRot * kVec4(center, 1.0f));
            const kVec3 boxCenterLS(snappedX, snappedY, centerLS.z);
            const kVec3 boxCenter = kVec3(lightRotInv * kVec4(boxCenterLS, 1.0f));

            const float zExtent = radius * 6.0f;
            kVec3 eye = boxCenter - lightDir * zExtent;
            kMat4 lightView = glm::lookAt(eye, boxCenter, up);
            const float halfW = width * 0.5f;
            const float halfH = height * 0.5f;
            kMat4 lightProj = glm::ortho(-halfW, halfW, -halfH, halfH,
                                         0.0f, 2.0f * zExtent);
            lightSpaceMatrices[cascade] = lightProj * lightView;

            driver->attachFBODepthTextureLayer(shadowFbo, shadowTexArray, cascade);
            driver->setViewport(0, 0, shadowResolution, shadowResolution);
            driver->clear(false, true, false);
            renderShadowNode(scene->getRootNode(), lightSpaceMatrices[cascade], shadowShader);
        }
        shadowShader->unuse();
        driver->unbindFramebuffer();
    }

    // -----------------------------------------------------------------------
    // Baked reflection probes
    // -----------------------------------------------------------------------

    void kOffscreenRenderer::collectReflectionProbes(kObject *node, bool ancestorActive)
    {
        if (!node) return;
        const bool active = ancestorActive && node->getActive();
        if (!active) return;
        node->calculateModelMatrix();

        if (kReflectionProbe *reflection = dynamic_cast<kReflectionProbe *>(node))
        {
            if (kTextureCube *cube = reflection->getBakedCubemap())
            {
                // Skip empty/incomplete cubemaps (e.g. a failed bake): sampling
                // one produces black reflections while still looking "baked".
                if (cube->getTextureID() != 0)
                {
                    CachedReflectionProbe cached;
                    cached.position = reflection->getGlobalPosition();
                    cached.cubemapTexture = cube->getTextureID();
                    cached.influenceRadius = reflection->getInfluenceRadius();
                    cached.affectLayerMask = reflection->getAffectLayerMask();
                    for (kObject *parentNode = reflection->getParent();
                         parentNode != nullptr; parentNode = parentNode->getParent())
                    {
                        if (kReflectionProbeGroup *group =
                                dynamic_cast<kReflectionProbeGroup *>(parentNode))
                        {
                            reflectionProbeGroupWorldBox(group, cached.groupMin,
                                                         cached.groupMax);
                            cached.hasGroupBox = true;
                            break;
                        }
                    }
                    reflectionProbeCache.push_back(cached);
                }
            }
        }

        for (kObject *child : node->getChildren())
            collectReflectionProbes(child, active);
    }

    void kOffscreenRenderer::collectLightProbes(kObject *node, bool ancestorActive)
    {
        if (!node) return;
        const bool active = ancestorActive && node->getActive();
        if (!active) return;
        node->calculateModelMatrix();

        if (kLightProbe *probe = dynamic_cast<kLightProbe *>(node))
        {
            if (probe->isBaked())
            {
                CachedLightProbe cached;
                cached.position = probe->getGlobalPosition();
                cached.irradiance = probe->getBakedIrradiance();
                cached.influenceRadius = probe->getInfluenceRadius();
                cached.affectLayerMask = probe->getAffectLayerMask();
                lightProbeCache.push_back(cached);
            }
        }

        for (kObject *child : node->getChildren())
            collectLightProbes(child, active);
    }

// -----------------------------------------------------------------------
// render — full scene
// -----------------------------------------------------------------------

bool kOffscreenRenderer::meshPassesCaptureFilter(kObject *node) const
{
    if (captureStaticMeshes && captureDynamicMeshes)
        return true;
    const bool isStatic = meshIsEffectivelyStatic(node);
    return isStatic ? captureStaticMeshes : captureDynamicMeshes;
}

kMat4 kOffscreenRenderer::effectiveProjectionMatrix(kCamera *camera) const
{
    const kMat4 proj = camera->getProjectionMatrix();
    if (!clipPlaneEnabled)
        return proj;
    return obliqueProjectionMatrix(proj, camera->getViewMatrix(), clipPlaneWorld);
}

void kOffscreenRenderer::renderPlanarPrepass(kWorld *world, kScene *scene, kCamera *camera)
{
    planarReflectionActive = false;
    planarReflectionTexture = 0;
    planarReflectionViewProjection = kMat4(1.0f);
    if (!driver || !world || !scene || !camera)
        return;
    if (!camera->getPlanarReflection())
        return;
    if (!camera->getPlanarReflectStatic() && !camera->getPlanarReflectDynamic())
        return;

    kCamera *mirror = camera->updatePlanarReflectionCamera();
    if (!mirror)
        return;

    kVec3 planePoint, planeNormal;
    camera->getPlanarReflectionPlane(planePoint, planeNormal);

    const int rtWidth = std::max(1, width / 2);
    const int rtHeight = std::max(1, height / 2);
    if (!planarMirrorRenderer)
    {
        planarMirrorRenderer = new kOffscreenRenderer(rtWidth, rtHeight, 1);
        planarMirrorRenderer->setAssetManager(assetManager);
    }
    if (planarMirrorRenderer->getWidth() != rtWidth ||
        planarMirrorRenderer->getHeight() != rtHeight)
        planarMirrorRenderer->resize(rtWidth, rtHeight);

    planarMirrorRenderer->setReflectionFilters(
        camera->getPlanarReflectStatic(), camera->getPlanarReflectDynamic());
    planarMirrorRenderer->setShadowsEnabled(false);
    mirror->setAspectRatio((float)rtWidth / (float)rtHeight);

    const float clipOffset = std::max(0.0f, camera->getPlanarClip());
    const kVec4 clipPlane(planeNormal,
                          -glm::dot(planeNormal, planePoint) - clipOffset);
    planarMirrorRenderer->setClipPlane(true, clipPlane);
    planarMirrorRenderer->render(world, scene, mirror);
    planarMirrorRenderer->setClipPlane(false);

    const uint32_t tex = planarMirrorRenderer->getTexture();
    if (tex == 0)
        return;
    planarReflectionTexture = tex;
    planarReflectionViewProjection =
        mirror->getProjectionMatrix() * mirror->getViewMatrix();
    planarReflectionPlanePoint = planePoint;
    planarReflectionPlaneNormal = planeNormal;
    planarReflectionClip = std::max(0.0001f, camera->getPlanarClip());
    planarReflectionActive = true;
}

void kOffscreenRenderer::render(kWorld *world, kScene *scene, kCamera *camera)
{
    if (!driver || !scene || !camera || !fbo) return;

    reflectionProbeCache.clear();
    lightProbeCache.clear();

    if (scene->getRootNode() != nullptr)
    {
        collectReflectionProbes(scene->getRootNode(), true);
        collectLightProbes(scene->getRootNode(), true);
    }

    // Planar reflection prepass (camera previews/captures): render the mirrored
    // view so the lit shaders below can sample it, matching the Game panel.
    renderPlanarPrepass(world, scene, camera);

    GLint savedVP[4];
    glGetIntegerv(GL_VIEWPORT, savedVP);

    // Shadow depth pass — must run before binding the colour FBO since it
    // changes the bound framebuffer and viewport.
    if (shadowsEnabled && scene->getShadowsEnabled())
    {
            // Terrain sizes its own shadow map from its world size (matching the
            // main renderer); fall back to the scene's authored resolution only
            // when the scene has no terrain. The cascade array is reallocated
            // only when the value actually changes.
            int terrainResolution = 0;
            for (kMesh *m : scene->getMeshesRef())
                if (m != nullptr)
                    terrainResolution = (std::max)(terrainResolution, m->getTerrainShadowResolution());
            applyShadowResolution(terrainResolution > 0 ? terrainResolution
                                                        : scene->getShadowMapResolution());
            renderShadowPass(world, scene, camera);
        }

        // Lit shaders sample a sampler2DArray shadow map; guarantee a valid array
        // exists to bind even when no shadow pass ran (an unbound array sampler
        // makes some drivers drop the whole draw). Allocate it BEFORE binding the
        // colour FBO so we don't disturb that binding mid-draw.
        ensureShadowResources();

        driver->bindFramebuffer(fbo);
        driver->setViewport(0, 0, width * ssaaScale, height * ssaaScale);
        driver->setClearColor(bgColor.r, bgColor.g, bgColor.b, bgColor.a);
        driver->clear(true, true, false);
        driver->setDepthTest(true);
        driver->setDepthWrite(true);
        driver->setCullFace(true);
        driver->setBlend(false);

        // Skybox — drawn first (depth disabled) so it appears behind all geometry
        kMaterial *skyboxMaterial = scene->getSkyboxMaterial();
        kMesh     *skyboxMesh     = scene->getSkyboxMesh();
        if (skyboxMaterial && skyboxMesh &&
            skyboxMesh->getLoaded() && skyboxMaterial->getShader())
        {
            kShader *skyboxShader = skyboxMaterial->getShader();
            skyboxShader->use();
            driver->setDepthTest(false);
            driver->setDepthWrite(false);
            driver->setCullFace(false);

            // Strip the translation from the view matrix so the skybox never moves
            skyboxShader->setValue("viewMatrix",       kMat4(kMat3(camera->getViewMatrix())));
            skyboxShader->setValue("projectionMatrix", camera->getProjectionMatrix());

            if (!skyboxMaterial->getTextures().empty() &&
                skyboxMaterial->getTexture(0)->getType() == kTextureType::TEX_TYPE_CUBE)
            {
                driver->bindTextureCube(0, skyboxMaterial->getTexture(0)->getTextureID());
                // Sampler uniforms must be set with an int; glUniform1ui is an
                // error on a sampler and leaves the sampler at its default.
                driver->setUniformInt(skyboxShader->getShaderProgram(),
                                      skyboxMaterial->getTexture(0)->getTextureName(), 0);
            }

            skyboxMesh->calculateModelMatrix();
            skyboxMesh->draw();
            skyboxShader->unuse();

            driver->setDepthTest(true);
            driver->setDepthWrite(true);
            driver->setCullFace(true);
        }

        renderNodeFull(scene->getRootNode(), scene, camera);

        driver->unbindFramebuffer();
        glViewport(savedVP[0], savedVP[1], savedVP[2], savedVP[3]);
    }

    void kOffscreenRenderer::renderNodeFull(kObject *node, kScene *scene, kCamera *camera)
    {
        if (!node || !node->getActive()) return;

        node->calculateModelMatrix();

        if (node->getType() == kNodeType::NODE_TYPE_MESH)
        {
            kMesh *mesh = static_cast<kMesh *>(node);

            if (mesh->getLoaded() && mesh->getVisible() &&
                mesh->getMaterial() != nullptr &&
                mesh->getMaterial()->getShader() != nullptr &&
                meshPassesCaptureFilter(node))
            {
                if (mesh->getMaterial()->getTransparent() == kTransparentType::TRANSP_TYPE_BLEND)
                {
                    driver->setBlend(true);
                    driver->setBlendFunc(kBlendFactor::SRC_ALPHA, kBlendFactor::ONE_MINUS_SRC_ALPHA);
                }
                else
                {
                    driver->setBlend(false);
                }

                if (mesh->getMaterial()->getSingleSided())
                {
                    driver->setCullFace(true);
                    driver->setFrontFace(kFrontFace::CCW);
                    driver->setCullMode(mesh->getMaterial()->getCullBack()
                                        ? kCullMode::BACK : kCullMode::FRONT);
                }
                else
                {
                    driver->setCullFace(false);
                }

                int sun = 0, point = 0, spot = 0;
                kShader *shader = mesh->getMaterial()->getShader();
                shader->use();

                setupLightsFromScene(shader, scene, sun, point, spot);
                drawMeshWithMaterial(mesh, scene, camera, sun, point, spot);

                shader->unuse();
            }
        }

        for (kObject *child : node->getChildren())
            renderNodeFull(child, scene, camera);
    }

    // -----------------------------------------------------------------------
    // renderMesh — single mesh, auto-framed
    // -----------------------------------------------------------------------

    void kOffscreenRenderer::renderMesh(kMesh *mesh, kCamera *camera)
    {
        if (!driver || !mesh || !fbo) return;

        // Auto-frame camera using the bounding box of the entire hierarchy
        kCamera autoCamera;
        kCamera *cam = camera;
        if (!cam)
        {
            // Compute combined AABB of root + all children recursively
            kAABB combined;
            std::function<void(kMesh*)> expandAABB = [&](kMesh *m) {
                m->calculateModelMatrix();
                kAABB b = m->getWorldAABB();
                if (b.isValid())
                {
                    combined.expandBy(b.min);
                    combined.expandBy(b.max);
                }
                for (kObject *child : m->getChildren())
                    if (child->getType() == kNodeType::NODE_TYPE_MESH)
                        expandAABB(static_cast<kMesh*>(child));
            };
            expandAABB(mesh);

            kVec3 center = combined.isValid() ? combined.center() : kVec3(0.0f);
            kVec3 he     = combined.isValid() ? combined.halfExtents() : kVec3(1.0f);
            float radius = glm::length(he);
            if (radius < 0.001f) radius = 1.0f;

            float fov  = 45.0f;
            float dist = (radius / glm::tan(glm::radians(fov * 0.5f))) * 1.1f;
            kVec3 dir  = glm::normalize(kVec3(0.5f, 0.5f, 1.0f));
            kVec3 eye  = center + dir * dist;

            // AABB extent along the view direction for tight near/far clips
            float heAlongDir = std::abs(dir.x) * he.x + std::abs(dir.y) * he.y + std::abs(dir.z) * he.z;

            autoCamera.setPosition(eye);
            autoCamera.setLookAt(center);
            autoCamera.setFOV(fov);
            autoCamera.setAspectRatio((float)width / (float)height);
            autoCamera.setNearClip(std::max(0.0001f, dist - heAlongDir - radius * 0.05f));
            autoCamera.setFarClip(dist * 1000.0f);
            cam = &autoCamera;
        }

        GLint savedVP[4];
        glGetIntegerv(GL_VIEWPORT, savedVP);

        driver->bindFramebuffer(fbo);
        driver->setViewport(0, 0, width * ssaaScale, height * ssaaScale);
        driver->setClearColor(bgColor.r, bgColor.g, bgColor.b, bgColor.a);
        driver->clear(true, true, false);
        driver->setDepthTest(true);
        driver->setDepthWrite(true);
        driver->setCullFace(false);
        driver->setBlend(false);

        drawMeshHierarchy(mesh, cam);

        driver->unbindFramebuffer();
        glViewport(savedVP[0], savedVP[1], savedVP[2], savedVP[3]);
    }

    // -----------------------------------------------------------------------
    // renderMeshWithMaterial — single mesh, uses its own material shader
    // -----------------------------------------------------------------------

    void kOffscreenRenderer::renderMeshWithMaterial(kMesh *mesh, kCamera *camera)
    {
        if (!driver || !mesh || !fbo) return;
        if (!mesh->getMaterial() || !mesh->getMaterial()->getShader()) return;
        if (mesh->getMaterial()->getShader()->getShaderProgram() == 0) return;

        // Single-mesh previews are not part of a scene; never reuse probes or
        // planar reflection state collected by an earlier full-scene render.
        reflectionProbeCache.clear();
        lightProbeCache.clear();
        planarReflectionActive = false;
        planarReflectionTexture = 0;

        // Auto-frame camera (same logic as renderMesh)
        kCamera autoCamera;
        kCamera *cam = camera;
        if (!cam)
        {
            kAABB combined;
            std::function<void(kMesh*)> expandAABB = [&](kMesh *m) {
                m->calculateModelMatrix();
                kAABB b = m->getWorldAABB();
                if (b.isValid())
                {
                    combined.expandBy(b.min);
                    combined.expandBy(b.max);
                }
                for (kObject *child : m->getChildren())
                    if (child->getType() == kNodeType::NODE_TYPE_MESH)
                        expandAABB(static_cast<kMesh*>(child));
            };
            expandAABB(mesh);

            kVec3 center = combined.isValid() ? combined.center()      : kVec3(0.0f);
            kVec3 he     = combined.isValid() ? combined.halfExtents() : kVec3(1.0f);
            float radius = glm::length(he);
            if (radius < 0.001f) radius = 1.0f;

            float fov  = 45.0f;
            float dist = (radius / glm::tan(glm::radians(fov * 0.5f))) * 1.1f;
            kVec3 dir  = glm::normalize(kVec3(0.5f, 0.5f, 1.0f));
            kVec3 eye  = center + dir * dist;

            // AABB extent along the view direction for tight near/far clips
            float heAlongDir = std::abs(dir.x) * he.x + std::abs(dir.y) * he.y + std::abs(dir.z) * he.z;

            autoCamera.setPosition(eye);
            autoCamera.setLookAt(center);
            autoCamera.setFOV(fov);
            autoCamera.setAspectRatio((float)width / (float)height);
            autoCamera.setNearClip(std::max(0.0001f, dist - heAlongDir - radius * 0.05f));
            autoCamera.setFarClip(dist * 1000.0f);
            cam = &autoCamera;
        }

        GLint savedVP[4];
        glGetIntegerv(GL_VIEWPORT, savedVP);

        // Allocate the shadow array before binding the FBO (see render()).
        // A terrain mesh previews at its own (world-size-driven) resolution.
        if (mesh->getTerrainShadowResolution() > 0)
            applyShadowResolution(mesh->getTerrainShadowResolution());
        ensureShadowResources();

        driver->bindFramebuffer(fbo);
        driver->setViewport(0, 0, width * ssaaScale, height * ssaaScale);
        driver->setClearColor(bgColor.r, bgColor.g, bgColor.b, bgColor.a);
        driver->clear(true, true, false);
        driver->setDepthTest(true);
        driver->setDepthWrite(true);
        driver->setCullFace(false);
        driver->setBlend(false);

        mesh->calculateModelMatrix();

        kShader *shader = mesh->getMaterial()->getShader();
        shader->use();

        // Inject a simple sun light (no scene object needed)
        setupSingleSunLight(shader,
                            glm::normalize(kVec3(-0.5f, -1.0f, -0.8f)),
                            kVec3(1.0f, 1.0f, 1.0f), 1.0f);
        shader->setValue("sunLightNum",           1);
        shader->setValue("pointLightNum",         0);
        shader->setValue("spotLightNum",          0);
        shader->setValue("sceneAmbient",          kVec3(0.15f, 0.15f, 0.15f));
        shader->setValue("skyboxAmbientEnabled",  false);
        shader->setValue("skyboxAmbientStrength", 0.0f);

        drawMeshWithMaterial(mesh, nullptr, cam, 1, 0, 0);

        shader->unuse();

        driver->unbindFramebuffer();
        glViewport(savedVP[0], savedVP[1], savedVP[2], savedVP[3]);
    }

    void kOffscreenRenderer::drawMeshHierarchy(kMesh *mesh, kCamera *camera)
    {
        if (!mesh) return;
        mesh->calculateModelMatrix();

        if (mesh->getLoaded())
            drawMeshBuiltin(mesh, camera);

        for (kObject *child : mesh->getChildren())
            if (child->getType() == kNodeType::NODE_TYPE_MESH)
                drawMeshHierarchy(static_cast<kMesh*>(child), camera);
    }

    void kOffscreenRenderer::drawMeshBuiltin(kMesh *mesh, kCamera *camera)
    {
        ensureBuiltinShader();
        builtinShader->use();
        mesh->calculateModelMatrix();
        mesh->calculateNormalMatrix();
        builtinShader->setValue("modelMatrix",      mesh->getModelMatrixWorld());
        builtinShader->setValue("viewMatrix",       camera->getViewMatrix());
        builtinShader->setValue("projectionMatrix", camera->getProjectionMatrix());
        // Must be the WORLD position: a camera parented to a moving object (the
        // game panel's player camera) has a local offset that never tracks the
        // parent, so using getPosition() would pin viewPos near the origin and
        // break cascade selection in the shaders.
        builtinShader->setValue("viewPos",          camera->getGlobalPosition());

        // Bone transforms for skinned meshes — mirrors the pattern in
        // drawMeshWithMaterial() so the white/preview shader supports
        // skeletal animation when lighting is toggled off.
        std::vector<kMat4> bones(128, kMat4(1.0f));
        if (mesh->getSkinned() && mesh->getAnimator() != nullptr)
            bones = mesh->getAnimator()->getFinalBoneMatrices();
        builtinShader->setValue("finalBoneMatrices", bones);

        {
            std::vector<float> morphWeights((size_t)kMesh::MAX_MORPH_TARGETS, 0.0f);
            const std::vector<float> &mw = mesh->getMorphWeights();
            for (size_t m = 0; m < mw.size() && m < morphWeights.size(); ++m)
                morphWeights[m] = mw[m];
            if (!mw.empty())
                builtinShader->setValue("morphWeights", morphWeights);
        }

        mesh->draw();
        builtinShader->unuse();
    }

    // -----------------------------------------------------------------------
    // Helpers
    // -----------------------------------------------------------------------

    void kOffscreenRenderer::drawMeshWithMaterial(kMesh *mesh, kScene *scene,
                                                   kCamera *camera,
                                                   int /*sunCount*/, int /*pointCount*/, int /*spotCount*/)
    {
        kShader *shader = mesh->getMaterial()->getShader();

        mesh->calculateNormalMatrix();

        shader->setValue("modelMatrix",      mesh->getModelMatrixWorld());
        shader->setValue("viewMatrix",       camera->getViewMatrix());
        shader->setValue("projectionMatrix", effectiveProjectionMatrix(camera));
        shader->setValue("normalMatrix",     mesh->getNormalMatrix());
        // World-space eye position (see the note in drawMeshBuiltin). The lit
        // shaders use distance(worldPos, viewPos) to pick a shadow cascade, so a
        // local position here makes the selected cascade — and thus the shadow
        // resolution — stop following a parented (player) camera.
        shader->setValue("viewPos",          camera->getGlobalPosition());

        // Volume / 3D-texture shaders raymarch in object space.
        {
            bool hasVolumeSampler = false;
            for (const auto &pv : mesh->getMaterial()->getParams())
                if (pv.second.type == kMaterialParamType::SAMPLER3D)
                {
                    hasVolumeSampler = true;
                    break;
                }
            if (hasVolumeSampler)
            {
                shader->setValue("inverseModelMatrix",
                                 glm::inverse(mesh->getModelMatrixWorld()));
                const kAABB &lb = mesh->getLocalAABB();
                if (lb.isValid())
                {
                    shader->setValue("volumeBoundsMin", lb.min);
                    shader->setValue("volumeBoundsMax", lb.max);
                }
            }
        }

        shader->setValue("material.tiling",    mesh->getMaterial()->getUvTiling());
        shader->setValue("material.ambient",   mesh->getMaterial()->getAmbientColor());
        shader->setValue("material.diffuse",   mesh->getMaterial()->getDiffuseColor());
        shader->setValue("material.specular",  mesh->getMaterial()->getSpecularColor());
        shader->setValue("material.emissive",  mesh->getMaterial()->getEmissiveColor());
        shader->setValue("material.shininess", mesh->getMaterial()->getShininess());
        shader->setValue("material.metallic",  mesh->getMaterial()->getMetallic());
        shader->setValue("material.roughness", mesh->getMaterial()->getRoughness());
        shader->setValue("material.metallicColor",
                         kVec3(mesh->getMaterial()->getMetallic()));
        shader->setValue("material.roughnessColor",
                         kVec3(mesh->getMaterial()->getRoughness()));

        // Bone transforms: identity by default; populated from animator when
        // the mesh is skinned (mirrors kRenderer::renderSceneGraph pattern).
        std::vector<kMat4> bones(128, kMat4(1.0f));
        if (mesh->getSkinned() && mesh->getAnimator() != nullptr)
            bones = mesh->getAnimator()->getFinalBoneMatrices();
        shader->setValue("finalBonesMatrices", bones);

        {
            std::vector<float> morphWeights((size_t)kMesh::MAX_MORPH_TARGETS, 0.0f);
            const std::vector<float> &mw = mesh->getMorphWeights();
            for (size_t m = 0; m < mw.size() && m < morphWeights.size(); ++m)
                morphWeights[m] = mw[m];
            if (!mw.empty())
                shader->setValue("morphWeights", morphWeights);
        }

        // Reset texture-presence flags so a previous draw whose material had
        // (e.g.) an albedoMap doesn't leave has_albedoMap=true on the shader
        // program. With stale flags the lit shader would sample a sampler2D
        // that defaults to unit 0 — where the shadow array's 2D_ARRAY texture
        // is bound — producing garbage that propagates as NaN and dims the
        // whole mesh to ambient-only.
        shader->setValue("has_albedoMap",            false);
        shader->setValue("has_normalMap",            false);
        shader->setValue("has_specularMap",          false);
        shader->setValue("has_glossinessMap",        false);
        shader->setValue("has_emissiveMap",          false);
        shader->setValue("has_metalRoughAOMap",      false);
        // The offscreen renderer shares shader programs with the main
        // renderer, so light-probe, reflection-probe and dynamic-shadow
        // uniforms can still hold values from the previous editor frame.
        // Reset them explicitly and point the probe samplers at their own
        // units so they never alias a 2D texture unit.
        shader->setValue("hasLightmap",       false);
        // Offscreen previews/bakes do not project light cookies; clear the
        // count shared programs may carry from an editor frame.
        shader->setValue("cookieLightCount",  0);
        shader->setValue("spotShadowLightIndex", -1);
        shader->setValue("pointShadowLightIndex", -1);
        shader->setValue("lightProbeCount",   0);
        shader->setValue("reflectionProbeCount", 0);
        shader->setValue("reflectionProbe0", 12);
        shader->setValue("reflectionProbe1", 13);
        shader->setValue("reflectionProbe2", 14);
        shader->setValue("reflectionProbe3", 15);
        shader->setValue("dynamicShadowEnabled", false);
        // Texture units: material textures take 0..N-1, the planar reflection
        // map is reserved at unit 7, the shadow array sits at 8 so sampler2D
        // defaults (unit 0) never collide with sampler2DArray bindings, then
        // skybox 9, lightmap 10, dynamic shadow 11 and reflection probes 12..15
        // (mirrors kRenderer's unit layout).
        const int planarReservedUnit = 7;
        const int shadowUnit = 8;
        const int skyboxUnit = 9;
        const int lightmapUnit = 10;
        const int dynamicShadowUnit = 11;

        // Real-time planar reflection prepass target for camera previews and
        // captures (rendered by renderPlanarPrepass above). Bound here so lit
        // materials show the same mirror reflection as the Game panel; the
        // shader layers it over probe/skybox reflection and masks it with the
        // material's metallic/roughness reflectivity.
        int planarUnit = driver->getTextureUnitForSampler(
            shader->getShaderProgram(), "planarReflectionMap");
        if (planarUnit < 0)
            planarUnit = planarReservedUnit;
        const bool hasPlanar = planarReflectionActive && planarReflectionTexture != 0;
        driver->bindTexture2D(planarUnit,
                              hasPlanar ? planarReflectionTexture : 0);
        shader->setValue("planarReflectionMap", planarUnit);
        shader->setValue("planarReflectionEnabled", hasPlanar);
        shader->setValue("planarReflectionViewProjection",
                         planarReflectionViewProjection);
        shader->setValue("planarReflectionPlanePoint", planarReflectionPlanePoint);
        shader->setValue("planarReflectionPlaneNormal", planarReflectionPlaneNormal);
        shader->setValue("planarReflectionClip", planarReflectionClip);

        // Skybox cubemap for IBL ambient — only when called from the full-scene
        // path. Thumbnail previews pass scene=nullptr.
        kMaterial *skyboxMaterial = scene ? scene->getSkyboxMaterial() : nullptr;
        uint32_t skyboxCube = 0;
        if (skyboxMaterial && !skyboxMaterial->getTextures().empty() &&
            skyboxMaterial->getTexture(0)->getType() == kTextureType::TEX_TYPE_CUBE)
        {
            skyboxCube = skyboxMaterial->getTexture(0)->getTextureID();
        }
        const bool skyboxBound = (skyboxCube != 0);
        // Always point skyboxMap at its own unit, even with no skybox bound. The
        // lit shaders declare samplerCube skyboxMap, sampler2DArray shadowMapArray
        // and sampler2D maps; if skyboxMap is left unassigned it defaults to unit
        // 0 alongside the sampler2D maps, and sampling one unit as two sampler
        // types is GL_INVALID_OPERATION — which silently drops the whole draw.
        shader->setValue("skyboxMap", skyboxUnit);
        driver->bindTextureCube(skyboxUnit, skyboxCube);

        // Reflection probes: blend the nearest baked cubemaps covering this
        // mesh, mirroring kRenderer so previews/camera captures show the same
        // probe reflections instead of only the skybox. Meshes inside a probe
        // group's volume use that group's probes even when outside a probe's
        // influence radius; otherwise the skybox remains the fallback.
        int reflectionProbeCount = 0;
        int reflUnits[4] = {12, 13, 14, 15};
        bool reflBound[4] = {false, false, false, false};
        {
            constexpr int kMaxReflectionProbes = 4;
            struct ReflectionProbeCandidate
            {
                const CachedReflectionProbe *probe = nullptr;
                float distSq = 0.0f;
                bool insideGroup = false;
            };
            const kAABB meshBounds = mesh->getWorldAABB();
            const kVec3 meshCenter = meshBounds.center();
            const bool meshBoundsValid = meshBounds.isValid();
            const uint32_t meshLayers = mesh->getLayerMask();
            auto probeDistanceSqToMesh = [&](const kVec3 &probePos) -> float
            {
                if (!meshBoundsValid)
                {
                    const kVec3 d = probePos - meshCenter;
                    return glm::dot(d, d);
                }
                const kVec3 closest(std::clamp(probePos.x, meshBounds.min.x, meshBounds.max.x),
                                    std::clamp(probePos.y, meshBounds.min.y, meshBounds.max.y),
                                    std::clamp(probePos.z, meshBounds.min.z, meshBounds.max.z));
                const kVec3 d = probePos - closest;
                return glm::dot(d, d);
            };
            std::vector<ReflectionProbeCandidate> candidates;
            candidates.reserve(reflectionProbeCache.size());
            for (const CachedReflectionProbe &probe : reflectionProbeCache)
            {
                if ((probe.affectLayerMask & meshLayers) == 0u)
                    continue;
                const float distSq = probeDistanceSqToMesh(probe.position);
                const bool insideGroup =
                    probe.hasGroupBox &&
                    meshOverlapsBox(mesh, probe.groupMin, probe.groupMax);
                if (!insideGroup && probe.influenceRadius > 0.0f &&
                    distSq > probe.influenceRadius * probe.influenceRadius)
                    continue;
                candidates.push_back({&probe, distSq, insideGroup});
            }
            std::sort(candidates.begin(), candidates.end(),
                      [](const ReflectionProbeCandidate &a,
                         const ReflectionProbeCandidate &b)
                      {
                          if (a.insideGroup != b.insideGroup)
                              return a.insideGroup;
                          return a.distSq < b.distSq;
                      });
            reflectionProbeCount = (int)std::min<size_t>(
                candidates.size(), (size_t)kMaxReflectionProbes);

            std::vector<float> posX((size_t)kMaxReflectionProbes, 0.0f);
            std::vector<float> posY((size_t)kMaxReflectionProbes, 0.0f);
            std::vector<float> posZ((size_t)kMaxReflectionProbes, 0.0f);
            std::vector<float> radii((size_t)kMaxReflectionProbes, 0.0f);
            std::vector<float> boxMinX((size_t)kMaxReflectionProbes, 0.0f);
            std::vector<float> boxMinY((size_t)kMaxReflectionProbes, 0.0f);
            std::vector<float> boxMinZ((size_t)kMaxReflectionProbes, 0.0f);
            std::vector<float> boxMaxX((size_t)kMaxReflectionProbes, 0.0f);
            std::vector<float> boxMaxY((size_t)kMaxReflectionProbes, 0.0f);
            std::vector<float> boxMaxZ((size_t)kMaxReflectionProbes, 0.0f);
            std::vector<float> boxValid((size_t)kMaxReflectionProbes, 0.0f);
            for (int i = 0; i < reflectionProbeCount; ++i)
            {
                const CachedReflectionProbe &probe = *candidates[(size_t)i].probe;
                posX[(size_t)i] = probe.position.x;
                posY[(size_t)i] = probe.position.y;
                posZ[(size_t)i] = probe.position.z;
                radii[(size_t)i] = probe.influenceRadius;

                kVec3 bmin(0.0f), bmax(0.0f);
                bool hasBox = false;
                if (probe.hasGroupBox)
                {
                    bmin = probe.groupMin;
                    bmax = probe.groupMax;
                    hasBox = true;
                }
                else if (probe.influenceRadius > 0.0f)
                {
                    const kVec3 ext(probe.influenceRadius);
                    bmin = probe.position - ext;
                    bmax = probe.position + ext;
                    hasBox = true;
                }
                if (hasBox)
                {
                    bmin = glm::min(bmin, probe.position - kVec3(0.001f));
                    bmax = glm::max(bmax, probe.position + kVec3(0.001f));
                }
                boxMinX[(size_t)i] = bmin.x;
                boxMinY[(size_t)i] = bmin.y;
                boxMinZ[(size_t)i] = bmin.z;
                boxMaxX[(size_t)i] = bmax.x;
                boxMaxY[(size_t)i] = bmax.y;
                boxMaxZ[(size_t)i] = bmax.z;
                boxValid[(size_t)i] = hasBox ? 1.0f : 0.0f;
            }
            shader->setValue("reflectionProbeCount", reflectionProbeCount);
            shader->setValue("reflectionProbePosX", posX);
            shader->setValue("reflectionProbePosY", posY);
            shader->setValue("reflectionProbePosZ", posZ);
            shader->setValue("reflectionProbeRadius", radii);
            shader->setValue("reflectionProbeBoxMinX", boxMinX);
            shader->setValue("reflectionProbeBoxMinY", boxMinY);
            shader->setValue("reflectionProbeBoxMinZ", boxMinZ);
            shader->setValue("reflectionProbeBoxMaxX", boxMaxX);
            shader->setValue("reflectionProbeBoxMaxY", boxMaxY);
            shader->setValue("reflectionProbeBoxMaxZ", boxMaxZ);
            shader->setValue("reflectionProbeBoxValid", boxValid);

            if (reflectionProbeCount > 0)
            {
                // Evaluate the environment reflection even when the scene's
                // sky ambient toggle is off (probes carry their own capture).
                shader->setValue("skyboxAmbientEnabled", true);
                float strength = scene ? scene->getSkyboxAmbientStrength() : 1.0f;
                if (strength <= 0.001f)
                    strength = 1.0f;
                shader->setValue("skyboxAmbientStrength", strength);
            }

            const char *samplerNames[kMaxReflectionProbes] = {
                "reflectionProbe0", "reflectionProbe1",
                "reflectionProbe2", "reflectionProbe3"
            };
            for (int i = 0; i < kMaxReflectionProbes; ++i)
            {
                int unit = driver->getTextureUnitForSampler(
                    shader->getShaderProgram(), samplerNames[i]);
                if (unit < 0)
                    unit = 12 + i;
                reflUnits[i] = unit;
                const uint32_t tex =
                    (i < reflectionProbeCount)
                        ? candidates[(size_t)i].probe->cubemapTexture
                        : skyboxCube;
                driver->bindTextureCube(unit, tex);
                reflBound[i] = (tex != 0);
                shader->setValue(samplerNames[i], unit);
            }
        }

        // Baked lightmap for static meshes. Mirrors kRenderer::renderSceneGraph
        // so previews/camera captures match the viewport instead of reading a
        // stale hasLightmap flag from the main renderer (which left the sampler
        // unbound here and produced completely black static meshes).
        shader->setValue("lightmap", lightmapUnit);
        bool useLightmap = false;
        if (mesh->hasLightmap() && mesh->getLightmapTexture() != nullptr)
        {
            bool effectivelyStatic = false;
            for (kObject *node = mesh; node != nullptr; node = node->getParent())
            {
                if (node->getStatic())
                {
                    effectivelyStatic = true;
                    break;
                }
            }
            useLightmap = effectivelyStatic;
        }
        if (useLightmap)
        {
            driver->bindTexture2D(lightmapUnit,
                                  mesh->getLightmapTexture()->getTextureID());
            shader->setValue("hasLightmap", true);
            shader->setValue("lightmapScale", mesh->getLightmapScale());
            shader->setValue("lightmapUVScale", mesh->getLightmapUVScale());
            shader->setValue("lightmapUVOffset", mesh->getLightmapUVOffset());
            shader->setValue("lightmapUsePrimaryUV", mesh->getLightmapUsePrimaryUV());
        }

        // Baked light probes: bind the nearest probes (sorted by distance to
        // the mesh bounds) with the same spatial blending kRenderer uses, so a
        // camera preview gets the same indirect ambient as the Game panel.
        if (!useLightmap && scene != nullptr && !lightProbeCache.empty())
        {
        // Keep in sync with K_MAX_LIGHT_PROBES in the GLSL shaders (fragment
        // constant-register budget).
        constexpr int kMaxLightProbeUniforms = 24;
            std::vector<float> probePosX((size_t)kMaxLightProbeUniforms, 0.0f);
            std::vector<float> probePosY((size_t)kMaxLightProbeUniforms, 0.0f);
            std::vector<float> probePosZ((size_t)kMaxLightProbeUniforms, 0.0f);
            std::vector<float> probeColorR((size_t)kMaxLightProbeUniforms, 0.0f);
            std::vector<float> probeColorG((size_t)kMaxLightProbeUniforms, 0.0f);
            std::vector<float> probeColorB((size_t)kMaxLightProbeUniforms, 0.0f);
            std::vector<float> probeRadius((size_t)kMaxLightProbeUniforms, 0.0f);

            const kAABB meshBounds = mesh->getWorldAABB();
            const kVec3 meshCenter = meshBounds.center();
            const bool meshBoundsValid = meshBounds.isValid();
            const uint32_t meshLayers = mesh->getLayerMask();
            auto probeDistanceSqToMesh = [&](const kVec3 &probePos) -> float
            {
                if (!meshBoundsValid)
                {
                    const kVec3 d = probePos - meshCenter;
                    return glm::dot(d, d);
                }
                const kVec3 closest(std::clamp(probePos.x, meshBounds.min.x, meshBounds.max.x),
                                    std::clamp(probePos.y, meshBounds.min.y, meshBounds.max.y),
                                    std::clamp(probePos.z, meshBounds.min.z, meshBounds.max.z));
                const kVec3 d = probePos - closest;
                return glm::dot(d, d);
            };
            struct LightProbeCandidate
            {
                const CachedLightProbe *probe = nullptr;
                float distSq = 0.0f;
            };
            std::vector<LightProbeCandidate> candidates;
            candidates.reserve(lightProbeCache.size());
            for (const CachedLightProbe &probe : lightProbeCache)
            {
                if ((probe.affectLayerMask & meshLayers) == 0u)
                    continue;
                candidates.push_back({&probe, probeDistanceSqToMesh(probe.position)});
            }
            std::sort(candidates.begin(), candidates.end(),
                      [](const LightProbeCandidate &a, const LightProbeCandidate &b)
                      {
                          return a.distSq < b.distSq;
                      });
            const int lightProbeCount = (int)std::min<size_t>(
                candidates.size(), (size_t)kMaxLightProbeUniforms);
            for (int i = 0; i < lightProbeCount; ++i)
            {
                const CachedLightProbe &probe = *candidates[(size_t)i].probe;
                probePosX[(size_t)i] = probe.position.x;
                probePosY[(size_t)i] = probe.position.y;
                probePosZ[(size_t)i] = probe.position.z;
                probeColorR[(size_t)i] = probe.irradiance.r;
                probeColorG[(size_t)i] = probe.irradiance.g;
                probeColorB[(size_t)i] = probe.irradiance.b;
                probeRadius[(size_t)i] = probe.influenceRadius;
            }
            shader->setValue("lightProbeCount", lightProbeCount);
            shader->setValue("lightProbePosX", probePosX);
            shader->setValue("lightProbePosY", probePosY);
            shader->setValue("lightProbePosZ", probePosZ);
            shader->setValue("lightProbeColorR", probeColorR);
            shader->setValue("lightProbeColorG", probeColorG);
            shader->setValue("lightProbeColorB", probeColorB);
            shader->setValue("lightProbeRadius", probeRadius);
        }

        // Shadow-map uniforms — always set so the offscreen pass never inherits
        // stale values left by an earlier main-renderer draw on the same shader
        // (would otherwise read the editor camera's lightSpaceMatrices and
        // render everything as fully shadowed). When scene is null (thumbnail
        // path), shadows are simply disabled.
        const bool shadowsOn = shadowsEnabled && scene && scene->getShadowsEnabled() && shadowTexArray != 0;
        shader->setValue("enableShadow",     shadowsOn);
        shader->setValue("receiveShadow",    mesh->getReceiveShadow());
        // cascadeCount<=0 is the lit shaders' signal that shadow uniforms aren't
        // set up — keep it 0 unless we actually have a shadow map this draw.
        shader->setValue("cascadeCount",     shadowsOn ? shadowCascadeCount : 0);
        shader->setValue("shadowResolution", (float)shadowResolution);
        shader->setValue("shadowBias",       scene ? scene->getShadowBias()       : 0.0f);
        shader->setValue("shadowNormalBias", scene ? scene->getShadowNormalBias() : 0.0003f);
        shader->setValue("shadowNormalOffset", scene ? scene->getShadowNormalOffset() : 1.5f);
        shader->setValue("shadowSoftness",   scene ? scene->getShadowSoftness()   : 1.5f);
        shader->setValue("cascadeSplits",
            kVec4(cascadeSplits[0], cascadeSplits[1], cascadeSplits[2], cascadeSplits[3]));
        std::vector<kMat4> lsm(lightSpaceMatrices, lightSpaceMatrices + shadowCascadeCount);
        shader->setValue("lightSpaceMatrices", lsm);

        // The lit shaders (Phong/PBR) declare a `sampler2DArray shadowMapArray`.
        // Even when shadows are off, leaving that sampler unbound (or pointing at
        // a 2D texture on unit 0) makes many drivers drop the whole draw — the
        // symptom is lit materials rendering blank in previews/thumbnails while
        // Unlit (which has no such sampler) renders fine. So always bind the
        // depth array (allocated by the caller before the FBO was bound) and set
        // the sampler; enableShadow/cascadeCount gate whether it's sampled.
        if (shadowTexArray != 0)
        {
            driver->bindTexture2DArray(shadowUnit, shadowTexArray);
            shader->setValue("shadowMapArray", shadowUnit);
            // Distinct sampler2DArray unit for the dynamic-only shadow map; the
            // lightmapped thin branches reference it, so it must point at a
            // valid depth array even though dynamicShadowEnabled stays false.
            driver->bindTexture2DArray(dynamicShadowUnit, shadowTexArray);
            shader->setValue("dynamicShadowMapArray", dynamicShadowUnit);
        }
        shader->setValue("dynamicShadowResolution", (float)shadowResolution);

        bindMaterialTextures(mesh, shader);

        // Dynamic, shader-driven parameters (from `// @var` annotations). Mirrors
        // kRenderer: scalars/vectors set the uniform of the same name; sampler
        // params bind their texture to a free unit (kept below the shadow unit).
        int paramTexUnit = (int)mesh->getMaterial()->getTextures().size();
        for (const auto &kv : mesh->getMaterial()->getParams())
        {
            const kString        &pn = kv.first;
            const kMaterialParam &p  = kv.second;
            switch (p.type)
            {
                case kMaterialParamType::FLOAT: shader->setValue(pn, p.value.x); break;
                case kMaterialParamType::INT:   shader->setValue(pn, (int)p.value.x); break;
                case kMaterialParamType::BOOL:  shader->setValue(pn, p.value.x != 0.0f); break;
                case kMaterialParamType::VEC2:  shader->setValue(pn, kVec2(p.value.x, p.value.y)); break;
                case kMaterialParamType::VEC3:  shader->setValue(pn, kVec3(p.value.x, p.value.y, p.value.z)); break;
                case kMaterialParamType::VEC4:  shader->setValue(pn, p.value); break;
                case kMaterialParamType::SAMPLER2D:
                    if (p.texture && paramTexUnit < planarReservedUnit)
                    {
                        // Backends with fixed sampler registers (D3D11) report the unit
                        // the sampler was compiled into; GL returns -1 and keeps picking
                        // a free unit plus setting the sampler uniform (glUniform1i).
                        int unit = driver->getTextureUnitForSampler(
                            shader->getShaderProgram(), pn);
                        if (unit < 0)
                        {
                            unit = paramTexUnit;
                            shader->setValue(pn, unit); // sampler units use glUniform1i
                        }
                        if (p.texture->getType() == kTextureType::TEX_TYPE_2D_ARRAY)
                            driver->bindTexture2DArray(unit, p.texture->getTextureID());
                        else
                            driver->bindTexture2D(unit, p.texture->getTextureID());
                        shader->setValue("has_" + pn, true);
                        paramTexUnit++;
                    }
                    break;
                case kMaterialParamType::SAMPLERCUBE:
                    if (p.texture && paramTexUnit < planarReservedUnit)
                    {
                        int unit = driver->getTextureUnitForSampler(
                            shader->getShaderProgram(), pn);
                        if (unit < 0)
                        {
                            unit = paramTexUnit;
                            shader->setValue(pn, unit); // sampler units use glUniform1i
                        }
                        driver->bindTextureCube(unit, p.texture->getTextureID());
                        shader->setValue("has_" + pn, true);
                        paramTexUnit++;
                    }
                    break;
                case kMaterialParamType::SAMPLER3D:
                    if (p.texture && paramTexUnit < planarReservedUnit)
                    {
                        int unit = driver->getTextureUnitForSampler(
                            shader->getShaderProgram(), pn);
                        if (unit < 0)
                        {
                            unit = paramTexUnit;
                            shader->setValue(pn, unit);
                        }
                        driver->bindTexture3D(unit, p.texture->getTextureID());
                        shader->setValue("has_" + pn, true);
                        paramTexUnit++;
                    }
                    break;
            }
        }

        mesh->draw();

        unbindMaterialTextures(mesh);
        for (int k = (int)mesh->getMaterial()->getTextures().size(); k < paramTexUnit; k++)
        {
            driver->unbindTexture2D(k);
            driver->unbindTextureCube(k);
            driver->unbindTexture3D(k);
        }

        for (int i = 3; i >= 0; --i)
            if (reflBound[i])
                driver->unbindTextureCube(reflUnits[i]);
        driver->unbindTexture2DArray(shadowUnit);
        driver->unbindTexture2DArray(dynamicShadowUnit);
        if (skyboxBound)
            driver->unbindTextureCube(skyboxUnit);
        driver->unbindTexture2D(lightmapUnit);
        driver->unbindTexture2D(planarUnit);
    }

    void kOffscreenRenderer::setupLightsFromScene(kShader *shader, kScene *scene,
                                                   int &outSun, int &outPoint, int &outSpot)
    {
        outSun = outPoint = outSpot = 0;

        shader->setValue("sceneAmbient",          scene->getAmbientLightColor());
        shader->setValue("skyboxAmbientEnabled",   scene->getSkyboxAmbientEnabled());
        shader->setValue("skyboxAmbientStrength",  scene->getSkyboxAmbientStrength());

        for (kLight *light : scene->getLights())
        {
            if (!light || !light->getActive()) continue;

            // Refresh the light's world transform so point/spot positions and
            // sun/spot directions inherit any parent chain's transform.
            light->calculateModelMatrix();

            if (light->getLightType() == LIGHT_TYPE_SUN)
            {
                kString idx = std::to_string(outSun);
                shader->setValue("sunLights[" + idx + "].power",
                                 light->getPower());
                shader->setValue("sunLights[" + idx + "].direction",
                                 glm::normalize(light->getGlobalRotation() * kVec3(0.0f, -1.0f, 0.0f)));
                shader->setValue("sunLights[" + idx + "].diffuse",
                                 light->getDiffuseColor());
                shader->setValue("sunLights[" + idx + "].specular",
                                 light->getSpecularColor());
                outSun++;
            }
            else if (light->getLightType() == LIGHT_TYPE_POINT)
            {
                kString idx = std::to_string(outPoint);
                shader->setValue("pointLights[" + idx + "].power",     light->getPower());
                shader->setValue("pointLights[" + idx + "].position",  light->getGlobalPosition());
                shader->setValue("pointLights[" + idx + "].constant",  light->getConstant());
                shader->setValue("pointLights[" + idx + "].linear",    light->getLinear());
                shader->setValue("pointLights[" + idx + "].quadratic", light->getQuadratic());
                shader->setValue("pointLights[" + idx + "].diffuse",   light->getDiffuseColor());
                shader->setValue("pointLights[" + idx + "].specular",  light->getSpecularColor());
                outPoint++;
            }
            else if (light->getLightType() == LIGHT_TYPE_SPOT)
            {
                kString idx = std::to_string(outSpot);
                shader->setValue("spotLights[" + idx + "].power",       light->getPower());
                shader->setValue("spotLights[" + idx + "].position",    light->getGlobalPosition());
                shader->setValue("spotLights[" + idx + "].direction",
                                 glm::normalize(light->getGlobalRotation() * kVec3(0.0f, -1.0f, 0.0f)));
                shader->setValue("spotLights[" + idx + "].cutOff",      light->getCutOff());
                shader->setValue("spotLights[" + idx + "].outerCutOff", light->getOuterCutOff());
                shader->setValue("spotLights[" + idx + "].distance",    light->getDistance());
                shader->setValue("spotLights[" + idx + "].constant",    light->getConstant());
                shader->setValue("spotLights[" + idx + "].linear",      light->getLinear());
                shader->setValue("spotLights[" + idx + "].quadratic",   light->getQuadratic());
                shader->setValue("spotLights[" + idx + "].diffuse",     light->getDiffuseColor());
                shader->setValue("spotLights[" + idx + "].specular",    light->getSpecularColor());
                outSpot++;
            }
        }

        shader->setValue("sunLightNum",   outSun);
        shader->setValue("pointLightNum", outPoint);
        shader->setValue("spotLightNum",  outSpot);
    }

    void kOffscreenRenderer::setupSingleSunLight(kShader *shader,
                                                  kVec3 direction, kVec3 diffuse, float power)
    {
        shader->setValue("sunLights[0].power",     power);
        shader->setValue("sunLights[0].direction", direction);
        shader->setValue("sunLights[0].diffuse",   diffuse);
        shader->setValue("sunLights[0].specular",  diffuse);
    }

    void kOffscreenRenderer::bindMaterialTextures(kMesh *mesh, kShader *shader)
    {
        const auto &textures = mesh->getMaterial()->getTextures();
        for (size_t i = 0; i < textures.size(); ++i)
        {
            kTexture *tex = textures[i];
            if (!tex) continue;

            if (tex->getType() == kTextureType::TEX_TYPE_2D)
                driver->bindTexture2D((int)i, tex->getTextureID());
            else if (tex->getType() == kTextureType::TEX_TYPE_CUBE)
                driver->bindTextureCube((int)i, tex->getTextureID());

            shader->setValue(tex->getTextureName().c_str(), (int)i); // sampler -> glUniform1i
            shader->setValue("has_" + tex->getTextureName(), true);
        }
    }

    void kOffscreenRenderer::unbindMaterialTextures(kMesh *mesh)
    {
        int count = (int)mesh->getMaterial()->getTextures().size();
        for (int i = count - 1; i >= 0; --i)
        {
            driver->unbindTexture2D(i);
            driver->unbindTextureCube(i);
        }
    }

    // -----------------------------------------------------------------------
    // saveToFile
    // -----------------------------------------------------------------------

    bool kOffscreenRenderer::saveToFile(const kString &filePath, bool includeAlpha,
                                        bool encodeSRGB, bool flipVertical) const
    {
        if (!fbo || !colorTex || filePath.empty()) return false;

        int rw = width  * ssaaScale;
        int rh = height * ssaaScale;

        std::vector<uint8_t> pixels((size_t)rw * (size_t)rh * 4);

        driver->bindFramebuffer(fbo);
        glReadPixels(0, 0, rw, rh, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        driver->unbindFramebuffer();

        auto encodeChannel = [](uint8_t v) -> uint8_t
        {
            const float c = (float)v / 255.0f;
            const float s = (c <= 0.0031308f)
                                ? (c * 12.92f)
                                : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
            return (uint8_t)std::lround(std::clamp(s, 0.0f, 1.0f) * 255.0f);
        };

        // Box-filter downsample from rw×rh → width×height, and flip vertically (GL bottom-left → top-left)
        const int channels = includeAlpha ? 4 : 3;
        std::vector<uint8_t> out((size_t)width * (size_t)height * (size_t)channels);
        for (int oy = 0; oy < height; ++oy)
        {
            // GL framebuffer rows are bottom-up. When flipVertical is false the
            // rows are written bottom-up so the PNG maps directly onto a GL
            // cubemap face uploaded without stb_image's vertical flip.
            int srcY = (flipVertical ? (height - 1 - oy) : oy) * ssaaScale;
            for (int ox = 0; ox < width; ++ox)
            {
                int srcX = ox * ssaaScale;
                int r = 0, g = 0, b = 0, a = 0;
                for (int dy = 0; dy < ssaaScale; ++dy)
                    for (int dx = 0; dx < ssaaScale; ++dx)
                    {
                        int idx = ((srcY + dy) * rw + (srcX + dx)) * 4;
                        r += pixels[idx + 0];
                        g += pixels[idx + 1];
                        b += pixels[idx + 2];
                        a += pixels[idx + 3];
                    }
                int s = ssaaScale * ssaaScale;
                int idx = (oy * width + ox) * channels;
                uint8_t R = static_cast<uint8_t>(r / s);
                uint8_t G = static_cast<uint8_t>(g / s);
                uint8_t B = static_cast<uint8_t>(b / s);
                if (encodeSRGB)
                {
                    R = encodeChannel(R);
                    G = encodeChannel(G);
                    B = encodeChannel(B);
                }
                out[idx + 0] = R;
                out[idx + 1] = G;
                out[idx + 2] = B;
                if (includeAlpha)
                    out[idx + 3] = static_cast<uint8_t>(a / s);
            }
        }

        // Determine format from extension
        kString ext = filePath;
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);

        int rowBytes = width * channels;
        if (ext.size() >= 4 && ext.substr(ext.size() - 4) == ".png")
            return stbi_write_png(filePath.c_str(), width, height, channels,
                                  out.data(), rowBytes) != 0;
        if (ext.size() >= 4 && ext.substr(ext.size() - 4) == ".jpg")
            return stbi_write_jpg(filePath.c_str(), width, height, channels,
                                  out.data(), 90) != 0;
        if (ext.size() >= 4 && ext.substr(ext.size() - 4) == ".bmp")
            return stbi_write_bmp(filePath.c_str(), width, height, channels,
                                  out.data()) != 0;
        if (ext.size() >= 4 && ext.substr(ext.size() - 4) == ".tga")
            return stbi_write_tga(filePath.c_str(), width, height, channels,
                                  out.data()) != 0;

        return false;
    }

    bool renderCubemapFaces(kWorld *world, kScene *scene,
                            const kVec3 &position, int resolution,
                            const kString &baseRelativePath,
                            const std::filesystem::path &projectPath,
                            kAssetManager *assetManager,
                            std::vector<std::string> *warnings,
                            bool staticMeshesOnly)
    {
        if (scene == nullptr)
            return false;
        if (kDriver::getCurrent() == nullptr)
        {
            if (warnings != nullptr)
                warnings->push_back("Reflection probe capture needs an active graphics context.");
            return false;
        }

        const int size = std::clamp(resolution, 32, 4096);
        kOffscreenRenderer offscreen(size, size, 1);
        offscreen.setAssetManager(assetManager);
        offscreen.setStaticMeshesOnly(staticMeshesOnly);
        offscreen.setBackgroundColor(kVec4(0.0f, 0.0f, 0.0f, 1.0f));

        const std::filesystem::path baseAbs = projectPath / baseRelativePath;
        std::error_code ec;
        std::filesystem::create_directories(baseAbs.parent_path(), ec);

        // Six 90-degree camera directions matching the standard GL cubemap
        // face layout. +X/-X/+Z/-Z use up=-Y, the usual capture convention for
        // GL cubemap faces.
        struct FaceView { kVec3 forward; kVec3 up; };
        static const FaceView kFaceViews[6] = {
            { kVec3( 1.0f,  0.0f,  0.0f), kVec3( 0.0f, -1.0f,  0.0f) }, // +X
            { kVec3(-1.0f,  0.0f,  0.0f), kVec3( 0.0f, -1.0f,  0.0f) }, // -X
            { kVec3( 0.0f,  1.0f,  0.0f), kVec3( 0.0f,  0.0f,  1.0f) }, // +Y
            { kVec3( 0.0f, -1.0f,  0.0f), kVec3( 0.0f,  0.0f, -1.0f) }, // -Y
            { kVec3( 0.0f,  0.0f,  1.0f), kVec3( 0.0f, -1.0f,  0.0f) }, // +Z
            { kVec3( 0.0f,  0.0f, -1.0f), kVec3( 0.0f, -1.0f,  0.0f) }, // -Z
        };
        static const char *kFaceSuffixes[6] = {
            "_px", "_nx", "_py", "_ny", "_pz", "_nz"
        };

        bool allOk = true;
        for (int face = 0; face < 6; ++face)
        {
            const kVec3 forward = glm::normalize(kFaceViews[face].forward);
            const kVec3 up      = glm::normalize(kFaceViews[face].up);
            const kVec3 right   = glm::normalize(glm::cross(forward, up));
            const kVec3 camUp   = glm::normalize(glm::cross(right, forward));

            kCamera faceCam;
            faceCam.setCameraType(kCameraType::CAMERA_TYPE_FREE);
            faceCam.setPosition(position);
            faceCam.setRotation(glm::normalize(glm::quat_cast(
                glm::mat3(right, camUp, -forward))));
            faceCam.setFOV(90.0f);
            faceCam.setAspectRatio(1.0f);
            faceCam.setNearClip(0.05f);
            faceCam.setFarClip(10000.0f);
            faceCam.calculateModelMatrix();

            offscreen.render(world, scene, &faceCam);

            const std::string file = baseRelativePath + kFaceSuffixes[face] + ".png";
            const std::filesystem::path absFile = projectPath / file;
            if (!offscreen.saveToFile(absFile.string(), false, true, false))
            {
                allOk = false;
                if (warnings != nullptr)
                    warnings->push_back("Failed to write reflection probe face '" +
                                        absFile.string() + "'.");
            }
        }
        return allOk;
    }
}
