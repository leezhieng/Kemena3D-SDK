#include "kmaterial.h"

namespace kemena
{
    kMaterial::kMaterial()
    {
    }

    kMaterial::~kMaterial()
    {
    }

    void kMaterial::setShader(kShader *newShader)
    {
        shader = newShader;
    }

    kShader *kMaterial::getShader()
    {
        return shader;
    }

    void kMaterial::addTexture(kTexture *texture)
    {
        textures.push_back(texture);
    }

    std::vector<kTexture *> kMaterial::getTextures()
    {
        return textures;
    }

    kTexture *kMaterial::getTexture(int index)
    {
        return textures.at(index);
    }

    void kMaterial::setTransparent(kTransparentType type)
    {
        transparent = type;
    }

    kTransparentType kMaterial::getTransparent()
    {
        return transparent;
    }

    void kMaterial::setUvTiling(kVec2 newTiling)
    {
        uvTiling = newTiling;
    }

    kVec2 kMaterial::getUvTiling()
    {
        return uvTiling;
    }

    void kMaterial::setAmbientColor(kVec3 color)
    {
        ambientColor = color;
    }

    void kMaterial::setDiffuseColor(kVec3 color)
    {
        diffuseColor = color;
    }

    void kMaterial::setSpecularColor(kVec3 color)
    {
        specularColor = color;
    }

    void kMaterial::setEmissiveColor(kVec3 color)
    {
        emissiveColor = color;
    }

    void kMaterial::setShininess(float value)
    {
        shininess = value;
    }

    void kMaterial::setMetallic(float value)
    {
        metallic = value;
    }

    void kMaterial::setRoughness(float value)
    {
        roughness = value;
    }

    kVec3 kMaterial::getAmbientColor()
    {
        return ambientColor;
    }

    kVec3 kMaterial::getDiffuseColor()
    {
        return diffuseColor;
    }

    kVec3 kMaterial::getSpecularColor()
    {
        return specularColor;
    }

    kVec3 kMaterial::getEmissiveColor()
    {
        return emissiveColor;
    }

    float kMaterial::getShininess()
    {
        return shininess;
    }

    float kMaterial::getMetallic()
    {
        return metallic;
    }

    float kMaterial::getRoughness()
    {
        return roughness;
    }

    void kMaterial::setSingleSided(bool newSingleSided, bool newCullBack)
    {
        isSingleSided = newSingleSided;
        isCullBack = newCullBack;
    }

    bool kMaterial::getSingleSided()
    {
        return isSingleSided;
    }

    bool kMaterial::getCullBack()
    {
        return isCullBack;
    }
}
