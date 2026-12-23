#include "klight.h"

namespace kemena
{
    kLight::kLight(kObject *parentNode)
    {
        if (parentNode != nullptr)
            setParent(parentNode);
        setType(kNodeType::NODE_TYPE_LIGHT);
    }

    kVec3 kLight::getDiffuseColor()
    {
        return diffuseColor;
    }

    void kLight::setDiffuseColor(kVec3 newColor)
    {
        diffuseColor = newColor;
    }

    kVec3 kLight::getSpecularColor()
    {
        return specularColor;
    }

    void kLight::setSpecularColor(kVec3 newColor)
    {
        specularColor = newColor;
    }

    float kLight::getPower()
    {
        return power;
    }

    void kLight::setPower(float newValue)
    {
        power = newValue;
    }

    float kLight::getConstant()
    {
        return constant;
    }

    float kLight::getLinear()
    {
        return linear;
    }

    float kLight::getQuadratic()
    {
        return quadratic;
    }

    void kLight::setConstant(float newValue)
    {
        constant = newValue;
    }

    void kLight::setLinear(float newValue)
    {
        linear = newValue;
    }

    void kLight::setQuadratic(float newValue)
    {
        quadratic = newValue;
    }

    kVec3 kLight::getDirection()
    {
        return direction;
    }

    void kLight::setDirection(kVec3 newValue)
    {
        direction = newValue;
    }

    float kLight::getCutOff()
    {
        return cutOff;
    }

    void kLight::setCutOff(float newValue)
    {
        cutOff = newValue;
    }

    float kLight::getDistance()
    {
        return distance;
    }

    void kLight::setDistance(float newValue)
    {
        distance = newValue;
    }

    float kLight::getOuterCutOff()
    {
        return outerCutOff;
    }

    void kLight::setOuterCutOff(float newValue)
    {
        outerCutOff = newValue;
    }

    kLightType kLight::getLightType()
    {
        return lightType;
    }

    void kLight::setLightType(kLightType newType)
    {
        lightType = newType;
    }

    kTexture2D *kLight::getLightTexture()
    {
        return lightTexture;
    }

    void kLight::setLightTexture(kTexture2D *newTexture)
    {
        lightTexture = newTexture;
    }

    kString kLight::getLightTextureUuid()
    {
        return lightTextureUuid;
    }

    void kLight::setLightTextureUuid(const kString &newUuid)
    {
        lightTextureUuid = newUuid;
    }

    float kLight::getLightTextureScale()
    {
        return lightTextureScale;
    }

    void kLight::setLightTextureScale(float newValue)
    {
        lightTextureScale = newValue;
    }

    float kLight::getLightTextureScrollSpeed()
    {
        return lightTextureScrollSpeed;
    }

    void kLight::setLightTextureScrollSpeed(float newValue)
    {
        lightTextureScrollSpeed = newValue;
    }

    kVec2 kLight::getLightTextureScrollDirection()
    {
        return lightTextureScrollDirection;
    }

    void kLight::setLightTextureScrollDirection(kVec2 newDirection)
    {
        lightTextureScrollDirection = newDirection;
    }

    bool kLight::getLightTextureColored()
    {
        return lightTextureColored;
    }

    void kLight::setLightTextureColored(bool newValue)
    {
        lightTextureColored = newValue;
    }

    bool kLight::getCastShadows()
    {
        return castShadows;
    }

    void kLight::setCastShadows(bool newValue)
    {
        castShadows = newValue;
    }

    float kLight::getShadowDistance()
    {
        return shadowDistance;
    }

    void kLight::setShadowDistance(float newValue)
    {
        shadowDistance = newValue;
    }

    json kLight::serialize()
    {
        json data = kObject::serialize();
        data["type"] = "light";

        std::string ltStr = "sun";
        if (lightType == kLightType::LIGHT_TYPE_POINT) ltStr = "point";
        else if (lightType == kLightType::LIGHT_TYPE_SPOT) ltStr = "spot";
        data["light_type"] = ltStr;

        data["diffuse"]  = {{"r", diffuseColor.r},  {"g", diffuseColor.g},  {"b", diffuseColor.b}};
        data["specular"] = {{"r", specularColor.r}, {"g", specularColor.g}, {"b", specularColor.b}};
        data["power"]    = power;
        data["constant"] = constant;
        data["linear"]   = linear;
        data["quadratic"]= quadratic;
        data["direction"]= {{"x", direction.x}, {"y", direction.y}, {"z", direction.z}};
        data["cut_off"]       = cutOff;
        data["outer_cut_off"] = outerCutOff;
        data["distance"]      = distance;

        data["light_texture"]                  = lightTextureUuid;
        data["light_texture_scale"]            = lightTextureScale;
        data["light_texture_scroll_speed"]     = lightTextureScrollSpeed;
        data["light_texture_scroll_direction"] = {
            {"x", lightTextureScrollDirection.x},
            {"y", lightTextureScrollDirection.y}};
        data["light_texture_colored"]          = lightTextureColored;
        data["cast_shadows"]                   = castShadows;
        data["shadow_distance"]                = shadowDistance;

        return data;
    }
}
