#pragma once

// Internal SDK helper that runs the screen-space SSGI / SSR effect passes on
// OpenCL. The renderer reads back the full-resolution scene colour and depth
// buffers, hands them to this module together with the projection matrices,
// and uploads the returned effect buffers into the GI/SSR targets.
//
// When OpenCL is unavailable (or the kernel fails to build) every entry point
// returns false and the renderer keeps using the GLSL screen-space passes.

#include <vector>

namespace kemena
{
    /** @brief Parameters for one OpenCL SSGI invocation. */
    struct kScreenFxSsgiParams
    {
        int   outWidth = 0;      ///< GI target width (effect resolution).
        int   outHeight = 0;     ///< GI target height.
        float radius = 2.0f;     ///< Gather radius in view-space units.
        float intensity = 1.0f;  ///< Final multiplier.
        int   rays = 24;         ///< Hemisphere rays per pixel.
        int   steps = 8;         ///< March steps per ray.
        int   blurRadius = 0;    ///< Box-blur radius in target texels (0..3).
    };

    /** @brief Parameters for one OpenCL SSR invocation. */
    struct kScreenFxSsrParams
    {
        int   outWidth = 0;        ///< SSR target width (effect resolution).
        int   outHeight = 0;       ///< SSR target height.
        float maxDistance = 25.0f; ///< View-space ray length.
        int   steps = 32;          ///< March steps.
        float intensity = 0.15f;   ///< Fresnel blend scale.
        float thickness = 1.5f;    ///< Max depth delta accepted as a hit.
        int   blurRadius = 0;      ///< Bilateral blur radius in target texels (0..3).
    };

    /** @brief Process-wide OpenCL screen-space effect runner. */
    class kScreenFxOpenCL
    {
    public:
        /** @brief Returns the singleton instance. */
        static kScreenFxOpenCL &instance();

        /**
         * @brief Returns true when an OpenCL device/program is usable.
         *
         * The first call builds the kernels; the result is cached so later
         * calls are a cheap flag read.
         */
        bool available();

        /**
         * @brief Runs the SSGI pass.
         *
         * @param srcColor Full-resolution scene colour (width*height*4 floats).
         * @param srcDepth Full-resolution scene depth (width*height floats).
         * @param proj     Projection matrix, 16 floats column-major.
         * @param invProj  Inverse projection matrix, 16 floats column-major.
         * @param outRGBA  Receives outWidth*outHeight*4 floats (bottom-up rows,
         *                 matching GL texture layout).
         * @return true when @p outRGBA was filled.
         */
        bool runSSGI(const float *srcColor, const float *srcDepth,
                     int srcWidth, int srcHeight,
                     const float *proj, const float *invProj,
                     const kScreenFxSsgiParams &params,
                     std::vector<float> &outRGBA);

        /**
         * @brief Runs the SSR pass (premultiplied colour, blend weight in alpha).
         */
        bool runSSR(const float *srcColor, const float *srcDepth,
                    int srcWidth, int srcHeight,
                    const float *proj, const float *invProj,
                    const kScreenFxSsrParams &params,
                    std::vector<float> &outRGBA);

        /** @brief Releases OpenCL resources (optional; process exit cleans up). */
        void shutdown();

    private:
        kScreenFxOpenCL();
        ~kScreenFxOpenCL();
        kScreenFxOpenCL(const kScreenFxOpenCL &) = delete;
        kScreenFxOpenCL &operator=(const kScreenFxOpenCL &) = delete;

        struct Impl;
        Impl *impl = nullptr;
    };
}
