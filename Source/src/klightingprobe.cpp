#include "klightingprobe.h"
#include "ktexturecube.h"

#include <algorithm>

namespace kemena
{
    kLightProbeGroup::kLightProbeGroup(kObject *parentNode)
    {
        if (parentNode != nullptr)
            setParent(parentNode);
        setType(kNodeType::NODE_TYPE_LIGHT_PROBE_GROUP);
        setGizmoShape(kGizmoShape::GIZMO_SHAPE_CUBE);
    }

    void kLightProbeGroup::setProbeSize(float value)
    {
        probeSize = std::max(0.05f, value);
        // Keep the existing child probes in sync so the probe spheres and their
        // influence radius reflect the new group probe size immediately.
        for (kObject *child : getChildren())
        {
            if (kLightProbe *probe = dynamic_cast<kLightProbe *>(child))
                probe->setInfluenceRadius(probeSize);
        }
    }

    json kLightProbeGroup::serialize()
    {
        json data = kObject::serialize();
        data["type"] = "light_probe_group";
        data["probe_size"] = probeSize;
        data["probes_visible"] = probesVisible;
        return data;
    }

    kLightProbe::kLightProbe(kObject *parentNode)
    {
        if (parentNode != nullptr)
            setParent(parentNode);
        setType(kNodeType::NODE_TYPE_LIGHT_PROBE);
        setGizmoShape(kGizmoShape::GIZMO_SHAPE_DIAMOND);
        setGizmoOffsetScale(kVec3(0.5f, 0.5f, 0.5f));
    }

    void kLightProbe::clearBakedData()
    {
        bakedIrradiance = kVec3(0.0f);
        baked = false;
    }

    void kLightProbe::setInfluenceRadius(float value)
    {
        influenceRadius = std::max(0.0f, value);
    }

    json kLightProbe::serialize()
    {
        json data = kObject::serialize();
        data["type"] = "light_probe";
        data["irradiance"] = {bakedIrradiance.x, bakedIrradiance.y, bakedIrradiance.z};
        data["baked"] = baked;
        data["influence_radius"] = influenceRadius;
        data["affect_layer_mask"] = affectLayerMask;
        return data;
    }

    kReflectionProbeGroup::kReflectionProbeGroup(kObject *parentNode)
    {
        if (parentNode != nullptr)
            setParent(parentNode);
        setType(kNodeType::NODE_TYPE_REFLECTION_PROBE_GROUP);
        setGizmoShape(kGizmoShape::GIZMO_SHAPE_CUBE);
    }

    void kReflectionProbeGroup::setProbeSize(float value)
    {
        probeSize = std::max(0.05f, value);
        // Keep the existing child probes in sync so the probe spheres and their
        // influence radius reflect the new group probe size immediately.
        for (kObject *child : getChildren())
        {
            if (kReflectionProbe *probe = dynamic_cast<kReflectionProbe *>(child))
                probe->setInfluenceRadius(probeSize);
        }
    }

    json kReflectionProbeGroup::serialize()
    {
        json data = kObject::serialize();
        data["type"] = "reflection_probe_group";
        data["probe_size"] = probeSize;
        data["probes_visible"] = probesVisible;
        data["static_mesh_only"] = staticMeshOnly;
        return data;
    }

    kReflectionProbe::kReflectionProbe(kObject *parentNode)
    {
        if (parentNode != nullptr)
            setParent(parentNode);
        setType(kNodeType::NODE_TYPE_REFLECTION_PROBE);
        setGizmoShape(kGizmoShape::GIZMO_SHAPE_SPHERE);
        setGizmoOffsetScale(kVec3(0.5f, 0.5f, 0.5f));
    }

    kReflectionProbe::~kReflectionProbe()
    {
        delete bakedCubemap;
        bakedCubemap = nullptr;
    }

    void kReflectionProbe::setBakedCubemap(kTextureCube *cube, const kString &basePath)
    {
        if (bakedCubemap == cube)
        {
            cubemapBasePath = basePath;
            return;
        }
        delete bakedCubemap;
        bakedCubemap = cube;
        cubemapBasePath = basePath;
    }

    void kReflectionProbe::clearBakedData()
    {
        delete bakedCubemap;
        bakedCubemap = nullptr;
        cubemapBasePath.clear();
    }

    void kReflectionProbe::setInfluenceRadius(float value)
    {
        influenceRadius = std::max(0.0f, value);
    }

    json kReflectionProbe::serialize()
    {
        json data = kObject::serialize();
        data["type"] = "reflection_probe";
        data["baked"] = bakedCubemap != nullptr;
        if (!cubemapBasePath.empty())
            data["cubemap_file"] = cubemapBasePath;
        data["influence_radius"] = influenceRadius;
        data["affect_layer_mask"] = affectLayerMask;
        return data;
    }
}
