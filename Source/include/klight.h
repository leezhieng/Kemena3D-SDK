/**
 * @file klight.h
 * @brief Light source scene-graph node (point, directional, spotlight).
 */

#ifndef KLIGHT_H
#define KLIGHT_H

#include "kexport.h"

#include "kobject.h"

namespace kemena
{
    /**
     * @brief Scene-graph node that emits light.
     *
     * Supports three light types controlled by setLightType():
     * - @c LIGHT_TYPE_POINT      — omnidirectional, attenuated by distance.
     * - @c LIGHT_TYPE_SUN        — parallel rays (directional), no attenuation.
     * - @c LIGHT_TYPE_SPOTLIGHT  — cone-shaped, inner/outer cut-off angles.
     *
     * Phong colour components (diffuse, specular) apply to all types.
     * Attenuation coefficients apply to point and spot lights only.
     * Ambient lighting is handled at the scene level via kScene::setAmbientLightColor().
     */
    class KEMENA3D_API kLight : public kObject
    {
    public:
        /**
         * @brief Constructs a light node and optionally attaches it to a parent.
         * @param parentNode Parent scene-graph node, or nullptr.
         */
        kLight(kObject *parentNode = nullptr);

        /**
         * @brief Returns the diffuse colour component.
         * @return RGB diffuse colour (0..1 per channel).
         */
        kVec3 getDiffuseColor();

        /**
         * @brief Sets the diffuse colour component.
         * @param newColor RGB diffuse colour.
         */
        void setDiffuseColor(kVec3 newColor);

        /**
         * @brief Returns the specular colour component.
         * @return RGB specular colour (0..1 per channel).
         */
        kVec3 getSpecularColor();

        /**
         * @brief Sets the specular colour component.
         * @param newColor RGB specular colour.
         */
        void setSpecularColor(kVec3 newColor);

        /**
         * @brief Returns the light power (intensity multiplier).
         * @return Power value (default 1.0, matching lights created in the editor).
         */
        float getPower();

        /**
         * @brief Sets the light power (intensity multiplier).
         * @param newValue New power value.
         */
        void setPower(float newValue);

        /**
         * @brief Returns the constant attenuation term.
         * @return Constant term used in the attenuation formula.
         */
        float getConstant();

        /**
         * @brief Returns the linear attenuation term.
         * @return Linear term used in the attenuation formula.
         */
        float getLinear();

        /**
         * @brief Returns the quadratic attenuation term.
         * @return Quadratic term used in the attenuation formula.
         */
        float getQuadratic();

        /**
         * @brief Sets the constant attenuation term.
         * @param newValue New constant attenuation value.
         */
        void setConstant(float newValue);

        /**
         * @brief Sets the linear attenuation term.
         * @param newValue New linear attenuation value.
         */
        void setLinear(float newValue);

        /**
         * @brief Sets the quadratic attenuation term.
         * @param newValue New quadratic attenuation value.
         */
        void setQuadratic(float newValue);

        /**
         * @brief Returns the light direction (sun and spotlight only).
         * @return Normalised direction vector in world space.
         */
        kVec3 getDirection();

        /**
         * @brief Sets the light direction (sun and spotlight only).
         * @param newValue Normalised direction vector in world space.
         */
        void setDirection(kVec3 newValue);

        /**
         * @brief Returns the inner cut-off cosine (spotlight only).
         * @return cos(inner half-angle).
         */
        float getCutOff();

        /**
         * @brief Sets the inner cut-off angle (spotlight only).
         * @param newValue cos(inner half-angle).
         */
        void setCutOff(float newValue);

        /**
         * @brief Returns the spotlight maximum distance (spotlight only).
         * @return Range in world units (0 = unlimited).
         */
        float getDistance();

        /**
         * @brief Sets the spotlight maximum distance (spotlight only).
         * @param newValue Range in world units (0 = unlimited).
         */
        void setDistance(float newValue);

        /**
         * @brief Returns the outer cut-off cosine (spotlight only).
         * @return cos(outer half-angle).
         */
        float getOuterCutOff();

        /**
         * @brief Sets the outer cut-off angle (spotlight only).
         * @param newValue cos(outer half-angle).
         */
        void setOuterCutOff(float newValue);

        /**
         * @brief Returns the light type.
         * @return One of the kLightType enum values.
         */
        kLightType getLightType();

        /**
         * @brief Sets the light type.
         * @param newType New light type.
         */
        void setLightType(kLightType newType);

        // ------------------------------------------------------------------
        // Projected light texture ("cookie" / gobo)
        // ------------------------------------------------------------------
        // Every light type can project an optional texture:
        //   - sun / spot: projected from the light's position along its
        //     forward (-Y local) axis using the light's local X/Z as U/V axes.
        //   - point: equirectangular projection around the light.
        // The texture can mask the light (luminance = fake shadow) or tint it
        // (RGB = coloured light). ScrollSpeed/Direction move the UVs over time.

        /** @brief Returns the current light cookie texture (may be nullptr). */
        kTexture2D *getLightTexture();

        /** @brief Sets the light cookie texture (not owned by the light). */
        void setLightTexture(kTexture2D *newTexture);

        /** @brief Returns the asset UUID of the light cookie texture. */
        kString getLightTextureUuid();

        /** @brief Sets the asset UUID of the light cookie texture. */
        void setLightTextureUuid(const kString &newUuid);

        /** @brief UV tiling multiplier for the cookie (default 1.0). */
        float getLightTextureScale();
        void setLightTextureScale(float newValue);

        /** @brief UV scroll speed in tiles per second (default 0 = static). */
        float getLightTextureScrollSpeed();
        void setLightTextureScrollSpeed(float newValue);

        /** @brief UV scroll direction (normalised by the renderer). */
        kVec2 getLightTextureScrollDirection();
        void setLightTextureScrollDirection(kVec2 newDirection);

        /** @brief true = multiply light colour by texture RGB; false = luminance mask. */
        bool getLightTextureColored();
        void setLightTextureColored(bool newValue);

        // ------------------------------------------------------------------
        // Local drop shadows (spot / point lights; sun uses the CSM path)
        // ------------------------------------------------------------------

        /** @brief Whether this light casts real-time drop shadows (default true). */
        bool getCastShadows();
        void setCastShadows(bool newValue);

        /**
         * @brief Maximum shadow-casting distance in world units.
         *
         * 0 = automatic (spot: the spotlight distance if set, otherwise 50;
         * point: 50). Only the first active shadow-casting spot and point light
         * are rendered per frame.
         */
        float getShadowDistance();
        void setShadowDistance(float newValue);

        /**
         * @brief Serialises this light node to JSON.
         *
         * Overrides kObject::serialize() to include the light-specific
         * properties (type, colours, power, attenuation, direction and
         * spotlight cut-off angles) in addition to the base node data.
         * @return JSON object describing the light.
         */
        json serialize() override;

    protected:
    private:
        kVec3 diffuseColor  = kVec3(1.0f, 1.0f, 1.0f); ///< Diffuse colour.
        kVec3 specularColor = kVec3(1.0f, 1.0f, 1.0f); ///< Specular colour.

        float power = 1.0f; ///< Intensity multiplier.

        // Point light attenuation
        float constant  = 1.0f; ///< Constant attenuation coefficient.
        float linear    = 0.7f; ///< Linear attenuation coefficient.
        float quadratic = 1.8f; ///< Quadratic attenuation coefficient.

        // Sun / directional
        kVec3 direction = kVec3(1.0f, 1.0f, 1.0f); ///< Light direction (normalised).

        // Spotlight cone
        float cutOff      = glm::cos(glm::radians(15.0f)); ///< Inner cone cosine.
        float outerCutOff = glm::cos(glm::radians(20.0f)); ///< Outer cone cosine.
        float distance    = 0.0f; ///< Maximum spotlight reach (0 = unlimited).

        kLightType lightType = kLightType::LIGHT_TYPE_POINT; ///< Active light type.

        // Projected light cookie (textured lighting)
        kTexture2D *lightTexture = nullptr;        ///< Texture bound by the editor.
        kString     lightTextureUuid;              ///< Asset UUID serialised with the light.
        float       lightTextureScale = 1.0f;      ///< UV tiling multiplier.
        float       lightTextureScrollSpeed = 0.0f; ///< Tiles per second.
        kVec2       lightTextureScrollDirection = kVec2(1.0f, 0.0f); ///< UV scroll axis.
        bool        lightTextureColored = false;   ///< Tint light with texture RGB.

        bool        castShadows = true;            ///< Cast real-time drop shadows.
        float       shadowDistance = 0.0f;         ///< Shadow far plane (0 = auto).
    };
}

#endif // KLIGHT_H
