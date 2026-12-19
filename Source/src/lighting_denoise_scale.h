#pragma once

// Shared helpers for the lightmap denoisers (used by both the OpenCL host code
// in lighting_opencl.cpp and the legacy CPU path in lighting_baker.cpp).
//
// 1. estimateNoiseSigma: robust per-channel noise estimate that stays accurate
//    when a large part of the lightmap is dark/smooth, while ignoring fireflies.
// 2. downsample/upsample: the indirect filters are tuned for a ~192 texel
//    working grid. Higher-resolution lightmaps are box-downsampled (which also
//    averages Monte Carlo noise), filtered on the coarse grid so the filter
//    support spans a consistent fraction of UV space, and upsampled back with
//    normal/position aware weights (multi-scale idea as in NL-SAR/despeckCL).

#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace lightingdenoise
{
    inline int filterDownsampleFactor(int w, int h, int target = 192)
    {
        const int m = std::max(w, h);
        if (m <= target)
            return 1;
        return (m + target - 1) / target;
    }

    // ------------------------------------------------------------------
    // Noise estimation
    // ------------------------------------------------------------------
    // For every sampled covered texel, compare it with the median of its
    // covered 3x3 neighbourhood (per channel). The median ignores single-pixel
    // fireflies in the neighbourhood, and taking the 85th percentile of the
    // residual magnitudes keeps the estimate driven by the noisy (brighter)
    // regions instead of collapsing to zero on mostly-dark charts.
    // Calibration: P85(|x - median9|) ~= 1.4165 * sigma for Gaussian noise.
    inline void estimateNoiseSigma(const std::vector<glm::vec3> &img,
                                   const std::vector<int> &texelTri,
                                   int w, int h, float sigma[3])
    {
        std::vector<float> residuals[3];
        if (w <= 2 || h <= 2 || img.size() < (size_t)w * h ||
            texelTri.size() < (size_t)w * h)
        {
            sigma[0] = sigma[1] = sigma[2] = 1e-3f;
            return;
        }
        const int sx = std::max(1, w / 192);
        const int sy = std::max(1, h / 192);
        for (int y = 1; y < h - 1; y += sy)
        {
            for (int x = 1; x < w - 1; x += sx)
            {
                const size_t idx = (size_t)y * w + x;
                if (texelTri[idx] < 0)
                    continue;
                float vals[3][9];
                int counts[3] = {0, 0, 0};
                for (int oy = -1; oy <= 1; ++oy)
                {
                    for (int ox = -1; ox <= 1; ++ox)
                    {
                        const size_t ni = (size_t)(y + oy) * w + (x + ox);
                        if (texelTri[ni] < 0)
                            continue;
                        const glm::vec3 &v = img[ni];
                        if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z))
                            continue;
                        vals[0][counts[0]++] = v.x;
                        vals[1][counts[1]++] = v.y;
                        vals[2][counts[2]++] = v.z;
                    }
                }
                const glm::vec3 &center = img[idx];
                if (!std::isfinite(center.x) || !std::isfinite(center.y) ||
                    !std::isfinite(center.z))
                    continue;
                const float c[3] = {center.x, center.y, center.z};
                for (int ch = 0; ch < 3; ++ch)
                {
                    const int n = counts[ch];
                    if (n < 3)
                        continue;
                    for (int i = 1; i < n; ++i)
                    {
                        const float v = vals[ch][i];
                        int j = i - 1;
                        while (j >= 0 && vals[ch][j] > v)
                        {
                            vals[ch][j + 1] = vals[ch][j];
                            --j;
                        }
                        vals[ch][j + 1] = v;
                    }
                    const float med = vals[ch][n / 2];
                    residuals[ch].push_back(std::fabs(c[ch] - med));
                }
            }
        }
        for (int ch = 0; ch < 3; ++ch)
        {
            std::vector<float> &r = residuals[ch];
            if (r.empty())
            {
                sigma[ch] = 1e-3f;
                continue;
            }
            const size_t idx = std::min(r.size() - 1, (size_t)((double)r.size() * 0.85));
            std::nth_element(r.begin(), r.begin() + (std::ptrdiff_t)idx, r.end());
            sigma[ch] = std::max(1e-3f, r[idx] / 1.4165f);
        }
    }

    // ------------------------------------------------------------------
    // Working-resolution pyramid
    // ------------------------------------------------------------------
    struct CoarseGrid
    {
        int width = 0;
        int height = 0;
        int factor = 1;
        std::vector<glm::vec3> values;
        std::vector<int> tri;
        std::vector<glm::vec3> pos;
        std::vector<glm::vec3> normal;
        std::vector<float> worldSize;
    };

    inline void downsample(int w, int h, int factor,
                           const std::vector<glm::vec3> &values,
                           const std::vector<int> &tri,
                           const std::vector<glm::vec3> &pos,
                           const std::vector<glm::vec3> &normal,
                           const std::vector<float> &worldSize,
                           CoarseGrid &out)
    {
        out.width = std::max(1, (w + factor - 1) / factor);
        out.height = std::max(1, (h + factor - 1) / factor);
        out.factor = factor;
        const size_t ccount = (size_t)out.width * out.height;
        out.values.assign(ccount, glm::vec3(0.0f));
        out.tri.assign(ccount, -1);
        out.pos.assign(ccount, glm::vec3(0.0f));
        out.normal.assign(ccount, glm::vec3(0.0f, 0.0f, 1.0f));
        out.worldSize.assign(ccount, 0.0f);

        const size_t count = (size_t)w * h;
        if (values.size() < count || tri.size() < count)
            return;
        const bool hasGeom = pos.size() >= count && normal.size() >= count &&
                             worldSize.size() >= count;

        for (int cy = 0; cy < out.height; ++cy)
        {
            for (int cx = 0; cx < out.width; ++cx)
            {
                const int x0 = cx * factor;
                const int y0 = cy * factor;
                const int x1 = std::min(w, x0 + factor);
                const int y1 = std::min(h, y0 + factor);

                // Representative texel: cell centre when covered, else the
                // first covered texel in the cell.
                int rep = -1;
                const int cxm = std::min(x1 - 1, x0 + factor / 2);
                const int cym = std::min(y1 - 1, y0 + factor / 2);
                if (tri[(size_t)cym * w + cxm] >= 0)
                {
                    rep = cym * w + cxm;
                }
                else
                {
                    for (int y = y0; y < y1 && rep < 0; ++y)
                    {
                        for (int x = x0; x < x1; ++x)
                        {
                            if (tri[(size_t)y * w + x] >= 0)
                            {
                                rep = y * w + x;
                                break;
                            }
                        }
                    }
                }
                if (rep < 0)
                    continue;

                const glm::vec3 repNormal = hasGeom ? normal[rep] : glm::vec3(0.0f, 0.0f, 1.0f);
                const glm::vec3 repPos = hasGeom ? pos[rep] : glm::vec3(0.0f);
                const float repSize = hasGeom ? std::max(worldSize[rep], 1e-5f) : 1.0f;
                const float maxDist = repSize * (float)factor * 2.0f;
                const float maxDist2 = maxDist * maxDist;

                glm::vec3 sum(0.0f);
                glm::vec3 nsum(0.0f);
                float wsum = 0.0f;
                float sizeSum = 0.0f;
                for (int y = y0; y < y1; ++y)
                {
                    for (int x = x0; x < x1; ++x)
                    {
                        const size_t i = (size_t)y * w + x;
                        if (tri[i] < 0)
                            continue;
                        if (hasGeom)
                        {
                            if (glm::dot(normal[i], repNormal) < 0.5f)
                                continue;
                            const glm::vec3 dp = pos[i] - repPos;
                            if (glm::dot(dp, dp) > maxDist2)
                                continue;
                        }
                        sum += values[i];
                        nsum += hasGeom ? normal[i] : glm::vec3(0.0f, 0.0f, 1.0f);
                        sizeSum += hasGeom ? worldSize[i] : 0.0f;
                        wsum += 1.0f;
                    }
                }
                if (wsum <= 0.0f)
                    continue;

                const size_t ci = (size_t)cy * out.width + cx;
                out.values[ci] = sum / wsum;
                out.tri[ci] = 0;
                if (hasGeom)
                {
                    out.pos[ci] = repPos;
                    const float nl = glm::length(nsum);
                    out.normal[ci] = (nl > 1e-8f) ? (nsum / nl) : repNormal;
                    out.worldSize[ci] = (sizeSum / wsum) * (float)factor;
                }
            }
        }
    }

    inline void upsample(int w, int h, int factor, const CoarseGrid &coarse,
                         const std::vector<int> &tri,
                         const std::vector<glm::vec3> &pos,
                         const std::vector<glm::vec3> &normal,
                         const std::vector<float> &worldSize,
                         std::vector<glm::vec3> &dst)
    {
        const size_t count = (size_t)w * h;
        if (dst.size() < count || tri.size() < count || coarse.tri.empty())
            return;
        const bool hasGeom = pos.size() >= count && normal.size() >= count &&
                             worldSize.size() >= count;
        const int cw = coarse.width;
        const int ch = coarse.height;

        for (int y = 0; y < h; ++y)
        {
            for (int x = 0; x < w; ++x)
            {
                const size_t i = (size_t)y * w + x;
                if (tri[i] < 0)
                    continue;

                // Map the fine texel centre to continuous coarse coordinates.
                const float fx = ((float)x + 0.5f) / (float)factor - 0.5f;
                const float fy = ((float)y + 0.5f) / (float)factor - 0.5f;
                const int cx0 = (int)std::floor(fx);
                const int cy0 = (int)std::floor(fy);
                const float tx = fx - (float)cx0;
                const float ty = fy - (float)cy0;

                const glm::vec3 fn = hasGeom ? normal[i] : glm::vec3(0.0f, 0.0f, 1.0f);
                const glm::vec3 fp = hasGeom ? pos[i] : glm::vec3(0.0f);
                const float fsize = hasGeom ? std::max(worldSize[i], 1e-5f) : 1.0f;
                const float maxDist = fsize * (float)factor * 2.0f;
                const float maxDist2 = maxDist * maxDist;

                glm::vec3 acc(0.0f);
                float wsum = 0.0f;
                for (int oy = 0; oy <= 1; ++oy)
                {
                    const int cy = cy0 + oy;
                    if (cy < 0 || cy >= ch)
                        continue;
                    const float wy = (oy == 0) ? (1.0f - ty) : ty;
                    for (int ox = 0; ox <= 1; ++ox)
                    {
                        const int cx = cx0 + ox;
                        if (cx < 0 || cx >= cw)
                            continue;
                        const size_t ci = (size_t)cy * cw + cx;
                        if (coarse.tri[ci] < 0)
                            continue;
                        const float wx = (ox == 0) ? (1.0f - tx) : tx;
                        float weight = wx * wy;
                        if (hasGeom)
                        {
                            if (glm::dot(coarse.normal[ci], fn) < 0.5f)
                                continue;
                            const glm::vec3 dp = coarse.pos[ci] - fp;
                            if (glm::dot(dp, dp) > maxDist2)
                                continue;
                        }
                        acc += coarse.values[ci] * weight;
                        wsum += weight;
                    }
                }
                if (wsum > 1e-6f)
                    dst[i] = acc / wsum;
            }
        }
    }
}
