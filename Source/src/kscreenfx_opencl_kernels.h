#pragma once

// Embedded OpenCL C source for the screen-space effects. The literal is split
// into chunks below 16 KB to stay under MSVC's per-literal size limit; the
// chunks are concatenated at compile time.

namespace screenfxcl
{
    static const char *kScreenFxOpenClSource =
R"SFXK(
// ---------------------------------------------------------------------------
// View-space helpers. Matrices are passed as float16 in GL column-major order
// (column 0 in s0..s3) and depth is the normalized [0,1] window depth.
// ---------------------------------------------------------------------------
static inline float sfx_frac(float x)
{
    return x - floor(x);
}

static inline float3 sfx_reflect(float3 i, float3 n)
{
    return i - 2.0f * dot(n, i) * n;
}

static inline float4 sfx_mul_mat4_vec4(float16 m, float4 v)
{
    return (float4)(
        m.s0 * v.x + m.s4 * v.y + m.s8  * v.z + m.sC * v.w,
        m.s1 * v.x + m.s5 * v.y + m.s9  * v.z + m.sD * v.w,
        m.s2 * v.x + m.s6 * v.y + m.sA  * v.z + m.sE * v.w,
        m.s3 * v.x + m.s7 * v.y + m.sB  * v.z + m.sF * v.w);
}

static inline float3 sfx_view_pos(float16 invProj, float u, float v, float depth)
{
    float4 clip = (float4)(u * 2.0f - 1.0f, v * 2.0f - 1.0f,
                           depth * 2.0f - 1.0f, 1.0f);
    float4 vp = sfx_mul_mat4_vec4(invProj, clip);
    float w = vp.w;
    if (fabs(w) < 1e-6f)
        w = 1e-6f;
    return (float3)(vp.x / w, vp.y / w, vp.z / w);
}

static inline float4 sfx_sample_rgba(__global const float4 *img, int w, int h,
                                     float u, float v)
{
    float fx = u * (float)w - 0.5f;
    float fy = v * (float)h - 0.5f;
    float flx = floor(fx);
    float fly = floor(fy);
    int x0 = (int)flx;
    int y0 = (int)fly;
    float tx = fx - flx;
    float ty = fy - fly;
    int x1 = x0 + 1;
    int y1 = y0 + 1;
    x0 = clamp(x0, 0, w - 1);
    x1 = clamp(x1, 0, w - 1);
    y0 = clamp(y0, 0, h - 1);
    y1 = clamp(y1, 0, h - 1);
    float4 c00 = img[y0 * w + x0];
    float4 c10 = img[y0 * w + x1];
    float4 c01 = img[y1 * w + x0];
    float4 c11 = img[y1 * w + x1];
    float4 top = c00 + (c10 - c00) * tx;
    float4 bot = c01 + (c11 - c01) * tx;
    return top + (bot - top) * ty;
}

static inline float sfx_sample_depth(__global const float *depth, int w, int h,
                                     float u, float v)
{
    float fx = u * (float)w - 0.5f;
    float fy = v * (float)h - 0.5f;
    float flx = floor(fx);
    float fly = floor(fy);
    int x0 = (int)flx;
    int y0 = (int)fly;
    float tx = fx - flx;
    float ty = fy - fly;
    int x1 = x0 + 1;
    int y1 = y0 + 1;
    x0 = clamp(x0, 0, w - 1);
    x1 = clamp(x1, 0, w - 1);
    y0 = clamp(y0, 0, h - 1);
    y1 = clamp(y1, 0, h - 1);
    float d00 = depth[y0 * w + x0];
    float d10 = depth[y0 * w + x1];
    float d01 = depth[y1 * w + x0];
    float d11 = depth[y1 * w + x1];
    float top = d00 + (d10 - d00) * tx;
    float bot = d01 + (d11 - d01) * tx;
    return top + (bot - top) * ty;
}

static inline float3 sfx_view_normal(__global const float *depth, int srcW, int srcH,
                                     float16 invProj, float u, float v,
                                     float3 p, int outW, int outH)
{
    float ux = fmin(u + 1.0f / (float)outW, 1.0f);
    float vy = fmin(v + 1.0f / (float)outH, 1.0f);
    float dxDepth = sfx_sample_depth(depth, srcW, srcH, ux, v);
    float dyDepth = sfx_sample_depth(depth, srcW, srcH, u, vy);
    float3 px = (dxDepth >= 1.0f) ? p : sfx_view_pos(invProj, ux, v, dxDepth);
    float3 py = (dyDepth >= 1.0f) ? p : sfx_view_pos(invProj, u, vy, dyDepth);
    float3 n = cross(px - p, py - p);
    float len = length(n);
    if (len < 1e-9f)
        n = (float3)(0.0f, 0.0f, 1.0f);
    else
        n = n / len;

    float pl = length(p);
    float3 viewDir = (pl > 1e-6f) ? p / pl : (float3)(0.0f, 0.0f, -1.0f);
    if (dot(n, -viewDir) < 0.0f)
        n = -n;
    return n;
}
)SFXK"
R"SFXK(
// ---------------------------------------------------------------------------
// SSGI: cosine-weighted hemisphere rays marched through the depth buffer,
// gathering the radiance of first hits. Compared to the GLSL version the rays
// are rotated per pixel (decorrelating banding) and each hit is refined by
// bisection so the colour lookup lands on the actual surface crossing.
// ---------------------------------------------------------------------------
__kernel void ssgi_main(
    __global const float4 *color,
    __global const float *depth,
    __global float4 *out,
    int srcW, int srcH,
    int outW, int outH,
    float16 proj, float16 invProj,
    float radius, float intensity,
    int rays, int steps)
{
    int x = (int)get_global_id(0);
    int y = (int)get_global_id(1);
    if (x >= outW || y >= outH)
        return;

    float u = ((float)x + 0.5f) / (float)outW;
    float v = ((float)y + 0.5f) / (float)outH;
    float centerDepth = sfx_sample_depth(depth, srcW, srcH, u, v);
    if (centerDepth >= 1.0f)
    {
        out[y * outW + x] = (float4)(0.0f, 0.0f, 0.0f, 1.0f);
        return;
    }

    float3 p = sfx_view_pos(invProj, u, v, centerDepth);
    float3 n = sfx_view_normal(depth, srcW, srcH, invProj, u, v, p, outW, outH);

    float3 up = fabs(n.y) < 0.99f ? (float3)(0.0f, 1.0f, 0.0f)
                                  : (float3)(1.0f, 0.0f, 0.0f);
    float3 tangent = normalize(cross(up, n));
    float3 bitangent = cross(n, tangent);

    // Interleaved gradient noise rotates the hemisphere pattern per pixel.
    float ign = sfx_frac(52.9829189f * sfx_frac(0.06711056f * ((float)x + 0.5f) +
                                                0.00583715f * ((float)y + 0.5f)));
    float angleOffset = ign * 6.2831853f;

    int rayCount = max(rays, 1);
    int stepCount = max(steps, 1);
    float stepLen = radius / (float)stepCount;
    float bias = fmax(radius * 0.02f, 0.02f);
    float hitEps = fmax(stepLen * 3.0f, 0.15f);

    float3 indirect = (float3)(0.0f, 0.0f, 0.0f);
    float hits = 0.0f;

    for (int r = 0; r < rayCount; ++r)
    {
        float fr = ((float)r + 0.5f) / (float)rayCount;
        float angle = fr * 6.2831853f + angleOffset;
        float sinTheta = sqrt(fr);
        float cosTheta = sqrt(fmax(1.0f - fr, 0.0f));
        float3 dir = normalize(tangent * (cos(angle) * sinTheta) +
                               bitangent * (sin(angle) * sinTheta) +
                               n * cosTheta);

        float3 rayPos = p + n * bias;
        float tHit = 0.0f;
        float2 uvHit = (float2)(u, v);
        int hit = 0;

        for (int s = 1; s <= stepCount; ++s)
        {
            float3 prevPos = rayPos;
            rayPos += dir * stepLen;
            float4 clip = sfx_mul_mat4_vec4(proj, (float4)(rayPos, 1.0f));
            if (clip.w <= 0.0f)
                break;
            float2 suv = (float2)(clip.x / clip.w * 0.5f + 0.5f,
                                  clip.y / clip.w * 0.5f + 0.5f);
            if (suv.x < 0.0f || suv.x > 1.0f || suv.y < 0.0f || suv.y > 1.0f)
                break;
            float sd = sfx_sample_depth(depth, srcW, srcH, suv.x, suv.y);
            if (sd >= 1.0f)
                continue;
            float3 sp = sfx_view_pos(invProj, suv.x, suv.y, sd);
            float delta = sp.z - rayPos.z;
            if (delta > 0.0f && delta < hitEps)
            {
                float3 lo = prevPos;
                float3 hi = rayPos;
                float2 fineUV = suv;
                for (int j = 0; j < 4; ++j)
                {
                    float3 mid = (lo + hi) * 0.5f;
                    float4 c = sfx_mul_mat4_vec4(proj, (float4)(mid, 1.0f));
                    if (c.w <= 0.0f)
                        break;
                    float2 muv = (float2)(c.x / c.w * 0.5f + 0.5f,
                                          c.y / c.w * 0.5f + 0.5f);
                    if (muv.x < 0.0f || muv.x > 1.0f || muv.y < 0.0f || muv.y > 1.0f)
                        break;
                    float md = sfx_sample_depth(depth, srcW, srcH, muv.x, muv.y);
                    if (md >= 1.0f)
                    {
                        lo = mid;
                        continue;
                    }
                    float3 mp = sfx_view_pos(invProj, muv.x, muv.y, md);
                    if (mp.z - mid.z > 0.0f)
                    {
                        hi = mid;
                        fineUV = muv;
                    }
                    else
                    {
                        lo = mid;
                    }
                }
                tHit = (float)s / (float)stepCount;
                uvHit = fineUV;
                hit = 1;
                break;
            }
        }

        if (hit != 0)
        {
            float falloff = 1.0f - tHit * tHit;
            float3 c = sfx_sample_rgba(color, srcW, srcH, uvHit.x, uvHit.y).xyz;
            c = min(c, (float3)(1.0f, 1.0f, 1.0f));
            indirect += c * falloff;
            hits += 1.0f;
        }
    }

    float3 gi = indirect / fmax(hits, 1.0f) * intensity;
    out[y * outW + x] = (float4)(gi.x, gi.y, gi.z, 1.0f);
}
)SFXK"
R"SFXK(
// ---------------------------------------------------------------------------
// SSR: reflect the view ray and march it against the depth buffer, refining
// the crossing with 8 bisection steps and sampling the colour at the
// converged hit UV. Output is premultiplied colour + blend weight in alpha.
// ---------------------------------------------------------------------------
__kernel void ssr_main(
    __global const float4 *color,
    __global const float *depth,
    __global float4 *out,
    int srcW, int srcH,
    int outW, int outH,
    float16 proj, float16 invProj,
    float maxDistance, int steps,
    float intensity, float thickness)
{
    int x = (int)get_global_id(0);
    int y = (int)get_global_id(1);
    if (x >= outW || y >= outH)
        return;

    float u = ((float)x + 0.5f) / (float)outW;
    float v = ((float)y + 0.5f) / (float)outH;
    float centerDepth = sfx_sample_depth(depth, srcW, srcH, u, v);
    if (centerDepth >= 1.0f)
    {
        out[y * outW + x] = (float4)(0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }

    float3 p = sfx_view_pos(invProj, u, v, centerDepth);
    float3 n = sfx_view_normal(depth, srcW, srcH, invProj, u, v, p, outW, outH);

    float pl = length(p);
    float3 viewDir = (pl > 1e-6f) ? p / pl : (float3)(0.0f, 0.0f, -1.0f);
    float3 reflectDir = normalize(sfx_reflect(viewDir, n));

    int stepCount = max(steps, 1);
    float stepSize = maxDistance / (float)stepCount;
    float3 rayPos = p + n * 0.08f;
    float3 hitColor = (float3)(0.0f, 0.0f, 0.0f);
    float hitWeight = 0.0f;
    float maxThick = fmax(thickness, 0.02f);

    for (int i = 0; i < stepCount; ++i)
    {
        float3 prevPos = rayPos;
        rayPos += reflectDir * stepSize;
        float4 clip = sfx_mul_mat4_vec4(proj, (float4)(rayPos, 1.0f));
        if (clip.w <= 0.0f)
            break;
        float2 suv = (float2)(clip.x / clip.w * 0.5f + 0.5f,
                              clip.y / clip.w * 0.5f + 0.5f);
        if (suv.x < 0.0f || suv.x > 1.0f || suv.y < 0.0f || suv.y > 1.0f)
            break;
        float sd = sfx_sample_depth(depth, srcW, srcH, suv.x, suv.y);
        if (sd >= 1.0f)
            continue;
        float3 sp = sfx_view_pos(invProj, suv.x, suv.y, sd);
        float delta = sp.z - rayPos.z;
        if (delta > 0.0f && delta < maxThick)
        {
            float3 lo = prevPos;
            float3 hi = rayPos;
            float2 hitUV = suv;
            for (int j = 0; j < 8; ++j)
            {
                float3 mid = (lo + hi) * 0.5f;
                float4 c = sfx_mul_mat4_vec4(proj, (float4)(mid, 1.0f));
                if (c.w <= 0.0f)
                    break;
                float2 muv = (float2)(c.x / c.w * 0.5f + 0.5f,
                                      c.y / c.w * 0.5f + 0.5f);
                if (muv.x < 0.0f || muv.x > 1.0f || muv.y < 0.0f || muv.y > 1.0f)
                    break;
                float md = sfx_sample_depth(depth, srcW, srcH, muv.x, muv.y);
                if (md >= 1.0f)
                {
                    lo = mid;
                    continue;
                }
                float3 mp = sfx_view_pos(invProj, muv.x, muv.y, md);
                if (mp.z - mid.z > 0.0f)
                {
                    hi = mid;
                    hitUV = muv;
                }
                else
                {
                    lo = mid;
                }
            }
            hitColor = sfx_sample_rgba(color, srcW, srcH, hitUV.x, hitUV.y).xyz;
            hitWeight = 1.0f - (float)i / (float)stepCount;
            break;
        }
    }

    float3 reflection = hitColor * hitWeight;
    float facing = clamp(dot(n, -viewDir), 0.0f, 1.0f);
    float fresnel = pow(1.0f - facing, 4.0f);
    float blend = clamp(fresnel * intensity, 0.0f, intensity * 0.5f);
    out[y * outW + x] = (float4)(reflection.x * blend, reflection.y * blend,
                                 reflection.z * blend, blend);
}
)SFXK"
R"SFXK(
// ---------------------------------------------------------------------------
// Post-blur for the effect buffers. bilateral == 0 matches the box blur used
// for SSGI; bilateral != 0 reproduces the depth-aware bilateral filter used
// for SSR. Runs at the effect buffer resolution and clamps UVs like the
// GLSL sampleBlurred / sampleBlurredBilateral helpers.
// ---------------------------------------------------------------------------
__kernel void fx_blur_main(
    __global const float4 *inTex,
    __global const float *depth,
    __global float4 *outTex,
    int w, int h,
    int srcW, int srcH,
    float16 invProj,
    int radius, int bilateral)
{
    int x = (int)get_global_id(0);
    int y = (int)get_global_id(1);
    if (x >= w || y >= h)
        return;

    int r = clamp(radius, 0, 3);
    int idx = y * w + x;
    if (r <= 0)
    {
        outTex[idx] = inTex[idx];
        return;
    }

    float u = ((float)x + 0.5f) / (float)w;
    float v = ((float)y + 0.5f) / (float)h;

    float3 centerPos = (float3)(0.0f, 0.0f, 0.0f);
    if (bilateral != 0)
    {
        float cd = sfx_sample_depth(depth, srcW, srcH, u, v);
        centerPos = sfx_view_pos(invProj, u, v, cd);
    }

    float4 sum = (float4)(0.0f, 0.0f, 0.0f, 0.0f);
    float count = 0.0f;
    for (int oy = -r; oy <= r; ++oy)
    {
        for (int ox = -r; ox <= r; ++ox)
        {
            float su = clamp(u + (float)ox / (float)w, 0.0f, 1.0f);
            float sv = clamp(v + (float)oy / (float)h, 0.0f, 1.0f);
            float weight = 1.0f;
            if (bilateral != 0)
            {
                float d = sfx_sample_depth(depth, srcW, srcH, su, sv);
                if (d >= 1.0f)
                    continue;
                float3 sp = sfx_view_pos(invProj, su, sv, d);
                weight = exp(-fabs(sp.z - centerPos.z) * 4.0f);
            }
            float4 s = sfx_sample_rgba(inTex, w, h, su, sv);
            sum += s * weight;
            count += weight;
        }
    }

    float4 result = inTex[idx];
    if (count > 0.0001f)
        result = sum / count;
    outTex[idx] = result;
}
)SFXK";
}
