/**
 * @file klightingprobe.h
 * @brief Light probe and reflection probe scene nodes.
 *
 * Probes are authoring/baking nodes. A probe group is an empty object whose
 * transform defines an oriented box (the unit cube scaled by the object); it
 * contains individual probe children. The editor's Lighting panel can add or
 * auto-scatter probes inside a selected group, and the static-lighting baker
 * fills in their baked data.
 */

#ifndef KLIGHTINGPROBE_H
#define KLIGHTINGPROBE_H

#include "kexport.h"
#include "kobject.h"

#include <cstdint>

namespace kemena
{
    class kTextureCube;

    /**
     * @brief Container object for light probes.
     *
     * Its local transform (especially scale) defines the probe volume used by
     * the editor's "Auto Add Probes" button. Child probes are transformed by
     * the group as usual.
     */
    class KEMENA3D_API kLightProbeGroup : public kObject
    {
    public:
        kLightProbeGroup(kObject *parentNode = nullptr);

        /**
         * @brief World-space size of the probes placed by this group.
         *
         * Controls the grid spacing used by "Auto Add Probes" (smaller size
         * places more probes in the same volume) and is assigned as the
         * influence radius of existing and newly created light probes.
         */
        float getProbeSize() const { return probeSize; }
        void setProbeSize(float value);

        /** @brief Whether the child probes are shown in the editor viewport. */
        bool getProbesVisible() const { return probesVisible; }
        void setProbesVisible(bool value) { probesVisible = value; }

        json serialize() override;

    private:
        float probeSize = 2.0f;
        bool probesVisible = true;
    };

    /**
     * @brief A single light probe storing baked indirect diffuse irradiance.
     */
    class KEMENA3D_API kLightProbe : public kObject
    {
    public:
        kLightProbe(kObject *parentNode = nullptr);

        /** @brief Baked indirect diffuse colour (linear RGB). */
        kVec3 getBakedIrradiance() const { return bakedIrradiance; }
        void setBakedIrradiance(const kVec3 &value) { bakedIrradiance = value; }

        bool isBaked() const { return baked; }
        void setBaked(bool value) { baked = value; }
        void clearBakedData();

        /** @brief World-space influence radius for non-lightmapped meshes. */
        float getInfluenceRadius() const { return influenceRadius; }
        /** @brief Sets the influence radius; 0 means unlimited. */
        void setInfluenceRadius(float value);

        /** @brief Mesh layers this probe is allowed to affect. */
        uint32_t getAffectLayerMask() const { return affectLayerMask; }
        void setAffectLayerMask(uint32_t mask) { affectLayerMask = mask; }

        json serialize() override;

    private:
        kVec3 bakedIrradiance = kVec3(0.0f);
        bool  baked = false;
        float influenceRadius = 10.0f;
        uint32_t affectLayerMask = 0xFFFFFFFFu;
    };

    /**
     * @brief Container object for reflection probes.
     */
    class KEMENA3D_API kReflectionProbeGroup : public kObject
    {
    public:
        kReflectionProbeGroup(kObject *parentNode = nullptr);

        /**
         * @brief World-space size of the probes placed by this group.
         *
         * Controls the grid spacing used by "Auto Add Probes" (smaller size
         * places more probes in the same volume) and is assigned as the
         * influence radius of existing and newly created reflection probes.
         */
        float getProbeSize() const { return probeSize; }
        void setProbeSize(float value);

        /** @brief Whether the child probes are shown in the editor viewport. */
        bool getProbesVisible() const { return probesVisible; }
        void setProbesVisible(bool value) { probesVisible = value; }

        /**
         * @brief When true, only static meshes are rendered into this group's
         *        reflection probe cubemaps during baking.
         *
         * Dynamic/non-static meshes are skipped so the captured environment
         * reflects the baked static scene instead of transient objects.
         */
        bool getStaticMeshOnly() const { return staticMeshOnly; }
        void setStaticMeshOnly(bool value) { staticMeshOnly = value; }

        json serialize() override;

    private:
        float probeSize = 4.0f;
        bool probesVisible = true;
        bool staticMeshOnly = true;
    };

    /**
     * @brief A single reflection probe storing a baked environment cube map.
     */
    class KEMENA3D_API kReflectionProbe : public kObject
    {
    public:
        kReflectionProbe(kObject *parentNode = nullptr);
        ~kReflectionProbe() override;

        /** @brief Baked environment cube map, or nullptr when not baked. */
        kTextureCube *getBakedCubemap() const { return bakedCubemap; }

        /**
         * @brief Assigns a baked cube map (takes ownership) and its base path.
         *
         * The base path is stored without the face suffix; the six faces live
         * at "<base>_px.png" ... "<base>_nz.png".
         */
        void setBakedCubemap(kTextureCube *cube, const kString &basePath);

        const kString &getCubemapBasePath() const { return cubemapBasePath; }
        /** @brief Sets the base path without requiring the cube texture yet (bake). */
        void setCubemapBasePath(const kString &basePath) { cubemapBasePath = basePath; }
        bool isBaked() const { return bakedCubemap != nullptr; }
        void clearBakedData();

        /** @brief World-space influence radius for meshes. */
        float getInfluenceRadius() const { return influenceRadius; }
        /** @brief Sets the influence radius; 0 means unlimited. */
        void setInfluenceRadius(float value);

        /** @brief Mesh layers this probe is allowed to affect. */
        uint32_t getAffectLayerMask() const { return affectLayerMask; }
        void setAffectLayerMask(uint32_t mask) { affectLayerMask = mask; }

        json serialize() override;

    private:
        kTextureCube *bakedCubemap = nullptr;
        kString cubemapBasePath;
        float influenceRadius = 10.0f;
        uint32_t affectLayerMask = 0xFFFFFFFFu;
    };
}

#endif // KLIGHTINGPROBE_H
