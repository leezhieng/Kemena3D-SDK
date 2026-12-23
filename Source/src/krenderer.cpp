#include "krenderer.h"

// The two GL backends are mutually exclusive per platform:
//   * ES builds (Android / iOS / Web / embedded) have no desktop GL, so the
//     GL 3.3 driver — whose header pulls in <GL/glew.h> and <GL/gl.h> — is
//     excluded by CMake and must not be referenced here.
//   * Desktop builds exclude the ES driver for the mirror-image reason.
// KEMENA_GLES is defined by CMake for mobile / embedded targets.
#ifndef KEMENA_GLES
#include "kopengldriver.h"
#else
#include "kopenglesdriver.h"
#endif
#ifdef KEMENA_D3D11
#include "kdx11driver.h"
#endif
#include "kphysicsobject.h"
#include "kdecal.h"
#include "klightingprobe.h"
#include "ktexturecube.h"
#include "kscreenfx_opencl.h"
#include "koffscreenrenderer.h"
#include <algorithm>
#include <functional>
#include <fstream>
#include <cstring>
#include <cmath>
#include <utility>
#include "stb_image_write.h"

namespace kemena
{
    /**
     * @brief Builds the batching key for a hardware-instanced mesh.
     *
     * The key combines the mesh's stable instance key (source asset + sub-mesh
     * path) with its material/shader identity, so copies that look different
     * never get merged into one draw.
     */
    static kString instancedGroupKey(kMesh *mesh)
    {
        if (!mesh || !mesh->getHardwareInstanced() || mesh->getInstanceKey().empty())
            return kString();

        kMaterial *mat = mesh->getMaterial();
        if (!mat || !mat->getShader() || !mat->getShader()->getSupportsInstancing())
            return kString();

        uint32_t program = mat->getShader()->getShaderProgram();
        return mesh->getInstanceKey() + "|" + mesh->getMaterialUuid() + "|" +
               std::to_string(program);
    }

    /**
     * @brief World-space AABB of a probe group's authored unit-cube volume.
     *
     * Probe groups are empty objects whose transform (position/rotation/scale)
     * defines a box in local [-0.5, 0.5]^3. Meshes inside that box belong to
     * the group even when they are farther from a probe centre than the
     * probe's influence radius.
     */
    static void reflectionProbeGroupWorldBox(kObject *group, kVec3 &bmin, kVec3 &bmax)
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

    kRenderer::kRenderer()
    {
    }

    bool kRenderer::init(kWindow *window, kRendererType type)
    {
        if (window != nullptr)
            appWindow = window;

        renderType = type;

        if (renderType == kRendererType::RENDERER_GL)
        {
#ifndef KEMENA_GLES
            driver = new kOpenGLDriver();
#else
            // Desktop GL does not exist on ES platforms; fail loudly instead of
            // falling back silently, which would mask a porting mistake.
            std::cout << "[kRenderer] RENDERER_GL is unavailable in an OpenGL ES "
                         "build. Use RENDERER_GLES."
                      << std::endl;
            return false;
#endif
        }
        else if (renderType == kRendererType::RENDERER_GLES)
        {
#ifdef KEMENA_GLES
            driver = new kOpenGLESDriver();
#else
            // Explicit failure rather than a silent fallback: on desktop the
            // ES driver is not compiled in, and pretending it initialised would
            // hide a genuine porting mistake.
            std::cout << "[kRenderer] RENDERER_GLES was requested but this build "
                         "has no OpenGL ES backend (KEMENA_GLES undefined). "
                         "Desktop targets must use RENDERER_GL or RENDERER_D3D11."
                      << std::endl;
            return false;
#endif
        }
#ifdef KEMENA_D3D11
        else if (renderType == kRendererType::RENDERER_D3D11)
        {
            driver = new kDX11Driver();
        }
#endif

        if (driver != nullptr)
        {
            if (!driver->init(window))
            {
                delete driver;
                driver = nullptr;
                return false;
            }
            kDriver::setCurrent(driver);

            if (window != nullptr)
            {
                fboWidth = window->getWindowWidth();
                fboHeight = window->getWindowHeight();
            }
        }

        return true;
    }

    bool kRenderer::initShared(kWindow *window, kDriver *sharedDriver, kRendererType type)
    {
        if (sharedDriver == nullptr)
            return false;

        if (window != nullptr)
            appWindow = window;

        renderType = type;

        // Adopt the existing driver/context without taking ownership. Sharing the
        // context (rather than creating one) is what lets this renderer draw the
        // meshes uploaded by the owning renderer — VAOs are context-local.
        driver = sharedDriver;
        ownsDriver = false;

        kDriver::setCurrent(driver);

        if (window != nullptr)
        {
            fboWidth = window->getWindowWidth();
            fboHeight = window->getWindowHeight();
        }

        return true;
    }

    void kRenderer::destroy()
    {
        if (driver == nullptr)
            return;

        if (planarReflectionRenderer != nullptr)
        {
            delete planarReflectionRenderer;
            planarReflectionRenderer = nullptr;
        }
        planarReflectionTexture = 0;
        planarReflectionActive = false;

        if (enableScreenBuffer)
        {
            if (fboMsaa)
            {
                driver->deleteFramebuffer(fboMsaa);
                fboMsaa = 0;
            }
            if (fboTexColorMsaa)
            {
                driver->deleteFBOTexture(fboTexColorMsaa);
                fboTexColorMsaa = 0;
            }
            if (rboDepthMsaa)
            {
                driver->deleteRenderbuffer(rboDepthMsaa);
                rboDepthMsaa = 0;
            }

            if (fbo)
            {
                driver->deleteFramebuffer(fbo);
                fbo = 0;
            }
            if (fboTexColor)
            {
                driver->deleteFBOTexture(fboTexColor);
                fboTexColor = 0;
            }
            if (rboDepth)
            {
                driver->deleteRenderbuffer(rboDepth);
                rboDepth = 0;
            }

            if (quadVao)
            {
                driver->deleteVertexArray(quadVao);
                quadVao = 0;
            }
            if (quadVbo)
            {
                driver->deleteBuffer(quadVbo);
                quadVbo = 0;
            }
            if (quadEbo)
            {
                driver->deleteBuffer(quadEbo);
                quadEbo = 0;
            }
            if (worldUiVao)
            {
                driver->deleteVertexArray(worldUiVao);
                worldUiVao = 0;
            }
            if (worldUiVbo)
            {
                driver->deleteBuffer(worldUiVbo);
                worldUiVbo = 0;
            }
        }

        if (enableShadow)
        {
            if (shadowFbo)
            {
                driver->deleteFramebuffer(shadowFbo);
                shadowFbo = 0;
            }
            if (shadowTexArray)
            {
                driver->deleteFBOTexture(shadowTexArray);
                shadowTexArray = 0;
            }
            if (dynamicShadowFbo)
            {
                driver->deleteFramebuffer(dynamicShadowFbo);
                dynamicShadowFbo = 0;
            }
            if (dynamicShadowTexArray)
            {
                driver->deleteFBOTexture(dynamicShadowTexArray);
                dynamicShadowTexArray = 0;
            }
            if (localShadowFbo)
            {
                driver->deleteFramebuffer(localShadowFbo);
                localShadowFbo = 0;
            }
            if (localShadowTexArray)
            {
                driver->deleteFBOTexture(localShadowTexArray);
                localShadowTexArray = 0;
            }
        }

        if (fogNoiseTex3D)
        {
            driver->deleteTexture(fogNoiseTex3D);
            fogNoiseTex3D = 0;
        }

        if (enablePicking)
        {
            if (pickFbo)
            {
                driver->deleteFramebuffer(pickFbo);
                pickFbo = 0;
            }
            if (pickFboTex)
            {
                driver->deleteFBOTexture(pickFboTex);
                pickFboTex = 0;
            }
            if (pickRboDepth)
            {
                driver->deleteRenderbuffer(pickRboDepth);
                pickRboDepth = 0;
            }
        }

        // Screen-space effect targets.
        auto releaseEffectTarget = [&](uint32_t &fbo, uint32_t &tex)
        {
            if (fbo) { driver->deleteFramebuffer(fbo); fbo = 0; }
            if (tex) { driver->deleteFBOTexture(tex); tex = 0; }
        };
        releaseEffectTarget(fboPost, fboTexPost);
        releaseEffectTarget(fboAO, fboTexAO);
        releaseEffectTarget(fboGI, fboTexGI);
        releaseEffectTarget(fboSSR, fboTexSSR);
        releaseEffectTarget(fboSSRMask, fboTexSSRMask);
        if (rboSSRMaskDepth)
        {
            driver->deleteRenderbuffer(rboSSRMaskDepth);
            rboSSRMaskDepth = 0;
        }
        if (ssrMaskShader)
        {
            delete ssrMaskShader;
            ssrMaskShader = nullptr;
        }
        releaseEffectTarget(fboBloomA, fboTexBloomA);
        releaseEffectTarget(fboBloomB, fboTexBloomB);
        releaseEffectTarget(fboMotion, fboTexMotion);
        releaseEffectTarget(fboGodRays, fboTexGodRays);
        releaseEffectTarget(fboTAA[0], fboTexTAA[0]);
        releaseEffectTarget(fboTAA[1], fboTexTAA[1]);
        releaseEffectTarget(fboFXAA, fboTexFXAA);
        releaseEffectTarget(fboFinal, fboTexFinal);

        if (outlineShader)
        {
            delete outlineShader;
            outlineShader = nullptr;
        }

        if (debugAlbedoShader)
        {
            delete debugAlbedoShader;
            debugAlbedoShader = nullptr;
        }
        if (debugNormalsShader)
        {
            delete debugNormalsShader;
            debugNormalsShader = nullptr;
        }
        if (debugWireShader)
        {
            delete debugWireShader;
            debugWireShader = nullptr;
        }
        if (debugDepthShader)
        {
            delete debugDepthShader;
            debugDepthShader = nullptr;
        }
        if (debugPickShader)
        {
            delete debugPickShader;
            debugPickShader = nullptr;
        }

        if (debugLineShader)
        {
            delete debugLineShader;
            debugLineShader = nullptr;
        }
        if (debugLineVao)
        {
            driver->deleteVertexArray(debugLineVao);
            debugLineVao = 0;
        }
        if (debugLineVbo)
        {
            driver->deleteBuffer(debugLineVbo);
            debugLineVbo = 0;
        }

        if (probePreviewShader)
        {
            delete probePreviewShader;
            probePreviewShader = nullptr;
        }
        if (probeSphereVao)
        {
            driver->deleteVertexArray(probeSphereVao);
            probeSphereVao = 0;
        }
        if (probeSphereVbo)
        {
            driver->deleteBuffer(probeSphereVbo);
            probeSphereVbo = 0;
        }
        probeSphereVertexCount = 0;

        // A driver supplied through initShared() is owned by another renderer and
        // backs a shared context, so it must not be destroyed or deleted here.
        if (ownsDriver)
        {
            driver->destroy();
            delete driver;
        }
        driver = nullptr;
    }

    void kRenderer::setEngineInfo(const kString name, uint32_t version)
    {
        engineName = name;
        engineVersion = version;
    }

    kWindow *kRenderer::getWindow()
    {
        return appWindow;
    }

    kDriver *kRenderer::getDriver()
    {
        return driver;
    }

    void kRenderer::clear()
    {
        if (enableScreenBuffer)
            driver->bindFramebuffer(fboMsaa);
        else
            driver->unbindFramebuffer();

        driver->setClearColor(clearColor.r, clearColor.g, clearColor.b, clearColor.a);
        driver->clear(true, true, true);
        driver->unbindFramebuffer();
    }

    // ---------------------------------------------------------------------------
    // Debug / render-mode visualization
    // ---------------------------------------------------------------------------

    // Shared vertex shader for all debug modes.
    // Outputs: vTexCoord, vNormal (world-space), vFragPos.
    static const char *kDebugVS = R"(
#version 330 core
layout(location = 0) in vec3 vertexPosition;
layout(location = 2) in vec2 vertexTexCoord;
layout(location = 3) in vec3 vertexNormal;
layout(location = 6) in ivec4 boneIDs;
layout(location = 7) in vec4  weights;
layout(location = 8)  in vec3 morphPosition0;
layout(location = 9)  in vec3 morphPosition1;
layout(location = 10) in vec3 morphPosition2;
layout(location = 11) in vec3 morphPosition3;
layout(location = 12) in vec3 morphNormal0;
layout(location = 13) in vec3 morphNormal1;
layout(location = 14) in vec3 morphNormal2;
layout(location = 15) in vec3 morphNormal3;

uniform mat4 modelMatrix;
uniform mat4 viewMatrix;
uniform mat4 projectionMatrix;

const int MAX_BONES         = 128;
const int MAX_BONE_INFLUENCE = 4;
const int MAX_MORPH_TARGETS  = 4;
uniform mat4 finalBonesMatrices[MAX_BONES];
uniform float morphWeights[MAX_MORPH_TARGETS];

out vec2 vTexCoord;
out vec3 vNormal;

void main()
{
    vec3 morphedPosition = vertexPosition;
    vec3 morphedNormal   = vertexNormal;
    morphedPosition += morphWeights[0] * morphPosition0;
    morphedNormal   += morphWeights[0] * morphNormal0;
    morphedPosition += morphWeights[1] * morphPosition1;
    morphedNormal   += morphWeights[1] * morphNormal1;
    morphedPosition += morphWeights[2] * morphPosition2;
    morphedNormal   += morphWeights[2] * morphNormal2;
    morphedPosition += morphWeights[3] * morphPosition3;
    morphedNormal   += morphWeights[3] * morphNormal3;

    vec4  pos = vec4(0.0);
    vec3  n   = vec3(0.0);
    float tw  = 0.0;

    for (int i = 0; i < MAX_BONE_INFLUENCE; i++)
    {
        int  id = boneIDs[i];
        float w = weights[i];
        if (id < 0 || w <= 0.0) continue;
        if (id >= MAX_BONES) { pos = vec4(0.0); n = vec3(0.0); break; }
        pos += finalBonesMatrices[id] * vec4(morphedPosition, 1.0) * w;
        n   += mat3(transpose(inverse(finalBonesMatrices[id]))) * morphedNormal * w;
        tw  += w;
    }
    if (tw == 0.0) { pos = vec4(morphedPosition, 1.0); n = morphedNormal; }

    vTexCoord = vertexTexCoord;
    vNormal   = normalize(mat3(transpose(inverse(modelMatrix))) * n);
    gl_Position = projectionMatrix * viewMatrix * modelMatrix * pos;
}
)";

    // Albedo mode — sample first texture or fall back to diffuse color.
    static const char *kDebugAlbedoFS = R"(
#version 330 core
in vec2 vTexCoord;
out vec4 fragColor;

uniform sampler2D debugTex;
uniform bool      hasDebugTex;
uniform vec3      diffuseColor;

void main()
{
    // Albedo-only: unlit base colour. When a map is present the tint (default
    // white) modulates it, matching the material's authored albedo.
    if (hasDebugTex)
        fragColor = vec4(diffuseColor * texture(debugTex, vTexCoord).rgb, 1.0);
    else
        fragColor = vec4(diffuseColor, 1.0);
}
)";

    // Normals mode — world-space normal as RGB.
    static const char *kDebugNormalsFS = R"(
#version 330 core
in vec3 vNormal;
out vec4 fragColor;

void main()
{
    fragColor = vec4(vNormal * 0.5 + 0.5, 1.0);
}
)";

    // Wireframe mode — flat light-grey fill (used with GL_LINE polygon mode).
    static const char *kDebugWireFS = R"(
#version 330 core
out vec4 fragColor;
void main() { fragColor = vec4(0.85, 0.85, 0.85, 1.0); }
)";

    // Depth mode — linearized depth as greyscale.
    static const char *kDebugDepthFS = R"(
#version 330 core
out vec4 fragColor;
uniform float near;
uniform float far;

void main()
{
    float z = gl_FragCoord.z * 2.0 - 1.0;
    float d = (2.0 * near * far) / (far + near - z * (far - near));
    float lin = clamp(d / far, 0.0, 1.0);
    fragColor = vec4(vec3(lin), 1.0);
}
)";

    // Full-screen quad VS (layout 0=pos, 1=UV) — shared by outline and pick-display passes.
    static const char *kOutlineVS = R"(
#version 330 core
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aTexCoord;
out vec2 texCoord;
void main()
{
    texCoord    = aTexCoord;
    gl_Position = vec4(aPos, 0.0, 1.0);
}
)";

    // Object IDs display FS — hashes each object's integer ID to a bright,
    // hue-varied color so every object is visually distinct in the viewport.
    static const char *kPickDisplayFS = R"(
#version 330 core
in vec2 texCoord;
out vec4 fragColor;
uniform sampler2D pickTex;

vec3 idToColor(int id)
{
    if (id == 0) return vec3(0.0);
    // Golden-ratio hash → uniform hue distribution across all IDs
    float h = fract(float(id) * 0.618033988749895);
    // HSV (h, 0.75, 1.0) → RGB
    vec3 p = abs(fract(vec3(h) + vec3(1.0, 2.0/3.0, 1.0/3.0)) * 6.0 - 3.0);
    return mix(vec3(1.0), clamp(p - 1.0, 0.0, 1.0), 0.75);
}

void main()
{
    vec3 rgb = texture(pickTex, texCoord).rgb;
    int id = int(rgb.r * 255.0 + 0.5)
           + int(rgb.g * 255.0 + 0.5) * 256
           + int(rgb.b * 255.0 + 0.5) * 65536;
    fragColor = vec4(idToColor(id), 1.0);
}
)";

    // ID-boundary outline FS — draws outline where selected pixels border non-selected.
    static const char *kOutlineFS = R"(
#version 330 core
in vec2 texCoord;
out vec4 fragColor;

uniform sampler2D pickTex;
uniform vec2      viewportSize;
uniform int       selectedIds[256];
uniform int       numSelected;
uniform vec4      outlineColor;
uniform int       outlinePixels;

bool isSelected(vec3 rgb)
{
    int id = int(rgb.r * 255.0 + 0.5)
           + int(rgb.g * 255.0 + 0.5) * 256
           + int(rgb.b * 255.0 + 0.5) * 65536;
    if (id == 0) return false;
    for (int i = 0; i < numSelected; i++)
        if (selectedIds[i] == id) return true;
    return false;
}

void main()
{
    vec2 texel       = 1.0 / viewportSize;
    vec3 centerRgb   = texture(pickTex, texCoord).rgb;
    bool centerSel   = isSelected(centerRgb);

    // Interior of a selected object — no outline.
    if (centerSel) { fragColor = vec4(0.0); return; }

    // Any NON-selected pixel (the sky background OR another object) that sits
    // next to a selected pixel is an edge of the selection — draw the outline
    // there. This outlines the full visible silhouette regardless of what is
    // behind the selected object.
    bool nearSelected = false;
    for (int dx = -outlinePixels; dx <= outlinePixels && !nearSelected; dx++)
    {
        for (int dy = -outlinePixels; dy <= outlinePixels && !nearSelected; dy++)
        {
            float dist = length(vec2(float(dx), float(dy)));
            if (dist < 0.5 || dist > float(outlinePixels) + 0.5) continue;
            if (isSelected(texture(pickTex, texCoord + vec2(float(dx), float(dy)) * texel).rgb))
                nearSelected = true;
        }
    }

    fragColor = nearSelected ? outlineColor : vec4(0.0);
}
)";

    void kRenderer::renderPlanarReflection(kWorld *world, kScene *scene, int width, int height)
    {
        planarReflectionActive = false;
        planarReflectionTexture = 0;

        if (driver == nullptr || world == nullptr || scene == nullptr ||
            width <= 0 || height <= 0)
            return;
        // The offscreen mirror renderer uses the GL driver path.
        if (renderType == kRendererType::RENDERER_D3D11)
            return;

        kCamera *camera = world->getMainCamera();
        if (camera == nullptr || !camera->getPlanarReflection())
            return;
        if (!camera->getPlanarReflectStatic() && !camera->getPlanarReflectDynamic())
            return;

        kCamera *mirror = camera->updatePlanarReflectionCamera();
        if (mirror == nullptr)
            return;

        kVec3 planePoint, planeNormal;
        camera->getPlanarReflectionPlane(planePoint, planeNormal);

        // Half-resolution target keeps the extra scene pass cheap; the mirror
        // image is sampled projectively by the lit shaders on the reflector.
        const int rtWidth = std::max(1, width / 2);
        const int rtHeight = std::max(1, height / 2);
        if (planarReflectionRenderer == nullptr)
            planarReflectionRenderer = new kOffscreenRenderer(rtWidth, rtHeight, 1);
        if (planarReflectionRenderer->getWidth() != rtWidth ||
            planarReflectionRenderer->getHeight() != rtHeight)
            planarReflectionRenderer->resize(rtWidth, rtHeight);

        planarReflectionRenderer->setReflectionFilters(
            camera->getPlanarReflectStatic(), camera->getPlanarReflectDynamic());
        planarReflectionRenderer->setShadowsEnabled(false);
        mirror->setAspectRatio((float)rtWidth / (float)rtHeight);

        // Oblique near plane: clip the reflector surface (and geometry within
        // planarClip of it) out of the mirrored view so the floor cannot
        // occlude its own reflection. The normal points into the scene.
        const float clipOffset = std::max(0.0f, camera->getPlanarClip());
        const kVec4 clipPlane(planeNormal,
                              -glm::dot(planeNormal, planePoint) - clipOffset);
        planarReflectionRenderer->setClipPlane(true, clipPlane);
        planarReflectionRenderer->render(world, scene, mirror);
        planarReflectionRenderer->setClipPlane(false);

        const uint32_t tex = planarReflectionRenderer->getTexture();
        if (tex == 0)
            return;

        // [TEMP DIAGNOSTIC] Planar reflection state + mirror target contents.
        {
            static int s_planarDbg = 0;
            if (s_planarDbg < 1000)
            {
                ++s_planarDbg;
                if (s_planarDbg <= 3 || (s_planarDbg % 15) == 0)
                {
                    const kVec3 mp = mirror->getGlobalPosition();
                    std::ofstream log("d:/Projects/Kemena3D/planar_debug.log", std::ios::app);
                    log << "planar cam='" << camera->getName() << "'"
                        << " plane=(" << planePoint.x << "," << planePoint.y << "," << planePoint.z << ")"
                        << " n=(" << planeNormal.x << "," << planeNormal.y << "," << planeNormal.z << ")"
                        << " dist=" << camera->getPlanarReflectorDistance()
                        << " clip=" << camera->getPlanarClip()
                        << " mirror=(" << mp.x << "," << mp.y << "," << mp.z << ")"
                        << " rt=" << rtWidth << "x" << rtHeight
                        << " tex=" << tex
                        << " static=" << camera->getPlanarReflectStatic()
                        << " dynamic=" << camera->getPlanarReflectDynamic() << "\n";
                }
            }
            static int s_planarRead = 0;
            if (s_planarRead < 2)
            {
                ++s_planarRead;
                std::vector<float> px;
                if (driver->readTexture2DRGBAFloat(tex, rtWidth, rtHeight, px) && !px.empty())
                {
                    double r = 0.0, g = 0.0, b = 0.0;
                    int count = 0;
                    for (size_t i = 0; i + 3 < px.size(); i += 4 * 97)
                    {
                        r += px[i]; g += px[i + 1]; b += px[i + 2]; ++count;
                    }
                    if (count > 0)
                    {
                        std::ofstream log("d:/Projects/Kemena3D/planar_debug.log", std::ios::app);
                        log << "planarRT avg=(" << (r / count) << "," << (g / count) << "," << (b / count)
                            << ") samples=" << count << "\n";
                    }
                }
            }
        }

        planarReflectionTexture = tex;
        planarReflectionViewProjection =
            mirror->getProjectionMatrix() * mirror->getViewMatrix();
        planarReflectionPlanePoint = planePoint;
        planarReflectionPlaneNormal = planeNormal;
        planarReflectionClip = std::max(0.0001f, camera->getPlanarClip());
        planarReflectionActive = true;
    }

    void kRenderer::render(kWorld *world, kScene *scene, int x, int y, int width, int height, float deltaTime, bool autoClearSwapWindow)
    {
        if (frameId > 999999999999)
            frameId = 0;
        else
            frameId++;

        // Remember the camera and scene so renderScreenPost() can reconstruct
        // view space and render the SSR material reflectivity mask.
        screenPostCamera = world != nullptr ? world->getMainCamera() : nullptr;
        screenPostScene = scene;
        if (deltaTime > 0.0f)
            lastRenderDeltaTime = deltaTime;
        // Animated light cookies scroll their UVs with this clock. Clamp the
        // step like the lens effects so a long frame hitch does not jump the
        // pattern across the scene.
        lightCookieTime += glm::clamp(deltaTime, 0.0f, 0.25f);

        // Primary directional light, used by the post pass for contact shadows
        // and screen-space fog scattering. The direction follows the same
        // convention as the mesh shading path (direction the light travels).
        screenPostSunDirection = kVec3(0.0f, -1.0f, 0.0f);
        screenPostSunColor = kVec3(1.0f, 1.0f, 1.0f);
        if (scene != nullptr)
        {
            for (kLight *light : scene->getLights())
            {
                if (light == nullptr || !light->getActive() ||
                    light->getLightType() != LIGHT_TYPE_SUN)
                    continue;
                light->calculateModelMatrix();
                screenPostSunDirection =
                    glm::normalize(light->getGlobalRotation() * kVec3(0.0f, -1.0f, 0.0f));
                screenPostSunColor = light->getDiffuseColor() * std::max(0.05f, light->getPower());
                break;
            }
        }

        // Collect baked probes once per scene render. They are queried while
        // drawing meshes (nearest probe per mesh) and never own GPU resources.
        lightProbeCache.clear();
        reflectionProbeCache.clear();
        if (scene != nullptr && scene->getRootNode() != nullptr)
            collectLightingProbes(scene->getRootNode(), true);

        // Terrain sizes its own shadow map: the PCF kernel below is derived from
        // each tile's world size, so the texel density has to scale with the
        // terrain too instead of inheriting the scene's shadow_map_resolution.
        // This overrides the authored setting while a terrain is present.
        setTerrainShadowResolution(computeTerrainShadowResolution(scene));

#ifdef KEMENA_D3D11
        // Backends that own a swap chain (D3D11) must recreate their back buffer
        // when the OS window changes size.  This is deliberately D3D11-only: the
        // OpenGL backends draw into the window's default framebuffer, which SDL
        // already resizes for them, so their behaviour is untouched.  The driver
        // itself ignores unchanged or non-positive sizes.
        if (renderType == kRendererType::RENDERER_D3D11 && driver != nullptr && appWindow != nullptr)
            driver->resizeSwapChain(appWindow->getWindowWidth(), appWindow->getWindowHeight());
#endif

        // Real-time planar reflection: render the mirrored view before the main
        // pass so the lit shaders can sample this frame's target.
        planarReflectionActive = false;
        planarReflectionTexture = 0;
        renderPlanarReflection(world, scene, width, height);

        // Local shadow state is rebuilt every frame. -1 means the lit shaders
        // skip spot/point shadow sampling entirely.
        spotShadowLightIndex = -1;
        pointShadowLightIndex = -1;

        // Render shadow scene (cascaded shadow mapping)
        if (enableShadow && shadowShader != nullptr && world->getMainCamera() != nullptr)
        {
            // Keep the cascade array in step with the effective (possibly
            // terrain-driven) resolution before the pass samples/sets it.
            if (shadowTexArray == 0 ||
                allocatedShadowResolution != getEffectiveShadowResolution())
                rebuildShadowResources(getEffectiveShadowResolution());

            kCamera *shadowCam = world->getMainCamera();
            float camNear = shadowCam->getNearClip();
            float camFar = shadowCam->getFarClip();
            kMat4 camView = shadowCam->getViewMatrix();

            // Practical split scheme: blend logarithmic and uniform by lambda.
            const int cascCount = std::max(1, std::min(shadowCascadeCount, kMaxShadowCascades));
            const float lambda = shadowSplitLambda;
            for (int i = 0; i < cascCount; ++i)
            {
                float ratio = (float)(i + 1) / (float)cascCount;
                float cLog = camNear * std::pow(camFar / camNear, ratio);
                float cUni = camNear + (camFar - camNear) * ratio;
                cascadeSplits[i] = lambda * cLog + (1.0f - lambda) * cUni;
            }

            // Find first active sun light
            kVec3 lightDir(0.0f, -1.0f, 0.0f);
            bool hasSun = false;
            for (size_t i = 0; i < scene->getLights().size(); ++i)
            {
                kLight *lt = scene->getLights().at(i);
                if (lt && lt->getActive() && lt->getLightType() == kLightType::LIGHT_TYPE_SUN &&
                    lt->getCastShadows())
                {
                    // Refresh the sun's world transform so a nested sun light
                    // inherits its parent chain's rotation.
                    lt->calculateModelMatrix();
                    lightDir = glm::normalize(lt->getGlobalRotation() * kVec3(0.0f, -1.0f, 0.0f));
                    hasSun = true;
                    break;
                }
            }

            if (hasSun)
            {
                kVec3 up = (std::abs(glm::dot(lightDir, kVec3(0, 1, 0))) > 0.99f)
                               ? kVec3(1, 0, 0)
                               : kVec3(0, 1, 0);

                driver->bindFramebuffer(shadowFbo);
                driver->setDepthTest(true);

                for (int cascade = 0; cascade < cascCount; ++cascade)
                {
                    driver->bindFramebuffer(shadowFbo);
                    float splitNear = (cascade == 0) ? camNear : cascadeSplits[cascade - 1];
                    float splitFar = cascadeSplits[cascade];

                    // World-space corners of this cascade's view sub-frustum.
                    kMat4 subProj = glm::perspective(
                        glm::radians(shadowCam->getFOV()),
                        shadowCam->getAspectRatio(),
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

                    // Bounding sphere of the slice. Its radius is used for the
                    // depth range and culling; the projection below is fit to
                    // the slice's light-space AABB instead of this sphere so the
                    // shadow map is used edge-to-edge in both axes.
                    kVec3 center(0.0f);
                    for (int c = 0; c < 8; ++c)
                        center += corners[c];
                    center /= 8.0f;
                    float radius = 0.0f;
                    for (int c = 0; c < 8; ++c)
                        radius = std::max(radius, glm::length(corners[c] - center));
                    radius = std::ceil(radius * 16.0f) / 16.0f; // quantise to steady it further

                    // Tight box fit in a world-anchored light-space frame. Using
                    // a rotation-only light view here means the bounds below are
                    // independent of the camera's world position. The box centre
                    // is then snapped to the map's texel grid and moved to the
                    // view's XY origin, so static geometry stays aligned to the
                    // shadow-map texels as the camera translates.
                    const int mapResolution = getEffectiveShadowResolution();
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

                    // Quantise the box size so the texel density stays steady as
                    // the camera moves, then grow each axis by one shadow-map
                    // texel. That margin guarantees the snapped box still
                    // contains every corner of the slice.
                    const float quantum = 1.0f / 16.0f;
                    float width = std::ceil(std::max(maxX - minX, quantum) / quantum) * quantum;
                    float height = std::ceil(std::max(maxY - minY, quantum) / quantum) * quantum;
                    const float resMargin = (mapResolution > 1)
                        ? (float)mapResolution / (float)(mapResolution - 1)
                        : 2.0f;
                    width *= resMargin;
                    height *= resMargin;

                    const float texelX = width / (float)std::max(1, mapResolution);
                    const float texelY = height / (float)std::max(1, mapResolution);
                    const float snappedX =
                        std::round(((minX + maxX) * 0.5f) / texelX) * texelX;
                    const float snappedY =
                        std::round(((minY + maxY) * 0.5f) / texelY) * texelY;

                    // Move the snapped XY centre to the light view's origin,
                    // keeping the slice's depth centre from the sphere. The
                    // sphere radius still covers the slice's depth extent.
                    const kVec3 centerLS = kVec3(lightRot * kVec4(center, 1.0f));
                    const kVec3 boxCenterLS(snappedX, snappedY, centerLS.z);
                    const kVec3 boxCenter = kVec3(lightRotInv * kVec4(boxCenterLS, 1.0f));

                    // Pull the eye well back along the light so casters between the
                    // light and the slice are still captured.
                    const float zExtent = radius * 6.0f;
                    kVec3 eye = boxCenter - lightDir * zExtent;
                    kMat4 lightView = glm::lookAt(eye, boxCenter, up);
                    const float halfW = width * 0.5f;
                    const float halfH = height * 0.5f;
                    kMat4 lightProj = glm::ortho(-halfW, halfW, -halfH, halfH,
                                                 0.0f, 2.0f * zExtent);
                    lightSpaceMatrices[cascade] = lightProj * lightView;

                    // Render the scene depth into this cascade's array layer.
                    driver->attachFBODepthTextureLayer(shadowFbo, shadowTexArray, cascade);
                    driver->setViewport(0, 0, mapResolution, mapResolution);
                    driver->clear(false, true, false);
                    shadowShader->use();
                    renderSceneGraphShadow(world, scene, scene->getRootNode(),
                                           lightSpaceMatrices[cascade], lightView,
                                           std::max(halfW, halfH), zExtent, deltaTime);
                    shadowShader->unuse();

                    // Second, lower-resolution cascade layer containing only
                    // non-static casters. Static lightmapped receivers sample
                    // this map so dynamic drop shadows are applied without
                    // double-applying the baked static occlusion.
                    if (dynamicShadowTexArray != 0 && dynamicShadowFbo != 0)
                    {
                        const int dynRes = std::max(256, mapResolution / 2);
                        driver->bindFramebuffer(dynamicShadowFbo);
                        driver->attachFBODepthTextureLayer(dynamicShadowFbo,
                                                           dynamicShadowTexArray, cascade);
                        driver->setViewport(0, 0, dynRes, dynRes);
                        driver->clear(false, true, false);
                        shadowShader->use();
                        renderSceneGraphShadow(world, scene, scene->getRootNode(),
                                               lightSpaceMatrices[cascade], lightView,
                                               std::max(halfW, halfH), zExtent, deltaTime,
                                               true);
                        shadowShader->unuse();
                    }
                }
            }
        }

        // -------------------------------------------------------------
        // Local drop shadows: first shadow-casting spot + first point light.
        // One 7-layer depth array: layer 0 is the spot map, layers 1..6 are
        // the six cube faces of the point light. The array is bound in a high
        // texture unit (16+) so it never collides with the 0..15 manager.
        // -------------------------------------------------------------
        if (enableShadow && shadowShader != nullptr && world->getMainCamera() != nullptr)
        {
            if (!localShadowSupported && driver->getMaxTextureUnits() > localShadowTextureUnit)
                localShadowSupported = true;

            if (localShadowSupported)
            {
                if (localShadowTexArray == 0)
                {
                    localShadowTexArray = driver->createFBODepthTextureArray(
                        kLocalShadowResolution, kLocalShadowResolution, kLocalShadowLayers);
                    if (localShadowFbo == 0)
                        localShadowFbo = driver->createFramebuffer();
                    if (localShadowTexArray != 0 && localShadowFbo != 0)
                    {
                        // Depth-only pass: do not rely on whatever depth state
                        // the previous frame's post pass left behind. Without
                        // depth test/write the shadow map keeps the last-drawn
                        // surface instead of the nearest caster.
                        driver->setDepthTest(true);
                        driver->setDepthWrite(true);
                        driver->setBlend(false);
                        driver->setCullFace(true);
                        driver->bindFramebuffer(localShadowFbo);
                        driver->attachFBODepthTextureLayer(localShadowFbo, localShadowTexArray, 0);
                        if (!driver->isFramebufferComplete())
                        {
                            std::cerr << "Local shadow framebuffer is incomplete" << std::endl;
                            driver->deleteFBOTexture(localShadowTexArray);
                            localShadowTexArray = 0;
                            localShadowSupported = false;
                        }
                        driver->unbindFramebuffer();
                    }
                    else
                    {
                        localShadowSupported = false;
                    }
                }

                if (localShadowSupported && localShadowTexArray != 0)
                {
                    // Pick the first active shadow-casting light of each type.
                    // The index must match the main pass's light-array index.
                    int spotCounter = 0, pointCounter = 0;
                    int spotShadowIdx = -1, pointShadowIdx = -1;
                    kLight *spotLight = nullptr;
                    kLight *pointLight = nullptr;
                    for (kLight *lt : scene->getLights())
                    {
                        if (lt == nullptr || !lt->getActive())
                            continue;
                        if (lt->getLightType() == LIGHT_TYPE_SPOT)
                        {
                            if (spotShadowIdx < 0 && lt->getCastShadows())
                            {
                                spotShadowIdx = spotCounter;
                                spotLight = lt;
                            }
                            ++spotCounter;
                        }
                        else if (lt->getLightType() == LIGHT_TYPE_POINT)
                        {
                            if (pointShadowIdx < 0 && lt->getCastShadows())
                            {
                                pointShadowIdx = pointCounter;
                                pointLight = lt;
                            }
                            ++pointCounter;
                        }
                    }

                    const float shadowNear = 0.05f;

                    if (spotLight != nullptr && spotShadowIdx < 32)
                    {
                        spotLight->calculateModelMatrix();
                        const kVec3 lightPos = spotLight->getGlobalPosition();
                        const kVec3 lightDir = glm::normalize(
                            spotLight->getGlobalRotation() * kVec3(0.0f, -1.0f, 0.0f));
                        const float outerCos = glm::clamp(spotLight->getOuterCutOff(), -1.0f, 1.0f);
                        const float halfFov = glm::acos(outerCos) + glm::radians(2.0f);
                        const float fov = glm::clamp(2.0f * halfFov,
                                                     glm::radians(1.0f), glm::radians(170.0f));
                        float shadowFar = spotLight->getShadowDistance();
                        if (shadowFar <= 0.0f)
                            shadowFar = spotLight->getDistance() > 0.0f
                                            ? spotLight->getDistance()
                                            : 50.0f;
                        shadowFar = std::max(shadowFar, 0.2f);

                        const kVec3 up = (std::abs(glm::dot(lightDir, kVec3(0, 1, 0))) > 0.99f)
                                             ? kVec3(1, 0, 0)
                                             : kVec3(0, 1, 0);
                        const kMat4 lightView = glm::lookAt(lightPos, lightPos + lightDir, up);
                        const kMat4 lightProj = glm::perspective(fov, 1.0f, shadowNear, shadowFar);
                        const kMat4 lightSpace = lightProj * lightView;

                        driver->setDepthTest(true);
                        driver->setDepthWrite(true);
                        driver->setBlend(false);
                        driver->setCullFace(true);
                        driver->bindFramebuffer(localShadowFbo);
                        driver->attachFBODepthTextureLayer(localShadowFbo, localShadowTexArray, 0);
                        driver->setViewport(0, 0, kLocalShadowResolution, kLocalShadowResolution);
                        driver->clear(false, true, false);
                        shadowShader->use();
                        // Pass a generous culling bound: a perspective slice has
                        // no orthographic box, so keep every caster in range.
                        renderSceneGraphShadow(world, scene, scene->getRootNode(),
                                               lightSpace, lightView, shadowFar, shadowFar,
                                               deltaTime);
                        shadowShader->unuse();

                        spotShadowMatrix = lightSpace;
                        spotShadowLightIndex = spotShadowIdx;
                    }

                    if (pointLight != nullptr && pointShadowIdx < 32)
                    {
                        pointLight->calculateModelMatrix();
                        const kVec3 lightPos = pointLight->getGlobalPosition();
                        float shadowFar = pointLight->getShadowDistance() > 0.0f
                                              ? pointLight->getShadowDistance()
                                              : 50.0f;
                        shadowFar = std::max(shadowFar, 0.2f);

                        // OpenGL-style cube face directions; the shader's face
                        // selection/UV formulas mirror these exact view cameras.
                        static const kVec3 kFaceDir[6] = {
                            kVec3(1, 0, 0), kVec3(-1, 0, 0),
                            kVec3(0, 1, 0), kVec3(0, -1, 0),
                            kVec3(0, 0, 1), kVec3(0, 0, -1)};
                        static const kVec3 kFaceUp[6] = {
                            kVec3(0, 1, 0), kVec3(0, 1, 0),
                            kVec3(0, 0, 1), kVec3(0, 0, -1),
                            kVec3(0, 1, 0), kVec3(0, 1, 0)};
                        const kMat4 lightProj = glm::perspective(
                            glm::radians(90.0f), 1.0f, shadowNear, shadowFar);

                        driver->setDepthTest(true);
                        driver->setDepthWrite(true);
                        driver->setBlend(false);
                        driver->setCullFace(true);
                        driver->bindFramebuffer(localShadowFbo);
                        shadowShader->use();
                        for (int face = 0; face < 6; ++face)
                        {
                            const kMat4 lightView = glm::lookAt(
                                lightPos, lightPos + kFaceDir[face], kFaceUp[face]);
                            const kMat4 lightSpace = lightProj * lightView;
                            driver->attachFBODepthTextureLayer(
                                localShadowFbo, localShadowTexArray, 1 + face);
                            driver->setViewport(0, 0, kLocalShadowResolution, kLocalShadowResolution);
                            driver->clear(false, true, false);
                            renderSceneGraphShadow(world, scene, scene->getRootNode(),
                                                   lightSpace, lightView, shadowFar, shadowFar,
                                                   deltaTime);
                        }
                        shadowShader->unuse();

                        pointShadowFar = shadowFar;
                        pointShadowLightIndex = pointShadowIdx;
                    }
                }
            }
        }

        driver->unbindFramebuffer();

        if (enableScreenBuffer)
        {
            resizeFbo(width, height);
            driver->bindFramebuffer(fboMsaa);
        }

        driver->setDepthTest(true);

        if (autoClearSwapWindow)
        {
            driver->setClearColor(clearColor.r, clearColor.g, clearColor.b, clearColor.a);
            driver->clear(true, true, true);
        }

        if (world->getMainCamera() != nullptr)
        {
            driver->setViewport(x, y, width, height);
            world->getMainCamera()->setAspectRatio((float)width / (float)height);

            // Render skybox (skip in non-full render modes)
            kMaterial *skyboxMaterial = scene->getSkyboxMaterial();
            kMesh *skyboxMesh = scene->getSkyboxMesh();
            bool skyboxAllowed = (renderMode == kRenderMode::RENDER_MODE_FULL ||
                                  renderMode == kRenderMode::RENDER_MODE_FULL_WIREFRAME);
            if (skyboxAllowed && skyboxMaterial != nullptr && skyboxMesh != nullptr)
            {
                if (skyboxMesh->getLoaded() && skyboxMaterial->getShader() != nullptr)
                {
                    kShader *skyboxShader = skyboxMaterial->getShader();
                    skyboxShader->use();

                    driver->setDepthTest(false);
                    driver->setDepthWrite(false);
                    driver->setCullFace(false);

                    skyboxShader->setValue("viewMatrix", kMat4(kMat3(world->getMainCamera()->getViewMatrix())));
                    skyboxShader->setValue("projectionMatrix", world->getMainCamera()->getProjectionMatrix());

                    if (skyboxMaterial->getTextures().size() > 0 &&
                        skyboxMaterial->getTexture(0)->getType() == kTextureType::TEX_TYPE_CUBE)
                    {
                        uint32_t tex = skyboxMaterial->getTexture(0)->getTextureID();
                        driver->bindTextureCube(0, tex);
                        driver->setUniformInt(skyboxShader->getShaderProgram(), skyboxMaterial->getTexture(0)->getTextureName(), 0);
                    }

                    skyboxMesh->calculateModelMatrix();
                    skyboxMesh->draw();

                    for (size_t i = 0; i < skyboxMesh->getChildren().size(); ++i)
                    {
                        kMesh *childMesh = (kMesh *)skyboxMesh->getChildren().at(i);
                        if (childMesh != nullptr)
                        {
                            childMesh->calculateModelMatrix();
                            childMesh->draw();
                        }
                    }

                    skyboxShader->unuse();
                }
            }

            driver->setDepthTest(true);
            driver->setDepthWrite(true);
            driver->setCullFace(true);

            // Build octree and populate visible mesh set for frustum culling
            visibleMeshSet.clear();
            currentFrustumValid = false;
            kCamera *frustumCam = cullingCamera ? cullingCamera : world->getMainCamera();
            if (octreeCullingEnabled && frustumCam != nullptr)
            {
                currentFrustum.extractFromMatrix(frustumCam->getProjectionMatrix() *
                                                 frustumCam->getViewMatrix());
                currentFrustumValid = true;

                if (octreeDirty)
                {
                    sceneOctree->build(scene);
                    octreeDirty = false;
                }
                auto visible = sceneOctree->queryVisible(currentFrustum);
                visibleMeshSet.insert(visible.begin(), visible.end());
            }

            if (renderMode == kRenderMode::RENDER_MODE_FULL ||
                renderMode == kRenderMode::RENDER_MODE_FULL_WIREFRAME)
            {
                // Rebuild instancing batches once per frame before the main
                // pass, so a group leader can upload every copy's transform in
                // a single draw.
                instancedGroups.clear();
                collectInstancedGroups(scene->getRootNode());

                renderSceneGraph(world, scene, scene->getRootNode(), false, deltaTime);
            }

            // Render particles after opaque geometry so they blend correctly
            // against the scene, but before screen-space post-processing.
            if (renderMode == kRenderMode::RENDER_MODE_FULL ||
                renderMode == kRenderMode::RENDER_MODE_FULL_WIREFRAME)
            {
                renderParticles(world);
                if (editorGizmosEnabled)
                    renderProbeGizmos(world, scene);
            }

            if (renderMode != kRenderMode::RENDER_MODE_FULL)
            {
                kShader *dbgShader = nullptr;
                bool wireframe = false;

                switch (renderMode)
                {
                case kRenderMode::RENDER_MODE_ALBEDO:
                    if (!debugAlbedoShader)
                    {
                        debugAlbedoShader = new kShader();
                        debugAlbedoShader->loadShadersCode(kDebugVS, kDebugAlbedoFS);
                    }
                    dbgShader = debugAlbedoShader;
                    break;
                case kRenderMode::RENDER_MODE_NORMALS:
                    if (!debugNormalsShader)
                    {
                        debugNormalsShader = new kShader();
                        debugNormalsShader->loadShadersCode(kDebugVS, kDebugNormalsFS);
                    }
                    dbgShader = debugNormalsShader;
                    break;
                case kRenderMode::RENDER_MODE_WIREFRAME:
                    if (!debugWireShader)
                    {
                        debugWireShader = new kShader();
                        debugWireShader->loadShadersCode(kDebugVS, kDebugWireFS);
                    }
                    dbgShader = debugWireShader;
                    wireframe = true;
                    break;
                case kRenderMode::RENDER_MODE_DEPTH:
                    if (!debugDepthShader)
                    {
                        debugDepthShader = new kShader();
                        debugDepthShader->loadShadersCode(kDebugVS, kDebugDepthFS);
                    }
                    dbgShader = debugDepthShader;
                    // Set camera near/far once before the traversal
                    dbgShader->use();
                    dbgShader->setValue("near", world->getMainCamera()->getNearClip());
                    dbgShader->setValue("far", world->getMainCamera()->getFarClip());
                    dbgShader->unuse();
                    break;
                case kRenderMode::RENDER_MODE_FULL_WIREFRAME:
                    if (!debugWireShader)
                    {
                        debugWireShader = new kShader();
                        debugWireShader->loadShadersCode(kDebugVS, kDebugWireFS);
                    }
                    dbgShader = debugWireShader;
                    wireframe = true;
                    break;
                default:
                    break;
                }

                if (dbgShader)
                    renderSceneGraphDebug(world, scene, scene->getRootNode(), dbgShader, wireframe);
            }
        }
        else
        {
            std::cout << "No main camera found" << std::endl;
        }

        driver->unbindFramebuffer();

        if (enableScreenBuffer)
        {
            // Blit MSAA to resolve FBO
            driver->bindReadFramebuffer(fboMsaa);
            driver->bindDrawFramebuffer(fbo);
            driver->blitFramebufferColor(0, 0, fboWidth, fboHeight, 0, 0, fboWidth, fboHeight);
            if (fboTexDepth != 0)
                driver->blitFramebufferDepth(0, 0, fboWidth, fboHeight, 0, 0, fboWidth, fboHeight);

            // Render resolve texture to screen quad — skip when the output is
            // consumed as an ImGui image (e.g. editor viewports) rather than
            // drawn directly to the window.
            if (!skipScreenQuad)
            {
                driver->unbindFramebuffer();
                driver->setDepthTest(false);
                driver->setClearColor(0.0f, 0.0f, 0.0f, 1.0f);
                driver->clear(true, false, false);

                getScreenShader()->use();
                driver->bindTexture2D(0, fboTexColor);

                if (enableAutoExposure)
                {
                    driver->generateMipmaps2D(fboTexColor);
                    int mipLevel = (int)std::floor(std::log2(std::max(width, height)));
                    driver->readTexture2DRGB(fboTexColor, mipLevel, averageLuminanceColor);
                    averageLuminance = 0.2126f * averageLuminanceColor[0] + 0.7152f * averageLuminanceColor[1] + 0.0722f * averageLuminanceColor[2];
                    float targetExposure = exposureKey / (averageLuminance + 0.001f);
                    exposure = glm::mix(exposure, targetExposure, deltaTime * exposureAdaptationRate);
                }

                if (screenShader != nullptr)
                {
                    screenShader->setValue("enable_autoExposure", enableAutoExposure);
                    screenShader->setValue("exposure", exposure * 3.0f);
                    screenShader->setValue("contrast", 1.01f);
                    screenShader->setValue("gamma", 2.2f);
                }

                driver->drawIndexed(quadVao, 6);
                getScreenShader()->unuse();
            }
        }

        driver->unbindVertexArray();

        if (autoClearSwapWindow && appWindow != nullptr)
        {
#ifdef KEMENA_D3D11
            if (renderType == kRendererType::RENDERER_D3D11)
                driver->swapBuffers();
            else
                appWindow->swap();
#else
            appWindow->swap();
#endif
        }
    }

    void kRenderer::collectInstancedGroups(kObject *node)
    {
        if (node == nullptr || !node->getActive())
            return;

        if (node->getType() == kNodeType::NODE_TYPE_MESH)
        {
            kMesh *mesh = static_cast<kMesh *>(node);
            if (mesh->getHardwareInstanced() && mesh->getLoaded() &&
                mesh->getMaterial() != nullptr && !mesh->hasLightmap())
            {
                kString key = instancedGroupKey(mesh);
                if (!key.empty())
                    instancedGroups[key].push_back(mesh);
            }
        }

        std::vector<kObject *> children = node->getChildren();
        for (kObject *child : children)
            collectInstancedGroups(child);
    }

    void kRenderer::collectLightingProbes(kObject *node, bool ancestorActive)
    {
        if (node == nullptr)
            return;

        const bool active = ancestorActive && node->getActive();
        if (!active)
            return;

        // Refresh this node's world transform before reading its position.
        node->calculateModelMatrix();

        if (kLightProbe *probe = dynamic_cast<kLightProbe *>(node))
        {
            if (probe->isBaked())
                lightProbeCache.push_back({probe->getGlobalPosition(),
                                           probe->getBakedIrradiance(),
                                           probe->getInfluenceRadius(),
                                           probe->getAffectLayerMask()});
        }
        else if (kReflectionProbe *reflection = dynamic_cast<kReflectionProbe *>(node))
        {
            if (kTextureCube *cube = reflection->getBakedCubemap())
            {
                // Never cache an empty/incomplete cubemap: sampling one turns
                // PBR reflections black while the probe still looks "baked".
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
            collectLightingProbes(child, active);
    }

    void kRenderer::renderSceneGraph(kWorld *world, kScene *scene, kObject *currentNode, bool transparent, float deltaTime)
    {
        if (currentNode == nullptr || !currentNode->getActive())
            return;

        currentNode->calculateModelMatrix();

        if (currentNode->getType() == kNodeType::NODE_TYPE_MESH)
        {
            kMesh *currentMesh = (kMesh *)currentNode;
            // Refresh the inverse-transpose normal matrix from the world
            // transform computed above. Without this the shader's world-space
            // normal (v_N) — and the tangent frame derived from it for normal
            // mapping — stays at whatever transform existed when the VBO was
            // first built, so rotated/scaled objects light incorrectly.
            currentMesh->calculateNormalMatrix();

            if (currentMesh->getLoaded() && currentMesh->getMaterial() != nullptr)
            {
                // Hardware instancing: only the first mesh of a group issues the
                // draw. Every other member contributes its transform to that
                // draw's instance buffer and skips its own draw call.
                bool drawInstancedGroup = false;
                std::vector<kMesh *> *instanceGroup = nullptr;
                if (currentMesh->getHardwareInstanced() &&
                    !currentMesh->getInstanceKey().empty())
                {
                    auto git = instancedGroups.find(instancedGroupKey(currentMesh));
                    // Only batch when there is something to batch: a group of one
                    // gains nothing from the instanced path (and a single instance
                    // would then depend on the per-instance attribute stream).
                    if (git != instancedGroups.end() && git->second.size() >= 2)
                    {
                        if (git->second.front() != currentMesh)
                            goto renderChildren; // drawn by the group leader
                        drawInstancedGroup = true;
                        instanceGroup = &git->second;
                    }
                }

                // Frustum cull (skip if the scene has culling disabled). Group
                // leaders are not culled individually — their batch may contain
                // visible members outside the leader's own bounds.
                if (!drawInstancedGroup && octreeCullingEnabled && currentFrustumValid &&
                    scene->getFrustumCullingEnabled())
                {
                    if (currentMesh->getStatic())
                    {
                        // Static: use octree result
                        if (!visibleMeshSet.empty() &&
                            visibleMeshSet.find(currentMesh) == visibleMeshSet.end())
                            goto renderChildren;
                    }
                    else
                    {
                        // Dynamic: direct per-mesh AABB test
                        if (!currentFrustum.intersectsAABB(currentMesh->getWorldAABB()))
                            goto renderChildren;
                    }
                }

                // Blend
                if (currentMesh->getMaterial()->getTransparent() == kTransparentType::TRANSP_TYPE_BLEND)
                {
                    driver->setBlend(true);
                    driver->setBlendFunc(kBlendFactor::SRC_ALPHA, kBlendFactor::ONE_MINUS_SRC_ALPHA);
                }
                else
                {
                    driver->setBlend(false);
                }

                // Face culling
                if (currentMesh->getMaterial()->getSingleSided())
                {
                    driver->setCullFace(true);
                    driver->setFrontFace(kFrontFace::CCW);
                    driver->setCullMode(currentMesh->getMaterial()->getCullBack() ? kCullMode::BACK : kCullMode::FRONT);
                }
                else
                {
                    driver->setCullFace(false);
                }

                if (currentMesh->getMaterial()->getShader() != nullptr)
                {
                    kShader *shader = currentMesh->getMaterial()->getShader();
                    shader->use();

                    shader->setValue("normalMatrix", currentMesh->getNormalMatrix());
                    shader->setValue("modelMatrix", currentMesh->getModelMatrixWorld());
                    shader->setValue("viewMatrix", world->getMainCamera()->getViewMatrix());
                    shader->setValue("projectionMatrix", world->getMainCamera()->getProjectionMatrix());
                    shader->setValue("viewPos", world->getMainCamera()->getGlobalPosition());

                    // Generic 3D-texture / volume shaders raymarch in object
                    // space. Only a material that actually declares a sampler3D
                    // pays for the inverse-model matrix and AABB upload.
                    bool hasVolumeSampler = false;
                    for (const auto &pv : currentMesh->getMaterial()->getParams())
                        if (pv.second.type == kMaterialParamType::SAMPLER3D)
                        {
                            hasVolumeSampler = true;
                            break;
                        }
                    if (hasVolumeSampler)
                    {
                        shader->setValue("inverseModelMatrix",
                                         glm::inverse(currentMesh->getModelMatrixWorld()));
                        const kAABB &lb = currentMesh->getLocalAABB();
                        if (lb.isValid())
                        {
                            shader->setValue("volumeBoundsMin", lb.min);
                            shader->setValue("volumeBoundsMax", lb.max);
                        }
                    }

                    shader->setValue("material.tiling", currentMesh->getMaterial()->getUvTiling());
                    shader->setValue("material.ambient", currentMesh->getMaterial()->getAmbientColor());
                    shader->setValue("material.diffuse", currentMesh->getMaterial()->getDiffuseColor());
                    shader->setValue("material.specular", currentMesh->getMaterial()->getSpecularColor());
                    shader->setValue("material.emissive", currentMesh->getMaterial()->getEmissiveColor());
                    shader->setValue("material.shininess", currentMesh->getMaterial()->getShininess());
                    shader->setValue("material.metallic", currentMesh->getMaterial()->getMetallic());
                    shader->setValue("material.roughness", currentMesh->getMaterial()->getRoughness());
                    // Scalar fallbacks for the metallic/roughness colours; a
                    // material's @var colours override these via the params loop.
                    shader->setValue("material.metallicColor",
                                     kVec3(currentMesh->getMaterial()->getMetallic()));
                    shader->setValue("material.roughnessColor",
                                     kVec3(currentMesh->getMaterial()->getRoughness()));

                    std::vector<kMat4> boneTransforms(128, kMat4(1.0f));
                    if (currentMesh->getSkinned() && currentMesh->getAnimator() != nullptr)
                    {
                        if (!currentMesh->getStatic())
                            currentMesh->getAnimator()->updateAnimation(
                                deltaTime * currentMesh->getAnimator()->getCurrentAnimation()->getSpeed(), frameId);
                        boneTransforms = currentMesh->getAnimator()->getFinalBoneMatrices();
                    }
                    shader->setValue("finalBonesMatrices", boneTransforms);

                    // Blend-shape weights, padded to the shader's fixed array so
                    // a mesh with fewer targets leaves the unused slots at rest.
                    {
                        std::vector<float> morphWeights((size_t)kMesh::MAX_MORPH_TARGETS, 0.0f);
                        const std::vector<float> &mw = currentMesh->getMorphWeights();
                        for (size_t m = 0; m < mw.size() && m < morphWeights.size(); ++m)
                            morphWeights[m] = mw[m];
                        if (!mw.empty())
                            shader->setValue("morphWeights", morphWeights);
                    }

                    // Lights
                    int countSun = 0, countPoint = 0, countSpot = 0;
                    // Textured lights (cookies/gobos) are gathered in upload
                    // order. The shader applies at most K_MAX_COOKIE_LIGHTS of
                    // them; texture units are assigned after the material's
                    // sampler parameters so they never collide.
                    struct LightCookiePick
                    {
                        int type;      // 0 = sun, 1 = point, 2 = spot
                        int index;     // index inside that light array
                        kLight *light;
                    };
                    std::vector<LightCookiePick> cookiePicks;
                    constexpr int kMaxShaderLights = 32;
                    for (size_t j = 0; j < scene->getLights().size(); ++j)
                    {
                        kLight *light = scene->getLights().at(j);
                        if (light == nullptr || !light->getActive())
                            continue;

                        // Refresh the light's world transform so point/spot
                        // positions and sun/spot directions inherit any parent
                        // chain's translation/rotation.
                        light->calculateModelMatrix();

                        if (light->getLightType() == LIGHT_TYPE_SUN)
                        {
                            if (countSun >= kMaxShaderLights)
                                continue;
                            kString idx = std::to_string(countSun);
                            shader->setValue("sunLights[" + idx + "].power", light->getPower());
                            shader->setValue("sunLights[" + idx + "].direction", glm::normalize(light->getGlobalRotation() * kVec3(0.0f, -1.0f, 0.0f)));
                            shader->setValue("sunLights[" + idx + "].diffuse", light->getDiffuseColor());
                            shader->setValue("sunLights[" + idx + "].specular", light->getSpecularColor());
                            if (light->getLightTexture() != nullptr)
                                cookiePicks.push_back({0, countSun, light});
                            countSun++;
                        }
                        else if (light->getLightType() == LIGHT_TYPE_POINT)
                        {
                            if (countPoint >= kMaxShaderLights)
                                continue;
                            kString idx = std::to_string(countPoint);
                            shader->setValue("pointLights[" + idx + "].power", light->getPower());
                            shader->setValue("pointLights[" + idx + "].position", light->getGlobalPosition());
                            shader->setValue("pointLights[" + idx + "].constant", light->getConstant());
                            shader->setValue("pointLights[" + idx + "].linear", light->getLinear());
                            shader->setValue("pointLights[" + idx + "].quadratic", light->getQuadratic());
                            shader->setValue("pointLights[" + idx + "].diffuse", light->getDiffuseColor());
                            shader->setValue("pointLights[" + idx + "].specular", light->getSpecularColor());
                            if (light->getLightTexture() != nullptr)
                                cookiePicks.push_back({1, countPoint, light});
                            countPoint++;
                        }
                        else if (light->getLightType() == LIGHT_TYPE_SPOT)
                        {
                            if (countSpot >= kMaxShaderLights)
                                continue;
                            kString idx = std::to_string(countSpot);
                            shader->setValue("spotLights[" + idx + "].power", light->getPower());
                            shader->setValue("spotLights[" + idx + "].position", light->getGlobalPosition());
                            shader->setValue("spotLights[" + idx + "].direction", glm::normalize(light->getGlobalRotation() * kVec3(0.0f, -1.0f, 0.0f)));
                            shader->setValue("spotLights[" + idx + "].cutOff", light->getCutOff());
                            shader->setValue("spotLights[" + idx + "].outerCutOff", light->getOuterCutOff());
                            shader->setValue("spotLights[" + idx + "].distance", light->getDistance());
                            shader->setValue("spotLights[" + idx + "].constant", light->getConstant());
                            shader->setValue("spotLights[" + idx + "].linear", light->getLinear());
                            shader->setValue("spotLights[" + idx + "].quadratic", light->getQuadratic());
                            shader->setValue("spotLights[" + idx + "].diffuse", light->getDiffuseColor());
                            shader->setValue("spotLights[" + idx + "].specular", light->getSpecularColor());
                            if (light->getLightTexture() != nullptr)
                                cookiePicks.push_back({2, countSpot, light});
                            countSpot++;
                        }
                    }
                    shader->setValue("sunLightNum", countSun);
                    shader->setValue("pointLightNum", countPoint);
                    shader->setValue("spotLightNum", countSpot);

                    // Baked probes nearest this mesh. Light probes add indirect
                    // diffuse light for meshes that are not using a baked
                    // lightmap; reflection probes replace the skybox IBL
                    // environment for PBR/Phong materials.
                    const kAABB meshBounds = currentMesh->getWorldAABB();
                    const kVec3 meshCenter = meshBounds.center();
                    const bool meshBoundsValid = meshBounds.isValid();
                    const uint32_t meshLayers = currentMesh->getLayerMask();
                    // Measure probe distance to the mesh bounds rather than its
                    // centre so large or non-static meshes still pick up the
                    // probes that surround them (even with a small probe size).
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
                    // A mesh is effectively static when it or an ancestor is
                    // static. Baked lightmaps belong to that static hierarchy;
                    // a dynamic object that still carries an old lightmap uses
                    // real-time lighting and probes instead.
                    bool effectivelyStatic = false;
                    for (kObject *node = currentMesh; node != nullptr;
                         node = node->getParent())
                    {
                        if (node->getStatic())
                        {
                            effectivelyStatic = true;
                            break;
                        }
                    }
                    const bool useMeshLightmap =
                        currentMesh->hasLightmap() && effectivelyStatic &&
                        !drawInstancedGroup;
                    // Gather multiple nearby light probes and let the shader
                    // interpolate them per fragment. Each probe is weighted by
                    // its direction from the fragment, distance and baked
                    // intensity so surfaces blend smoothly between probes
                    // instead of popping to one probe's colour.
                    // Keep this in sync with K_MAX_LIGHT_PROBES in the GLSL
                    // shaders. The OpenGL fragment stage has a 1024 constant
                    // register budget, and 32 probes (7 scalar arrays) pushed
                    // mesh_phong/mesh_pbr over it once the spotlight distance
                    // field was added.
                    constexpr int kMaxLightProbeUniforms = 24;
                    std::vector<float> probePosX(kMaxLightProbeUniforms, 0.0f);
                    std::vector<float> probePosY(kMaxLightProbeUniforms, 0.0f);
                    std::vector<float> probePosZ(kMaxLightProbeUniforms, 0.0f);
                    std::vector<float> probeColorR(kMaxLightProbeUniforms, 0.0f);
                    std::vector<float> probeColorG(kMaxLightProbeUniforms, 0.0f);
                    std::vector<float> probeColorB(kMaxLightProbeUniforms, 0.0f);
                    std::vector<float> probeRadius(kMaxLightProbeUniforms, 0.0f);
                    int lightProbeCount = 0;
                    if (!useMeshLightmap)
                    {
                        // Rank probes by distance only. Scenes with <= 24 baked
                        // light probes bind the exact same global set on every
                        // mesh, and the shader's inverse-distance kernel blends
                        // them continuously per fragment. Larger scenes still
                        // get the nearest 24, keeping the set stable across
                        // adjacent meshes. No hard radius cutoff so the blend
                        // never pops as a probe enters/leaves range.
                        struct ProbeCandidate
                        {
                            const CachedLightProbe *probe = nullptr;
                            float distSq = 0.0f;
                        };
                        std::vector<ProbeCandidate> candidates;
                        candidates.reserve(lightProbeCache.size());
                        for (const CachedLightProbe &probe : lightProbeCache)
                        {
                            if ((probe.affectLayerMask & meshLayers) == 0u)
                                continue;
                            candidates.push_back({&probe,
                                                  probeDistanceSqToMesh(probe.position)});
                        }
                        std::sort(candidates.begin(), candidates.end(),
                                  [](const ProbeCandidate &a, const ProbeCandidate &b)
                                  {
                                      return a.distSq < b.distSq;
                                  });
                        lightProbeCount = (int)std::min<size_t>(
                            candidates.size(), (size_t)kMaxLightProbeUniforms);
                        for (int i = 0; i < lightProbeCount; ++i)
                        {
                            const CachedLightProbe &probe =
                                *candidates[(size_t)i].probe;
                            probePosX[(size_t)i] = probe.position.x;
                            probePosY[(size_t)i] = probe.position.y;
                            probePosZ[(size_t)i] = probe.position.z;
                            probeColorR[(size_t)i] = probe.irradiance.r;
                            probeColorG[(size_t)i] = probe.irradiance.g;
                            probeColorB[(size_t)i] = probe.irradiance.b;
                            probeRadius[(size_t)i] = probe.influenceRadius;
                        }
                    }
                    shader->setValue("lightProbeCount", lightProbeCount);
                    shader->setValue("lightProbePosX", probePosX);
                    shader->setValue("lightProbePosY", probePosY);
                    shader->setValue("lightProbePosZ", probePosZ);
                    shader->setValue("lightProbeColorR", probeColorR);
                    shader->setValue("lightProbeColorG", probeColorG);
                    shader->setValue("lightProbeColorB", probeColorB);
                    shader->setValue("lightProbeRadius", probeRadius);

                    // Gather the nearest baked reflection probes so PBR/Phong
                    // materials can interpolate their reflection cubemaps per
                    // fragment (roughness-driven mip + metallic Fresnel).
                    constexpr int kMaxReflectionProbes = 4;
                    struct ReflectionProbeCandidate
                    {
                        const CachedReflectionProbe *probe = nullptr;
                        float distSq = 0.0f;
                        bool insideGroup = false;
                    };
                    // A mesh overlaps a probe group's box: group members own
                    // the reflection for anything inside their volume.
                    auto meshOverlapsBox = [&](const kVec3 &bmin, const kVec3 &bmax) -> bool
                    {
                        if (meshBoundsValid)
                        {
                            return !(meshBounds.max.x < bmin.x || meshBounds.min.x > bmax.x ||
                                     meshBounds.max.y < bmin.y || meshBounds.min.y > bmax.y ||
                                     meshBounds.max.z < bmin.z || meshBounds.min.z > bmax.z);
                        }
                        return meshCenter.x >= bmin.x && meshCenter.x <= bmax.x &&
                               meshCenter.y >= bmin.y && meshCenter.y <= bmax.y &&
                               meshCenter.z >= bmin.z && meshCenter.z <= bmax.z;
                    };
                    std::vector<ReflectionProbeCandidate> reflCandidates;
                    reflCandidates.reserve(reflectionProbeCache.size());
                    for (const CachedReflectionProbe &probe : reflectionProbeCache)
                    {
                        if ((probe.affectLayerMask & meshLayers) == 0u)
                            continue;
                        const float distSq = probeDistanceSqToMesh(probe.position);
                        const bool insideGroup =
                            probe.hasGroupBox &&
                            meshOverlapsBox(probe.groupMin, probe.groupMax);
                        // Probes whose group volume contains the mesh always
                        // cover it; otherwise the probe must be within its
                        // influence radius.
                        if (!insideGroup && probe.influenceRadius > 0.0f &&
                            distSq > probe.influenceRadius * probe.influenceRadius)
                            continue;
                        reflCandidates.push_back({&probe, distSq, insideGroup});
                    }
                    std::sort(reflCandidates.begin(), reflCandidates.end(),
                              [](const ReflectionProbeCandidate &a,
                                 const ReflectionProbeCandidate &b)
                              {
                                  if (a.insideGroup != b.insideGroup)
                                      return a.insideGroup;
                                  return a.distSq < b.distSq;
                              });
                    const int reflectionProbeCount = (int)std::min<size_t>(
                        reflCandidates.size(), (size_t)kMaxReflectionProbes);

                    // Scene ambient (light-probe indirect is applied per
                    // fragment in the shader from the uniforms above).
                    kVec3 sceneAmbient = scene->getAmbientLightColor();
                    shader->setValue("sceneAmbient", sceneAmbient);
                    const bool useReflectionProbe = reflectionProbeCount > 0;
                    shader->setValue("skyboxAmbientEnabled",
                                     (scene->getSkyboxAmbientEnabled() || useReflectionProbe));
                    float probeSkyStrength = scene->getSkyboxAmbientStrength();
                    if (useReflectionProbe && probeSkyStrength <= 0.001f)
                        probeSkyStrength = 1.0f;
                    shader->setValue("skyboxAmbientStrength", probeSkyStrength);

                    // Per-probe positions/radii used by the shader to blend the
                    // nearest cubemaps smoothly across overlapping probe volumes.
                    // The box volume (group box, or an influence-radius cube)
                    // drives box-projected parallax so reflections stay
                    // undistorted on flat surfaces.
                    std::vector<float> reflProbePosX((size_t)kMaxReflectionProbes, 0.0f);
                    std::vector<float> reflProbePosY((size_t)kMaxReflectionProbes, 0.0f);
                    std::vector<float> reflProbePosZ((size_t)kMaxReflectionProbes, 0.0f);
                    std::vector<float> reflProbeRadius((size_t)kMaxReflectionProbes, 0.0f);
                    std::vector<float> reflProbeBoxMinX((size_t)kMaxReflectionProbes, 0.0f);
                    std::vector<float> reflProbeBoxMinY((size_t)kMaxReflectionProbes, 0.0f);
                    std::vector<float> reflProbeBoxMinZ((size_t)kMaxReflectionProbes, 0.0f);
                    std::vector<float> reflProbeBoxMaxX((size_t)kMaxReflectionProbes, 0.0f);
                    std::vector<float> reflProbeBoxMaxY((size_t)kMaxReflectionProbes, 0.0f);
                    std::vector<float> reflProbeBoxMaxZ((size_t)kMaxReflectionProbes, 0.0f);
                    std::vector<float> reflProbeBoxValid((size_t)kMaxReflectionProbes, 0.0f);
                    for (int i = 0; i < reflectionProbeCount; ++i)
                    {
                        const CachedReflectionProbe &probe =
                            *reflCandidates[(size_t)i].probe;
                        reflProbePosX[(size_t)i] = probe.position.x;
                        reflProbePosY[(size_t)i] = probe.position.y;
                        reflProbePosZ[(size_t)i] = probe.position.z;
                        reflProbeRadius[(size_t)i] = probe.influenceRadius;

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
                            // Keep the probe origin inside its box.
                            bmin = glm::min(bmin, probe.position - kVec3(0.001f));
                            bmax = glm::max(bmax, probe.position + kVec3(0.001f));
                        }
                        reflProbeBoxMinX[(size_t)i] = bmin.x;
                        reflProbeBoxMinY[(size_t)i] = bmin.y;
                        reflProbeBoxMinZ[(size_t)i] = bmin.z;
                        reflProbeBoxMaxX[(size_t)i] = bmax.x;
                        reflProbeBoxMaxY[(size_t)i] = bmax.y;
                        reflProbeBoxMaxZ[(size_t)i] = bmax.z;
                        reflProbeBoxValid[(size_t)i] = hasBox ? 1.0f : 0.0f;
                    }
                    shader->setValue("reflectionProbeCount", reflectionProbeCount);
                    shader->setValue("reflectionProbePosX", reflProbePosX);
                    shader->setValue("reflectionProbePosY", reflProbePosY);
                    shader->setValue("reflectionProbePosZ", reflProbePosZ);
                    shader->setValue("reflectionProbeRadius", reflProbeRadius);
                    shader->setValue("reflectionProbeBoxMinX", reflProbeBoxMinX);
                    shader->setValue("reflectionProbeBoxMinY", reflProbeBoxMinY);
                    shader->setValue("reflectionProbeBoxMinZ", reflProbeBoxMinZ);
                    shader->setValue("reflectionProbeBoxMaxX", reflProbeBoxMaxX);
                    shader->setValue("reflectionProbeBoxMaxY", reflProbeBoxMaxY);
                    shader->setValue("reflectionProbeBoxMaxZ", reflProbeBoxMaxZ);
                    shader->setValue("reflectionProbeBoxValid", reflProbeBoxValid);

                    // Reset texture-presence flags so a previous draw's
                    // material doesn't leak its has_X flags onto a mesh whose
                    // material has fewer textures. With a stale has_albedoMap,
                    // the lit shader samples a sampler2D that defaults to
                    // texture unit 0 — where the sampler2DArray shadow texture
                    // is bound — and the cross-type read returns garbage that
                    // poisons the lighting math and dims the mesh.
                    shader->setValue("has_albedoMap", false);
                    shader->setValue("has_normalMap", false);
                    shader->setValue("has_specularMap", false);
                    shader->setValue("has_glossinessMap", false);
                    shader->setValue("has_emissiveMap", false);
                    shader->setValue("has_metalRoughAOMap", false);

                    // Texture units: material textures take 0..N-1, shadow
                    // array sits at a fixed high unit so sampler2D defaults
                    // (which all bind to unit 0) never collide with the
                    // sampler2DArray binding.
                    const int shadowUnit = 8;
                    const int skyboxUnit = 9;

                    // Bind the scene skybox as the fallback environment. The
                    // shader samples it when no reflection probe covers the
                    // mesh (and for probes' blended result fallback); it must
                    // always own its own unit so the samplerCube never defaults
                    // onto material unit 0.
                    kMaterial *skyboxMaterial = scene->getSkyboxMaterial();
                    uint32_t sceneSkyboxCube = 0;
                    if (skyboxMaterial != nullptr && skyboxMaterial->getTextures().size() > 0 &&
                        skyboxMaterial->getTexture(0)->getType() == kTextureType::TEX_TYPE_CUBE)
                    {
                        sceneSkyboxCube = skyboxMaterial->getTexture(0)->getTextureID();
                    }
                    const uint32_t fallbackCube = sceneSkyboxCube;
                    const bool skyboxBound = (fallbackCube != 0);
                    driver->bindTextureCube(skyboxUnit, fallbackCube);
                    shader->setValue("skyboxMap", skyboxUnit);

                    // Up to four nearest reflection probes share the free
                    // cubemap texture units (12..15). Bind every slot so unused
                    // samplerCube uniforms never default onto a 2D texture unit.
                    const int kReflectionProbeFallbackUnits[kMaxReflectionProbes] = {12, 13, 14, 15};
                    const char *kReflectionProbeSamplerNames[kMaxReflectionProbes] = {
                        "reflectionProbe0", "reflectionProbe1",
                        "reflectionProbe2", "reflectionProbe3"
                    };
                    int reflUnits[kMaxReflectionProbes] = {12, 13, 14, 15};
                    bool reflBound[kMaxReflectionProbes] = {false, false, false, false};
                    for (int i = 0; i < kMaxReflectionProbes; ++i)
                    {
                        const char *samplerName = kReflectionProbeSamplerNames[i];
                        int unit = driver->getTextureUnitForSampler(
                            shader->getShaderProgram(), samplerName);
                        if (unit < 0)
                            unit = kReflectionProbeFallbackUnits[i];
                        reflUnits[i] = unit;
                        const uint32_t tex =
                            (i < reflectionProbeCount)
                                ? reflCandidates[(size_t)i].probe->cubemapTexture
                                : fallbackCube;
                        driver->bindTextureCube(unit, tex);
                        reflBound[i] = (tex != 0);
                        shader->setValue(samplerName, unit);
                    }

                    // Baked lightmap for static meshes. Instanced groups draw
                    // every instance with the group leader's material state, so
                    // they deliberately stay on real-time lighting for now.
                    const int lightmapUnit = 10;
                    if (useMeshLightmap)
                    {
                        driver->bindTexture2D(lightmapUnit,
                                              currentMesh->getLightmapTexture()->getTextureID());
                        shader->setValue("lightmap", lightmapUnit);
                        shader->setValue("hasLightmap", true);
                        shader->setValue("lightmapScale", currentMesh->getLightmapScale());
                        shader->setValue("lightmapUVScale", currentMesh->getLightmapUVScale());
                        shader->setValue("lightmapUVOffset", currentMesh->getLightmapUVOffset());
                        shader->setValue("lightmapUsePrimaryUV",
                                         currentMesh->getLightmapUsePrimaryUV());
                    }
                    else
                    {
                        shader->setValue("hasLightmap", false);
                    }

                    // Cascaded shadow maps (single depth-texture array).
                    int cascCount = std::max(1, std::min(shadowCascadeCount, kMaxShadowCascades));
                    driver->bindTexture2DArray(shadowUnit, shadowTexArray);
                    shader->setValue("shadowMapArray", shadowUnit);
                    std::vector<kMat4> lsm(lightSpaceMatrices, lightSpaceMatrices + cascCount);
                    shader->setValue("lightSpaceMatrices", lsm);
                    // Up to 4 split distances packed into a vec4; cascadeCount says how many are valid.
                    shader->setValue("cascadeSplits",
                                     kVec4(cascadeSplits[0], cascadeSplits[1], cascadeSplits[2], cascadeSplits[3]));
                    shader->setValue("cascadeCount", cascCount);
                    shader->setValue("shadowResolution", (float)getEffectiveShadowResolution());
                    shader->setValue("shadowDebug", shadowDebug);
                    shader->setValue("enableShadow", enableShadow);
                    shader->setValue("receiveShadow", currentMesh->getReceiveShadow());
                    shader->setValue("shadowBias", shadowBias);
                    shader->setValue("shadowNormalBias", shadowNormalBias);
                    shader->setValue("shadowNormalOffset", shadowNormalOffset);
                    shader->setValue("shadowSoftness", shadowSoftness);

                    // Dynamic-caster-only shadow map (used by lightmapped
                    // static receivers to apply dynamic drop shadows).
                    const int dynamicShadowUnit = 11;
                    driver->bindTexture2DArray(dynamicShadowUnit, dynamicShadowTexArray);
                    shader->setValue("dynamicShadowMapArray", dynamicShadowUnit);
                    shader->setValue("dynamicShadowEnabled",
                                     enableShadow && dynamicShadowTexArray != 0);
                    shader->setValue("dynamicShadowResolution",
                                     (float)std::max(1, dynamicShadowResolution));

                    // Material textures
                    for (size_t k = 0; k < currentMesh->getMaterial()->getTextures().size(); k++)
                    {
                        kTexture *tex = currentMesh->getMaterial()->getTexture(k);
                        if (tex == nullptr)
                            continue;

                        if (tex->getType() == kTextureType::TEX_TYPE_2D)
                            driver->bindTexture2D((int)k, tex->getTextureID());
                        else if (tex->getType() == kTextureType::TEX_TYPE_CUBE)
                            driver->bindTextureCube((int)k, tex->getTextureID());

                        shader->setValue(tex->getTextureName().c_str(), (int)k); // sampler -> glUniform1i
                        shader->setValue("has_" + tex->getTextureName(), true);
                    }

                    // [TEMP DIAGNOSTIC] What does the *scene* mesh actually
                    // carry at draw time? If params=0 here, the object isn't
                    // using the JSON-built material (assignment problem), not a
                    // shader problem. Remove once resolved.
                    {
                        static int s_rdbg = 0;
                        if (s_rdbg++ < 30)
                        {
                            std::ofstream rlog("d:/Projects/Kemena3D/render_debug.log", std::ios::app);
                            rlog << "draw mesh='" << currentMesh->getName()
                                 << "' shaderProg=" << shader->getShaderProgram()
                                 << " texs=" << currentMesh->getMaterial()->getTextures().size()
                                 << " params=" << currentMesh->getMaterial()->getParams().size();
                            for (const auto &kv : currentMesh->getMaterial()->getParams())
                                rlog << " [" << kv.first << "]";
                            rlog << "\n";
                        }
                    }

                    // Dynamic, shader-driven parameters (from `// @var`
                    // annotations). Scalars/vectors set the uniform of the same
                    // name; sampler params bind their texture to a free unit
                    // (kept below the shadow unit) and set the sampler + has_<n>.
                    int paramTexUnit = (int)currentMesh->getMaterial()->getTextures().size();
                    for (const auto &kv : currentMesh->getMaterial()->getParams())
                    {
                        const kString &pn = kv.first;
                        const kMaterialParam &p = kv.second;
                        switch (p.type)
                        {
                        case kMaterialParamType::FLOAT:
                            shader->setValue(pn, p.value.x);
                            break;
                        case kMaterialParamType::INT:
                            shader->setValue(pn, (int)p.value.x);
                            break;
                        case kMaterialParamType::BOOL:
                            shader->setValue(pn, p.value.x != 0.0f);
                            break;
                        case kMaterialParamType::VEC2:
                            shader->setValue(pn, kVec2(p.value.x, p.value.y));
                            break;
                        case kMaterialParamType::VEC3:
                            shader->setValue(pn, kVec3(p.value.x, p.value.y, p.value.z));
                            break;
                        case kMaterialParamType::VEC4:
                            shader->setValue(pn, p.value);
                            break;
                        case kMaterialParamType::SAMPLER2D:
                            if (p.texture && paramTexUnit < 7)
                            {
                                // A backend with fixed sampler registers (D3D11) reports
                                // the unit the sampler was compiled into; GL returns -1
                                // and keeps picking a free unit plus setting the sampler
                                // uniform (glUniform1i).
                                int unit = driver->getTextureUnitForSampler(
                                    shader->getShaderProgram(), pn);
                                if (unit < 0)
                                {
                                    unit = paramTexUnit;
                                    shader->setValue(pn, unit); // sampler units use glUniform1i
                                }
                                // Layered textures (terrain albedo/normal/ORM/mask arrays)
                                // bind to the 2D-array target; plain 2D textures to GL_TEXTURE_2D.
                                if (p.texture->getType() == kTextureType::TEX_TYPE_2D_ARRAY)
                                    driver->bindTexture2DArray(unit, p.texture->getTextureID());
                                else
                                    driver->bindTexture2D(unit, p.texture->getTextureID());
                                shader->setValue("has_" + pn, true);
                                paramTexUnit++;
                            }
                            break;
                        case kMaterialParamType::SAMPLERCUBE:
                            if (p.texture && paramTexUnit < 7)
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
                            if (p.texture && paramTexUnit < 7)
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

                    // Textured lights (cookies/gobos). Units 4..6 are free for
                    // typical PBR/Phong materials (sampler params occupy 0..N-1,
                    // planar/shadows/skybox/lightmap/probes sit at 7..15). If a
                    // material uses more sampler params, use whatever tail of
                    // 4..6 is still free.
                    int cookieBase = -1;
                    int cookieApplied = 0;
                    {
                        constexpr int kMaxCookieLights = 3; // K_MAX_COOKIE_LIGHTS in the shaders
                        cookieBase = std::max(4, paramTexUnit);
                        const int cookieAvail = std::max(0, 7 - cookieBase);
                        cookieApplied = std::min(
                            std::min((int)cookiePicks.size(), kMaxCookieLights),
                            cookieAvail);

                        for (int c = 0; c < kMaxCookieLights; ++c)
                        {
                            const std::string ci = std::to_string(c);
                            if (c < cookieApplied)
                            {
                                const LightCookiePick &pick = cookiePicks[(size_t)c];
                                kLight *cl = pick.light;
                                kTexture2D *ct = cl->getLightTexture();
                                const int unit = cookieBase + c;
                                driver->bindTexture2D(unit, ct->getTextureID());
                                shader->setValue("cookieMap" + ci, unit);

                                // Sun/spot project the cookie in the light's
                                // local X/Z plane; point lights use an
                                // equirectangular map, so their axes are unused.
                                kVec3 right(1.0f, 0.0f, 0.0f);
                                kVec3 up(0.0f, 0.0f, 1.0f);
                                if (pick.type != 1)
                                {
                                    const kQuat rot = cl->getGlobalRotation();
                                    right = glm::normalize(rot * kVec3(1.0f, 0.0f, 0.0f));
                                    up = glm::normalize(rot * kVec3(0.0f, 0.0f, 1.0f));
                                }
                                kVec2 sdir = cl->getLightTextureScrollDirection();
                                const float slen = glm::length(sdir);
                                if (slen > 1e-5f)
                                    sdir /= slen;
                                else
                                    sdir = kVec2(0.0f, 0.0f);
                                const kVec2 vel = sdir * cl->getLightTextureScrollSpeed();
                                const kVec3 cpos = cl->getGlobalPosition();

                                shader->setValue("cookieLightInfo[" + ci + "]",
                                                 kVec4((float)pick.type, (float)pick.index,
                                                       cl->getLightTextureColored() ? 1.0f : 0.0f,
                                                       cl->getLightTextureScale()));
                                shader->setValue("cookieLightPos[" + ci + "]",
                                                 kVec4(cpos.x, cpos.y, cpos.z, 0.0f));
                                shader->setValue("cookieLightRight[" + ci + "]",
                                                 kVec4(right.x, right.y, right.z, vel.x));
                                shader->setValue("cookieLightUp[" + ci + "]",
                                                 kVec4(up.x, up.y, up.z, vel.y));
                            }
                            else
                            {
                                // Clear stale descriptors so a shader program
                                // reused by a non-cookie draw can never sample
                                // an old slot (the count guard also covers it).
                                shader->setValue("cookieLightInfo[" + ci + "]",
                                                 kVec4(0.0f, 0.0f, 0.0f, 1.0f));
                                shader->setValue("cookieLightPos[" + ci + "]", kVec4(0.0f));
                                shader->setValue("cookieLightRight[" + ci + "]",
                                                 kVec4(1.0f, 0.0f, 0.0f, 0.0f));
                                shader->setValue("cookieLightUp[" + ci + "]",
                                                 kVec4(0.0f, 0.0f, 1.0f, 0.0f));
                            }
                        }
                        shader->setValue("cookieLightCount", cookieApplied);
                        shader->setValue("cookieTime", lightCookieTime);
                    }

                    // Local spot/point drop shadows. With no shadow-casting
                    // light the indices stay -1 and the shader skips sampling.
                    {
                        if (localShadowSupported && localShadowTexArray != 0)
                        {
                            driver->bindTexture2DArray(localShadowTextureUnit,
                                                       localShadowTexArray);
                            shader->setValue("localShadowMapArray", localShadowTextureUnit);
                        }
                        shader->setValue("spotShadowLightIndex", spotShadowLightIndex);
                        shader->setValue("pointShadowLightIndex", pointShadowLightIndex);
                        shader->setValue("spotShadowMatrix", spotShadowMatrix);
                        shader->setValue("pointShadowFar", pointShadowFar);
                        shader->setValue("localShadowResolution",
                                         (float)kLocalShadowResolution);
                    }

                    // Real-time planar reflection target (projectively sampled on
                    // surfaces near the camera's reflector plane). Pick a free
                    // 2D unit below the shadow unit, or a fixed backend register.
                    int planarUnit = (paramTexUnit <= 7) ? 7 : 6;
                    {
                        const int declared = driver->getTextureUnitForSampler(
                            shader->getShaderProgram(), "planarReflectionMap");
                        if (declared >= 0)
                            planarUnit = declared;
                    }
                    const bool hasPlanar = planarReflectionActive &&
                                           planarReflectionTexture != 0;
                    driver->bindTexture2D(planarUnit,
                                          hasPlanar ? planarReflectionTexture : 0);
                    shader->setValue("planarReflectionMap", planarUnit);
                    shader->setValue("planarReflectionEnabled", hasPlanar);
                    shader->setValue("planarReflectionViewProjection",
                                     planarReflectionViewProjection);
                    shader->setValue("planarReflectionPlanePoint",
                                     planarReflectionPlanePoint);
                    shader->setValue("planarReflectionPlaneNormal",
                                     planarReflectionPlaneNormal);
                    shader->setValue("planarReflectionClip", planarReflectionClip);

                    // [TEMP DIAGNOSTIC] Receiving mesh draw state for planar
                    // reflection. Capped globally (not per activation) so the
                    // log cannot flood now that previews render planar passes too.
                    {
                        static int s_planarDrawDbg = 0;
                        if (planarReflectionActive && s_planarDrawDbg < 16)
                        {
                            ++s_planarDrawDbg;
                            std::ofstream log("d:/Projects/Kemena3D/planar_debug.log", std::ios::app);
                            log << "planarDraw mesh='" << currentMesh->getName()
                                << "' prog=" << shader->getShaderProgram()
                                << " static=" << currentMesh->getStatic()
                                << " tex=" << planarReflectionTexture
                                << " unit=" << planarUnit << "\n";
                        }
                    }

                    if (drawInstancedGroup && instanceGroup != nullptr)
                    {
                        std::vector<kMat4> instanceMatrices;
                        instanceMatrices.reserve(instanceGroup->size());
                        for (kMesh *instance : *instanceGroup)
                        {
                            instance->calculateModelMatrix();
                            instanceMatrices.push_back(instance->getModelMatrixWorld());
                        }

                        shader->setValue("useInstancing", 1);
                        currentMesh->drawInstanced(instanceMatrices);
                    }
                    else
                    {
                        shader->setValue("useInstancing", 0);
                        currentMesh->draw();
                    }

                    // Unbind material + param units, shadow array, and skybox.
                    int matUnits = paramTexUnit;
                    for (int k = matUnits - 1; k >= 0; k--)
                    {
                        driver->unbindTexture2D(k);
                        driver->unbindTexture2DArray(k);
                        driver->unbindTextureCube(k);
                        driver->unbindTexture3D(k);
                    }
                    for (int i = kMaxReflectionProbes - 1; i >= 0; --i)
                        if (reflBound[i])
                            driver->unbindTextureCube(reflUnits[i]);
                    driver->unbindTexture2DArray(shadowUnit);
                    driver->unbindTexture2DArray(dynamicShadowUnit);
                    if (skyboxBound)
                        driver->unbindTextureCube(skyboxUnit);
                    driver->unbindTexture2D(lightmapUnit);
                    driver->unbindTexture2D(planarUnit);
                    for (int c = 0; c < cookieApplied; ++c)
                        driver->unbindTexture2D(cookieBase + c);
                    if (localShadowSupported && localShadowTexArray != 0)
                        driver->unbindTexture2DArray(localShadowTextureUnit);

                    shader->unuse();
                }
            }
        }
        else if (currentNode->getType() == kNodeType::NODE_TYPE_DECAL)
        {
            kDecal *decal = (kDecal *)currentNode;

            // Rebuild the projected polygon mesh against the scene. This is a
            // cheap no-op unless the projection parameters, the decal transform
            // or the scene mesh count changed since the last rebuild.
            decal->updateProjectedGeometry(scene);

            // Decals are drawn like meshes through their assigned material. An
            // "Unlit" material with alpha blending is the intended setup so the
            // sticker ignores scene lighting; lit materials also work but shade
            // the generated surface like a normal one.
            if (decal->getMaterial() != nullptr && world->getMainCamera() != nullptr)
            {
                kMaterial *mat = decal->getMaterial();

                if (mat->getTransparent() == kTransparentType::TRANSP_TYPE_BLEND)
                {
                    driver->setBlend(true);
                    driver->setBlendFunc(kBlendFactor::SRC_ALPHA, kBlendFactor::ONE_MINUS_SRC_ALPHA);
                }
                else
                {
                    driver->setBlend(false);
                }

                // Stickers must be visible from both faces; never cull them.
                driver->setCullFace(false);

                if (mat->getShader() != nullptr)
                {
                    kShader *shader = mat->getShader();
                    shader->use();

                    // The generated decal geometry is already in world space, so
                    // the model and normal matrices are identity.
                    shader->setValue("modelMatrix", kMat4(1.0f));
                    shader->setValue("viewMatrix", world->getMainCamera()->getViewMatrix());
                    shader->setValue("projectionMatrix", world->getMainCamera()->getProjectionMatrix());
                    shader->setValue("normalMatrix", kMat3(1.0f));
                    // Camera position for lit (PBR/Phong) decal materials.
                    shader->setValue("viewPos", world->getMainCamera()->getGlobalPosition());

                    shader->setValue("material.tiling", mat->getUvTiling());
                    shader->setValue("material.ambient", mat->getAmbientColor());
                    shader->setValue("material.diffuse", mat->getDiffuseColor());
                    shader->setValue("material.specular", mat->getSpecularColor());
                    shader->setValue("material.emissive", mat->getEmissiveColor());
                    shader->setValue("material.shininess", mat->getShininess());
                    shader->setValue("material.metallic", mat->getMetallic());
                    shader->setValue("material.roughness", mat->getRoughness());
                    shader->setValue("material.metallicColor", kVec3(mat->getMetallic()));
                    shader->setValue("material.roughnessColor", kVec3(mat->getRoughness()));
                    // The lit shader programs are shared with meshes; never
                    // inherit a stale lightmap or reflection-probe binding from
                    // an earlier draw.
                    shader->setValue("hasLightmap", false);
                    shader->setValue("reflectionProbeCount", 0);
                    shader->setValue("reflectionProbe0", 12);
                    shader->setValue("reflectionProbe1", 13);
                    shader->setValue("reflectionProbe2", 14);
                    shader->setValue("reflectionProbe3", 15);
                    shader->setValue("planarReflectionEnabled", false);
                    shader->setValue("planarReflectionMap", 7);

                    // Lighting uniforms so lit (PBR/Phong) decal materials
                    // evaluate exactly like meshes. Flat/unlit materials simply
                    // ignore them (uniform lookups for absent locations are no-ops).
                    int countSun = 0, countPoint = 0, countSpot = 0;
                    for (size_t j = 0; j < scene->getLights().size(); ++j)
                    {
                        kLight *light = scene->getLights().at(j);
                        if (light == nullptr || !light->getActive())
                            continue;

                        // Refresh the light's world transform so point/spot
                        // positions and sun/spot directions inherit any parent
                        // chain's translation/rotation.
                        light->calculateModelMatrix();

                        if (light->getLightType() == LIGHT_TYPE_SUN)
                        {
                            kString idx = std::to_string(countSun);
                            shader->setValue("sunLights[" + idx + "].power", light->getPower());
                            shader->setValue("sunLights[" + idx + "].direction", glm::normalize(light->getGlobalRotation() * kVec3(0.0f, -1.0f, 0.0f)));
                            shader->setValue("sunLights[" + idx + "].diffuse", light->getDiffuseColor());
                            shader->setValue("sunLights[" + idx + "].specular", light->getSpecularColor());
                            countSun++;
                        }
                        else if (light->getLightType() == LIGHT_TYPE_POINT)
                        {
                            kString idx = std::to_string(countPoint);
                            shader->setValue("pointLights[" + idx + "].power", light->getPower());
                            shader->setValue("pointLights[" + idx + "].position", light->getGlobalPosition());
                            shader->setValue("pointLights[" + idx + "].constant", light->getConstant());
                            shader->setValue("pointLights[" + idx + "].linear", light->getLinear());
                            shader->setValue("pointLights[" + idx + "].quadratic", light->getQuadratic());
                            shader->setValue("pointLights[" + idx + "].diffuse", light->getDiffuseColor());
                            shader->setValue("pointLights[" + idx + "].specular", light->getSpecularColor());
                            countPoint++;
                        }
                        else if (light->getLightType() == LIGHT_TYPE_SPOT)
                        {
                            kString idx = std::to_string(countSpot);
                            shader->setValue("spotLights[" + idx + "].power", light->getPower());
                            shader->setValue("spotLights[" + idx + "].position", light->getGlobalPosition());
                            shader->setValue("spotLights[" + idx + "].direction", glm::normalize(light->getGlobalRotation() * kVec3(0.0f, -1.0f, 0.0f)));
                            shader->setValue("spotLights[" + idx + "].cutOff", light->getCutOff());
                            shader->setValue("spotLights[" + idx + "].outerCutOff", light->getOuterCutOff());
                            shader->setValue("spotLights[" + idx + "].distance", light->getDistance());
                            shader->setValue("spotLights[" + idx + "].constant", light->getConstant());
                            shader->setValue("spotLights[" + idx + "].linear", light->getLinear());
                            shader->setValue("spotLights[" + idx + "].quadratic", light->getQuadratic());
                            shader->setValue("spotLights[" + idx + "].diffuse", light->getDiffuseColor());
                            shader->setValue("spotLights[" + idx + "].specular", light->getSpecularColor());
                            countSpot++;
                        }
                    }
                    shader->setValue("sunLightNum", countSun);
                    shader->setValue("pointLightNum", countPoint);
                    shader->setValue("spotLightNum", countSpot);
                    // Decals do not project light cookies; reset the count so a
                    // shader program shared with a mesh draw never samples a
                    // stale cookie slot.
                    shader->setValue("cookieLightCount", 0);
                    shader->setValue("spotShadowLightIndex", -1);
                    shader->setValue("pointShadowLightIndex", -1);

                    // Scene ambient + skybox IBL ambient (used by PBR/Phong).
                    shader->setValue("sceneAmbient", scene->getAmbientLightColor());
                    shader->setValue("skyboxAmbientEnabled", scene->getSkyboxAmbientEnabled());
                    shader->setValue("skyboxAmbientStrength", scene->getSkyboxAmbientStrength());

                    bool decalSkyboxBound = false;
                    {
                        kMaterial *skyboxMaterial = scene->getSkyboxMaterial();
                        if (skyboxMaterial != nullptr && skyboxMaterial->getTextures().size() > 0 &&
                            skyboxMaterial->getTexture(0)->getType() == kTextureType::TEX_TYPE_CUBE)
                        {
                            driver->bindTextureCube(9, skyboxMaterial->getTexture(0)->getTextureID());
                            shader->setValue("skyboxMap", 9);
                            decalSkyboxBound = true;
                        }
                    }

                    // Lit (PBR/Phong) decal materials receive scene shadows the
                    // same way meshes do. Flat/unlit materials simply ignore
                    // these uniforms. The decal geometry is already world-space
                    // (normal matrix = identity), so it samples the cascaded
                    // shadow map exactly like the mesh path above.
                    const int decalShadowUnit = 8;
                    int decalCascCount = std::max(1, std::min(shadowCascadeCount, kMaxShadowCascades));
                    driver->bindTexture2DArray(decalShadowUnit, shadowTexArray);
                    shader->setValue("shadowMapArray", decalShadowUnit);
                    std::vector<kMat4> decalLsm(lightSpaceMatrices, lightSpaceMatrices + decalCascCount);
                    shader->setValue("lightSpaceMatrices", decalLsm);
                    shader->setValue("cascadeSplits",
                                     kVec4(cascadeSplits[0], cascadeSplits[1], cascadeSplits[2], cascadeSplits[3]));
                    shader->setValue("cascadeCount", decalCascCount);
                    shader->setValue("shadowResolution", (float)getEffectiveShadowResolution());
                    shader->setValue("shadowDebug", shadowDebug);
                    shader->setValue("enableShadow", enableShadow);
                    shader->setValue("receiveShadow", true);
                    shader->setValue("shadowBias", shadowBias);
                    shader->setValue("shadowNormalBias", shadowNormalBias);
                    shader->setValue("shadowNormalOffset", shadowNormalOffset);
                    shader->setValue("shadowSoftness", shadowSoftness);

                    // Reset texture-presence flags so a previous draw's material
                    // doesn't leak its has_X flags onto this decal.
                    shader->setValue("has_albedoMap", false);
                    shader->setValue("has_normalMap", false);
                    shader->setValue("has_specularMap", false);
                    shader->setValue("has_glossinessMap", false);
                    shader->setValue("has_emissiveMap", false);
                    shader->setValue("has_metalRoughAOMap", false);

                    // Material textures (unit 0..N-1).
                    size_t texCount = mat->getTextures().size();
                    for (size_t k = 0; k < texCount; ++k)
                    {
                        kTexture *tex = mat->getTexture(k);
                        if (tex == nullptr)
                            continue;

                        if (tex->getType() == kTextureType::TEX_TYPE_2D)
                            driver->bindTexture2D((int)k, tex->getTextureID());
                        else if (tex->getType() == kTextureType::TEX_TYPE_CUBE)
                            driver->bindTextureCube((int)k, tex->getTextureID());

                        shader->setValue(tex->getTextureName().c_str(), (int)k); // sampler -> glUniform1i
                        shader->setValue("has_" + tex->getTextureName(), true);
                    }

                    // Dynamic, shader-driven parameters (from `// @var`
                    // annotations). Scalars/vectors set the uniform of the same
                    // name; sampler params bind their texture to a free unit.
                    int paramTexUnit = (int)texCount;
                    for (const auto &kv : mat->getParams())
                    {
                        const kString &pn = kv.first;
                        const kMaterialParam &p = kv.second;
                        switch (p.type)
                        {
                        case kMaterialParamType::FLOAT:
                            shader->setValue(pn, p.value.x);
                            break;
                        case kMaterialParamType::INT:
                            shader->setValue(pn, (int)p.value.x);
                            break;
                        case kMaterialParamType::BOOL:
                            shader->setValue(pn, p.value.x != 0.0f);
                            break;
                        case kMaterialParamType::VEC2:
                            shader->setValue(pn, kVec2(p.value.x, p.value.y));
                            break;
                        case kMaterialParamType::VEC3:
                            shader->setValue(pn, kVec3(p.value.x, p.value.y, p.value.z));
                            break;
                        case kMaterialParamType::VEC4:
                            shader->setValue(pn, p.value);
                            break;
                        case kMaterialParamType::SAMPLER2D:
                            if (p.texture && paramTexUnit < 8)
                            {
                                // See the mesh path above: D3D11 reports a fixed sampler
                                // register, GL returns -1 and assigns a free unit.
                                int unit = driver->getTextureUnitForSampler(
                                    shader->getShaderProgram(), pn);
                                if (unit < 0)
                                {
                                    unit = paramTexUnit;
                                    shader->setValue(pn, unit);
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
                            if (p.texture && paramTexUnit < 8)
                            {
                                int unit = driver->getTextureUnitForSampler(
                                    shader->getShaderProgram(), pn);
                                if (unit < 0)
                                {
                                    unit = paramTexUnit;
                                    shader->setValue(pn, unit);
                                }
                                driver->bindTextureCube(unit, p.texture->getTextureID());
                                shader->setValue("has_" + pn, true);
                                paramTexUnit++;
                            }
                            break;
                        case kMaterialParamType::SAMPLER3D:
                            if (p.texture && paramTexUnit < 8)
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

                    // Projection-depth fade: the generated geometry stores a
                    // per-vertex fade factor (1 at the projector, 0 at the far
                    // face of the volume) in the vertex-colour slot; the
                    // material shader multiplies it into alpha when enabled.
                    // Disabled by default; the flag is reset after the draw so
                    // meshes sharing this shader program never inherit it.
                    shader->setValue("decalFadeEnabled", decal->getFadeByDistance());

                    decal->draw();

                    shader->setValue("decalFadeEnabled", false);

                    // Unbind material + param units.
                    for (int k = paramTexUnit - 1; k >= 0; --k)
                    {
                        driver->unbindTexture2D(k);
                        driver->unbindTextureCube(k);
                        driver->unbindTexture3D(k);
                    }
                    if (decalSkyboxBound)
                        driver->unbindTextureCube(9);
                    shader->unuse();
                }
            }

            // Editor gizmo icon: a billboard at the pivot drawn with a
            // dedicated icon material (the projection material carries the
            // decal artwork, so it cannot double as the icon). Editor-only —
            // skipped in the Game view and at runtime.
            if (kMaterial *iconMat = decal->getIconMaterial();
                iconMat != nullptr && editorGizmosEnabled)
            {
                if (world->getMainCamera() != nullptr && iconMat->getShader() != nullptr)
                {
                    if (iconMat->getTransparent() == kTransparentType::TRANSP_TYPE_BLEND)
                    {
                        driver->setBlend(true);
                        driver->setBlendFunc(kBlendFactor::SRC_ALPHA, kBlendFactor::ONE_MINUS_SRC_ALPHA);
                    }
                    else
                    {
                        driver->setBlend(false);
                    }
                    driver->setCullFace(false);

                    kMat4 iconView = world->getMainCamera()->getViewMatrix();
                    kMat4 iconProj = world->getMainCamera()->getProjectionMatrix();
                    kShader *iconShader = iconMat->getShader();
                    iconShader->use();

                    iconShader->setValue("viewProjection", iconProj * iconView);
                    iconShader->setValue("cameraRightWorldSpace", kVec3(iconView[0][0], iconView[1][0], iconView[2][0]));
                    iconShader->setValue("cameraUpWorldSpace", kVec3(iconView[0][1], iconView[1][1], iconView[2][1]));
                    iconShader->setValue("billboardPosition", decal->getGlobalPosition());
                    iconShader->setValue("billboardSize", kVec2(iconGizmoSize, iconGizmoSize));
                    iconShader->setValue("color", kVec3(1.0f, 1.0f, 1.0f));

                    for (size_t l = 0; l < iconMat->getTextures().size(); ++l)
                    {
                        kTexture *tex = iconMat->getTexture(l);
                        if (tex != nullptr && tex->getType() == kTextureType::TEX_TYPE_2D)
                        {
                            driver->bindTexture2D((int)l, tex->getTextureID());
                            driver->setUniformInt(iconShader->getShaderProgram(), "albedoMap", (int)l);
                        }
                    }

                    decal->drawIcon();

                    driver->unbindTexture2D(0);
                    iconShader->unuse();
                }
            }
        }
        else if (editorGizmosEnabled && currentNode->getType() == kNodeType::NODE_TYPE_LIGHT)
        {
            kLight *currentLight = (kLight *)currentNode;

            if (editorGizmosEnabled && world->getMainCamera() != nullptr && currentLight->getMaterial() != nullptr)
            {
                kMat4 view = world->getMainCamera()->getViewMatrix();
                kMat4 projection = world->getMainCamera()->getProjectionMatrix();

                if (currentLight->getMaterial()->getTransparent() == kTransparentType::TRANSP_TYPE_BLEND)
                {
                    driver->setBlend(true);
                    driver->setBlendFunc(kBlendFactor::SRC_ALPHA, kBlendFactor::ONE_MINUS_SRC_ALPHA);
                }
                else
                {
                    driver->setBlend(false);
                }

                if (currentLight->getMaterial()->getShader() != nullptr)
                {
                    kShader *shader = currentLight->getMaterial()->getShader();
                    shader->use();

                    shader->setValue("viewProjection", projection * view);
                    shader->setValue("cameraRightWorldSpace", kVec3(view[0][0], view[1][0], view[2][0]));
                    shader->setValue("cameraUpWorldSpace", kVec3(view[0][1], view[1][1], view[2][1]));
                    shader->setValue("billboardPosition", currentLight->getGlobalPosition());
                    shader->setValue("billboardSize", kVec2(iconGizmoSize, iconGizmoSize));
                    shader->setValue("color", currentLight->getDiffuseColor());

                    for (size_t l = 0; l < currentLight->getMaterial()->getTextures().size(); l++)
                    {
                        kTexture *tex = currentLight->getMaterial()->getTexture(l);
                        if (tex != nullptr && tex->getType() == kTextureType::TEX_TYPE_2D)
                        {
                            driver->bindTexture2D((int)l, tex->getTextureID());
                            driver->setUniformInt(shader->getShaderProgram(), "albedoMap", (int)l);
                        }
                    }

                    currentLight->draw();

                    driver->unbindTexture2D(0);
                    shader->unuse();
                }
            }
        }
        else if (editorGizmosEnabled && currentNode->getType() == kNodeType::NODE_TYPE_CAMERA)
        {
            kCamera *currentCamera = (kCamera *)currentNode;

            // A camera shouldn't render its own gizmo when we're viewing the
            // scene through it (the icon would smear across the whole view).
            // Other cameras in the scene still get their icon.
            if (currentCamera == world->getMainCamera())
                goto renderChildren;

            if (editorGizmosEnabled && world->getMainCamera() != nullptr && currentCamera->getMaterial() != nullptr)
            {
                kMat4 view = world->getMainCamera()->getViewMatrix();
                kMat4 projection = world->getMainCamera()->getProjectionMatrix();

                if (currentCamera->getMaterial()->getTransparent() == kTransparentType::TRANSP_TYPE_BLEND)
                {
                    driver->setBlend(true);
                    driver->setBlendFunc(kBlendFactor::SRC_ALPHA, kBlendFactor::ONE_MINUS_SRC_ALPHA);
                }
                else
                {
                    driver->setBlend(false);
                }

                if (currentCamera->getMaterial()->getShader() != nullptr)
                {
                    kShader *shader = currentCamera->getMaterial()->getShader();
                    shader->use();

                    shader->setValue("viewProjection", projection * view);
                    shader->setValue("cameraRightWorldSpace", kVec3(view[0][0], view[1][0], view[2][0]));
                    shader->setValue("cameraUpWorldSpace", kVec3(view[0][1], view[1][1], view[2][1]));
                    shader->setValue("billboardPosition", currentCamera->getGlobalPosition());
                    shader->setValue("billboardSize", kVec2(iconGizmoSize, iconGizmoSize));
                    shader->setValue("color", kVec3(1.0f, 1.0f, 1.0f));

                    for (size_t l = 0; l < currentCamera->getMaterial()->getTextures().size(); l++)
                    {
                        kTexture *tex = currentCamera->getMaterial()->getTexture(l);
                        if (tex != nullptr && tex->getType() == kTextureType::TEX_TYPE_2D)
                        {
                            driver->bindTexture2D((int)l, tex->getTextureID());
                            driver->setUniformInt(shader->getShaderProgram(), "albedoMap", (int)l);
                        }
                    }

                    currentCamera->draw();

                    driver->unbindTexture2D(0);
                    shader->unuse();
                }
            }
        }
        else if (editorGizmosEnabled && currentNode->getType() == kNodeType::NODE_TYPE_AUDIO)
        {
            kObject *audioObj = currentNode;

            if (editorGizmosEnabled && world->getMainCamera() != nullptr && audioObj->getMaterial() != nullptr)
            {
                kMat4 view = world->getMainCamera()->getViewMatrix();
                kMat4 projection = world->getMainCamera()->getProjectionMatrix();

                if (audioObj->getMaterial()->getTransparent() == kTransparentType::TRANSP_TYPE_BLEND)
                {
                    driver->setBlend(true);
                    driver->setBlendFunc(kBlendFactor::SRC_ALPHA, kBlendFactor::ONE_MINUS_SRC_ALPHA);
                }
                else
                {
                    driver->setBlend(false);
                }

                if (audioObj->getMaterial()->getShader() != nullptr)
                {
                    kShader *shader = audioObj->getMaterial()->getShader();
                    shader->use();

                    shader->setValue("viewProjection", projection * view);
                    shader->setValue("cameraRightWorldSpace", kVec3(view[0][0], view[1][0], view[2][0]));
                    shader->setValue("cameraUpWorldSpace", kVec3(view[0][1], view[1][1], view[2][1]));
                    shader->setValue("billboardPosition", audioObj->getGlobalPosition());
                    shader->setValue("billboardSize", kVec2(iconGizmoSize, iconGizmoSize));
                    shader->setValue("color", kVec3(1.0f, 1.0f, 1.0f));

                    for (size_t l = 0; l < audioObj->getMaterial()->getTextures().size(); l++)
                    {
                        kTexture *tex = audioObj->getMaterial()->getTexture(l);
                        if (tex != nullptr && tex->getType() == kTextureType::TEX_TYPE_2D)
                        {
                            driver->bindTexture2D((int)l, tex->getTextureID());
                            driver->setUniformInt(shader->getShaderProgram(), "albedoMap", (int)l);
                        }
                    }

                    audioObj->draw();

                    driver->unbindTexture2D(0);
                    shader->unuse();
                }
            }
        }
        else if (currentNode->getType() == kNodeType::NODE_TYPE_OBJECT)
        {
            kObject *currentObject = currentNode;

            // Editor gizmo (authoring aid). An IMAGE gizmo is drawn as a
            // billboard from the object's icon material and replaces the normal
            // material draw (the icon material carries the gizmo texture).
            // Shape gizmos are wireframe overlays drawn in addition to any
            // real material.
            bool gizmoIsImage = false;
            if (editorGizmosEnabled && currentObject->hasGizmo() &&
                world->getMainCamera() != nullptr)
            {
                renderObjectGizmo(world, currentObject);
                gizmoIsImage = (currentObject->getGizmoShape() == kGizmoShape::GIZMO_SHAPE_IMAGE);
            }

            if (!gizmoIsImage && currentObject->getMaterial() != nullptr)
            {
                if (currentObject->getMaterial()->getTransparent() == kTransparentType::TRANSP_TYPE_BLEND)
                {
                    driver->setBlend(true);
                    driver->setBlendFunc(kBlendFactor::SRC_ALPHA, kBlendFactor::ONE_MINUS_SRC_ALPHA);
                }
                else
                {
                    driver->setBlend(false);
                }

                if (currentObject->getMaterial()->getShader() != nullptr)
                {
                    kShader *shader = currentObject->getMaterial()->getShader();
                    shader->use();

                    shader->setValue("modelMatrix", currentObject->getModelMatrixWorld());
                    shader->setValue("viewMatrix", world->getMainCamera()->getViewMatrix());
                    shader->setValue("projectionMatrix", world->getMainCamera()->getProjectionMatrix());

                    currentObject->draw();

                    driver->unbindTexture2D(0);
                    shader->unuse();
                }
            }
        }
    renderChildren:
        // Recurse children
        for (size_t i = 0; i < currentNode->getChildren().size(); ++i)
        {
            if (currentNode->getChildren().at(i) != nullptr)
                renderSceneGraph(world, scene, currentNode->getChildren().at(i), transparent, deltaTime);
        }
    }

    void kRenderer::renderSceneGraphShadow(kWorld *world, kScene *scene, kObject *currentNode,
                                           const kMat4 &lightSpaceMatrix, const kMat4 &lightView,
                                           float lightRadius, float lightZExtent, float deltaTime,
                                           bool dynamicOnly, bool ancestorStatic)
    {
        if (currentNode == nullptr || !currentNode->getActive())
            return;

        currentNode->calculateModelMatrix();
        const bool effectiveStatic = ancestorStatic || currentNode->getStatic();
        const bool skipForDynamicOnly = dynamicOnly && effectiveStatic;

        if (currentNode->getType() == kNodeType::NODE_TYPE_MESH)
        {
            kMesh *currentMesh = (kMesh *)currentNode;

            // Cascade culling (see header): reject casters whose world AABB
            // lies fully outside this cascade's light-space box. Skinned meshes
            // are exempt — their local AABB is the rest pose, which can be far
            // smaller than the animated pose, so culling them risks dropout.
            bool inCascade = true;
            if (currentMesh->getCastShadow() && !skipForDynamicOnly &&
                !currentMesh->getSkinned() && currentMesh->getLocalAABB().isValid())
            {
                kAABB wb = currentMesh->getWorldAABB();
                const float margin = lightRadius * 0.02f + 0.01f;
                float mnx =  1e30f, mxx = -1e30f;
                float mny =  1e30f, mxy = -1e30f;
                float mnz =  1e30f, mxz = -1e30f;
                for (int c = 0; c < 8; ++c)
                {
                    kVec3 p((c & 1) ? wb.max.x : wb.min.x,
                            (c & 2) ? wb.max.y : wb.min.y,
                            (c & 4) ? wb.max.z : wb.min.z);
                    kVec4 lp = lightView * kVec4(p, 1.0f);
                    mnx = std::min(mnx, lp.x); mxx = std::max(mxx, lp.x);
                    mny = std::min(mny, lp.y); mxy = std::max(mxy, lp.y);
                    mnz = std::min(mnz, lp.z); mxz = std::max(mxz, lp.z);
                }
                // Ortho box is x,y ∈ [-R, R] and z ∈ [-2Z, 0] (light looks
                // down -Z, eye sits Z behind the slice centre).
                inCascade = !(mxx < -lightRadius - margin || mnx > lightRadius + margin ||
                              mxy < -lightRadius - margin || mny > lightRadius + margin ||
                              mxz < -2.0f * lightZExtent - margin || mnz > margin);
            }

            if (currentMesh->getCastShadow() && !skipForDynamicOnly && inCascade)
            {
                shadowShader->setValue("lightSpaceMatrix", lightSpaceMatrix);
                shadowShader->setValue("modelMatrix", currentMesh->getModelMatrixWorld());

                std::vector<kMat4> boneTransforms(128, kMat4(1.0f));
                if (currentMesh->getSkinned() && currentMesh->getAnimator() != nullptr)
                {
                    if (!currentMesh->getStatic())
                        currentMesh->getAnimator()->updateAnimation(
                            deltaTime * currentMesh->getAnimator()->getCurrentAnimation()->getSpeed(), frameId);
                    boneTransforms = currentMesh->getAnimator()->getFinalBoneMatrices();
                }
                shadowShader->setValue("finalBonesMatrices", boneTransforms);

                // Morph weights must match the shadow pass too, otherwise the
                // depth geometry would use the un-morphed rest shape.
                {
                    std::vector<float> morphWeights((size_t)kMesh::MAX_MORPH_TARGETS, 0.0f);
                    const std::vector<float> &mw = currentMesh->getMorphWeights();
                    for (size_t m = 0; m < mw.size() && m < morphWeights.size(); ++m)
                        morphWeights[m] = mw[m];
                    if (!mw.empty())
                        shadowShader->setValue("morphWeights", morphWeights);
                }

                // Terrain height displacement: bind u_HeightMap if the mesh's
                // material has it as a dynamic parameter.
                bool hasHeightMap = false;
                kMaterial *mat = currentMesh->getMaterial();
                if (mat && mat->hasParam("u_HeightMap"))
                {
                    const kMaterialParam &hp = mat->getParams().at("u_HeightMap");
                    if (hp.type == kMaterialParamType::SAMPLER2D && hp.texture && hp.texture->getTextureID() != 0)
                    {
                        driver->bindTexture2D(0, hp.texture->getTextureID());
                        shadowShader->setValue("u_HeightMap", 0);
                        shadowShader->setValue("has_u_HeightMap", true);
                        hasHeightMap = true;
                    }
                    if (mat->hasParam("u_HeightScale"))
                        shadowShader->setValue("u_HeightScale", mat->getParams().at("u_HeightScale").value.x);
                }
                if (!hasHeightMap)
                    shadowShader->setValue("has_u_HeightMap", false);

                currentMesh->draw();

                if (hasHeightMap)
                    driver->unbindTexture2D(0);
            }
        }

        for (size_t i = 0; i < currentNode->getChildren().size(); ++i)
        {
            if (currentNode->getChildren().at(i) != nullptr)
                renderSceneGraphShadow(world, scene, currentNode->getChildren().at(i),
                                       lightSpaceMatrix, lightView, lightRadius, lightZExtent,
                                       deltaTime, dynamicOnly, effectiveStatic);
        }
    }

    kVec4 kRenderer::getClearColor()
    {
        return clearColor;
    }

    void kRenderer::setClearColor(kVec4 newColor)
    {
        newColor.r = srgbToLinear(newColor.r);
        newColor.g = srgbToLinear(newColor.g);
        newColor.b = srgbToLinear(newColor.b);
        clearColor = newColor;
        if (driver)
            driver->setClearColor(clearColor.r, clearColor.g, clearColor.b, clearColor.a);
    }

    void kRenderer::setEnableScreenBuffer(bool newEnable, bool useDefaultShader)
    {
        enableScreenBuffer = newEnable;

        if (newEnable)
        {
            driver->setMultisample(true);
            driver->setSRGBEncoding(false);

            // Screen quad
            float quadVerts[] = {
                -1.0f,
                -1.0f,
                0.0f,
                0.0f,
                1.0f,
                -1.0f,
                1.0f,
                0.0f,
                1.0f,
                1.0f,
                1.0f,
                1.0f,
                -1.0f,
                1.0f,
                0.0f,
                1.0f,
            };
            uint32_t quadIndices[] = {0, 1, 2, 2, 3, 0};

            quadVao = driver->createVertexArray();
            quadVbo = driver->createBuffer();
            quadEbo = driver->createBuffer();
            driver->bindVertexArray(quadVao);
            driver->uploadVertexBuffer(quadVbo, quadVerts, sizeof(quadVerts));
            driver->setVertexAttribFloat(0, 2, 4 * sizeof(float), 0);
            driver->setVertexAttribFloat(1, 2, 4 * sizeof(float), 2 * sizeof(float));
            driver->uploadIndexBuffer(quadEbo, quadIndices, sizeof(quadIndices));
            driver->unbindVertexArray();

            // MSAA FBO
            fboMsaa = driver->createFramebuffer();
            // Prefer RGBA16F so HDR highlights survive the scene pass; fall back to
            // the 8-bit target when the backend cannot provide one.
            fboTexColorMsaa = driver->createFBOColorTextureMSAAHDR(8, fboWidth, fboHeight);
            fboColorHDR = fboTexColorMsaa != 0;
            if (!fboColorHDR)
                fboTexColorMsaa = driver->createFBOColorTextureMSAA(8, fboWidth, fboHeight);
            driver->attachFBOColorTextureMSAA(fboMsaa, fboTexColorMsaa);
            rboDepthMsaa = driver->createRenderbuffer();
            driver->setupRenderbufferMSAA(rboDepthMsaa, 8, fboWidth, fboHeight);
            driver->attachRenderbufferDepthStencil(fboMsaa, rboDepthMsaa);
            driver->bindFramebuffer(fboMsaa);
            driver->setFramebufferDrawBuffer();
            if (!driver->isFramebufferComplete())
            {
                std::cerr << "MSAA FBO not complete!" << std::endl;
                return;
            }
            driver->unbindFramebuffer();

            // Resolve FBO
            fbo = driver->createFramebuffer();
            fboTexColor = fboColorHDR
                              ? driver->createFBOColorTextureHDR(fboWidth, fboHeight)
                              : driver->createFBOColorTexture(fboWidth, fboHeight);
            driver->attachFBOColorTexture(fbo, fboTexColor);
            // Prefer a depth texture so the screen-space effects can sample depth;
            // fall back to a renderbuffer when the backend cannot provide one.
            fboTexDepth = driver->createFBODepthStencilTexture(fboWidth, fboHeight);
            if (fboTexDepth != 0)
            {
                driver->attachFBODepthStencilTexture(fbo, fboTexDepth);
            }
            else
            {
                rboDepth = driver->createRenderbuffer();
                driver->setupRenderbuffer(rboDepth, fboWidth, fboHeight);
                driver->attachRenderbufferDepthStencil(fbo, rboDepth);
            }
            driver->bindFramebuffer(fbo);
            driver->setFramebufferDrawBuffer();
            if (!driver->isFramebufferComplete())
            {
                std::cerr << "Resolve FBO not complete!" << std::endl;
                return;
            }
            driver->unbindFramebuffer();

            if (useDefaultShader)
            {
                kString vertexShader = R"(#version 330 core
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aTexCoord;
out vec2 TexCoord;

void main()
{
    TexCoord = aTexCoord;
    gl_Position = vec4(aPos, 0.0, 1.0);
})";

                kString fragmentShader = R"(#version 330 core
in vec2 TexCoord;
out vec4 FragColor;

uniform sampler2D screenTexture;
uniform int enable_autoExposure;
uniform float exposure;
uniform float contrast;
uniform float gamma;

void main()
{
    vec3 color = texture(screenTexture, TexCoord).rgb;
    vec3 mapped = color * exposure;
    mapped = (mapped - 0.5) * contrast + 0.5;
    mapped = pow(max(mapped, vec3(0.0)), vec3(1.0 / gamma));
    FragColor = vec4(mapped, 1.0);
})";

                kShader *newScreenShader = new kShader();
                newScreenShader->loadShadersCode(vertexShader.c_str(), fragmentShader.c_str());
                setScreenShader(newScreenShader);
            }
        }
        else
        {
            driver->setSRGBEncoding(true);
        }
    }

    bool kRenderer::getEnableScreenBuffer()
    {
        return enableScreenBuffer;
    }

    void kRenderer::setScreenShader(kShader *newShader)
    {
        screenShader = newShader;
    }

    kShader *kRenderer::getScreenShader()
    {
        return screenShader;
    }

    void kRenderer::setEnableShadow(bool newEnable, bool useDefaultShader)
    {
        enableShadow = newEnable;

        // Allocate shadow resources lazily so this setter is cheap to call
        // every frame (the studio toggles it from kScene::getShadowsEnabled).
        // Once allocated we keep the FBO around — toggling shadows off just
        // skips the pass, it doesn't tear the resources down.
        if (newEnable && (shadowTexArray == 0 ||
                          getEffectiveShadowResolution() != allocatedShadowResolution ||
                          (useDefaultShader && shadowShader == nullptr)))
        {
            // One depth-texture array (max cascades) + one FBO; the per-cascade
            // layer is attached during the shadow pass. Allocate at the effective
            // resolution: terrain may already have overridden the authored size.
            if (shadowTexArray == 0 ||
                getEffectiveShadowResolution() != allocatedShadowResolution)
                rebuildShadowResources(getEffectiveShadowResolution());

            if (useDefaultShader && shadowShader == nullptr)
            {
                kString vertexShader = R"(#version 330 core
layout (location = 0) in vec3 vertexPosition;
layout (location = 2) in vec2 texCoord;
layout (location = 6) in ivec4 boneIDs;
layout (location = 7) in vec4 weights;
layout (location = 8)  in vec3 morphPosition0;
layout (location = 9)  in vec3 morphPosition1;
layout (location = 10) in vec3 morphPosition2;
layout (location = 11) in vec3 morphPosition3;

uniform mat4 lightSpaceMatrix;
uniform mat4 modelMatrix;

uniform bool        has_u_HeightMap;
uniform sampler2D   u_HeightMap;
uniform float       u_HeightScale;

const int MAX_BONES = 128;
const int MAX_BONE_INFLUENCE = 4;
const int MAX_MORPH_TARGETS = 4;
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

    if (totalWeight == 0.0)
        totalPosition = vec4(morphedPosition, 1.0);

    vec4 worldPos = modelMatrix * totalPosition;
    if (has_u_HeightMap)
        worldPos.y += texture(u_HeightMap, texCoord).r * u_HeightScale;
    gl_Position = lightSpaceMatrix * worldPos;
})";

                kString fragmentShader = R"(#version 330 core
void main() {}
)";

                kShader *newShadowShader = new kShader();
                newShadowShader->loadShadersCode(vertexShader.c_str(), fragmentShader.c_str());
                setShadowShader(newShadowShader);
            }
        }
    }

    bool kRenderer::getEnableShadow()
    {
        return enableShadow;
    }

    void kRenderer::setShadowShader(kShader *newShader)
    {
        shadowShader = newShader;
    }

    kShader *kRenderer::getShadowShader()
    {
        return shadowShader;
    }

    void kRenderer::setShadowCascadeCount(int count)
    {
        shadowCascadeCount = std::max(1, std::min(count, kMaxShadowCascades));
    }

    void kRenderer::setShadowResolution(int resolution)
    {
        if (resolution <= 0 || resolution == shadowResolution)
            return;
        shadowResolution = resolution;

        // Rebuild only when the authored value is the one actually in use: a
        // terrain override keeps the map at the terrain-driven size.
        if (enableShadow && shadowTexArray &&
            getEffectiveShadowResolution() != allocatedShadowResolution)
            rebuildShadowResources(getEffectiveShadowResolution());
    }

    void kRenderer::setTerrainShadowResolution(int resolution)
    {
        if (resolution < 0)
            resolution = 0;
        if (resolution == terrainShadowResolution)
            return;
        terrainShadowResolution = resolution;

        if (enableShadow && shadowTexArray &&
            getEffectiveShadowResolution() != allocatedShadowResolution)
            rebuildShadowResources(getEffectiveShadowResolution());
    }

    int kRenderer::computeTerrainShadowResolution(kScene *scene) const
    {
        if (scene == nullptr)
            return 0;

        // Terrain tiles own the policy: kMesh::getTerrainShadowResolution()
        // derives the map size from each tile's world size. Use the largest tile
        // in the scene (they normally share one size), so the renderer just
        // honours what the terrain asks for instead of the scene's authored
        // shadow_map_resolution. Non-terrain meshes return 0.
        int resolution = 0;
        for (kMesh *mesh : scene->getMeshesRef())
        {
            if (mesh == nullptr)
                continue;
            resolution = (std::max)(resolution, mesh->getTerrainShadowResolution());
        }
        return resolution;
    }

    void kRenderer::rebuildShadowResources(int resolution)
    {
        if (resolution <= 0)
            resolution = 1;

        if (shadowTexArray != 0)
        {
            driver->deleteFBOTexture(shadowTexArray);
            shadowTexArray = 0;
        }

        shadowTexArray = driver->createFBODepthTextureArray(
            resolution, resolution, kMaxShadowCascades);
        if (shadowFbo == 0)
            shadowFbo = driver->createFramebuffer();
        driver->attachFBODepthTextureLayer(shadowFbo, shadowTexArray, 0);

        if (!driver->isFramebufferComplete())
            std::cerr << "Shadow framebuffer is incomplete" << std::endl;

        // Dynamic-caster-only shadow map, at half resolution to limit cost.
        if (dynamicShadowTexArray != 0)
        {
            driver->deleteFBOTexture(dynamicShadowTexArray);
            dynamicShadowTexArray = 0;
        }
        dynamicShadowResolution = std::max(256, resolution / 2);
        dynamicShadowTexArray = driver->createFBODepthTextureArray(
            dynamicShadowResolution, dynamicShadowResolution, kMaxShadowCascades);
        if (dynamicShadowFbo == 0)
            dynamicShadowFbo = driver->createFramebuffer();
        driver->attachFBODepthTextureLayer(dynamicShadowFbo, dynamicShadowTexArray, 0);
        if (!driver->isFramebufferComplete())
            std::cerr << "Dynamic shadow framebuffer is incomplete" << std::endl;
        driver->unbindFramebuffer();

        allocatedShadowResolution = resolution;
    }

    void kRenderer::setEnableAutoExposure(bool newEnable)
    {
        enableAutoExposure = newEnable;
    }

    bool kRenderer::getEnableAutoExposure()
    {
        return enableAutoExposure;
    }

    void kRenderer::resizeFbo(int newWidth, int newHeight)
    {
        if (newWidth == fboWidth && newHeight == fboHeight)
            return;
        if (newWidth <= 0 || newHeight <= 0)
            return;

        driver->setMultisample(true);

        // Resize MSAA color texture and depth RBO
        if (fboColorHDR)
            driver->resizeFBOColorTextureMSAAHDR(fboTexColorMsaa, 8, newWidth, newHeight);
        else
            driver->resizeFBOColorTextureMSAA(fboTexColorMsaa, 8, newWidth, newHeight);
        driver->setupRenderbufferMSAA(rboDepthMsaa, 8, newWidth, newHeight);

        // Re-attach to MSAA FBO
        driver->attachFBOColorTextureMSAA(fboMsaa, fboTexColorMsaa);
        driver->attachRenderbufferDepthStencil(fboMsaa, rboDepthMsaa);
        driver->bindFramebuffer(fboMsaa);
        driver->setFramebufferDrawBuffer();
        driver->unbindFramebuffer();

        // Resize resolve colour + depth textures (the depth texture matches the
        // MSAA renderbuffer format so blitFramebufferDepth can resolve it).
        if (fboColorHDR)
            driver->resizeFBOColorTextureHDR(fboTexColor, newWidth, newHeight);
        else
            driver->resizeFBOColorTexture(fboTexColor, newWidth, newHeight);
        if (fboTexDepth != 0)
            driver->resizeFBODepthStencilTexture(fboTexDepth, newWidth, newHeight);
        else
            driver->setupRenderbuffer(rboDepth, newWidth, newHeight);

        // Re-attach to resolve FBO
        driver->attachFBOColorTexture(fbo, fboTexColor);
        if (fboTexDepth != 0)
            driver->attachFBODepthStencilTexture(fbo, fboTexDepth);
        else
            driver->attachRenderbufferDepthStencil(fbo, rboDepth);
        driver->bindFramebuffer(fbo);
        driver->setFramebufferDrawBuffer();
        driver->unbindFramebuffer();

        fboWidth = newWidth;
        fboHeight = newHeight;
    }

    uint32_t kRenderer::getFboTexture()
    {
        if (!screenPostActive)
            return fboTexColor;
        return screenPostFinalTex != 0 ? screenPostFinalTex : fboTexPost;
    }

    uint32_t kRenderer::getFboDepthTexture()
    {
        return fboTexDepth;
    }

    void kRenderer::setScreenPostShader(kShader *shader)
    {
        screenPostShader = shader;
    }

    kShader *kRenderer::getScreenPostShader()
    {
        return screenPostShader;
    }

    void kRenderer::setScreenPostSettings(const kScreenPostSettings &settings)
    {
        screenPostSettings = settings;
    }

    const kRenderer::kScreenPostSettings &kRenderer::getScreenPostSettings() const
    {
        return screenPostSettings;
    }

    void kRenderer::setScreenFade(float alpha, kVec3 color)
    {
        screenFadeAlpha = glm::clamp(alpha, 0.0f, 1.0f);
        screenFadeColor = color;
    }

    bool kRenderer::isScreenPostActive() const
    {
        return screenPostActive;
    }

    void kRenderer::ensureFogNoiseTexture()
    {
        if (fogNoiseTex3D != 0 || driver == nullptr)
            return;
        const int N = 32;
        const auto hash3 = [](int x, int y, int z, int seed) -> float
        {
            uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u +
                         (uint32_t)z * 2147483647u + (uint32_t)seed;
            h = (h ^ (h >> 13)) * 1274126177u;
            h ^= h >> 16;
            return (float)(h & 0xFFFFFFu) / 16777215.0f;
        };
        const auto vnoise = [&](int x, int y, int z, int period, int seed) -> float
        {
            const int cells = std::max(1, N / period);
            auto wrap = [cells](int v) { v %= cells; return v < 0 ? v + cells : v; };
            int cx = x / period, cy = y / period, cz = z / period;
            float tx = (float)(x % period) / (float)period;
            float ty = (float)(y % period) / (float)period;
            float tz = (float)(z % period) / (float)period;
            tx = tx * tx * (3.0f - 2.0f * tx);
            ty = ty * ty * (3.0f - 2.0f * ty);
            tz = tz * tz * (3.0f - 2.0f * tz);
            int x0 = wrap(cx), x1 = wrap(cx + 1);
            int y0 = wrap(cy), y1 = wrap(cy + 1);
            int z0 = wrap(cz), z1 = wrap(cz + 1);
            auto l = [&](int a, int b, int c) { return hash3(a, b, c, seed); };
            float c00 = l(x0, y0, z0) * (1 - tx) + l(x1, y0, z0) * tx;
            float c10 = l(x0, y1, z0) * (1 - tx) + l(x1, y1, z0) * tx;
            float c01 = l(x0, y0, z1) * (1 - tx) + l(x1, y0, z1) * tx;
            float c11 = l(x0, y1, z1) * (1 - tx) + l(x1, y1, z1) * tx;
            float c0 = c00 * (1 - ty) + c10 * ty;
            float c1 = c01 * (1 - ty) + c11 * ty;
            return c0 * (1 - tz) + c1 * tz;
        };

        std::vector<unsigned char> data((size_t)N * N * N * 4);
        for (int z = 0; z < N; ++z)
        {
            for (int y = 0; y < N; ++y)
            {
                for (int x = 0; x < N; ++x)
                {
                    float v = 0.0f, amp = 0.55f;
                    int period = N / 2;
                    for (int oct = 0; oct < 4; ++oct)
                    {
                        v += amp * vnoise(x, y, z, period, 17 + oct * 31);
                        amp *= 0.5f;
                        period /= 2;
                        if (period < 1)
                            period = 1;
                    }
                    v = std::min(1.0f, std::max(0.0f, v));
                    const unsigned char c = (unsigned char)(v * 255.0f + 0.5f);
                    size_t idx = ((size_t)z * N * N + (size_t)y * N + (size_t)x) * 4;
                    data[idx + 0] = c;
                    data[idx + 1] = c;
                    data[idx + 2] = c;
                    data[idx + 3] = c;
                }
            }
        }
        fogNoiseTex3D = driver->createTexture3D(
            N, N, N, kTextureFormat::TEX_FORMAT_RGBA, data.data(),
            kTextureWrap::REPEAT, kTextureFilter::LINEAR, kTextureFilter::LINEAR, false);
        if (fogNoiseTex3D == 0)
        {
            // Backends without 3D textures: fall back to a 1x1x1 flat volume so
            // fog still renders, just without density noise.
            unsigned char flat[4] = {128, 128, 128, 128};
            fogNoiseTex3D = driver->createTexture3D(
                1, 1, 1, kTextureFormat::TEX_FORMAT_RGBA, flat,
                kTextureWrap::REPEAT, kTextureFilter::LINEAR, kTextureFilter::LINEAR, false);
        }
    }

    void kRenderer::renderScreenPost()
    {
        screenPostActive = false;
        screenPostFinalFbo = 0;
        screenPostFinalTex = 0;

        // The rendered camera can own a screen fade (kCamera::fadeIn/fadeOut).
        // Combine it with the renderer-level fade used by the cinematic player:
        // whichever is more opaque wins, so both systems can be used together.
        const float cameraFadeAlpha =
            screenPostCamera != nullptr ? screenPostCamera->getFadeAlpha() : 0.0f;
        const bool cameraFadeActive = cameraFadeAlpha > 0.0001f;

        const bool postReady =
            driver != nullptr && enableScreenBuffer && fboTexDepth != 0 &&
            screenPostShader != nullptr &&
            (screenPostSettings.anyEnabled() || screenFadeAlpha > 0.0001f ||
             cameraFadeActive) &&
            screenPostCamera != nullptr && fboWidth > 0 && fboHeight > 0;

        // TAA history is only meaningful while the temporal pipeline is running.
        if (!postReady || !screenPostSettings.taa)
            taaHistoryValid = false;

        if (!postReady)
            return;

        float effectiveFadeAlpha = screenFadeAlpha;
        kVec3 effectiveFadeColor = screenFadeColor;
        if (cameraFadeActive && cameraFadeAlpha > effectiveFadeAlpha)
        {
            effectiveFadeAlpha = cameraFadeAlpha;
            effectiveFadeColor = screenPostCamera->getFadeColor();
        }

        screenPostTime += glm::clamp(lastRenderDeltaTime, 0.0f, 0.25f);

        if (fboPost == 0)
        {
            fboPost = driver->createFramebuffer();
            fboTexPost = driver->createFBOColorTexture(fboWidth, fboHeight);
            driver->attachFBOColorTexture(fboPost, fboTexPost);
            driver->bindFramebuffer(fboPost);
            driver->setFramebufferDrawBuffer();
            driver->unbindFramebuffer();
        }
        else if (fboPostWidth != fboWidth || fboPostHeight != fboHeight)
        {
            driver->resizeFBOColorTexture(fboTexPost, fboWidth, fboHeight);
        }
        fboPostWidth = fboWidth;
        fboPostHeight = fboHeight;

        // Camera matrices used by the new vector/depth-driven effects.
        const kMat4 currentView = screenPostCamera->getViewMatrix();
        const kMat4 currentProjection = screenPostCamera->getProjectionMatrix();
        const kMat4 currentViewProjection = currentProjection * currentView;
        const kMat4 previousViewProjection = hasLastPostMatrices
                                                 ? lastPostProjectionMatrix * lastPostViewMatrix
                                                 : currentViewProjection;
        const kVec3 toSunWorld = glm::normalize(-screenPostSunDirection);
        const kVec4 toSunView4 = currentView * kVec4(toSunWorld, 0.0f);
        kVec3 toSunView(toSunView4.x, toSunView4.y, toSunView4.z);
        if (glm::length(toSunView) > 1e-6f)
            toSunView = glm::normalize(toSunView);
        else
            toSunView = kVec3(0.0f, 1.0f, 0.0f);

        // Screen-space position of the primary directional light for god rays.
        // Project a point far along the light direction; the sun is considered
        // visible only when that point lands in front of the camera and inside
        // the viewport.
        kVec2 godRaySunUV(0.5f, 0.5f);
        int godRaySunVisible = 0;
        if (screenPostSettings.godRays)
        {
            const kVec3 sunWorld =
                screenPostCamera->getGlobalPosition() +
                toSunWorld * std::max(screenPostCamera->getFarClip() * 0.5f, 10.0f);
            const kVec4 clip = currentProjection * (currentView * kVec4(sunWorld, 1.0f));
            if (clip.w > 0.0001f)
            {
                const kVec2 sunUV(clip.x / clip.w * 0.5f + 0.5f,
                                  clip.y / clip.w * 0.5f + 0.5f);
                if (sunUV.x >= 0.0f && sunUV.x <= 1.0f &&
                    sunUV.y >= 0.0f && sunUV.y <= 1.0f)
                {
                    godRaySunUV = sunUV;
                    godRaySunVisible = 1;
                }
            }
        }

        // -----------------------------------------------------------------
        // Per-effect pre-passes. Each renders at its own resolution scale
        // (0.25..2.0 of the screen) into an RGBA16F target; the composite pass
        // samples them with an optional box blur.
        // -----------------------------------------------------------------
        const float ssaoScale = glm::clamp(screenPostSettings.ssaoResolution, 0.25f, 2.0f);
        const int aoWidth = std::max(1, (int)std::lround(fboWidth * ssaoScale));
        const int aoHeight = std::max(1, (int)std::lround(fboHeight * ssaoScale));
        const float ssgiScale = glm::clamp(screenPostSettings.ssgiResolution, 0.25f, 2.0f);
        const int giWidth = std::max(1, (int)std::lround(fboWidth * ssgiScale));
        const int giHeight = std::max(1, (int)std::lround(fboHeight * ssgiScale));
        const float ssrScale = glm::clamp(screenPostSettings.ssrResolution, 0.25f, 2.0f);
        const int ssrWidth = std::max(1, (int)std::lround(fboWidth * ssrScale));
        const int ssrHeight = std::max(1, (int)std::lround(fboHeight * ssrScale));
        const float bloomScale = glm::clamp(screenPostSettings.bloomResolution, 0.25f, 1.0f);
        const int bloomWidth = std::max(1, (int)std::lround(fboWidth * bloomScale));
        const int bloomHeight = std::max(1, (int)std::lround(fboHeight * bloomScale));
        const float godRayScale = glm::clamp(screenPostSettings.godRayResolution, 0.25f, 1.0f);
        const int godRayWidth = std::max(1, (int)std::lround(fboWidth * godRayScale));
        const int godRayHeight = std::max(1, (int)std::lround(fboHeight * godRayScale));
        const bool needBloom = screenPostSettings.bloom || screenPostSettings.lensFlare ||
                               screenPostSettings.lensDirt;

        auto ensureTarget = [&](uint32_t &fbo, uint32_t &tex, int &width, int &height,
                                int newWidth, int newHeight)
        {
            if (fbo == 0)
            {
                fbo = driver->createFramebuffer();
                tex = driver->createFBOColorTextureHDR(newWidth, newHeight);
                driver->attachFBOColorTexture(fbo, tex);
                driver->bindFramebuffer(fbo);
                driver->setFramebufferDrawBuffer();
            }
            else if (width != newWidth || height != newHeight)
            {
                driver->resizeFBOColorTextureHDR(tex, newWidth, newHeight);
            }
            width = newWidth;
            height = newHeight;
        };

        auto ensureTargetLDR = [&](uint32_t &fbo, uint32_t &tex, int &width, int &height,
                                   int newWidth, int newHeight)
        {
            if (fbo == 0)
            {
                fbo = driver->createFramebuffer();
                tex = driver->createFBOColorTexture(newWidth, newHeight);
                driver->attachFBOColorTexture(fbo, tex);
                driver->bindFramebuffer(fbo);
                driver->setFramebufferDrawBuffer();
            }
            else if (width != newWidth || height != newHeight)
            {
                driver->resizeFBOColorTexture(tex, newWidth, newHeight);
            }
            width = newWidth;
            height = newHeight;
        };

        auto ensureTAATargets = [&]()
        {
            if (fboTAA[0] == 0 || fboTAA[1] == 0 ||
                fboTAAWidth != fboWidth || fboTAAHeight != fboHeight)
            {
                for (int i = 0; i < 2; ++i)
                {
                    if (fboTAA[i] == 0)
                    {
                        fboTAA[i] = driver->createFramebuffer();
                        fboTexTAA[i] = driver->createFBOColorTextureHDR(fboWidth, fboHeight);
                        driver->attachFBOColorTexture(fboTAA[i], fboTexTAA[i]);
                        driver->bindFramebuffer(fboTAA[i]);
                        driver->setFramebufferDrawBuffer();
                    }
                    else
                    {
                        driver->resizeFBOColorTextureHDR(fboTexTAA[i], fboWidth, fboHeight);
                    }
                }
                fboTAAWidth = fboWidth;
                fboTAAHeight = fboHeight;
                taaHistoryValid = false;
            }
        };

        auto beginEffectPass = [&](uint32_t &fbo, uint32_t &tex, int &width, int &height,
                                   int newWidth, int newHeight, int mode)
        {
            ensureTarget(fbo, tex, width, height, newWidth, newHeight);
            driver->bindFramebuffer(fbo);
            driver->setViewport(0, 0, newWidth, newHeight);
            driver->setDepthTest(false);
            screenPostShader->use();
            driver->bindTexture2D(0, fboTexColor);
            driver->bindTexture2D(1, fboTexDepth);
            screenPostShader->setValue("screenTexture", 0);
            screenPostShader->setValue("depthTexture", 1);
            screenPostShader->setValue("postMode", mode);
            const kMat4 effectProjection = screenPostCamera->getProjectionMatrix();
            screenPostShader->setValue("projectionMatrix", effectProjection);
            screenPostShader->setValue("inverseProjection", glm::inverse(effectProjection));
            screenPostShader->setValue("cameraPosition", screenPostCamera->getGlobalPosition());
            screenPostShader->setValue("resolution", kVec2((float)newWidth, (float)newHeight));
            screenPostShader->setValue("nearPlane", screenPostCamera->getNearClip());
            screenPostShader->setValue("farPlane", screenPostCamera->getFarClip());
            screenPostShader->setValue("viewMatrix", currentView);
            screenPostShader->setValue("inverseView", glm::inverse(currentView));
            screenPostShader->setValue("previousViewProjection", previousViewProjection);
            screenPostShader->setValue("sunDirection", screenPostSunDirection);
            screenPostShader->setValue("sunColor", screenPostSunColor);
            screenPostShader->setValue("contactShadowLightDir", toSunView);
            screenPostShader->setValue("screenTime", screenPostTime);
        };

        // Per-pixel material reflectivity mask for SSR: only metallic / smooth
        // (PBR metallic & roughness) materials should receive screen-space
        // reflections, not every lit or unlit surface.
        if (screenPostSettings.ssr)
        {
            static int s_ssrDbg = 0;
            if (s_ssrDbg < 1000)
            {
                ++s_ssrDbg;
                if (s_ssrDbg <= 3 || (s_ssrDbg % 15) == 0)
                {
                    kVec3 pp(0.0f), pn(0.0f, -1.0f, 0.0f);
                    if (screenPostCamera != nullptr)
                        screenPostCamera->getPlanarReflectionPlane(pp, pn);
                    std::ofstream log("d:/Projects/Kemena3D/planar_debug.log", std::ios::app);
                    log << "ssr cam='"
                        << (screenPostCamera ? screenPostCamera->getName() : kString(""))
                        << "' planar=" << screenPostSettings.ssrPlanarReflection
                        << " intensity=" << screenPostSettings.ssrIntensity
                        << " maskTex=" << fboTexSSRMask
                        << " plane=(" << pp.x << "," << pp.y << "," << pp.z << ")"
                        << " n=(" << pn.x << "," << pn.y << "," << pn.z << ")\n";
                }
            }
            renderSSRMaterialMask(fboWidth, fboHeight);

            // [TEMP DIAGNOSTIC] Sample average of the SSR material reflectivity mask.
            static int s_ssrMaskRead = 0;
            if (s_ssrMaskRead < 2 && fboTexSSRMask != 0)
            {
                ++s_ssrMaskRead;
                std::vector<float> px;
                if (driver->readTexture2DRGBAFloat(fboTexSSRMask, fboWidth, fboHeight, px) &&
                    !px.empty())
                {
                    double r = 0.0;
                    int count = 0;
                    for (size_t i = 0; i + 3 < px.size(); i += 4 * 97)
                    {
                        r += px[i];
                        ++count;
                    }
                    if (count > 0)
                    {
                        std::ofstream log("d:/Projects/Kemena3D/planar_debug.log", std::ios::app);
                        log << "ssrMask avgR=" << (r / count) << " samples=" << count << "\n";
                    }
                }
            }
        }

        // Try the OpenCL screen-space path for SSGI/SSR. It refines ray hits
        // with bisection, decorrelates rays per pixel and pre-blurs the result,
        // then uploads the effect buffers directly into the GI/SSR targets.
        // When OpenCL or a driver readback/upload is unavailable the GLSL
        // effect passes below run unchanged.
        bool giOpenClDone = false;
        bool ssrOpenClDone = false;
        if (screenPostSettings.ssgi ||
            (screenPostSettings.ssr && !screenPostSettings.ssrPlanarReflection))
        {
            kScreenFxOpenCL &fx = kScreenFxOpenCL::instance();
            if (fx.available())
            {
                std::vector<float> colorData;
                std::vector<float> depthData;
                const bool haveColor = driver->readTexture2DRGBAFloat(
                    fboTexColor, fboWidth, fboHeight, colorData);
                const bool haveDepth = driver->readTexture2DDepthFloat(
                    fboTexDepth, fboWidth, fboHeight, depthData);
                if (haveColor && haveDepth &&
                    colorData.size() >= (size_t)fboWidth * (size_t)fboHeight * 4 &&
                    depthData.size() >= (size_t)fboWidth * (size_t)fboHeight)
                {
                    float projData[16];
                    float invProjData[16];
                    std::memcpy(projData, &currentProjection[0][0], sizeof(projData));
                    const kMat4 inverseProjectionCurrent = glm::inverse(currentProjection);
                    std::memcpy(invProjData, &inverseProjectionCurrent[0][0], sizeof(invProjData));

                    if (screenPostSettings.ssgi)
                    {
                        kScreenFxSsgiParams giParams;
                        giParams.outWidth = giWidth;
                        giParams.outHeight = giHeight;
                        giParams.radius = screenPostSettings.ssgiRadius;
                        giParams.intensity = screenPostSettings.ssgiIntensity;
                        giParams.rays = std::max(1, screenPostSettings.ssgiRays);
                        giParams.steps = std::max(1, screenPostSettings.ssgiSteps);
                        giParams.blurRadius =
                            std::max(0, std::min(3, screenPostSettings.ssgiBlur));
                        std::vector<float> giOut;
                        if (fx.runSSGI(colorData.data(), depthData.data(),
                                       fboWidth, fboHeight, projData, invProjData,
                                       giParams, giOut))
                        {
                            ensureTarget(fboGI, fboTexGI, fboGIWidth, fboGIHeight,
                                         giWidth, giHeight);
                            driver->unbindFramebuffer();
                            if (driver->writeTexture2DRGBAFloat(fboTexGI, giWidth, giHeight,
                                                                 giOut.data()))
                                giOpenClDone = true;
                        }
                    }

                    if (screenPostSettings.ssr && !screenPostSettings.ssrPlanarReflection)
                    {
                        kScreenFxSsrParams ssrParams;
                        ssrParams.outWidth = ssrWidth;
                        ssrParams.outHeight = ssrHeight;
                        ssrParams.maxDistance = screenPostSettings.ssrMaxDistance;
                        ssrParams.steps = std::max(1, screenPostSettings.ssrSteps);
                        ssrParams.intensity = screenPostSettings.ssrIntensity;
                        ssrParams.thickness = screenPostSettings.ssrThickness;
                        ssrParams.blurRadius =
                            std::max(0, std::min(3, screenPostSettings.ssrBlur));
                        std::vector<float> ssrOut;
                        if (fx.runSSR(colorData.data(), depthData.data(),
                                      fboWidth, fboHeight, projData, invProjData,
                                      ssrParams, ssrOut))
                        {
                            ensureTarget(fboSSR, fboTexSSR, fboSSRWidth, fboSSRHeight,
                                         ssrWidth, ssrHeight);
                            driver->unbindFramebuffer();
                            if (driver->writeTexture2DRGBAFloat(fboTexSSR, ssrWidth, ssrHeight,
                                                                 ssrOut.data()))
                                ssrOpenClDone = true;
                        }
                    }
                }
            }
        }

        if (screenPostSettings.ssao)
        {
            beginEffectPass(fboAO, fboTexAO, fboAOWidth, fboAOHeight,
                            aoWidth, aoHeight, /*mode*/ 3);
            screenPostShader->setValue("ssaoRadius", screenPostSettings.ssaoRadius);
            screenPostShader->setValue("ssaoIntensity", screenPostSettings.ssaoIntensity);
            driver->drawIndexed(quadVao, 6);
        }

        if (screenPostSettings.ssgi && !giOpenClDone)
        {
            beginEffectPass(fboGI, fboTexGI, fboGIWidth, fboGIHeight,
                            giWidth, giHeight, /*mode*/ 1);
            screenPostShader->setValue("ssgiRadius", screenPostSettings.ssgiRadius);
            screenPostShader->setValue("ssgiIntensity", screenPostSettings.ssgiIntensity);
            screenPostShader->setValue("ssgiRays", std::max(1, screenPostSettings.ssgiRays));
            screenPostShader->setValue("ssgiSteps", std::max(1, screenPostSettings.ssgiSteps));
            driver->drawIndexed(quadVao, 6);
        }

        if (screenPostSettings.ssr && !ssrOpenClDone)
        {
            beginEffectPass(fboSSR, fboTexSSR, fboSSRWidth, fboSSRHeight,
                            ssrWidth, ssrHeight, /*mode*/ 2);
            screenPostShader->setValue("ssrMaxDistance", screenPostSettings.ssrMaxDistance);
            screenPostShader->setValue("ssrSteps", screenPostSettings.ssrSteps);
            screenPostShader->setValue("ssrIntensity", screenPostSettings.ssrIntensity);
            screenPostShader->setValue("ssrThickness", screenPostSettings.ssrThickness);
            // Pseudo planar reflection option for SSR: restrict/aim reflections
            // using the camera's reflector plane.
            screenPostShader->setValue("enableSSRPlanar",
                                       screenPostSettings.ssrPlanarReflection ? 1 : 0);
            if (screenPostCamera != nullptr)
            {
                kVec3 ssrPlanarPoint, ssrPlanarNormal;
                screenPostCamera->getPlanarReflectionPlane(ssrPlanarPoint, ssrPlanarNormal);
                screenPostShader->setValue("ssrPlanarPoint", ssrPlanarPoint);
                screenPostShader->setValue("ssrPlanarNormal", ssrPlanarNormal);
                screenPostShader->setValue("ssrPlanarClip",
                    std::max(0.0001f, screenPostCamera->getPlanarClip()));
            }
            driver->drawIndexed(quadVao, 6);
        }

        // Camera-motion vector blur pass (writes the colour used by the composite).
        if (screenPostSettings.motionBlur)
        {
            beginEffectPass(fboMotion, fboTexMotion, fboMotionWidth, fboMotionHeight,
                            fboWidth, fboHeight, /*mode*/ 7);
            screenPostShader->setValue("motionBlurStrength", screenPostSettings.motionBlurStrength);
            screenPostShader->setValue("motionBlurSamples", std::max(1, std::min(screenPostSettings.motionBlurSamples, 16)));
            driver->drawIndexed(quadVao, 6);
        }

        // Screen-space god rays: radial gathering toward the projected sun.
        if (screenPostSettings.godRays)
        {
            beginEffectPass(fboGodRays, fboTexGodRays, fboGodRayWidth, fboGodRayHeight,
                            godRayWidth, godRayHeight, /*mode*/ 8);
            screenPostShader->setValue("godRaySunUV", godRaySunUV);
            screenPostShader->setValue("godRaySunVisible", godRaySunVisible);
            screenPostShader->setValue("godRayThreshold", screenPostSettings.godRayThreshold);
            screenPostShader->setValue("godRaySamples",
                                       std::max(1, std::min(screenPostSettings.godRaySamples, 64)));
            screenPostShader->setValue("godRayDecay",
                                       glm::clamp(screenPostSettings.godRayDecay, 0.0f, 1.0f));
            driver->drawIndexed(quadVao, 6);
        }

        const uint32_t colorBaseTexture = screenPostSettings.motionBlur ? fboTexMotion : fboTexColor;

        // Bloom chain: bright-pass -> horizontal blur -> vertical blur, all at
        // the bloom resolution. Lens flare and lens dirt reuse this bright buffer.
        if (needBloom)
        {
            auto beginBloomPass = [&](uint32_t fbo, uint32_t &tex, int &width, int &height,
                                      int newWidth, int newHeight, uint32_t sourceTexture,
                                      int mode, float sourceWidth, float sourceHeight, float radius)
            {
                ensureTarget(fbo, tex, width, height, newWidth, newHeight);
                driver->bindFramebuffer(fbo);
                driver->setViewport(0, 0, newWidth, newHeight);
                driver->setDepthTest(false);
                screenPostShader->use();
                driver->bindTexture2D(0, sourceTexture);
                screenPostShader->setValue("screenTexture", 0);
                screenPostShader->setValue("postMode", mode);
                screenPostShader->setValue("resolution", kVec2((float)newWidth, (float)newHeight));
                screenPostShader->setValue("bloomSourceTexel",
                                           kVec2(1.0f / std::max(sourceWidth, 1.0f),
                                                 1.0f / std::max(sourceHeight, 1.0f)));
                screenPostShader->setValue("bloomRadius", radius);
                screenPostShader->setValue("bloomThreshold", screenPostSettings.bloomThreshold);
                driver->drawIndexed(quadVao, 6);
            };

            beginBloomPass(fboBloomA, fboTexBloomA, fboBloomAWidth, fboBloomAHeight,
                           bloomWidth, bloomHeight, colorBaseTexture, /*mode*/ 4,
                           (float)fboWidth, (float)fboHeight, 0.0f);
            beginBloomPass(fboBloomB, fboTexBloomB, fboBloomBWidth, fboBloomBHeight,
                           bloomWidth, bloomHeight, fboTexBloomA, /*mode*/ 5,
                           (float)bloomWidth, (float)bloomHeight, screenPostSettings.bloomRadius);
            beginBloomPass(fboBloomA, fboTexBloomA, fboBloomAWidth, fboBloomAHeight,
                           bloomWidth, bloomHeight, fboTexBloomB, /*mode*/ 6,
                           (float)bloomWidth, (float)bloomHeight, screenPostSettings.bloomRadius);
        }

        driver->bindFramebuffer(fboPost);
        driver->setViewport(0, 0, fboWidth, fboHeight);
        driver->setDepthTest(false);

        screenPostShader->use();
        driver->bindTexture2D(0, colorBaseTexture);
        driver->bindTexture2D(1, fboTexDepth);
        screenPostShader->setValue("screenTexture", 0);
        screenPostShader->setValue("depthTexture", 1);

        kMat4 projection = currentProjection;
        screenPostShader->setValue("projectionMatrix", projection);
        screenPostShader->setValue("inverseProjection", glm::inverse(projection));
        screenPostShader->setValue("cameraPosition", screenPostCamera->getGlobalPosition());
        screenPostShader->setValue("resolution", kVec2((float)fboWidth, (float)fboHeight));
        screenPostShader->setValue("nearPlane", screenPostCamera->getNearClip());
        screenPostShader->setValue("farPlane", screenPostCamera->getFarClip());
        screenPostShader->setValue("postMode", 0);
        screenPostShader->setValue("viewMatrix", currentView);
        screenPostShader->setValue("inverseView", glm::inverse(currentView));
        screenPostShader->setValue("previousViewProjection", previousViewProjection);
        screenPostShader->setValue("sunDirection", screenPostSunDirection);
        screenPostShader->setValue("sunColor", screenPostSunColor);
        screenPostShader->setValue("contactShadowLightDir", toSunView);
        screenPostShader->setValue("screenTime", screenPostTime);

        if (fboTexGI != 0)
        {
            driver->bindTexture2D(2, fboTexGI);
            screenPostShader->setValue("giTexture", 2);
            screenPostShader->setValue("giResolution",
                kVec2((float)std::max(fboGIWidth, 1), (float)std::max(fboGIHeight, 1)));
        }
        if (fboTexSSR != 0)
        {
            driver->bindTexture2D(3, fboTexSSR);
            screenPostShader->setValue("ssrTexture", 3);
            screenPostShader->setValue("ssrBufferResolution",
                kVec2((float)std::max(fboSSRWidth, 1), (float)std::max(fboSSRHeight, 1)));
        }
        if (fboTexAO != 0)
        {
            driver->bindTexture2D(4, fboTexAO);
            screenPostShader->setValue("aoTexture", 4);
            screenPostShader->setValue("aoBufferResolution",
                kVec2((float)std::max(fboAOWidth, 1), (float)std::max(fboAOHeight, 1)));
        }

        // SSR material reflectivity mask (unit 8): limits screen-space
        // reflections to materials whose metallic/roughness settings make them
        // reflective instead of reflecting everything.
        {
            const bool hasMaterialMask = (fboTexSSRMask != 0);
            driver->bindTexture2D(8, hasMaterialMask ? fboTexSSRMask : fboTexColor);
            screenPostShader->setValue("materialMaskTexture", 8);
            screenPostShader->setValue("enableMaterialMask", hasMaterialMask ? 1 : 0);
        }

        // Bloom / lens buffer (unit 5).
        driver->bindTexture2D(5, (needBloom && fboTexBloomA != 0) ? fboTexBloomA : fboTexColor);
        screenPostShader->setValue("bloomTexture", 5);
        screenPostShader->setValue("enableBloom", screenPostSettings.bloom ? 1 : 0);
        screenPostShader->setValue("bloomIntensity", screenPostSettings.bloomIntensity);
        screenPostShader->setValue("enableLensFlare", screenPostSettings.lensFlare ? 1 : 0);
        screenPostShader->setValue("lensFlareIntensity", screenPostSettings.lensFlareIntensity);
        screenPostShader->setValue("lensFlareGhosts", std::max(1, screenPostSettings.lensFlareGhosts));
        screenPostShader->setValue("lensFlareSpread", screenPostSettings.lensFlareSpread);
        screenPostShader->setValue("enableLensDirt", screenPostSettings.lensDirt ? 1 : 0);
        screenPostShader->setValue("lensDirtIntensity", screenPostSettings.lensDirtIntensity);
        screenPostShader->setValue("lensDirtScale", screenPostSettings.lensDirtScale);

        // God-ray buffer (unit 7). Fall back to the scene colour when disabled
        // so the sampler always has a valid binding.
        driver->bindTexture2D(7, (screenPostSettings.godRays && fboTexGodRays != 0)
                                    ? fboTexGodRays : fboTexColor);
        screenPostShader->setValue("godRayTexture", 7);
        screenPostShader->setValue("enableGodRays", screenPostSettings.godRays ? 1 : 0);
        screenPostShader->setValue("godRayIntensity", screenPostSettings.godRayIntensity);

        screenPostShader->setValue("enableContactShadows", screenPostSettings.contactShadows ? 1 : 0);
        screenPostShader->setValue("contactShadowDistance", screenPostSettings.contactShadowDistance);
        screenPostShader->setValue("contactShadowIntensity", screenPostSettings.contactShadowIntensity);
        screenPostShader->setValue("contactShadowThickness", screenPostSettings.contactShadowThickness);
        screenPostShader->setValue("contactShadowSteps",
                                   std::max(1, std::min(screenPostSettings.contactShadowSteps, 32)));

        screenPostShader->setValue("enableWaterDrops", screenPostSettings.waterDrops ? 1 : 0);
        screenPostShader->setValue("waterDropIntensity", screenPostSettings.waterDropIntensity);
        screenPostShader->setValue("waterDropDensity", screenPostSettings.waterDropDensity);
        screenPostShader->setValue("waterDropSpeed", screenPostSettings.waterDropSpeed);
        screenPostShader->setValue("waterRain", screenPostSettings.waterRain);

        screenPostShader->setValue("enableDepthOfField", screenPostSettings.depthOfField ? 1 : 0);
        screenPostShader->setValue("dofFocusDistance", screenPostSettings.dofFocusDistance);
        screenPostShader->setValue("dofFocusRange", screenPostSettings.dofFocusRange);
        screenPostShader->setValue("dofIntensity", screenPostSettings.dofIntensity);
        screenPostShader->setValue("dofSamples", std::max(1, std::min(screenPostSettings.dofSamples, 32)));

        screenPostShader->setValue("enableFogScattering",
                                   (screenPostSettings.fogScattering || screenPostSettings.fogVolumetric)
                                       ? 1
                                       : 0);
        screenPostShader->setValue("fogDensity", screenPostSettings.fogDensity);
        screenPostShader->setValue("fogStart", screenPostSettings.fogStart);
        screenPostShader->setValue("fogIntensity", screenPostSettings.fogIntensity);
        screenPostShader->setValue("fogAnisotropy", screenPostSettings.fogAnisotropy);
        screenPostShader->setValue("fogSunStrength", screenPostSettings.fogSunStrength);
        screenPostShader->setValue("fogColor", screenPostSettings.fogColor);

        // Volumetric fog / light shafts. The 3D noise and local shadow array
        // must always be bound to fixed high units, even when disabled, so the
        // sampler3D / sampler2DArray defaults never collide with unit 0's
        // sampler2D (which makes some drivers drop the whole post draw).
        ensureFogNoiseTexture();
        {
            const bool vol = screenPostSettings.fogVolumetric && fogNoiseTex3D != 0;
            screenPostShader->setValue("fogVolumetric", vol ? 1 : 0);
            screenPostShader->setValue("fogSteps",
                                       std::max(8, std::min(screenPostSettings.fogSteps, 128)));
            screenPostShader->setValue("fogNoiseScale", screenPostSettings.fogNoiseScale);
            screenPostShader->setValue("fogNoiseStrength", screenPostSettings.fogNoiseStrength);
            screenPostShader->setValue("fogNoiseSpeed", screenPostSettings.fogNoiseSpeed);
            screenPostShader->setValue("fogHeightFalloff", screenPostSettings.fogHeightFalloff);
            screenPostShader->setValue("fogMaxDistance", screenPostSettings.fogMaxDistance);
            screenPostShader->setValue("fogLightStrength", screenPostSettings.fogLightStrength);

            driver->bindTexture3D(14, fogNoiseTex3D);
            screenPostShader->setValue("fogNoiseTexture", 14);
            driver->bindTexture2DArray(13, localShadowTexArray);
            screenPostShader->setValue("localShadowMapArray", 13);
            screenPostShader->setValue("spotShadowMatrix", spotShadowMatrix);
            screenPostShader->setValue("pointShadowFar", pointShadowFar);
            screenPostShader->setValue("localShadowResolution",
                                       (float)kLocalShadowResolution);

            kLight *spotLight = nullptr;
            kLight *pointLight = nullptr;
            if (screenPostScene != nullptr)
            {
                for (kLight *lt : screenPostScene->getLights())
                {
                    if (lt == nullptr || !lt->getActive() || !lt->getCastShadows())
                        continue;
                    if (lt->getLightType() == kLightType::LIGHT_TYPE_SPOT && spotLight == nullptr)
                        spotLight = lt;
                    else if (lt->getLightType() == kLightType::LIGHT_TYPE_POINT && pointLight == nullptr)
                        pointLight = lt;
                }
            }
            const bool haveLocalShadow = localShadowTexArray != 0;
            screenPostShader->setValue("fogSpotEnabled", (vol && spotLight) ? 1 : 0);
            screenPostShader->setValue("fogSpotShadow",
                                       (vol && spotLight && haveLocalShadow &&
                                        spotShadowLightIndex >= 0) ? 1 : 0);
            if (spotLight)
            {
                screenPostShader->setValue("fogSpotPosition", spotLight->getGlobalPosition());
                screenPostShader->setValue(
                    "fogSpotDirection",
                    glm::normalize(spotLight->getGlobalRotation() * kVec3(0.0f, -1.0f, 0.0f)));
                screenPostShader->setValue("fogSpotDiffuse", spotLight->getDiffuseColor());
                screenPostShader->setValue("fogSpotPower", spotLight->getPower());
                screenPostShader->setValue("fogSpotConstant", spotLight->getConstant());
                screenPostShader->setValue("fogSpotLinear", spotLight->getLinear());
                screenPostShader->setValue("fogSpotQuadratic", spotLight->getQuadratic());
                screenPostShader->setValue("fogSpotCutOff", spotLight->getCutOff());
                screenPostShader->setValue("fogSpotOuterCutOff", spotLight->getOuterCutOff());
                screenPostShader->setValue("fogSpotDistance", spotLight->getDistance());
            }
            screenPostShader->setValue("fogPointEnabled", (vol && pointLight) ? 1 : 0);
            screenPostShader->setValue("fogPointShadow",
                                       (vol && pointLight && haveLocalShadow &&
                                        pointShadowLightIndex >= 0) ? 1 : 0);
            if (pointLight)
            {
                screenPostShader->setValue("fogPointPosition", pointLight->getGlobalPosition());
                screenPostShader->setValue("fogPointDiffuse", pointLight->getDiffuseColor());
                screenPostShader->setValue("fogPointPower", pointLight->getPower());
                screenPostShader->setValue("fogPointConstant", pointLight->getConstant());
                screenPostShader->setValue("fogPointLinear", pointLight->getLinear());
                screenPostShader->setValue("fogPointQuadratic", pointLight->getQuadratic());
                screenPostShader->setValue("fogPointDistance", pointLight->getDistance());
            }
        }

        screenPostShader->setValue("enableRefraction", screenPostSettings.refraction ? 1 : 0);
        screenPostShader->setValue("refractionStrength", screenPostSettings.refractionStrength);
        screenPostShader->setValue("refractionScale", screenPostSettings.refractionScale);
        screenPostShader->setValue("refractionSpeed", screenPostSettings.refractionSpeed);

        screenPostShader->setValue("enableSubsurface", screenPostSettings.subsurface ? 1 : 0);
        screenPostShader->setValue("sssStrength", screenPostSettings.sssStrength);
        screenPostShader->setValue("sssRadius", screenPostSettings.sssRadius);
        screenPostShader->setValue("sssSamples", std::max(1, std::min(screenPostSettings.sssSamples, 24)));
        screenPostShader->setValue("sssColor", screenPostSettings.sssColor);

        screenPostShader->setValue("enableVignette", screenPostSettings.vignette ? 1 : 0);
        screenPostShader->setValue("vignetteStrength", screenPostSettings.vignetteStrength);
        screenPostShader->setValue("vignetteRadius", screenPostSettings.vignetteRadius);
        screenPostShader->setValue("vignetteSoftness", screenPostSettings.vignetteSoftness);

        screenPostShader->setValue("enableFisheye", screenPostSettings.fisheye ? 1 : 0);
        screenPostShader->setValue("fisheyeStrength", screenPostSettings.fisheyeStrength);

        screenPostShader->setValue("motionBlurStrength", screenPostSettings.motionBlurStrength);
        screenPostShader->setValue("bloomThreshold", screenPostSettings.bloomThreshold);

        screenPostShader->setValue("enableToneMap", screenPostSettings.toneMap ? 1 : 0);
        screenPostShader->setValue("tmBrightness", screenPostSettings.toneMapBrightness);
        screenPostShader->setValue("tmContrast", screenPostSettings.toneMapContrast);
        screenPostShader->setValue("tmSaturation", screenPostSettings.toneMapSaturation);
        screenPostShader->setValue("tmHue", glm::radians(screenPostSettings.toneMapHue));
        screenPostShader->setValue("tmGamma", screenPostSettings.toneMapGamma);
        screenPostShader->setValue("tmBlack", screenPostSettings.toneMapBlack);
        screenPostShader->setValue("tmWhite", screenPostSettings.toneMapWhite);
        screenPostShader->setValue("tmColor", kVec3(screenPostSettings.toneMapColorR,
                                                    screenPostSettings.toneMapColorG,
                                                    screenPostSettings.toneMapColorB));

        screenPostShader->setValue("enableHDR", screenPostSettings.hdr ? 1 : 0);

        // HDR exposure: manual, or adapted to the scene's average luminance.
        float postExposure = screenPostSettings.exposure;
        if (screenPostSettings.hdr && screenPostSettings.autoExposure)
        {
            driver->generateMipmaps2D(fboTexColor);
            const int mipLevel = (int)std::floor(std::log2((float)std::max(fboWidth, fboHeight)));
            float averageColor[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            driver->readTexture2DRGB(fboTexColor, mipLevel, averageColor);
            const float averageLuminance = 0.2126f * averageColor[0] +
                                           0.7152f * averageColor[1] +
                                           0.0722f * averageColor[2];
            float targetExposure = screenPostSettings.autoExposureKey / (averageLuminance + 0.001f);
            targetExposure = glm::clamp(targetExposure, screenPostSettings.autoExposureMin,
                                        screenPostSettings.autoExposureMax);
            const float dt = glm::clamp(lastRenderDeltaTime, 0.0f, 0.25f);
            const float alpha = glm::clamp(dt * screenPostSettings.autoExposureSpeed, 0.0f, 1.0f);
            postAutoExposureCurrent = glm::mix(postAutoExposureCurrent, targetExposure, alpha);
            postExposure = postAutoExposureCurrent;
        }
        else
        {
            postAutoExposureCurrent = screenPostSettings.exposure;
        }
        screenPostShader->setValue("exposure", postExposure);

        screenPostShader->setValue("enableSSAO", screenPostSettings.ssao ? 1 : 0);
        screenPostShader->setValue("enableSSR", screenPostSettings.ssr ? 1 : 0);
        screenPostShader->setValue("enableSSGI", screenPostSettings.ssgi ? 1 : 0);
        screenPostShader->setValue("ssaoRadius", screenPostSettings.ssaoRadius);
        screenPostShader->setValue("ssaoIntensity", screenPostSettings.ssaoIntensity);
        screenPostShader->setValue("ssrMaxDistance", screenPostSettings.ssrMaxDistance);
        screenPostShader->setValue("ssrSteps", screenPostSettings.ssrSteps);
        screenPostShader->setValue("ssgiRadius", screenPostSettings.ssgiRadius);
        screenPostShader->setValue("ssgiIntensity", screenPostSettings.ssgiIntensity);
        screenPostShader->setValue("ssgiRays", std::max(1, screenPostSettings.ssgiRays));
        screenPostShader->setValue("ssgiSteps", std::max(1, screenPostSettings.ssgiSteps));
        screenPostShader->setValue("ssrIntensity", screenPostSettings.ssrIntensity);
        screenPostShader->setValue("ssrEdgeFade", screenPostSettings.ssrEdgeFade);
        screenPostShader->setValue("ssaoBlur", screenPostSettings.ssaoBlur);
        // Buffers produced by the OpenCL path are already pre-blurred.
        screenPostShader->setValue("ssgiBlur",
                                   giOpenClDone ? 0 : screenPostSettings.ssgiBlur);
        screenPostShader->setValue("ssrBlur",
                                   ssrOpenClDone ? 0 : screenPostSettings.ssrBlur);
        screenPostShader->setValue("fadeAlpha", effectiveFadeAlpha);
        screenPostShader->setValue("fadeColor", effectiveFadeColor);

        driver->drawIndexed(quadVao, 6);

        // Output-space final passes. TAA resolves against the previous history
        // (using the previous view-projection so camera jitter and motion are
        // accounted for), FXAA cleans up remaining geometric edges, and the
        // last pass adds lens-level chromatic aberration and film grain.
        uint32_t stageFbo = fboPost;
        uint32_t stageTex = fboTexPost;

        if (screenPostSettings.taa)
        {
            ensureTAATargets();
            const int historyIdx = taaHistoryIndex;
            const int writeIdx = 1 - historyIdx;
            const int historyValidThisFrame =
                (taaHistoryValid && fboTexTAA[historyIdx] != 0) ? 1 : 0;

            driver->bindFramebuffer(fboTAA[writeIdx]);
            driver->setViewport(0, 0, fboWidth, fboHeight);
            driver->setDepthTest(false);
            screenPostShader->use();
            driver->bindTexture2D(0, fboTexPost);
            driver->bindTexture2D(1, fboTexDepth);
            driver->bindTexture2D(6, fboTexTAA[historyIdx]);
            screenPostShader->setValue("screenTexture", 0);
            screenPostShader->setValue("depthTexture", 1);
            screenPostShader->setValue("historyTexture", 6);
            screenPostShader->setValue("postMode", 9);
            screenPostShader->setValue("resolution", kVec2((float)fboWidth, (float)fboHeight));
            screenPostShader->setValue("projectionMatrix", currentProjection);
            screenPostShader->setValue("inverseProjection", glm::inverse(currentProjection));
            screenPostShader->setValue("viewMatrix", currentView);
            screenPostShader->setValue("inverseView", glm::inverse(currentView));
            screenPostShader->setValue("previousViewProjection", previousViewProjection);
            screenPostShader->setValue("cameraPosition", screenPostCamera->getGlobalPosition());
            screenPostShader->setValue("nearPlane", screenPostCamera->getNearClip());
            screenPostShader->setValue("farPlane", screenPostCamera->getFarClip());
            screenPostShader->setValue("taaBlend",
                                       glm::clamp(screenPostSettings.taaBlend, 0.0f, 0.95f));
            screenPostShader->setValue("historyValid", historyValidThisFrame);
            driver->drawIndexed(quadVao, 6);

            stageFbo = fboTAA[writeIdx];
            stageTex = fboTexTAA[writeIdx];
            taaHistoryIndex = writeIdx;
            taaHistoryValid = true;
        }

        if (screenPostSettings.fxaa)
        {
            ensureTargetLDR(fboFXAA, fboTexFXAA, fboFXAAWidth, fboFXAAHeight,
                            fboWidth, fboHeight);
            driver->bindFramebuffer(fboFXAA);
            driver->setViewport(0, 0, fboWidth, fboHeight);
            driver->setDepthTest(false);
            screenPostShader->use();
            driver->bindTexture2D(0, stageTex);
            screenPostShader->setValue("screenTexture", 0);
            screenPostShader->setValue("postMode", 10);
            screenPostShader->setValue("resolution", kVec2((float)fboWidth, (float)fboHeight));
            driver->drawIndexed(quadVao, 6);
            stageFbo = fboFXAA;
            stageTex = fboTexFXAA;
        }

        const bool needDisplayPass = screenPostSettings.taa || screenPostSettings.fxaa ||
                                     screenPostSettings.chromaticAberration ||
                                     screenPostSettings.filmGrain;
        if (needDisplayPass)
        {
            ensureTargetLDR(fboFinal, fboTexFinal, fboFinalWidth, fboFinalHeight,
                            fboWidth, fboHeight);
            driver->bindFramebuffer(fboFinal);
            driver->setViewport(0, 0, fboWidth, fboHeight);
            driver->setDepthTest(false);
            screenPostShader->use();
            driver->bindTexture2D(0, stageTex);
            screenPostShader->setValue("screenTexture", 0);
            screenPostShader->setValue("postMode", 11);
            screenPostShader->setValue("resolution", kVec2((float)fboWidth, (float)fboHeight));
            screenPostShader->setValue("enableChromaticAberration",
                                       screenPostSettings.chromaticAberration ? 1 : 0);
            screenPostShader->setValue("chromaticAberrationIntensity",
                                       screenPostSettings.chromaticAberrationIntensity);
            screenPostShader->setValue("enableFilmGrain", screenPostSettings.filmGrain ? 1 : 0);
            screenPostShader->setValue("filmGrainIntensity", screenPostSettings.filmGrainIntensity);
            screenPostShader->setValue("filmGrainSize", screenPostSettings.filmGrainSize);
            screenPostShader->setValue("filmGrainSpeed", screenPostSettings.filmGrainSpeed);
            screenPostShader->setValue("screenTime", screenPostTime);
            driver->drawIndexed(quadVao, 6);
            stageFbo = fboFinal;
            stageTex = fboTexFinal;
        }

        screenPostShader->unuse();
        driver->unbindFramebuffer();
        screenPostFinalFbo = stageFbo;
        screenPostFinalTex = stageTex;

        // Remember this camera pose for the next frame's vector motion blur.
        lastPostViewMatrix = currentView;
        lastPostProjectionMatrix = currentProjection;
        hasLastPostMatrices = true;
        screenPostActive = true;
    }
    bool kRenderer::saveFboToPng(const kString &path, bool includePost)
    {
        if (!enableScreenBuffer || fboWidth <= 0 || fboHeight <= 0 || driver == nullptr)
            return false;

        const uint32_t sourceFbo =
            (includePost && screenPostActive)
                ? (screenPostFinalFbo != 0 ? screenPostFinalFbo
                                           : (fboPost != 0 ? fboPost : fbo))
                : fbo;
        std::vector<uint8_t> pixels;
        driver->readFramebufferRGBA(sourceFbo, fboWidth, fboHeight, pixels);
        if (pixels.size() < static_cast<size_t>(fboWidth) * static_cast<size_t>(fboHeight) * 4)
            return false;

        // GL rows are bottom-up; flip so the PNG is top-down.
        std::vector<uint8_t> flipped(pixels.size());
        const size_t rowBytes = static_cast<size_t>(fboWidth) * 4;
        for (int y = 0; y < fboHeight; ++y)
            std::memcpy(&flipped[static_cast<size_t>(y) * rowBytes],
                        &pixels[static_cast<size_t>(fboHeight - 1 - y) * rowBytes], rowBytes);

        return stbi_write_png(path.c_str(), fboWidth, fboHeight, 4, flipped.data(),
                              static_cast<int>(rowBytes)) != 0;
    }

    int kRenderer::getFboWidth()
    {
        return fboWidth;
    }

    int kRenderer::getFboHeight()
    {
        return fboHeight;
    }

    float kRenderer::srgbToLinear(float c)
    {
        return (c <= 0.04045f) ? (c / 12.92f) : std::pow((c + 0.055f) / 1.055f, 2.4f);
    }

    kVec3 kRenderer::idToRgb(unsigned int i)
    {
        int r = (i & 0x000000FF) >> 0;
        int g = (i & 0x0000FF00) >> 8;
        int b = (i & 0x00FF0000) >> 16;
        return kVec3(r, g, b);
    }

    unsigned int kRenderer::rgbToId(unsigned int r, unsigned int g, unsigned int b)
    {
        return r + g * 256 + b * 256 * 256;
    }

    // -------------------------------------------------------------------------
    // Color ID object picking
    // -------------------------------------------------------------------------

    void kRenderer::setEnableObjectPicking(bool enable, bool useDefaultShader)
    {
        enablePicking = enable;

        if (enable)
        {
            // Allocate picking FBO at 1×1; it will be resized on first use.
            pickFbo = driver->createFramebuffer();
            pickFboTex = driver->createFBOColorTexture(1, 1);
            driver->attachFBOColorTexture(pickFbo, pickFboTex);
            pickRboDepth = driver->createRenderbuffer();
            driver->setupRenderbuffer(pickRboDepth, 1, 1);
            driver->attachRenderbufferDepthStencil(pickFbo, pickRboDepth);
            driver->bindFramebuffer(pickFbo);
            driver->setFramebufferDrawBuffer();
            if (!driver->isFramebufferComplete())
                std::cerr << "Picking FBO not complete!" << std::endl;
            driver->unbindFramebuffer();
            pickFboWidth = 1;
            pickFboHeight = 1;

            if (useDefaultShader)
            {
                const char *vertSrc = R"(#version 330 core
layout(location = 0) in vec3 vertexPosition;
layout(location = 6) in ivec4 boneIDs;
layout(location = 7) in vec4 weights;
layout(location = 8)  in vec3 morphPosition0;
layout(location = 9)  in vec3 morphPosition1;
layout(location = 10) in vec3 morphPosition2;
layout(location = 11) in vec3 morphPosition3;

uniform mat4 modelMatrix;
uniform mat4 viewMatrix;
uniform mat4 projectionMatrix;

const int MAX_BONES = 128;
const int MAX_BONE_INFLUENCE = 4;
const int MAX_MORPH_TARGETS = 4;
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

    for (int i = 0; i < MAX_BONE_INFLUENCE; i++)
    {
        int boneID = boneIDs[i];
        float weight = weights[i];
        if (boneID == -1 || weight <= 0.0) continue;
        if (boneID >= MAX_BONES) { totalPosition = vec4(0.0); break; }
        totalPosition += (finalBonesMatrices[boneID] * vec4(morphedPosition, 1.0)) * weight;
        totalWeight += weight;
    }

    if (totalWeight == 0.0)
        totalPosition = vec4(morphedPosition, 1.0);

    gl_Position = projectionMatrix * viewMatrix * modelMatrix * totalPosition;
})";

                const char *fragSrc = R"(#version 330 core
out vec4 fragColor;
uniform vec3 pickColor;

void main()
{
    fragColor = vec4(pickColor, 1.0);
})";

                kShader *newPickShader = new kShader();
                newPickShader->loadShadersCode(vertSrc, fragSrc);
                pickingShader = newPickShader;

                // Billboard picking shader (for lights, cameras, empty objects)
                const char *iconVertSrc = R"(#version 330 core
layout(location = 0) in vec3 vertexPosition;

uniform vec3  cameraRightWorldSpace;
uniform vec3  cameraUpWorldSpace;
uniform mat4  viewProjection;
uniform vec3  billboardPosition;
uniform vec2  billboardSize;

void main()
{
    vec3 worldPos = billboardPosition
        + cameraRightWorldSpace * vertexPosition.x * billboardSize.x
        + cameraUpWorldSpace    * vertexPosition.y * billboardSize.y;
    gl_Position = viewProjection * vec4(worldPos, 1.0);
})";

                kShader *newIconPickShader = new kShader();
                newIconPickShader->loadShadersCode(iconVertSrc, fragSrc);
                pickingIconShader = newIconPickShader;

                // Create a reusable billboard quad VAO
                float iconVerts[12] = {
                    -0.5f,
                    -0.5f,
                    0.0f,
                    0.5f,
                    -0.5f,
                    0.0f,
                    -0.5f,
                    0.5f,
                    0.0f,
                    0.5f,
                    0.5f,
                    0.0f,
                };
                pickingIconVAO = driver->createVertexArray();
                pickingIconVBO = driver->createBuffer();
                driver->bindVertexArray(pickingIconVAO);
                driver->uploadVertexBuffer(pickingIconVBO, iconVerts, sizeof(iconVerts));
                driver->setVertexAttribFloat(0, 3, 3 * sizeof(float), 0);
                driver->unbindVertexArray();
            }
        }
        else
        {
            if (pickFbo)
            {
                driver->deleteFramebuffer(pickFbo);
                pickFbo = 0;
            }
            if (pickFboTex)
            {
                driver->deleteFBOTexture(pickFboTex);
                pickFboTex = 0;
            }
            if (pickRboDepth)
            {
                driver->deleteRenderbuffer(pickRboDepth);
                pickRboDepth = 0;
            }
            delete pickingShader;
            pickingShader = nullptr;
            delete pickingIconShader;
            pickingIconShader = nullptr;
            if (pickingIconVAO)
            {
                driver->deleteVertexArray(pickingIconVAO);
                pickingIconVAO = 0;
            }
            if (pickingIconVBO)
            {
                driver->deleteBuffer(pickingIconVBO);
                pickingIconVBO = 0;
            }
            pickFboWidth = 0;
            pickFboHeight = 0;
        }
    }

    bool kRenderer::getEnableObjectPicking()
    {
        return enablePicking;
    }

    void kRenderer::renderSceneGraphPicking(kWorld *world, kScene *scene, kObject *currentNode)
    {
        if (currentNode == nullptr || !currentNode->getActive())
            return;

        currentNode->calculateModelMatrix();

        if (currentNode->getType() == kNodeType::NODE_TYPE_MESH)
        {
            kMesh *currentMesh = (kMesh *)currentNode;
            if (currentMesh->getLoaded())
            {
                kVec3 idColor = idToRgb(currentMesh->getId());
                pickingShader->setValue("modelMatrix", currentMesh->getModelMatrixWorld());
                pickingShader->setValue("pickColor", kVec3(idColor.r / 255.0f,
                                                           idColor.g / 255.0f,
                                                           idColor.b / 255.0f));

                std::vector<kMat4> boneTransforms(128, kMat4(1.0f));
                if (currentMesh->getSkinned() && currentMesh->getAnimator() != nullptr)
                    boneTransforms = currentMesh->getAnimator()->getFinalBoneMatrices();
                pickingShader->setValue("finalBonesMatrices", boneTransforms);

                // Morph weights so picking geometry matches the rendered shape.
                {
                    std::vector<float> morphWeights((size_t)kMesh::MAX_MORPH_TARGETS, 0.0f);
                    const std::vector<float> &mw = currentMesh->getMorphWeights();
                    for (size_t m = 0; m < mw.size() && m < morphWeights.size(); ++m)
                        morphWeights[m] = mw[m];
                    if (!mw.empty())
                        pickingShader->setValue("morphWeights", morphWeights);
                }

                currentMesh->draw();
            }
        }
        else if (currentNode->getType() == kNodeType::NODE_TYPE_DECAL)
        {
            // Decals are pickable through their generated world-space geometry,
            // exactly like a mesh: the picking shader colors it by object ID.
            kDecal *decal = (kDecal *)currentNode;
            decal->updateProjectedGeometry(scene);
            kVec3 idColor = idToRgb(decal->getId());
            pickingShader->setValue("modelMatrix", kMat4(1.0f));
            pickingShader->setValue("pickColor", kVec3(idColor.r / 255.0f,
                                                       idColor.g / 255.0f,
                                                       idColor.b / 255.0f));

            std::vector<kMat4> boneTransforms(128, kMat4(1.0f));
            pickingShader->setValue("finalBonesMatrices", boneTransforms);

            decal->draw();

            // Billboard fallback so a decal with no projected geometry is still
            // clickable in the viewport.
            if (pickingIconShader && pickingIconVAO && world->getMainCamera() != nullptr)
            {
                pickingShader->unuse();
                pickingIconShader->use();

                kMat4 view = world->getMainCamera()->getViewMatrix();
                kMat4 proj = world->getMainCamera()->getProjectionMatrix();
                pickingIconShader->setValue("viewProjection", proj * view);
                pickingIconShader->setValue("cameraRightWorldSpace", kVec3(view[0][0], view[1][0], view[2][0]));
                pickingIconShader->setValue("cameraUpWorldSpace", kVec3(view[0][1], view[1][1], view[2][1]));
                pickingIconShader->setValue("billboardPosition", decal->getGlobalPosition());
                // Follow the icon size (never below the legacy 0.8 so small icons
                // stay comfortably clickable).
                pickingIconShader->setValue("billboardSize",
                    kVec2((iconGizmoSize > 0.8f) ? iconGizmoSize : 0.8f,
                          (iconGizmoSize > 0.8f) ? iconGizmoSize : 0.8f));
                pickingIconShader->setValue("pickColor", kVec3(idColor.r / 255.0f,
                                                               idColor.g / 255.0f,
                                                               idColor.b / 255.0f));

                driver->drawArrays(pickingIconVAO, kPrimitiveType::TRIANGLE_STRIP, 4);

                pickingIconShader->unuse();
                pickingShader->use();
            }
        }
        else if (pickingIconShader && pickingIconVAO &&
                 (currentNode->getType() == kNodeType::NODE_TYPE_LIGHT ||
                  currentNode->getType() == kNodeType::NODE_TYPE_CAMERA ||
                  currentNode->getType() == kNodeType::NODE_TYPE_OBJECT ||
                  currentNode->getType() == kNodeType::NODE_TYPE_AUDIO) &&
                 (currentNode->getMaterial() != nullptr ||
                  (currentNode->getType() == kNodeType::NODE_TYPE_OBJECT && currentNode->hasGizmo())) &&
                 world->getMainCamera() != nullptr)
        {
            // Render icon billboard for non-mesh scene objects
            pickingShader->unuse();
            pickingIconShader->use();

            kMat4 view = world->getMainCamera()->getViewMatrix();
            kMat4 proj = world->getMainCamera()->getProjectionMatrix();

            // Objects with an editor gizmo are picked at the gizmo's offset
            // position so the click proxy lines up with the visible gizmo.
            kVec3 pickPos = currentNode->getGlobalPosition();
            if (currentNode->getType() == kNodeType::NODE_TYPE_OBJECT && currentNode->hasGizmo())
            {
                kMat4 gm = currentNode->getGizmoMatrixWorld();
                pickPos = kVec3(gm[3][0], gm[3][1], gm[3][2]);
            }

            kVec3 idColor = idToRgb(currentNode->getId());
            pickingIconShader->setValue("viewProjection", proj * view);
            pickingIconShader->setValue("cameraRightWorldSpace", kVec3(view[0][0], view[1][0], view[2][0]));
            pickingIconShader->setValue("cameraUpWorldSpace", kVec3(view[0][1], view[1][1], view[2][1]));
            pickingIconShader->setValue("billboardPosition", pickPos);
            // Follow the icon size (never below the legacy 0.8 so small icons
            // stay comfortably clickable).
            pickingIconShader->setValue("billboardSize",
                kVec2((iconGizmoSize > 0.8f) ? iconGizmoSize : 0.8f,
                      (iconGizmoSize > 0.8f) ? iconGizmoSize : 0.8f));
            pickingIconShader->setValue("pickColor", kVec3(idColor.r / 255.0f,
                                                           idColor.g / 255.0f,
                                                           idColor.b / 255.0f));

            driver->drawArrays(pickingIconVAO, kPrimitiveType::TRIANGLE_STRIP, 4);

            pickingIconShader->unuse();
            pickingShader->use();
        }

        for (size_t i = 0; i < currentNode->getChildren().size(); ++i)
        {
            if (currentNode->getChildren().at(i) != nullptr)
                renderSceneGraphPicking(world, scene, currentNode->getChildren().at(i));
        }
    }

    static kObject *findObjectById(kObject *node, unsigned int id)
    {
        if (node == nullptr)
            return nullptr;
        if (node->getId() == id)
            return node;
        for (kObject *child : node->getChildren())
        {
            kObject *found = findObjectById(child, id);
            if (found)
                return found;
        }
        return nullptr;
    }

    // -------------------------------------------------------------------------
    // Screen-space reflection material mask
    // -------------------------------------------------------------------------

    // Resolves the PBR metallic/roughness reflectivity inputs for a material the
    // same way the lit shaders do (the packed metalRoughAOMap, else the scalar
    // metallic/roughness params, else the legacy colour swatches). Returns false
    // for materials with no reflection settings (unlit, terrain, particles,
    // gizmos, ...), which must not receive screen-space reflections.
    static bool ssrMaterialParams(kMaterial *mat, float &metallic, float &roughness,
                                  kTexture *&mrTexture, kVec2 &tiling)
    {
        if (mat == nullptr)
            return false;
        const auto &params = mat->getParams();
        auto findParam = [&](const char *name) -> const kMaterialParam *
        {
            auto it = params.find(name);
            return it == params.end() ? nullptr : &it->second;
        };
        const kMaterialParam *pMetallic = findParam("material.metallic");
        const kMaterialParam *pRoughness = findParam("material.roughness");
        const kMaterialParam *pShininess = findParam("material.shininess");
        const kMaterialParam *pGlossiness = findParam("material.glossiness");
        const kMaterialParam *pMetallicColor = findParam("material.metallicColor");
        const kMaterialParam *pRoughnessColor = findParam("material.roughnessColor");

        // Only lit materials (PBR / Phong) can carry environment reflections.
        if (pMetallic == nullptr && pRoughness == nullptr && pShininess == nullptr &&
            pGlossiness == nullptr && pMetallicColor == nullptr &&
            pRoughnessColor == nullptr)
        {
            // Materials built purely from legacy kMaterial fields carry no
            // dynamic @var params but are still drawn with the built-in lit
            // shaders; keep them eligible using their legacy values. Unlit/flat
            // shaders normally expose at least one param (tiling/albedoMap), so
            // they remain excluded here.
            if (!mat->getParams().empty())
                return false;
        }

        metallic = mat->getMetallic();
        roughness = mat->getRoughness();
        if (pMetallic && pMetallic->type == kMaterialParamType::FLOAT)
            metallic = pMetallic->value.x;
        const bool hasRoughnessScalar =
            pRoughness != nullptr && pRoughness->type == kMaterialParamType::FLOAT;
        if (hasRoughnessScalar)
            roughness = pRoughness->value.x;

        mrTexture = nullptr;
        const kMaterialParam *pMR = findParam("metalRoughAOMap");
        if (pMR && pMR->type == kMaterialParamType::SAMPLER2D && pMR->texture != nullptr)
            mrTexture = pMR->texture;

        if (mrTexture == nullptr)
        {
            // Without the packed map the scalar factors are authoritative (the
            // same rule as mesh_pbr.glsl). Only fall back to the legacy colour
            // swatches when the scalar was never stored — a material saved with
            // the default white Metallic Color must not read as fully metallic.
            auto colorLuma = [](const kMaterialParam *p, float &out) -> bool
            {
                if (p == nullptr || p->type != kMaterialParamType::VEC3)
                    return false;
                out = 0.2126f * p->value.x + 0.7152f * p->value.y +
                      0.0722f * p->value.z;
                return true;
            };
            if (pMetallic == nullptr || pMetallic->type != kMaterialParamType::FLOAT)
                colorLuma(pMetallicColor, metallic);
            if (!hasRoughnessScalar)
                colorLuma(pRoughnessColor, roughness);
        }

        if (!hasRoughnessScalar)
        {
            // Phong has no roughness scalar; derive it from shininess and
            // glossiness like mesh_phong.glsl does for its reflection.
            float shininess = mat->getShininess();
            if (pShininess && pShininess->type == kMaterialParamType::FLOAT)
                shininess = pShininess->value.x;
            float gloss = 1.0f;
            if (pGlossiness && pGlossiness->type == kMaterialParamType::FLOAT)
                gloss = pGlossiness->value.x;
            const float effective = std::max(1.0f, shininess * std::max(gloss, 0.0f));
            roughness = 1.0f - effective / (effective + 1.0f);
        }

        metallic = std::clamp(metallic, 0.0f, 1.0f);
        roughness = std::clamp(roughness, 0.0f, 1.0f);

        tiling = mat->getUvTiling();
        const kMaterialParam *pTiling = findParam("material.tiling");
        if (pTiling && pTiling->type == kMaterialParamType::VEC2)
            tiling = kVec2(pTiling->value.x, pTiling->value.y);
        return true;
    }

    void kRenderer::renderSceneGraphSSRMask(kObject *node)
    {
        if (node == nullptr || !node->getActive() || ssrMaskShader == nullptr)
            return;
        node->calculateModelMatrix();

        if (node->getType() == kNodeType::NODE_TYPE_MESH)
        {
            kMesh *mesh = static_cast<kMesh *>(node);
            kMaterial *mat = mesh->getMaterial();
            if (mesh->getLoaded() && mat != nullptr && mat->getShader() != nullptr &&
                mat->getShader()->getShaderProgram() != 0)
            {
                float metallic = 0.0f;
                float roughness = 0.5f;
                kTexture *mrTexture = nullptr;
                kVec2 tiling(1.0f, 1.0f);
                if (ssrMaterialParams(mat, metallic, roughness, mrTexture, tiling))
                {
                    ssrMaskShader->setValue("modelMatrix", mesh->getModelMatrixWorld());
                    ssrMaskShader->setValue("uMetallic", metallic);
                    ssrMaskShader->setValue("uRoughness", roughness);
                    ssrMaskShader->setValue("uTiling", tiling);
                    int hasMap = 0;
                    if (mrTexture != nullptr && mrTexture->getTextureID() != 0)
                    {
                        driver->bindTexture2D(1, mrTexture->getTextureID());
                        hasMap = 1;
                    }
                    ssrMaskShader->setValue("uHasMetallicRoughnessMap", hasMap);

                    std::vector<kMat4> boneTransforms(128, kMat4(1.0f));
                    if (mesh->getSkinned() && mesh->getAnimator() != nullptr)
                        boneTransforms = mesh->getAnimator()->getFinalBoneMatrices();
                    ssrMaskShader->setValue("finalBonesMatrices", boneTransforms);

                    mesh->draw();
                    if (hasMap)
                        driver->unbindTexture2D(1);
                }
            }
        }

        for (kObject *child : node->getChildren())
            renderSceneGraphSSRMask(child);
    }

    void kRenderer::renderSSRMaterialMask(int viewWidth, int viewHeight)
    {
        if (driver == nullptr || screenPostCamera == nullptr || screenPostScene == nullptr ||
            screenPostScene->getRootNode() == nullptr || viewWidth <= 0 || viewHeight <= 0)
            return;

        if (ssrMaskShader == nullptr)
        {
            const char *vertSrc = R"(#version 330 core
layout(location = 0) in vec3 vertexPosition;
layout(location = 2) in vec2 vertexTexCoord;
layout(location = 6) in ivec4 boneIDs;
layout(location = 7) in vec4 weights;

uniform mat4 modelMatrix;
uniform mat4 viewMatrix;
uniform mat4 projectionMatrix;

const int MAX_BONES = 128;
const int MAX_BONE_INFLUENCE = 4;
uniform mat4 finalBonesMatrices[MAX_BONES];

out vec2 v_uv;

void main()
{
    vec4 totalPosition = vec4(0.0);
    float totalWeight = 0.0;
    for (int i = 0; i < MAX_BONE_INFLUENCE; i++)
    {
        int boneID = boneIDs[i];
        float weight = weights[i];
        if (boneID < 0 || weight <= 0.0) continue;
        if (boneID >= MAX_BONES) { totalPosition = vec4(vertexPosition, 1.0); totalWeight = 1.0; break; }
        totalPosition += finalBonesMatrices[boneID] * vec4(vertexPosition, 1.0) * weight;
        totalWeight += weight;
    }
    if (totalWeight == 0.0)
        totalPosition = vec4(vertexPosition, 1.0);
    v_uv = vertexTexCoord;
    gl_Position = projectionMatrix * viewMatrix * modelMatrix * totalPosition;
})";

            const char *fragSrc = R"(#version 330 core
in vec2 v_uv;
out vec4 fragColor;

uniform float uMetallic;
uniform float uRoughness;
uniform vec2  uTiling;
uniform int   uHasMetallicRoughnessMap;
uniform sampler2D uMetallicRoughnessMap;

void main()
{
    float metallic  = clamp(uMetallic, 0.0, 1.0);
    float roughness = clamp(uRoughness, 0.0, 1.0);
    if (uHasMetallicRoughnessMap != 0)
    {
        vec2 mr = texture(uMetallicRoughnessMap, v_uv * uTiling).bg;
        metallic  *= mr.x;
        roughness *= mr.y;
    }
    metallic  = clamp(metallic, 0.0, 1.0);
    roughness = clamp(roughness, 0.0, 1.0);

    // Normal-incidence reflectance: 4% dielectric, up to 100% metallic.
    float f0 = mix(0.04, 1.0, metallic);
    // Rough surfaces scatter the reflection; only smooth/metallic surfaces
    // should receive screen-space reflections.
    float smoothness = 1.0 - roughness;
    float reflectivity = clamp(f0 * smoothness, 0.0, 1.0);
    fragColor = vec4(reflectivity, roughness, metallic, 1.0);
})";

            ssrMaskShader = new kShader();
            ssrMaskShader->loadShadersCode(vertSrc, fragSrc);
            if (ssrMaskShader->getShaderProgram() == 0)
            {
                delete ssrMaskShader;
                ssrMaskShader = nullptr;
                return;
            }
        }

        if (fboSSRMask == 0)
        {
            fboSSRMask = driver->createFramebuffer();
            fboTexSSRMask = driver->createFBOColorTexture(viewWidth, viewHeight);
            rboSSRMaskDepth = driver->createRenderbuffer();
            driver->setupRenderbuffer(rboSSRMaskDepth, viewWidth, viewHeight);
            driver->attachFBOColorTexture(fboSSRMask, fboTexSSRMask);
            driver->attachRenderbufferDepthStencil(fboSSRMask, rboSSRMaskDepth);
            driver->bindFramebuffer(fboSSRMask);
            driver->setFramebufferDrawBuffer();
            driver->unbindFramebuffer();
            fboSSRMaskWidth = viewWidth;
            fboSSRMaskHeight = viewHeight;
        }
        else if (fboSSRMaskWidth != viewWidth || fboSSRMaskHeight != viewHeight)
        {
            driver->resizeFBOColorTexture(fboTexSSRMask, viewWidth, viewHeight);
            driver->setupRenderbuffer(rboSSRMaskDepth, viewWidth, viewHeight);
            driver->attachFBOColorTexture(fboSSRMask, fboTexSSRMask);
            driver->attachRenderbufferDepthStencil(fboSSRMask, rboSSRMaskDepth);
            fboSSRMaskWidth = viewWidth;
            fboSSRMaskHeight = viewHeight;
        }

        driver->setSRGBEncoding(false);
        driver->bindFramebuffer(fboSSRMask);
        driver->setViewport(0, 0, viewWidth, viewHeight);
        driver->setClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        driver->clear(true, true, false);
        driver->setDepthTest(true);
        driver->setDepthWrite(true);
        driver->setBlend(false);
        driver->setCullFace(false);

        screenPostCamera->setAspectRatio((float)viewWidth / (float)viewHeight);
        ssrMaskShader->use();
        ssrMaskShader->setValue("viewMatrix", screenPostCamera->getViewMatrix());
        ssrMaskShader->setValue("projectionMatrix", screenPostCamera->getProjectionMatrix());
        ssrMaskShader->setValue("uMetallicRoughnessMap", 1);
        renderSceneGraphSSRMask(screenPostScene->getRootNode());
        ssrMaskShader->unuse();

        driver->unbindTexture2D(1);
        driver->unbindFramebuffer();
        if (!enableScreenBuffer)
            driver->setSRGBEncoding(true);
        driver->setDepthTest(false);
        driver->setCullFace(true);
    }

    void kRenderer::renderPickingPass(kWorld *world, kScene *scene, int viewWidth, int viewHeight)
    {
        if (!enablePicking || pickingShader == nullptr)
            return;
        if (!world || !scene || !world->getMainCamera())
            return;
        if (viewWidth <= 0 || viewHeight <= 0)
            return;

        if (viewWidth != pickFboWidth || viewHeight != pickFboHeight)
        {
            driver->resizeFBOColorTexture(pickFboTex, viewWidth, viewHeight);
            driver->setupRenderbuffer(pickRboDepth, viewWidth, viewHeight);
            driver->attachFBOColorTexture(pickFbo, pickFboTex);
            driver->attachRenderbufferDepthStencil(pickFbo, pickRboDepth);
            pickFboWidth = viewWidth;
            pickFboHeight = viewHeight;
        }

        driver->setSRGBEncoding(false);
        driver->bindFramebuffer(pickFbo);
        driver->setViewport(0, 0, viewWidth, viewHeight);
        driver->setClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        driver->clear(true, true, false);
        driver->setDepthTest(true);
        driver->setDepthWrite(true);
        driver->setBlend(false);
        driver->setCullFace(false);

        world->getMainCamera()->setAspectRatio((float)viewWidth / (float)viewHeight);
        pickingShader->use();
        pickingShader->setValue("viewMatrix", world->getMainCamera()->getViewMatrix());
        pickingShader->setValue("projectionMatrix", world->getMainCamera()->getProjectionMatrix());
        renderSceneGraphPicking(world, scene, scene->getRootNode());
        pickingShader->unuse();

        driver->unbindFramebuffer();
        if (!enableScreenBuffer)
            driver->setSRGBEncoding(true);

        // In Object IDs mode, blit the pick texture into the display FBO so the
        // world panel shows the raw color-coded ID buffer instead of the scene.
        if (renderMode == kRenderMode::RENDER_MODE_OBJECT_IDS && enableScreenBuffer && quadVao)
        {
            if (!debugPickShader)
            {
                debugPickShader = new kShader();
                debugPickShader->loadShadersCode(kOutlineVS, kPickDisplayFS);
            }

            driver->bindFramebuffer(fboMsaa);
            driver->setViewport(0, 0, fboWidth, fboHeight);
            driver->setClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            driver->clear(true, true, false);
            driver->setDepthTest(false);
            driver->setDepthWrite(false);

            debugPickShader->use();
            driver->bindTexture2D(0, pickFboTex);
            debugPickShader->setValue("pickTex", 0);
            driver->drawIndexed(quadVao, 6);
            debugPickShader->unuse();
            driver->unbindTexture2D(0);

            driver->setDepthTest(true);
            driver->setDepthWrite(true);
            driver->unbindFramebuffer();

            driver->bindReadFramebuffer(fboMsaa);
            driver->bindDrawFramebuffer(fbo);
            driver->blitFramebufferColor(0, 0, fboWidth, fboHeight, 0, 0, fboWidth, fboHeight);
            driver->unbindFramebuffer();
        }
    }

    kObject *kRenderer::pickObject(kWorld *world, kScene *scene,
                                   int mouseX, int mouseY,
                                   int viewWidth, int viewHeight)
    {
        if (!enablePicking || pickingShader == nullptr)
            return nullptr;
        if (!world || !scene || !world->getMainCamera())
            return nullptr;
        if (viewWidth <= 0 || viewHeight <= 0)
            return nullptr;

        // Re-render if FBO size doesn't match — handles first call and panel resize.
        if (viewWidth != pickFboWidth || viewHeight != pickFboHeight)
            renderPickingPass(world, scene, viewWidth, viewHeight);

        // Read back pixel. OpenGL origin is bottom-left; flip Y for screen coords.
        int glX = std::max(0, std::min(mouseX, pickFboWidth - 1));
        int glY = std::max(0, std::min(pickFboHeight - 1 - mouseY, pickFboHeight - 1));

        driver->setSRGBEncoding(false);
        driver->bindFramebuffer(pickFbo);
        uint8_t r = 0, g = 0, b = 0, a = 0;
        driver->readPixelsRGBA(glX, glY, r, g, b, a);
        driver->unbindFramebuffer();
        if (!enableScreenBuffer)
            driver->setSRGBEncoding(true);

        unsigned int pickedId = rgbToId(r, g, b);
        if (pickedId == 0)
            return nullptr;
        return findObjectById(scene->getRootNode(), pickedId);
    }

    void kRenderer::setRenderMode(kRenderMode mode)
    {
        renderMode = mode;
    }

    kRenderMode kRenderer::getRenderMode()
    {
        return renderMode;
    }

    void kRenderer::renderSceneGraphDebug(kWorld *world, kScene *scene, kObject *currentNode,
                                          kShader *shader, bool wireframe)
    {
        if (!currentNode || !currentNode->getActive())
            return;
        currentNode->calculateModelMatrix();

        if (currentNode->getType() == kNodeType::NODE_TYPE_MESH)
        {
            kMesh *mesh = static_cast<kMesh *>(currentNode);
            if (mesh->getLoaded())
            {
                shader->use();
                shader->setValue("modelMatrix", mesh->getModelMatrixWorld());
                shader->setValue("viewMatrix", world->getMainCamera()->getViewMatrix());
                shader->setValue("projectionMatrix", world->getMainCamera()->getProjectionMatrix());

                std::vector<kMat4> bones(128, kMat4(1.0f));
                if (mesh->getSkinned() && mesh->getAnimator())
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

                // Resolve the material's albedo texture + tint for the albedo
                // mode.
                //
                // Editor-authored materials store their surface maps as named
                // `// @var` parameters (sampler2D albedoMap, vec3 tint /
                // material.diffuse, ...) instead of the legacy kMaterial texture
                // list, which is only populated by built-in materials (gizmos,
                // skybox). Looking only at getTextures() made albedo mode fall
                // back to the default white diffuse colour for every user
                // material, so the map lookup below checks the params first.
                kMaterial *dbgMat = mesh->getMaterial();
                kTexture *albedoTex = nullptr;
                kVec3 tint(1.0f, 1.0f, 1.0f);

                if (dbgMat)
                {
                    static const char *kAlbedoSamplerNames[] = {
                        "albedoMap", "albedo", "diffuseMap", "baseColorMap", "baseColor"};

                    for (const char *samplerName : kAlbedoSamplerNames)
                    {
                        auto pit = dbgMat->getParams().find(samplerName);
                        if (pit != dbgMat->getParams().end() &&
                            pit->second.type == kMaterialParamType::SAMPLER2D &&
                            pit->second.texture &&
                            pit->second.texture->getType() == kTextureType::TEX_TYPE_2D)
                        {
                            albedoTex = pit->second.texture;
                            break;
                        }
                    }

                    // Legacy texture list (built-in / gizmo / skybox materials).
                    if (!albedoTex)
                    {
                        for (kTexture *tex : dbgMat->getTextures())
                            if (tex && tex->getType() == kTextureType::TEX_TYPE_2D)
                            {
                                albedoTex = tex;
                                break;
                            }
                    }

                    // Tint: an explicit diffuse/tint parameter wins, then the
                    // material's legacy diffuse colour field.
                    auto paramVec3 = [&](const char *name, kVec3 &out) -> bool
                    {
                        auto it = dbgMat->getParams().find(name);
                        if (it != dbgMat->getParams().end() &&
                            it->second.type == kMaterialParamType::VEC3)
                        {
                            out = kVec3(it->second.value.x, it->second.value.y, it->second.value.z);
                            return true;
                        }
                        return false;
                    };
                    if (!paramVec3("material.diffuse", tint) && !paramVec3("tint", tint))
                        tint = dbgMat->getDiffuseColor();
                }

                int albedoUnit = 0;
                bool hasTex = (albedoTex != nullptr);
                if (hasTex)
                {
                    // Resolve the sampler's unit (D3D11 pins samplers to fixed
                    // registers; GL returns -1 and picks a free unit).
                    int unit = driver->getTextureUnitForSampler(
                        shader->getShaderProgram(), "debugTex");
                    if (unit < 0)
                        unit = 0;
                    albedoUnit = unit;
                    driver->bindTexture2D(albedoUnit, albedoTex->getTextureID());
                    shader->setValue("debugTex", albedoUnit);
                    shader->setValue("hasDebugTex", true);
                }
                else
                {
                    shader->setValue("hasDebugTex", false);
                }
                shader->setValue("diffuseColor", tint);

                driver->setBlend(false);
                driver->setCullFace(false);

                if (wireframe)
                    driver->setWireframe(true);

                mesh->draw();

                if (wireframe)
                    driver->setWireframe(false);

                if (hasTex)
                    driver->unbindTexture2D(albedoUnit);

                shader->unuse();
            }
        }

        for (size_t i = 0; i < currentNode->getChildren().size(); ++i)
            if (currentNode->getChildren().at(i))
                renderSceneGraphDebug(world, scene, currentNode->getChildren().at(i), shader, wireframe);
    }

    // ---------------------------------------------------------------------------
    // Outline rendering — screen-space ID buffer approach
    // ---------------------------------------------------------------------------
    // Shaders (kOutlineVS, kOutlineFS, kPickDisplayFS) are defined at file scope
    // above kRenderer::render() so they are visible to all methods.

    static const char *kDebugLineVS = R"(
#version 330 core
layout(location = 0) in vec3 aPos;
uniform mat4 viewMatrix;
uniform mat4 projectionMatrix;
void main() {
    gl_Position = projectionMatrix * viewMatrix * vec4(aPos, 1.0);
}
)";

    static const char *kDebugLineFS = R"(
#version 330 core
out vec4 outColor;
uniform vec3 lineColor;
void main() { outColor = vec4(lineColor, 1.0); }
)";

    static const char *kProbePreviewVS = R"(
#version 330 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
uniform mat4 modelMatrix;
uniform mat4 viewMatrix;
uniform mat4 projectionMatrix;
out vec3 vWorldPos;
out vec3 vWorldNormal;
void main() {
    vec4 worldPos = modelMatrix * vec4(aPos, 1.0);
    vWorldPos = worldPos.xyz;
    vWorldNormal = normalize(mat3(modelMatrix) * aNormal);
    gl_Position = projectionMatrix * viewMatrix * worldPos;
}
)";

    static const char *kProbePreviewFS = R"(
#version 330 core
in vec3 vWorldPos;
in vec3 vWorldNormal;
uniform vec3 cameraPosition;
uniform vec3 probeColor;
uniform int previewMode;
uniform samplerCube environmentMap;
out vec4 outColor;
void main() {
    vec3 N = normalize(vWorldNormal);
    vec3 V = normalize(cameraPosition - vWorldPos);
    float ndv = clamp(dot(N, V), 0.0, 1.0);
    vec3 result;
    if (previewMode == 1) {
        vec3 R = reflect(-V, N);
        result = texture(environmentMap, R).rgb;
        // Keep the sphere readable even when the captured environment is flat.
        result *= 0.72 + 0.28 * ndv;
        result += vec3(1.0) * pow(1.0 - ndv, 3.0) * 0.12;
    } else {
        // Editor preview: tone-map the HDR irradiance so bright probes do not
        // clip to solid white and dark probes stay distinguishable.
        vec3 c = max(probeColor, vec3(0.0));
        c = c / (1.0 + c);
        // A headlight term gives the sphere its form while the baked
        // irradiance determines its colour.
        result = c * (0.30 + 0.70 * ndv);
        result += vec3(1.0) * pow(1.0 - ndv, 3.0) * 0.08;
    }
    outColor = vec4(result, 1.0);
}
)";

    static void buildProbePreviewSphere(std::vector<float> &vertices,
                                        int stacks, int slices)
    {
        const float pi = 3.14159265358979f;
        auto appendVertex = [&vertices](const kVec3 &position)
        {
            // The sphere is unit-radius, so the normal is the position itself.
            vertices.push_back(position.x);
            vertices.push_back(position.y);
            vertices.push_back(position.z);
            vertices.push_back(position.x);
            vertices.push_back(position.y);
            vertices.push_back(position.z);
        };
        auto pointAt = [pi, stacks, slices](int stack, int slice)
        {
            const float phi = pi * (float)stack / (float)stacks;
            const float theta = 2.0f * pi * (float)slice / (float)slices;
            const float sinPhi = std::sin(phi);
            return kVec3(sinPhi * std::cos(theta), std::cos(phi),
                         sinPhi * std::sin(theta));
        };

        // Match kMeshGenerator::generateSphere's winding so back-face culling
        // shows the front hemisphere consistently.
        for (int s = 0; s < stacks; ++s)
        {
            for (int l = 0; l < slices; ++l)
            {
                const kVec3 a = pointAt(s, l);
                const kVec3 b = pointAt(s, l + 1);
                const kVec3 c = pointAt(s + 1, l);
                const kVec3 d = pointAt(s + 1, l + 1);
                appendVertex(a);
                appendVertex(b);
                appendVertex(c);
                appendVertex(b);
                appendVertex(d);
                appendVertex(c);
            }
        }
    }

    static void appendCircle(std::vector<float> &verts, kVec3 center,
                             kVec3 axisU, kVec3 axisV, float radius, int segments = 32)
    {
        const float pi2 = 2.0f * glm::pi<float>();
        for (int i = 0; i < segments; ++i)
        {
            float a0 = pi2 * i / segments;
            float a1 = pi2 * (i + 1) / segments;
            kVec3 p0 = center + axisU * (radius * cosf(a0)) + axisV * (radius * sinf(a0));
            kVec3 p1 = center + axisU * (radius * cosf(a1)) + axisV * (radius * sinf(a1));
            verts.insert(verts.end(), {p0.x, p0.y, p0.z, p1.x, p1.y, p1.z});
        }
    }

    static void appendLine(std::vector<float> &verts, kVec3 a, kVec3 b)
    {
        verts.insert(verts.end(), {a.x, a.y, a.z, b.x, b.y, b.z});
    }

    static kObject *findNodeByUuid(kObject *node, const kString &uuid)
    {
        if (!node)
            return nullptr;
        if (node->getUuid() == uuid)
            return node;
        for (kObject *child : node->getChildren())
        {
            kObject *found = findNodeByUuid(child, uuid);
            if (found)
                return found;
        }
        return nullptr;
    }

    void kRenderer::renderOutline(kWorld *world, kScene *scene,
                                  const std::vector<kString> &selectedUuids,
                                  kVec4 color, float thickness)
    {
        if (!enableScreenBuffer || selectedUuids.empty() || !world || !scene)
            return;
        if (!world->getMainCamera())
            return;
        if (!enablePicking || pickFboWidth <= 0 || pickFboHeight <= 0)
            return;

        // Lazy-compile the post-process outline shader.
        if (!outlineShader)
        {
            kShader *s = new kShader();
            s->loadShadersCode(kOutlineVS, kOutlineFS);
            outlineShader = s;
        }

        // Collect integer IDs of selected objects and all their descendants.
        // OBJ-loaded meshes have an empty root; geometry lives in child nodes.
        std::function<void(kObject *, std::vector<int> &)> collectIds;
        collectIds = [&](kObject *node, std::vector<int> &ids)
        {
            if (!node || !node->getActive())
                return;
            ids.push_back((int)node->getId());
            for (kObject *child : node->getChildren())
                collectIds(child, ids);
        };

        std::vector<int> selectedIds;
        for (const auto &uuid : selectedUuids)
        {
            kObject *obj = findNodeByUuid(scene->getRootNode(), uuid);
            if (obj)
                collectIds(obj, selectedIds);
        }
        if (selectedIds.empty())
            return;
        if ((int)selectedIds.size() > 256)
            selectedIds.resize(256);

        // Draw the outline into the MSAA FBO on top of the rendered scene.
        driver->bindFramebuffer(fboMsaa);
        driver->setViewport(0, 0, fboWidth, fboHeight);

        outlineShader->use();
        driver->bindTexture2D(0, pickFboTex);
        outlineShader->setValue("pickTex", 0);
        outlineShader->setValue("viewportSize", kVec2((float)fboWidth, (float)fboHeight));
        outlineShader->setValue("numSelected", (int)selectedIds.size());
        outlineShader->setValue("outlineColor", color);
        outlineShader->setValue("outlinePixels", (int)std::max(1.0f, thickness));

        driver->setUniformInt(outlineShader->getShaderProgram(), "selectedIds[0]", selectedIds.empty() ? 0 : selectedIds[0]);
        // Upload selected IDs as individual ints (max 256).
        // GLES does not have glUniform1iv easily exposed through the driver
        // interface, so we set them individually up to 256.
        {
            int count = std::min((int)selectedIds.size(), 256);
            for (int i = 0; i < count; ++i)
            {
                kString name = "selectedIds[" + std::to_string(i) + "]";
                driver->setUniformInt(outlineShader->getShaderProgram(), name, selectedIds[i]);
            }
        }

        driver->setBlend(true);
        driver->setBlendFunc(kBlendFactor::SRC_ALPHA, kBlendFactor::ONE_MINUS_SRC_ALPHA);
        driver->setDepthTest(false);
        driver->setDepthWrite(false);

        driver->drawIndexed(quadVao, 6);

        driver->setBlend(false);
        driver->setDepthTest(true);
        driver->setDepthWrite(true);

        outlineShader->unuse();
        driver->unbindTexture2D(0);

        // Blit updated MSAA buffer to the resolve FBO (display texture).
        driver->bindReadFramebuffer(fboMsaa);
        driver->bindDrawFramebuffer(fbo);
        driver->blitFramebufferColor(0, 0, fboWidth, fboHeight, 0, 0, fboWidth, fboHeight);
        driver->unbindFramebuffer();
    }

    void kRenderer::renderDebugShapes(kWorld *world, kScene *scene,
                                      const std::vector<kString> &selectedUuids)
    {
        if (!enableScreenBuffer || !world || !scene || selectedUuids.empty())
            return;
        if (!world->getMainCamera())
            return;

        // Lazy-compile line shader
        if (!debugLineShader)
        {
            debugLineShader = new kShader();
            debugLineShader->loadShadersCode(kDebugLineVS, kDebugLineFS);
        }

        // Create VAO/VBO on first use with dynamic draw hint
        if (!debugLineVao)
        {
            debugLineVao = driver->createVertexArray();
            debugLineVbo = driver->createBuffer();
            glBindVertexArray(static_cast<GLuint>(debugLineVao));
            glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(debugLineVbo));
            glBufferData(GL_ARRAY_BUFFER, 0, nullptr, GL_DYNAMIC_DRAW);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void *)0);
            glEnableVertexAttribArray(0);
            glBindVertexArray(0);
        }

        // Helper: upload vertices and draw as lines
        auto drawLines = [&](const std::vector<float> &verts, kVec3 color)
        {
            if (verts.empty())
                return;
            glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(debugLineVbo));
            glBufferData(GL_ARRAY_BUFFER,
                         static_cast<GLsizeiptr>(verts.size() * sizeof(float)),
                         verts.data(), GL_DYNAMIC_DRAW);
            debugLineShader->setValue("lineColor", color);
            driver->drawArrays(debugLineVao, kPrimitiveType::LINES,
                               static_cast<int>(verts.size() / 3));
        };

        driver->bindFramebuffer(fboMsaa);
        driver->setViewport(0, 0, fboWidth, fboHeight);

        debugLineShader->use();
        debugLineShader->setValue("viewMatrix", world->getMainCamera()->getViewMatrix());
        debugLineShader->setValue("projectionMatrix", world->getMainCamera()->getProjectionMatrix());

        // Always-on-top: physics debug wireframes are an editor overlay, so
        // skip depth-test entirely. Collider geometry typically lives inside
        // the mesh and would otherwise be occluded.
        driver->setDepthTest(false);
        driver->setDepthWrite(false);
        driver->setCullFace(false);
        driver->setBlend(false);

        // Build a fast lookup set for selected UUIDs
        std::set<kString> selectedSet(selectedUuids.begin(), selectedUuids.end());

        // --- Lights ---
        for (kLight *light : scene->getLights())
        {
            if (!light->getActive())
                continue;
            if (selectedSet.find(light->getUuid()) == selectedSet.end())
                continue;
            light->calculateModelMatrix();

            std::vector<float> verts;
            kVec3 color;
            kVec3 pos = light->getGlobalPosition();
            kLightType lt = light->getLightType();

            if (lt == kLightType::LIGHT_TYPE_POINT)
            {
                color = kVec3(1.0f, 1.0f, 0.0f); // yellow
                float L = light->getLinear();
                float Q = light->getQuadratic();
                float C = light->getConstant();
                float radius = 3.0f;
                // Size the gizmo from the falloff curve only: the distance where
                // the attenuation has dropped to 5% of its value at the lamp
                // (C + L*r + Q*r^2 = 20*C). Power is a brightness multiplier,
                // so editing it must not resize the light's reach indicator.
                if (C > 0.0001f)
                {
                    const float target = 19.0f * C;
                    if (Q > 0.0001f)
                    {
                        const float disc = L * L + 4.0f * Q * target;
                        if (disc > 0.0f)
                        {
                            const float r = (-L + sqrtf(disc)) / (2.0f * Q);
                            if (r > 0.0f)
                                radius = r;
                        }
                    }
                    else if (L > 0.0001f)
                    {
                        // Purely linear falloff (or constant + linear): the old
                        // quadratic-only branch left the gizmo stuck at 3 units.
                        radius = target / L;
                    }
                }
                appendCircle(verts, pos, kVec3(1, 0, 0), kVec3(0, 1, 0), radius);
                appendCircle(verts, pos, kVec3(1, 0, 0), kVec3(0, 0, 1), radius);
                appendCircle(verts, pos, kVec3(0, 1, 0), kVec3(0, 0, 1), radius);
            }
            else if (lt == kLightType::LIGHT_TYPE_SPOT)
            {
                color = kVec3(1.0f, 0.6f, 0.0f); // orange
                float innerAngle = glm::acos(glm::clamp(light->getCutOff(), -1.0f, 1.0f));
                float outerAngle = glm::acos(glm::clamp(light->getOuterCutOff(), -1.0f, 1.0f));
                // The authored spotlight distance is its maximum reach; draw the
                // gizmo cone to that length so editing Distance visibly changes
                // the cone. 0 means "unlimited": keep a compact schematic cone.
                float coneLen = light->getDistance();
                if (coneLen <= 0.0f)
                    coneLen = 5.0f;
                float innerR = tanf(innerAngle) * coneLen;
                float outerR = tanf(outerAngle) * coneLen;

                kVec3 dir = glm::normalize(light->getGlobalRotation() * kVec3(0.0f, -1.0f, 0.0f));
                kVec3 crossY = glm::cross(dir, kVec3(0, 1, 0));
                kVec3 right = (glm::length(crossY) > 0.001f)
                                  ? glm::normalize(crossY)
                                  : glm::normalize(glm::cross(dir, kVec3(1, 0, 0)));
                kVec3 up = glm::normalize(glm::cross(right, dir));

                kVec3 endCenter = pos + dir * coneLen;

                // 8 lines from origin to outer cone circle
                const int coneSegs = 8;
                for (int i = 0; i < coneSegs; ++i)
                {
                    float a = 2.0f * glm::pi<float>() * i / coneSegs;
                    kVec3 edge = endCenter + right * (outerR * cosf(a)) + up * (outerR * sinf(a));
                    appendLine(verts, pos, edge);
                }
                appendCircle(verts, endCenter, right, up, innerR);
                appendCircle(verts, endCenter, right, up, outerR);
            }
            else if (lt == kLightType::LIGHT_TYPE_SUN)
            {
                color = kVec3(1.0f, 1.0f, 0.3f); // bright yellow
                kVec3 dir = glm::normalize(light->getGlobalRotation() * kVec3(0.0f, -1.0f, 0.0f));
                float arrowLen = 3.0f;
                float headLen = 0.5f;

                kVec3 perp = glm::cross(dir, kVec3(0, 1, 0));
                if (glm::length(perp) < 0.01f)
                    perp = glm::cross(dir, kVec3(1, 0, 0));
                perp = glm::normalize(perp);

                const float offsets[] = {0.0f, -1.0f, 1.0f};
                for (float off : offsets)
                {
                    kVec3 start = pos + perp * off;
                    kVec3 end = start + dir * arrowLen;
                    appendLine(verts, start, end);
                    kVec3 back = -dir;
                    appendLine(verts, end, end + back * headLen + perp * (headLen * 0.4f));
                    appendLine(verts, end, end + back * headLen - perp * (headLen * 0.4f));
                }
            }

            drawLines(verts, color);
        }

        // --- Cameras ---
        for (kObject *obj : scene->getObjects())
        {
            if (obj->getType() != kNodeType::NODE_TYPE_CAMERA)
                continue;
            if (!obj->getActive())
                continue;
            if (selectedSet.find(obj->getUuid()) == selectedSet.end())
                continue;
            obj->calculateModelMatrix();

            kCamera *cam = static_cast<kCamera *>(obj);
            float fovRad = glm::radians(cam->getFOV());
            float aspect = cam->getAspectRatio();
            float nearD = cam->getNearClip();
            // Use the camera's authored far clip so the far-plane wireframe
            // follows edits to Far Clip (it used to be capped at 50 units,
            // which made the debug line stop responding above 50).
            float farD = cam->getFarClip();

            float nearH = tanf(fovRad * 0.5f) * nearD;
            float nearW = nearH * aspect;
            float farH = tanf(fovRad * 0.5f) * farD;
            float farW = farH * aspect;

            kMat4 invView = glm::inverse(cam->getViewMatrix());
            auto corner = [&](float x, float y, float z) -> kVec3
            {
                return kVec3(invView * kVec4(x, y, z, 1.0f));
            };

            kVec3 nBL = corner(-nearW, -nearH, -nearD);
            kVec3 nBR = corner(nearW, -nearH, -nearD);
            kVec3 nTL = corner(-nearW, nearH, -nearD);
            kVec3 nTR = corner(nearW, nearH, -nearD);
            kVec3 fBL = corner(-farW, -farH, -farD);
            kVec3 fBR = corner(farW, -farH, -farD);
            kVec3 fTL = corner(-farW, farH, -farD);
            kVec3 fTR = corner(farW, farH, -farD);

            std::vector<float> verts;
            // Near plane
            appendLine(verts, nBL, nBR);
            appendLine(verts, nBR, nTR);
            appendLine(verts, nTR, nTL);
            appendLine(verts, nTL, nBL);
            // Far plane
            appendLine(verts, fBL, fBR);
            appendLine(verts, fBR, fTR);
            appendLine(verts, fTR, fTL);
            appendLine(verts, fTL, fBL);
            // Connecting edges
            appendLine(verts, nBL, fBL);
            appendLine(verts, nBR, fBR);
            appendLine(verts, nTL, fTL);
            appendLine(verts, nTR, fTR);

            drawLines(verts, kVec3(0.5f, 0.8f, 1.0f)); // light blue
        }

        // --- Audio sources (spatialized only) ---
        // Walk the full scene graph so nested objects show their audio radii.
        {
            const kVec3 audioMinColor(0.2f, 0.85f, 0.7f); // teal for min distance
            const kVec3 audioMaxColor(0.4f, 0.6f, 0.9f);  // light blue for max distance

            std::function<void(kObject *)> walkAudio = [&](kObject *node)
            {
                if (!node || !node->getActive())
                    return;

                if (selectedSet.find(node->getUuid()) != selectedSet.end())
                {
                    const auto &sources = node->getAudioSources();
                    if (!sources.empty())
                    {
                        node->calculateModelMatrix();
                        kVec3 pos = node->getGlobalPosition();

                        for (const kAudioSource &src : sources)
                        {
                            if (!src.spatialize)
                                continue;

                            // Min distance — teal rings
                            {
                                std::vector<float> verts;
                                appendCircle(verts, pos, kVec3(1, 0, 0), kVec3(0, 1, 0), src.minDistance);
                                appendCircle(verts, pos, kVec3(1, 0, 0), kVec3(0, 0, 1), src.minDistance);
                                appendCircle(verts, pos, kVec3(0, 1, 0), kVec3(0, 0, 1), src.minDistance);
                                drawLines(verts, audioMinColor);
                            }
                            // Max distance — blue rings
                            {
                                std::vector<float> verts;
                                appendCircle(verts, pos, kVec3(1, 0, 0), kVec3(0, 1, 0), src.maxDistance);
                                appendCircle(verts, pos, kVec3(1, 0, 0), kVec3(0, 0, 1), src.maxDistance);
                                appendCircle(verts, pos, kVec3(0, 1, 0), kVec3(0, 0, 1), src.maxDistance);
                                drawLines(verts, audioMaxColor);
                            }
                        }
                    }
                }

                for (kObject *child : node->getChildren())
                    walkAudio(child);
            };

            if (scene->getRootNode())
                walkAudio(scene->getRootNode());
        }

        // --- Physics shapes (green wireframe) + character controllers -------
        // (cyan capsule) for any selected object. Walks the full scene graph so
        // nested objects show their collider / controller too.
        const kVec3 physColor(0.2f, 1.0f, 0.2f);
        std::function<void(kObject *)> walkColliders = [&](kObject *node)
        {
            if (!node)
                return;
            if (node->getActive() && node->getHasPhysicsDesc() &&
                selectedSet.find(node->getUuid()) != selectedSet.end())
            {
                node->calculateModelMatrix();
                const kPhysicsObjectDesc &pd = node->getPhysicsDesc();
                // Fold the collider offset into the frame so the wireframe
                // matches where Jolt places the shape (the offset is baked into
                // the body-local shape, not applied by the body transform).
                kQuat nodeRot = node->getGlobalRotation();
                kVec3 pos = node->getGlobalPosition() + nodeRot * pd.offsetPosition;
                kQuat rot = nodeRot * pd.offsetRotation;
                std::vector<float> verts;

                // Local-axis vectors rotated into world space — colliders are
                // defined in the body's local frame and rotated with it.
                kVec3 rx = rot * kVec3(1, 0, 0);
                kVec3 ry = rot * kVec3(0, 1, 0);
                kVec3 rz = rot * kVec3(0, 0, 1);

                auto boxEdges = [&](kVec3 he)
                {
                    kVec3 c[8];
                    for (int i = 0; i < 8; ++i)
                    {
                        float sx = (i & 1) ? he.x : -he.x;
                        float sy = (i & 2) ? he.y : -he.y;
                        float sz = (i & 4) ? he.z : -he.z;
                        c[i] = pos + rx * sx + ry * sy + rz * sz;
                    }
                    const int e[12][2] = {
                        {0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3}, {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
                    for (auto &edge : e)
                        appendLine(verts, c[edge[0]], c[edge[1]]);
                };

                switch (pd.shape.type)
                {
                case kPhysicsShapeType::Sphere:
                {
                    float r = pd.shape.radius;
                    // World-axis rings (sphere is rotation-invariant)
                    appendCircle(verts, pos, kVec3(1, 0, 0), kVec3(0, 1, 0), r);
                    appendCircle(verts, pos, kVec3(1, 0, 0), kVec3(0, 0, 1), r);
                    appendCircle(verts, pos, kVec3(0, 1, 0), kVec3(0, 0, 1), r);
                    break;
                }
                case kPhysicsShapeType::Box:
                    boxEdges(pd.shape.halfExtents);
                    break;
                case kPhysicsShapeType::Capsule:
                case kPhysicsShapeType::Cylinder:
                {
                    float radius = pd.shape.radius;
                    float total = pd.shape.height;
                    bool caps = (pd.shape.type == kPhysicsShapeType::Capsule);
                    // Jolt capsule height is total tip-to-tip; the
                    // cylindrical core is (height - 2*radius).
                    float cylHalf = caps ? std::max(0.0f, total * 0.5f - radius)
                                         : total * 0.5f;

                    kVec3 topC = pos + ry * cylHalf;
                    kVec3 botC = pos - ry * cylHalf;

                    appendCircle(verts, topC, rx, rz, radius);
                    appendCircle(verts, botC, rx, rz, radius);
                    appendLine(verts, topC + rx * radius, botC + rx * radius);
                    appendLine(verts, topC - rx * radius, botC - rx * radius);
                    appendLine(verts, topC + rz * radius, botC + rz * radius);
                    appendLine(verts, topC - rz * radius, botC - rz * radius);

                    if (caps)
                    {
                        // Side-view great circles approximate the rounded caps.
                        appendCircle(verts, topC, rx, ry, radius);
                        appendCircle(verts, topC, rz, ry, radius);
                        appendCircle(verts, botC, rx, ry, radius);
                        appendCircle(verts, botC, rz, ry, radius);
                    }
                    break;
                }
                case kPhysicsShapeType::Plane:
                {
                    // Rectangle outline in the local XZ plane (+Y normal)
                    // sized by halfExtents.x / halfExtents.z, plus a short
                    // stub showing the normal direction.
                    float hx = std::max(0.1f, pd.shape.halfExtents.x);
                    float hz = std::max(0.1f, pd.shape.halfExtents.z);
                    kVec3 c0 = pos + rx * hx + rz * hz;
                    kVec3 c1 = pos - rx * hx + rz * hz;
                    kVec3 c2 = pos - rx * hx - rz * hz;
                    kVec3 c3 = pos + rx * hx - rz * hz;
                    appendLine(verts, c0, c1);
                    appendLine(verts, c1, c2);
                    appendLine(verts, c2, c3);
                    appendLine(verts, c3, c0);
                    appendLine(verts, pos, pos + ry * 0.75f);
                    break;
                }
                case kPhysicsShapeType::ConvexHull:
                case kPhysicsShapeType::Mesh:
                {
                    // Show the mesh's world AABB scaled by customScale so
                    // the wireframe reflects what Jolt's ScaledShape will
                    // actually simulate. When the AABB is degenerate
                    // (e.g. the mesh hasn't streamed in yet) we fall back
                    // to a unit cube around the body's position.
                    kVec3 bmin, bmax;
                    bool haveBox = false;
                    if (node->getType() == kNodeType::NODE_TYPE_MESH)
                    {
                        kAABB box = ((kMesh *)node)->getWorldAABB();
                        kVec3 ext = box.max - box.min;
                        if (ext.x > 1e-4f || ext.y > 1e-4f || ext.z > 1e-4f)
                        {
                            kVec3 c = (box.min + box.max) * 0.5f + nodeRot * pd.offsetPosition;
                            kVec3 e = ext * 0.5f;
                            e.x *= pd.shape.customScale.x;
                            e.y *= pd.shape.customScale.y;
                            e.z *= pd.shape.customScale.z;
                            bmin = c - e;
                            bmax = c + e;
                            haveBox = true;
                        }
                    }
                    if (!haveBox)
                    {
                        kVec3 e = pd.shape.customScale * 0.5f;
                        bmin = pos - e;
                        bmax = pos + e;
                    }
                    kVec3 c[8] = {
                        {bmin.x, bmin.y, bmin.z}, {bmax.x, bmin.y, bmin.z}, {bmin.x, bmax.y, bmin.z}, {bmax.x, bmax.y, bmin.z}, {bmin.x, bmin.y, bmax.z}, {bmax.x, bmin.y, bmax.z}, {bmin.x, bmax.y, bmax.z}, {bmax.x, bmax.y, bmax.z}};
                    const int edges[12][2] = {
                        {0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3}, {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
                    for (auto &edge : edges)
                        appendLine(verts, c[edge[0]], c[edge[1]]);
                    break;
                }
                }

                drawLines(verts, physColor);
            }

            // --- Character controllers (cyan capsule for any selected object) --
            // A character controller is an independent capsule whose origin sits
            // at the object's feet (the shape is offset up by half the total
            // height), so we draw it starting at the node position and extending
            // up to pos + height along the node's local +Y axis.
            if (node->getActive() && node->getHasCharacterDesc() &&
                selectedSet.find(node->getUuid()) != selectedSet.end())
            {
                node->calculateModelMatrix();
                const kCharacterControllerDesc &cd = node->getCharacterDesc();
                kVec3 pos = node->getGlobalPosition();
                kQuat rot = node->getGlobalRotation();

                // Local-axis vectors rotated into world space.
                kVec3 rx = rot * kVec3(1, 0, 0);
                kVec3 ry = rot * kVec3(0, 1, 0);
                kVec3 rz = rot * kVec3(0, 0, 1);

                const float radius = cd.radius;
                // Total tip-to-tip height is cd.height; the cylindrical core is
                // (height - 2*radius), matching the Jolt capsule in the runtime.
                const float cylHalf = std::max(cd.height * 0.5f - radius, 0.0f);

                // Capsule centre sits at feet + height/2; hemisphere centres are
                // ±cylHalf from there along the local up axis.
                kVec3 topC = pos + ry * (cd.height * 0.5f + cylHalf);
                kVec3 botC = pos + ry * (cd.height * 0.5f - cylHalf);

                std::vector<float> verts;
                appendCircle(verts, topC, rx, rz, radius);
                appendCircle(verts, botC, rx, rz, radius);
                appendLine(verts, topC + rx * radius, botC + rx * radius);
                appendLine(verts, topC - rx * radius, botC - rx * radius);
                appendLine(verts, topC + rz * radius, botC + rz * radius);
                appendLine(verts, topC - rz * radius, botC - rz * radius);

                // Rounded end caps approximated by side-view great circles.
                appendCircle(verts, topC, rx, ry, radius);
                appendCircle(verts, topC, rz, ry, radius);
                appendCircle(verts, botC, rx, ry, radius);
                appendCircle(verts, botC, rz, ry, radius);

                drawLines(verts, kVec3(0.3f, 0.85f, 1.0f)); // cyan
            }

            for (kObject *child : node->getChildren())
                walkColliders(child);
        };
        if (scene->getRootNode())
            walkColliders(scene->getRootNode());

        // Restore state
        driver->setDepthWrite(true);
        debugLineShader->unuse();

        // Blit updated MSAA buffer to the resolve FBO
        driver->bindReadFramebuffer(fboMsaa);
        driver->bindDrawFramebuffer(fbo);
        driver->blitFramebufferColor(0, 0, fboWidth, fboHeight, 0, 0, fboWidth, fboHeight);
        driver->unbindFramebuffer();
    }

    void kRenderer::renderOctreeDebug(kWorld *world, kScene *scene)
    {
        if (!octreeDebugEnabled || !enableScreenBuffer || !world)
            return;
        if (!world->getMainCamera())
            return;

        // Lazy-compile line shader
        if (!debugLineShader)
        {
            debugLineShader = new kShader();
            debugLineShader->loadShadersCode(kDebugLineVS, kDebugLineFS);
        }
        if (!debugLineVao)
        {
            debugLineVao = driver->createVertexArray();
            debugLineVbo = driver->createBuffer();
            glBindVertexArray(static_cast<GLuint>(debugLineVao));
            glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(debugLineVbo));
            glBufferData(GL_ARRAY_BUFFER, 0, nullptr, GL_DYNAMIC_DRAW);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void *)0);
            glEnableVertexAttribArray(0);
            glBindVertexArray(0);
        }

        auto appendLine = [](std::vector<float> &v, kVec3 a, kVec3 b)
        {
            v.insert(v.end(), {a.x, a.y, a.z, b.x, b.y, b.z});
        };

        auto drawLines = [&](const std::vector<float> &verts, kVec3 color)
        {
            if (verts.empty())
                return;
            glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(debugLineVbo));
            glBufferData(GL_ARRAY_BUFFER,
                         static_cast<GLsizeiptr>(verts.size() * sizeof(float)),
                         verts.data(), GL_DYNAMIC_DRAW);
            debugLineShader->setValue("lineColor", color);
            driver->drawArrays(debugLineVao, kPrimitiveType::LINES,
                               static_cast<int>(verts.size() / 3));
        };

        driver->bindFramebuffer(fboMsaa);
        driver->setViewport(0, 0, fboWidth, fboHeight);

        debugLineShader->use();
        debugLineShader->setValue("viewMatrix", world->getMainCamera()->getViewMatrix());
        debugLineShader->setValue("projectionMatrix", world->getMainCamera()->getProjectionMatrix());

        driver->setDepthTest(false);
        driver->setDepthWrite(false);

        // Leaf nodes: green  |  Internal nodes: grey
        const kVec3 colorLeaf(0.2f, 0.85f, 0.2f);
        const kVec3 colorInternal(0.5f, 0.5f, 0.5f);

        std::vector<float> leafVerts, internalVerts;

        sceneOctree->traverse([&](const kAABB &b, int /*depth*/, bool isLeaf)
                              {
            std::vector<float> &v = isLeaf ? leafVerts : internalVerts;
            kVec3 mn = b.min, mx = b.max;
            // Bottom face
            appendLine(v, {mn.x,mn.y,mn.z}, {mx.x,mn.y,mn.z});
            appendLine(v, {mx.x,mn.y,mn.z}, {mx.x,mn.y,mx.z});
            appendLine(v, {mx.x,mn.y,mx.z}, {mn.x,mn.y,mx.z});
            appendLine(v, {mn.x,mn.y,mx.z}, {mn.x,mn.y,mn.z});
            // Top face
            appendLine(v, {mn.x,mx.y,mn.z}, {mx.x,mx.y,mn.z});
            appendLine(v, {mx.x,mx.y,mn.z}, {mx.x,mx.y,mx.z});
            appendLine(v, {mx.x,mx.y,mx.z}, {mn.x,mx.y,mx.z});
            appendLine(v, {mn.x,mx.y,mx.z}, {mn.x,mx.y,mn.z});
            // Vertical edges
            appendLine(v, {mn.x,mn.y,mn.z}, {mn.x,mx.y,mn.z});
            appendLine(v, {mx.x,mn.y,mn.z}, {mx.x,mx.y,mn.z});
            appendLine(v, {mx.x,mn.y,mx.z}, {mx.x,mx.y,mx.z});
            appendLine(v, {mn.x,mn.y,mx.z}, {mn.x,mx.y,mx.z}); });

        drawLines(internalVerts, colorInternal);
        drawLines(leafVerts, colorLeaf);

        // Draw individual mesh world AABBs: yellow = static, cyan = dynamic
        if (scene)
        {
            const kVec3 colorStatic(1.0f, 0.9f, 0.0f);
            const kVec3 colorDynamic(0.0f, 0.85f, 0.9f);

            std::vector<float> staticVerts, dynamicVerts;

            std::function<void(kObject *)> collectMeshAABBs = [&](kObject *node)
            {
                if (!node)
                    return;
                if (node->getType() == kNodeType::NODE_TYPE_MESH)
                {
                    kMesh *m = static_cast<kMesh *>(node);
                    if (m->getLoaded())
                    {
                        m->calculateModelMatrix();
                        kAABB b = m->getWorldAABB();
                        if (b.isValid())
                        {
                            std::vector<float> &v = m->getStatic() ? staticVerts : dynamicVerts;
                            kVec3 mn = b.min, mx = b.max;
                            appendLine(v, {mn.x, mn.y, mn.z}, {mx.x, mn.y, mn.z});
                            appendLine(v, {mx.x, mn.y, mn.z}, {mx.x, mn.y, mx.z});
                            appendLine(v, {mx.x, mn.y, mx.z}, {mn.x, mn.y, mx.z});
                            appendLine(v, {mn.x, mn.y, mx.z}, {mn.x, mn.y, mn.z});
                            appendLine(v, {mn.x, mx.y, mn.z}, {mx.x, mx.y, mn.z});
                            appendLine(v, {mx.x, mx.y, mn.z}, {mx.x, mx.y, mx.z});
                            appendLine(v, {mx.x, mx.y, mx.z}, {mn.x, mx.y, mx.z});
                            appendLine(v, {mn.x, mx.y, mx.z}, {mn.x, mx.y, mn.z});
                            appendLine(v, {mn.x, mn.y, mn.z}, {mn.x, mx.y, mn.z});
                            appendLine(v, {mx.x, mn.y, mn.z}, {mx.x, mx.y, mn.z});
                            appendLine(v, {mx.x, mn.y, mx.z}, {mx.x, mx.y, mx.z});
                            appendLine(v, {mn.x, mn.y, mx.z}, {mn.x, mx.y, mx.z});
                        }
                    }
                }
                for (kObject *child : node->getChildren())
                    collectMeshAABBs(child);
            };
            collectMeshAABBs(scene->getRootNode());

            drawLines(staticVerts, colorStatic);
            drawLines(dynamicVerts, colorDynamic);
        }

        driver->setDepthWrite(true);
        debugLineShader->unuse();

        driver->bindReadFramebuffer(fboMsaa);
        driver->bindDrawFramebuffer(fbo);
        driver->blitFramebufferColor(0, 0, fboWidth, fboHeight, 0, 0, fboWidth, fboHeight);
        driver->unbindFramebuffer();
    }

    void kRenderer::renderDebugLines(kWorld *world, const std::vector<kVec3> &segments, kVec3 color)
    {
        if (!enableScreenBuffer || !world || segments.empty())
            return;
        if (!world->getMainCamera())
            return;

        // Lazy-compile the shared debug-line shader / buffers.
        if (!debugLineShader)
        {
            debugLineShader = new kShader();
            debugLineShader->loadShadersCode(kDebugLineVS, kDebugLineFS);
        }
        if (!debugLineVao)
        {
            debugLineVao = driver->createVertexArray();
            debugLineVbo = driver->createBuffer();
            glBindVertexArray(static_cast<GLuint>(debugLineVao));
            glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(debugLineVbo));
            glBufferData(GL_ARRAY_BUFFER, 0, nullptr, GL_DYNAMIC_DRAW);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void *)0);
            glEnableVertexAttribArray(0);
            glBindVertexArray(0);
        }

        std::vector<float> verts;
        verts.reserve(segments.size() * 3);
        for (const kVec3 &p : segments)
        {
            verts.push_back(p.x);
            verts.push_back(p.y);
            verts.push_back(p.z);
        }

        driver->bindFramebuffer(fboMsaa);
        driver->setViewport(0, 0, fboWidth, fboHeight);

        debugLineShader->use();
        debugLineShader->setValue("viewMatrix", world->getMainCamera()->getViewMatrix());
        debugLineShader->setValue("projectionMatrix", world->getMainCamera()->getProjectionMatrix());
        debugLineShader->setValue("lineColor", color);

        driver->setDepthTest(false);
        driver->setDepthWrite(false);

        glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(debugLineVbo));
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(verts.size() * sizeof(float)),
                     verts.data(), GL_DYNAMIC_DRAW);
        driver->drawArrays(debugLineVao, kPrimitiveType::LINES,
                           static_cast<int>(verts.size() / 3));

        driver->setDepthWrite(true);
        debugLineShader->unuse();

        // Resolve MSAA → display texture so the overlay shows in the panel.
        driver->bindReadFramebuffer(fboMsaa);
        driver->bindDrawFramebuffer(fbo);
        driver->blitFramebufferColor(0, 0, fboWidth, fboHeight, 0, 0, fboWidth, fboHeight);
        driver->unbindFramebuffer();
    }

    void kRenderer::renderObjectGizmo(kWorld *world, kObject *object)
    {
        if (object == nullptr || world == nullptr || world->getMainCamera() == nullptr)
            return;

        const kGizmoShape shape = object->getGizmoShape();
        if (shape == kGizmoShape::GIZMO_SHAPE_NONE)
            return;

        const kMat4 gm = object->getGizmoMatrixWorld();

        // Image gizmo: billboard using the object's icon material.
        if (shape == kGizmoShape::GIZMO_SHAPE_IMAGE)
        {
            kMaterial *mat = object->getMaterial();
            if (mat == nullptr || mat->getShader() == nullptr)
                return;

            kMat4 view = world->getMainCamera()->getViewMatrix();
            kMat4 proj = world->getMainCamera()->getProjectionMatrix();

            if (mat->getTransparent() == kTransparentType::TRANSP_TYPE_BLEND)
            {
                driver->setBlend(true);
                driver->setBlendFunc(kBlendFactor::SRC_ALPHA, kBlendFactor::ONE_MINUS_SRC_ALPHA);
            }
            else
            {
                driver->setBlend(false);
            }
            driver->setCullFace(false);

            kShader *shader = mat->getShader();
            shader->use();

            // Billboard position comes from the gizmo's offset matrix.
            kVec3 pos = kVec3(gm[3][0], gm[3][1], gm[3][2]);
            kVec3 sc = object->getGizmoOffsetScale();
            float sizeScale = (sc.x + sc.y + sc.z) / 3.0f;
            if (sizeScale <= 0.0001f)
                sizeScale = 1.0f;

            shader->setValue("viewProjection", proj * view);
            shader->setValue("cameraRightWorldSpace", kVec3(view[0][0], view[1][0], view[2][0]));
            shader->setValue("cameraUpWorldSpace", kVec3(view[0][1], view[1][1], view[2][1]));
            shader->setValue("billboardPosition", pos);
            shader->setValue("billboardSize", kVec2(iconGizmoSize * sizeScale,
                                                    iconGizmoSize * sizeScale));
            shader->setValue("color", kVec3(1.0f, 1.0f, 1.0f));

            for (size_t l = 0; l < mat->getTextures().size(); ++l)
            {
                kTexture *tex = mat->getTexture((int)l);
                if (tex != nullptr && tex->getType() == kTextureType::TEX_TYPE_2D)
                {
                    driver->bindTexture2D((int)l, tex->getTextureID());
                    driver->setUniformInt(shader->getShaderProgram(), "albedoMap", (int)l);
                }
            }

            object->drawIcon();

            driver->unbindTexture2D(0);
            shader->unuse();
            driver->setCullFace(true);
            return;
        }

        // Shape gizmos: wireframe overlay. Keep probes visually distinct from
        // the generic editor gizmos so light and reflection probes are easy to
        // tell apart in the scene viewport.
        kVec3 wireColor(1.0f, 0.75f, 0.2f);
        switch (object->getType())
        {
        case kNodeType::NODE_TYPE_LIGHT_PROBE:
        case kNodeType::NODE_TYPE_LIGHT_PROBE_GROUP:
            wireColor = kVec3(1.0f, 0.9f, 0.25f);
            break;
        case kNodeType::NODE_TYPE_REFLECTION_PROBE:
        case kNodeType::NODE_TYPE_REFLECTION_PROBE_GROUP:
            wireColor = kVec3(0.35f, 0.75f, 1.0f);
            break;
        default:
            break;
        }
        drawGizmoWireframe(world, gm, shape, wireColor);
    }

    void kRenderer::drawGizmoWireframe(kWorld *world, const kMat4 &model,
                                       kGizmoShape shape, kVec3 color)
    {
        if (world == nullptr || world->getMainCamera() == nullptr)
            return;

        const float pi = 3.14159265358979f;
        std::vector<kVec3> local;
        auto line = [&local](const kVec3 &a, const kVec3 &b)
        {
            local.push_back(a);
            local.push_back(b);
        };

        switch (shape)
        {
        case kGizmoShape::GIZMO_SHAPE_CUBE:
        {
            const float h = 0.5f;
            kVec3 v[8] = {
                {-h, -h, -h}, {h, -h, -h}, {h, h, -h}, {-h, h, -h},
                {-h, -h, h}, {h, -h, h}, {h, h, h}, {-h, h, h}};
            const int e[12][2] = {
                {0, 1}, {1, 2}, {2, 3}, {3, 0}, {4, 5}, {5, 6},
                {6, 7}, {7, 4}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
            for (auto &ed : e)
                line(v[ed[0]], v[ed[1]]);
            break;
        }
        case kGizmoShape::GIZMO_SHAPE_SPHERE:
        {
            const float r = 0.5f;
            const int seg = 24;
            for (int i = 0; i < seg; ++i)
            {
                float t0 = (float)i / seg * 2.0f * pi;
                float t1 = (float)(i + 1) / seg * 2.0f * pi;
                line(kVec3(r * cosf(t0), r * sinf(t0), 0.0f),
                     kVec3(r * cosf(t1), r * sinf(t1), 0.0f));
                line(kVec3(r * cosf(t0), 0.0f, r * sinf(t0)),
                     kVec3(r * cosf(t1), 0.0f, r * sinf(t1)));
                line(kVec3(0.0f, r * cosf(t0), r * sinf(t0)),
                     kVec3(0.0f, r * cosf(t1), r * sinf(t1)));
            }
            break;
        }
        case kGizmoShape::GIZMO_SHAPE_DIAMOND:
        {
            kVec3 top(0.0f, 0.5f, 0.0f);
            kVec3 bot(0.0f, -0.5f, 0.0f);
            kVec3 mid[4] = {{0.5f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.5f},
                            {-0.5f, 0.0f, 0.0f}, {0.0f, 0.0f, -0.5f}};
            for (int i = 0; i < 4; ++i)
            {
                line(top, mid[i]);
                line(bot, mid[i]);
                line(mid[i], mid[(i + 1) % 4]);
            }
            break;
        }
        case kGizmoShape::GIZMO_SHAPE_TRIANGLE:
        {
            // Pyramid: square base at y = -0.5, apex at y = +0.5.
            const float h = 0.5f;
            kVec3 base[4] = {{-h, -h, -h}, {h, -h, -h}, {h, -h, h}, {-h, -h, h}};
            kVec3 apex(0.0f, h, 0.0f);
            for (int i = 0; i < 4; ++i)
            {
                line(base[i], base[(i + 1) % 4]);
                line(base[i], apex);
            }
            break;
        }
        case kGizmoShape::GIZMO_SHAPE_CYLINDER:
        {
            const float r = 0.5f;
            const float h = 0.5f;
            const int seg = 20;
            for (int i = 0; i < seg; ++i)
            {
                float t0 = (float)i / seg * 2.0f * pi;
                float t1 = (float)(i + 1) / seg * 2.0f * pi;
                line(kVec3(r * cosf(t0), h, r * sinf(t0)),
                     kVec3(r * cosf(t1), h, r * sinf(t1)));
                line(kVec3(r * cosf(t0), -h, r * sinf(t0)),
                     kVec3(r * cosf(t1), -h, r * sinf(t1)));
            }
            for (int i = 0; i < 4; ++i)
            {
                float t = (float)i / 4.0f * 2.0f * pi;
                line(kVec3(r * cosf(t), h, r * sinf(t)),
                     kVec3(r * cosf(t), -h, r * sinf(t)));
            }
            break;
        }
        case kGizmoShape::GIZMO_SHAPE_CAPSULE:
        {
            const float r = 0.3f;
            const float cy = 0.2f;
            const int seg = 20;
            // Cylinder wall lines.
            for (int i = 0; i < 8; ++i)
            {
                float t = (float)i / 8.0f * 2.0f * pi;
                line(kVec3(r * cosf(t), cy, r * sinf(t)),
                     kVec3(r * cosf(t), -cy, r * sinf(t)));
            }
            // Cap rings.
            for (int i = 0; i < seg; ++i)
            {
                float t0 = (float)i / seg * 2.0f * pi;
                float t1 = (float)(i + 1) / seg * 2.0f * pi;
                line(kVec3(r * cosf(t0), cy, r * sinf(t0)),
                     kVec3(r * cosf(t1), cy, r * sinf(t1)));
                line(kVec3(r * cosf(t0), -cy, r * sinf(t0)),
                     kVec3(r * cosf(t1), -cy, r * sinf(t1)));
            }
            // Rounded caps (two orthogonal arcs per cap).
            for (int i = 0; i < seg / 2; ++i)
            {
                float a0 = (float)i / (seg / 2) * pi;
                float a1 = (float)(i + 1) / (seg / 2) * pi;
                line(kVec3(r * cosf(a0), cy + r * sinf(a0), 0.0f),
                     kVec3(r * cosf(a1), cy + r * sinf(a1), 0.0f));
                line(kVec3(0.0f, cy + r * sinf(a0), r * cosf(a0)),
                     kVec3(0.0f, cy + r * sinf(a1), r * cosf(a1)));
                line(kVec3(r * cosf(a0), -cy - r * sinf(a0), 0.0f),
                     kVec3(r * cosf(a1), -cy - r * sinf(a1), 0.0f));
                line(kVec3(0.0f, -cy - r * sinf(a0), r * cosf(a0)),
                     kVec3(0.0f, -cy - r * sinf(a1), r * cosf(a1)));
            }
            break;
        }
        default:
            break;
        }

        if (local.empty())
            return;

        // Transform the local unit shape into world space.
        std::vector<kVec3> worldSegs;
        worldSegs.reserve(local.size());
        for (const kVec3 &p : local)
        {
            kVec4 w = model * kVec4(p, 1.0f);
            worldSegs.push_back(kVec3(w.x, w.y, w.z));
        }

        // Lazy-compile the shared debug-line shader / buffers.
        if (!debugLineShader)
        {
            debugLineShader = new kShader();
            debugLineShader->loadShadersCode(kDebugLineVS, kDebugLineFS);
        }
        if (!debugLineVao)
        {
            debugLineVao = driver->createVertexArray();
            debugLineVbo = driver->createBuffer();
            glBindVertexArray(static_cast<GLuint>(debugLineVao));
            glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(debugLineVbo));
            glBufferData(GL_ARRAY_BUFFER, 0, nullptr, GL_DYNAMIC_DRAW);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void *)0);
            glEnableVertexAttribArray(0);
            glBindVertexArray(0);
        }

        std::vector<float> verts;
        verts.reserve(worldSegs.size() * 3);
        for (const kVec3 &p : worldSegs)
        {
            verts.push_back(p.x);
            verts.push_back(p.y);
            verts.push_back(p.z);
        }

        debugLineShader->use();
        debugLineShader->setValue("viewMatrix", world->getMainCamera()->getViewMatrix());
        debugLineShader->setValue("projectionMatrix", world->getMainCamera()->getProjectionMatrix());
        debugLineShader->setValue("lineColor", color);

        // Draw the gizmo on top of the scene, then restore state for the
        // objects rendered afterwards.
        driver->setDepthTest(false);
        driver->setDepthWrite(false);
        driver->setBlend(false);

        glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(debugLineVbo));
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(verts.size() * sizeof(float)),
                     verts.data(), GL_DYNAMIC_DRAW);
        driver->drawArrays(debugLineVao, kPrimitiveType::LINES,
                           static_cast<int>(verts.size() / 3));

        driver->setDepthTest(true);
        driver->setDepthWrite(true);
        debugLineShader->unuse();
    }

    void kRenderer::renderProbeGizmos(kWorld *world, kScene *scene)
    {
        if (!editorGizmosEnabled || world == nullptr || scene == nullptr ||
            world->getMainCamera() == nullptr)
            return;

        const kMat4 view = world->getMainCamera()->getViewMatrix();
        const kMat4 projection = world->getMainCamera()->getProjectionMatrix();
        const kVec3 cameraPosition = kVec3(glm::inverse(view)[3]);

        if (!probePreviewShader)
        {
            probePreviewShader = new kShader();
            probePreviewShader->loadShadersCode(kProbePreviewVS, kProbePreviewFS);
        }
        if (probeSphereVao == 0)
        {
            std::vector<float> vertices;
            buildProbePreviewSphere(vertices, 18, 36);
            probeSphereVertexCount = (int)(vertices.size() / 6);

            probeSphereVao = driver->createVertexArray();
            probeSphereVbo = driver->createBuffer();
            glBindVertexArray(static_cast<GLuint>(probeSphereVao));
            glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(probeSphereVbo));
            glBufferData(GL_ARRAY_BUFFER,
                         static_cast<GLsizeiptr>(vertices.size() * sizeof(float)),
                         vertices.data(), GL_STATIC_DRAW);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void *)0);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float),
                                  (void *)(3 * sizeof(float)));
            glEnableVertexAttribArray(1);
            glBindVertexArray(0);
        }

        // Probe preview spheres use their own viewport size setting instead
        // of following the probe's influence radius / bake distance.
        const float previewSphereRadius = std::max(0.05f, probeGizmoSize);

        auto drawPreviewSphere = [&](const kVec3 &center, kTextureCube *cube,
                                     const kVec3 &fallbackColor, float radius)
        {
            const float sphereRadius = std::max(0.05f, radius);
            kMat4 model(1.0f);
            model[0][0] = sphereRadius;
            model[1][1] = sphereRadius;
            model[2][2] = sphereRadius;
            model[3][0] = center.x;
            model[3][1] = center.y;
            model[3][2] = center.z;

            probePreviewShader->use();
            probePreviewShader->setValue("modelMatrix", model);
            probePreviewShader->setValue("viewMatrix", view);
            probePreviewShader->setValue("projectionMatrix", projection);
            probePreviewShader->setValue("cameraPosition", cameraPosition);

            const bool useCubemap = cube != nullptr;
            if (useCubemap)
            {
                driver->bindTextureCube(0, cube->getTextureID());
                probePreviewShader->setValue("environmentMap", 0);
                probePreviewShader->setValue("previewMode", 1);
            }
            else
            {
                probePreviewShader->setValue("probeColor", fallbackColor);
                probePreviewShader->setValue("previewMode", 0);
            }

            // Probe spheres are editor gizmos: always show them over the scene
            // even when the probe sits inside geometry. Back-face culling keeps
            // the preview visibly spherical without needing a depth buffer.
            driver->setBlend(false);
            driver->setDepthTest(false);
            driver->setDepthWrite(false);
            driver->setCullFace(true);
            driver->drawArrays(probeSphereVao, kPrimitiveType::TRIANGLES,
                               probeSphereVertexCount);

            probePreviewShader->unuse();
            if (useCubemap)
                driver->unbindTextureCube(0);
        };

        auto drawInfluenceRadius = [&](const kVec3 &center, float radius,
                                       const kVec3 &color)
        {
            if (radius <= 0.001f)
                return;
            kMat4 model(1.0f);
            model[0][0] = radius * 2.0f;
            model[1][1] = radius * 2.0f;
            model[2][2] = radius * 2.0f;
            model[3][0] = center.x;
            model[3][1] = center.y;
            model[3][2] = center.z;
            drawGizmoWireframe(world, model, kGizmoShape::GIZMO_SHAPE_SPHERE, color);
        };

        const kVec3 lightWireColor(1.0f, 0.9f, 0.25f);
        const kVec3 reflectionWireColor(0.35f, 0.75f, 1.0f);
        // Before the first bake there is no irradiance/cubemap to display. Use
        // a muted probe-type tint so the sphere remains a visible placeholder.
        const kVec3 lightFallbackColor(0.22f, 0.22f, 0.22f);
        const kVec3 reflectionFallbackColor(0.26f, 0.34f, 0.42f);

        std::function<void(kObject *, bool, bool)> walk;
        walk = [&](kObject *node, bool ancestorActive, bool ancestorProbesVisible)
        {
            if (node == nullptr)
                return;
            const bool active = ancestorActive && node->getActive();
            if (!active)
                return;

            node->calculateModelMatrix();
            bool probesVisible = ancestorProbesVisible;

            if (kLightProbeGroup *lightGroup = dynamic_cast<kLightProbeGroup *>(node))
            {
                renderObjectGizmo(world, node);
                probesVisible = probesVisible && lightGroup->getProbesVisible();
            }
            else if (kReflectionProbeGroup *reflectionGroup =
                         dynamic_cast<kReflectionProbeGroup *>(node))
            {
                renderObjectGizmo(world, node);
                probesVisible = probesVisible && reflectionGroup->getProbesVisible();
            }
            else if (kLightProbe *lightProbe = dynamic_cast<kLightProbe *>(node))
            {
                if (probesVisible)
                {
                    const kVec3 center = lightProbe->getGlobalPosition();
                    const kVec3 color = lightProbe->isBaked()
                                            ? lightProbe->getBakedIrradiance()
                                            : lightFallbackColor;
                    const float radius = lightProbe->getInfluenceRadius();
                    drawPreviewSphere(center, nullptr, color, previewSphereRadius);
                    drawInfluenceRadius(center, radius, lightWireColor);
                }
            }
            else if (kReflectionProbe *reflectionProbe =
                         dynamic_cast<kReflectionProbe *>(node))
            {
                if (probesVisible)
                {
                    const kVec3 center = reflectionProbe->getGlobalPosition();
                    kTextureCube *cube = reflectionProbe->isBaked()
                                             ? reflectionProbe->getBakedCubemap()
                                             : nullptr;
                    const float radius = reflectionProbe->getInfluenceRadius();
                    drawPreviewSphere(center, cube, reflectionFallbackColor, previewSphereRadius);
                    drawInfluenceRadius(center, radius, reflectionWireColor);
                }
            }

            for (kObject *child : node->getChildren())
                walk(child, active, probesVisible);
        };
        walk(scene->getRootNode(), true, true);

        driver->setDepthTest(true);
        driver->setDepthWrite(true);
        driver->setCullFace(true);
        driver->setBlend(false);
    }

    void kRenderer::ensureWorldUiQuad()
    {
        if (worldUiVao != 0 && worldUiVbo != 0)
            return;
        if (driver == nullptr)
            return;
        static const float verts[12] = {
            -0.5f, -0.5f, 0.0f,
             0.5f, -0.5f, 0.0f,
            -0.5f,  0.5f, 0.0f,
             0.5f,  0.5f, 0.0f,
        };
        worldUiVao = driver->createVertexArray();
        worldUiVbo = driver->createBuffer();
        driver->bindVertexArray(worldUiVao);
        driver->uploadVertexBuffer(worldUiVbo, verts, sizeof(verts));
        driver->setVertexAttribFloat(0, 3, 3 * sizeof(float), 0);
        driver->unbindVertexArray();
    }

    bool kRenderer::beginWorldUiPass()
    {
        if (driver == nullptr || fbo == 0 || !enableScreenBuffer || fboWidth <= 0 || fboHeight <= 0)
            return false;
        driver->bindFramebuffer(fbo);
        driver->setViewport(0, 0, fboWidth, fboHeight);
        driver->setDepthTest(true);
        driver->setDepthWrite(false);
        driver->setBlend(true);
        driver->setBlendFunc(kBlendFactor::ONE, kBlendFactor::ONE_MINUS_SRC_ALPHA);
        driver->setCullFace(false);
        return true;
    }

    void kRenderer::endWorldUiPass()
    {
        if (driver == nullptr)
            return;
        driver->setDepthWrite(true);
        driver->setBlend(false);
        driver->setCullFace(true);
        driver->unbindFramebuffer();
    }

    void kRenderer::renderWorldUiQuad(kShader *quadShader, const kMat4 &modelMatrix,
                                      uint32_t textureId, int textureW, int textureH,
                                      kCamera *camera)
    {
        if (quadShader == nullptr || textureId == 0 || camera == nullptr || driver == nullptr)
            return;
        ensureWorldUiQuad();
        if (worldUiVao == 0 || worldUiVbo == 0)
            return;

        quadShader->use();
        quadShader->setValue("viewProjection",
                             camera->getProjectionMatrix() * camera->getViewMatrix());
        quadShader->setValue("modelMatrix", modelMatrix);
        driver->bindTexture2D(0, textureId);
        quadShader->setValue("albedoMap", 0);
        quadShader->setValue("albedoSize", kVec2((float)std::max(textureW, 1),
                                                 (float)std::max(textureH, 1)));
        driver->bindVertexArray(worldUiVao);
        driver->drawArrays(worldUiVao, kPrimitiveType::TRIANGLE_STRIP, 4);
        driver->unbindVertexArray();
        driver->unbindTexture2D(0);
        quadShader->unuse();
    }

    void kRenderer::renderParticles(kWorld *world)
    {
        if (!world || !world->getMainCamera())
            return;

        kParticleManager *pm = world->getParticleManager();
        if (!pm || !pm->isInitialized())
            return;

        kCamera *cam = world->getMainCamera();
        kMat4 view = cam->getViewMatrix();
        kMat4 proj = cam->getProjectionMatrix();

        // Camera right/up in world space (for billboarding).
        // Extract from the view matrix inverse.
        kMat4 viewInv = glm::inverse(view);
        kVec3 camRight = kVec3(viewInv[0]);
        kVec3 camUp    = kVec3(viewInv[1]);

        pm->render(view, proj, camRight, camUp);
    }
}
