#pragma once

// Embedded OpenCL C (1.2) kernel source for the lighting baker. Kept in a
// header so the editor builds without an OpenCL SDK or external kernel files.
// Split into chunks to stay below MSVC string-literal limits.

namespace lightingcl
{
    static const char *kLightingOpenClSource =
R"CLC(
// ---------------------------------------------------------------------------
// Constants / small math helpers
// ---------------------------------------------------------------------------
#define PI 3.14159265358979323846f
#define INV_PI 0.31830988618379067154f
#define RAY_BIAS 0.0015f
#define SUN_COS 0.99992802f

__constant uint kPrimes[64] = {
    2u, 3u, 5u, 7u, 11u, 13u, 17u, 19u, 23u, 29u, 31u, 37u, 41u, 43u, 47u, 53u,
    59u, 61u, 67u, 71u, 73u, 79u, 83u, 89u, 97u, 101u, 103u, 107u, 109u, 113u, 127u, 131u,
    137u, 139u, 149u, 151u, 157u, 163u, 167u, 173u, 179u, 181u, 191u, 193u, 197u, 199u, 211u, 223u,
    227u, 229u, 233u, 239u, 241u, 251u, 257u, 263u, 269u, 271u, 277u, 281u, 283u, 293u, 307u, 311u
};

inline uint hash_seed(uint a, uint b, uint c)
{
    uint h = a * 73856093u ^ b * 19349663u ^ c * 83492791u ^ 0x9e3779b9u;
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    h *= 0x846ca68bu;
    h ^= h >> 16;
    return h ? h : 0x9e3779b9u;
}

inline float hash_to_unit(uint h)
{
    return (float)(h & 0x00FFFFFFu) / 16777216.0f;
}

inline uint rng_next(__private uint *state)
{
    uint s = *state;
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    *state = s;
    return s;
}

inline float rng_float(__private uint *state)
{
    return hash_to_unit(rng_next(state));
}

inline float radical_inverse(uint n, uint base)
{
    float invBase = 1.0f / (float)base;
    float invBaseN = invBase;
    float result = 0.0f;
    while (n > 0u)
    {
        uint digit = n % base;
        result += (float)digit * invBaseN;
        n /= base;
        invBaseN *= invBase;
    }
    return result;
}

inline float2 qmc2(uint sampleIndex, int dimension, uint seed)
{
    int d = ((dimension % 32) + 32) % 32;
    uint base0 = kPrimes[d * 2];
    uint base1 = kPrimes[d * 2 + 1];
    float off0 = hash_to_unit(hash_seed(seed, (uint)(d * 2 + 1), 0x51u));
    float off1 = hash_to_unit(hash_seed(seed, (uint)(d * 2 + 2), 0x97u));
    float x = radical_inverse(sampleIndex, base0) + off0;
    float y = radical_inverse(sampleIndex, base1) + off1;
    x -= floor(x);
    y -= floor(y);
    return (float2)(x, y);
}

inline void build_onb(float3 n, __private float3 *t, __private float3 *b)
{
    float sign = (n.z >= 0.0f) ? 1.0f : -1.0f;
    float a = -1.0f / (sign + n.z);
    float bx = n.x * n.y * a;
    *t = (float3)(1.0f + sign * n.x * n.x * a, sign * bx, -sign * n.x);
    *b = (float3)(bx, sign + n.y * n.y * a, -n.y);
}

inline float3 cosine_hemisphere(float3 normal, float u1, float u2)
{
    float r = sqrt(max(0.0f, u1));
    float phi = 2.0f * PI * u2;
    float x = r * cos(phi);
    float y = r * sin(phi);
    float z = sqrt(max(0.0f, 1.0f - u1));
    float3 t;
    float3 b;
    build_onb(normal, &t, &b);
    return normalize(t * x + b * y + normal * z);
}

inline float3 uniform_sphere(float u1, float u2)
{
    float z = 1.0f - 2.0f * u1;
    float r = sqrt(max(0.0f, 1.0f - z * z));
    float phi = 2.0f * PI * u2;
    return (float3)(r * cos(phi), z, r * sin(phi));
}

inline float3 sample_cone(float3 axis, float cosMaxAngle, float u1, float u2)
{
    float cosTheta = 1.0f - u1 * (1.0f - cosMaxAngle);
    float sinTheta = sqrt(max(0.0f, 1.0f - cosTheta * cosTheta));
    float phi = 2.0f * PI * u2;
    float3 t;
    float3 b;
    build_onb(axis, &t, &b);
    return normalize(t * (sinTheta * cos(phi)) +
                     b * (sinTheta * sin(phi)) +
                     axis * cosTheta);
}

inline float3 cube_direction(int face, float u, float v)
{
    if (face == 0) return normalize((float3)(1.0f, -v, -u));
    if (face == 1) return normalize((float3)(-1.0f, -v, u));
    if (face == 2) return normalize((float3)(u, 1.0f, v));
    if (face == 3) return normalize((float3)(u, -1.0f, -v));
    if (face == 4) return normalize((float3)(u, -v, 1.0f));
    return normalize((float3)(-u, -v, -1.0f));
}

)CLC"
R"CLC(
// ---------------------------------------------------------------------------
// Scene argument macros (must match setSceneArgs() on the host)
// ---------------------------------------------------------------------------
#define SCENE_PARAMS \
    __global const float4 *tris, \
    __global const float4 *bvhMin, \
    __global const float4 *bvhMax, \
    __global const int4 *bvhMeta, \
    __global const float4 *lightData, \
    int lightCount, \
    __global const float4 *emitterData, \
    int emitterCount, \
    float emitterTotal, \
    __global const float *envInfo, \
    __global const int *envMeta, \
    __global const float4 *envDiffuse, \
    __global const float4 *envReflect

#define SCENE_ARGS \
    tris, bvhMin, bvhMax, bvhMeta, lightData, lightCount, \
    emitterData, emitterCount, emitterTotal, \
    envInfo, envMeta, envDiffuse, envReflect

// ---------------------------------------------------------------------------
// Environment / cubemap sampling
// ---------------------------------------------------------------------------
inline void direction_to_face(float3 d, __private int *faceOut,
                              __private float *uOut, __private float *vOut)
{
    float ax = fabs(d.x);
    float ay = fabs(d.y);
    float az = fabs(d.z);
    float sc = 0.0f;
    float tc = 0.0f;
    float ma = 1.0f;
    int face = 0;
    if (ax >= ay && ax >= az)
    {
        ma = max(ax, 1e-8f);
        if (d.x >= 0.0f) { face = 0; sc = -d.z / ma; tc = -d.y / ma; }
        else             { face = 1; sc =  d.z / ma; tc = -d.y / ma; }
    }
    else if (ay >= az)
    {
        ma = max(ay, 1e-8f);
        if (d.y >= 0.0f) { face = 2; sc = d.x / ma; tc =  d.z / ma; }
        else             { face = 3; sc = d.x / ma; tc = -d.z / ma; }
    }
    else
    {
        ma = max(az, 1e-8f);
        if (d.z >= 0.0f) { face = 4; sc =  d.x / ma; tc = -d.y / ma; }
        else             { face = 5; sc = -d.x / ma; tc = -d.y / ma; }
    }
    *faceOut = face;
    *uOut = 0.5f * (sc + 1.0f);
    *vOut = 0.5f * (tc + 1.0f);
}

inline float3 sample_face(__global const float4 *faces, int size, int face,
                          float u, float v)
{
    u = clamp(u, 0.0f, 1.0f);
    v = clamp(v, 0.0f, 1.0f);
    float fx = u * (float)size - 0.5f;
    float fy = v * (float)size - 0.5f;
    int x0 = (int)floor(fx);
    int y0 = (int)floor(fy);
    float tx = fx - (float)x0;
    float ty = fy - (float)y0;
    int x1 = x0 + 1;
    int y1 = y0 + 1;
    x0 = clamp(x0, 0, size - 1);
    y0 = clamp(y0, 0, size - 1);
    x1 = clamp(x1, 0, size - 1);
    y1 = clamp(y1, 0, size - 1);
    int base = face * size * size;
    float3 c00 = faces[base + y0 * size + x0].xyz;
    float3 c10 = faces[base + y0 * size + x1].xyz;
    float3 c01 = faces[base + y1 * size + x0].xyz;
    float3 c11 = faces[base + y1 * size + x1].xyz;
    float3 c0 = c00 * (1.0f - tx) + c10 * tx;
    float3 c1 = c01 * (1.0f - tx) + c11 * tx;
    return c0 * (1.0f - ty) + c1 * ty;
}

inline float3 env_diffuse_radiance(SCENE_PARAMS, float3 dir)
{
    float3 L = (float3)(envInfo[0], envInfo[1], envInfo[2]);
    if (envMeta[1] != 0)
    {
        int ds = envMeta[2];
        if (ds > 0)
        {
            int face = 0;
            float u = 0.0f, v = 0.0f;
            direction_to_face(dir, &face, &u, &v);
            L += sample_face(envDiffuse, ds, face, u, v) * envInfo[6];
        }
        else
        {
            L += (float3)(envInfo[3], envInfo[4], envInfo[5]) * envInfo[6];
        }
    }
    return L;
}

inline float3 env_probe_radiance(SCENE_PARAMS, float3 dir)
{
    float3 ambient = (float3)(envInfo[0], envInfo[1], envInfo[2]);
    if (envMeta[0] != 0)
    {
        float strength = envInfo[6];
        int ds = envMeta[2];
        if (ds > 0)
        {
            int face = 0;
            float u = 0.0f, v = 0.0f;
            direction_to_face(dir, &face, &u, &v);
            return ambient + sample_face(envDiffuse, ds, face, u, v) * strength;
        }
        return ambient + (float3)(envInfo[3], envInfo[4], envInfo[5]) * strength;
    }
    return ambient;
}

inline float3 env_reflection_radiance(SCENE_PARAMS, float3 dir)
{
    if (envMeta[0] != 0 && envMeta[3] > 0)
    {
        int face = 0;
        float u = 0.0f, v = 0.0f;
        direction_to_face(dir, &face, &u, &v);
        return sample_face(envReflect, envMeta[3], face, u, v);
    }
    return (float3)(envInfo[3], envInfo[4], envInfo[5]);
}

// ---------------------------------------------------------------------------
// BVH traversal
// Tris are stored in BVH leaf order as 9 float4s:
//   0..2 p0..p2, 3..5 n0..n2, 6 faceN.xyz + twoSided, 7 albedo, 8 emission
// bvhMeta = int4(left, right, start, count)
// ---------------------------------------------------------------------------
inline int ray_aabb(float3 bmin, float3 bmax, float3 origin, float3 invDir,
                    float tMin, float tMax)
{
    float t0 = tMin;
    float t1 = tMax;
    for (int axis = 0; axis < 3; ++axis)
    {
        float originAxis = origin[axis];
        float inv = invDir[axis];
        if (fabs(inv) > 1e20f)
        {
            if (originAxis < bmin[axis] || originAxis > bmax[axis])
                return 0;
            continue;
        }
        float a = (bmin[axis] - originAxis) * inv;
        float b = (bmax[axis] - originAxis) * inv;
        if (a > b)
        {
            float tmp = a;
            a = b;
            b = tmp;
        }
        t0 = max(t0, a);
        t1 = min(t1, b);
        if (t0 > t1)
            return 0;
    }
    return 1;
}

inline int ray_triangle(__global const float4 *tris, int triIdx,
                        float3 origin, float3 direction,
                        float tMin, float tMax,
                        __private float *tOut, __private float *uOut,
                        __private float *vOut)
{
    int base = triIdx * 9;
    float3 p0 = tris[base + 0].xyz;
    float3 p1 = tris[base + 1].xyz;
    float3 p2 = tris[base + 2].xyz;
    float3 e1 = p1 - p0;
    float3 e2 = p2 - p0;
    float3 pvec = cross(direction, e2);
    float det = dot(e1, pvec);
    if (fabs(det) < 1e-9f)
        return 0;
    float invDet = 1.0f / det;
    float3 tvec = origin - p0;
    float u = dot(tvec, pvec) * invDet;
    if (u < -0.0001f || u > 1.0001f)
        return 0;
    float3 qvec = cross(tvec, e1);
    float v = dot(direction, qvec) * invDet;
    if (v < -0.0001f || u + v > 1.0001f)
        return 0;
    float t = dot(e2, qvec) * invDet;
    if (t < tMin || t > tMax)
        return 0;
    *tOut = t;
    *uOut = u;
    *vOut = v;
    return 1;
}

inline int closest_hit(__global const float4 *tris,
                       __global const float4 *bvhMin,
                       __global const float4 *bvhMax,
                       __global const int4 *bvhMeta,
                       float3 origin, float3 direction,
                       float tMin, float tMax,
                       __private int *triOut, __private float *tOut,
                       __private float *uOut, __private float *vOut)
{
    float3 invDir = (float3)(
        fabs(direction.x) > 1e-12f ? 1.0f / direction.x : 1e30f,
        fabs(direction.y) > 1e-12f ? 1.0f / direction.y : 1e30f,
        fabs(direction.z) > 1e-12f ? 1.0f / direction.z : 1e30f);

    int stack[64];
    int sp = 0;
    stack[sp++] = 0;
    int found = 0;
    float bestT = tMax;
    int bestTri = -1;
    float bestU = 0.0f;
    float bestV = 0.0f;
    while (sp > 0)
    {
        int nodeIndex = stack[--sp];
        int4 meta = bvhMeta[nodeIndex];
        float4 nmin = bvhMin[nodeIndex];
        float4 nmax = bvhMax[nodeIndex];
        if (!ray_aabb(nmin.xyz, nmax.xyz, origin, invDir, tMin, bestT))
            continue;
        if (meta.w > 0)
        {
            for (int i = 0; i < meta.w; ++i)
            {
                int triIdx = meta.z + i;
                float t, u, v;
                if (ray_triangle(tris, triIdx, origin, direction, tMin, bestT, &t, &u, &v))
                {
                    bestT = t;
                    bestTri = triIdx;
                    bestU = u;
                    bestV = v;
                    found = 1;
                }
            }
        }
        else
        {
            if (meta.y >= 0)
                stack[sp++] = meta.y;
            if (meta.x >= 0)
                stack[sp++] = meta.x;
        }
    }
    *triOut = bestTri;
    *tOut = bestT;
    *uOut = bestU;
    *vOut = bestV;
    return found;
}

inline int any_hit(__global const float4 *tris,
                   __global const float4 *bvhMin,
                   __global const float4 *bvhMax,
                   __global const int4 *bvhMeta,
                   float3 origin, float3 direction,
                   float tMin, float tMax)
{
    float3 invDir = (float3)(
        fabs(direction.x) > 1e-12f ? 1.0f / direction.x : 1e30f,
        fabs(direction.y) > 1e-12f ? 1.0f / direction.y : 1e30f,
        fabs(direction.z) > 1e-12f ? 1.0f / direction.z : 1e30f);

    int stack[64];
    int sp = 0;
    stack[sp++] = 0;
    while (sp > 0)
    {
        int nodeIndex = stack[--sp];
        int4 meta = bvhMeta[nodeIndex];
        float4 nmin = bvhMin[nodeIndex];
        float4 nmax = bvhMax[nodeIndex];
        if (!ray_aabb(nmin.xyz, nmax.xyz, origin, invDir, tMin, tMax))
            continue;
        if (meta.w > 0)
        {
            for (int i = 0; i < meta.w; ++i)
            {
                int triIdx = meta.z + i;
                float t, u, v;
                if (ray_triangle(tris, triIdx, origin, direction, tMin, tMax, &t, &u, &v))
                    return 1;
            }
        }
        else
        {
            if (meta.y >= 0)
                stack[sp++] = meta.y;
            if (meta.x >= 0)
                stack[sp++] = meta.x;
        }
    }
    return 0;
}

inline float3 normal_at_hit(__global const float4 *tris, int triIdx, float u, float v)
{
    int base = triIdx * 9;
    float3 n0 = tris[base + 3].xyz;
    float3 n1 = tris[base + 4].xyz;
    float3 n2 = tris[base + 5].xyz;
    float w = max(0.0f, 1.0f - u - v);
    float3 n = n0 * w + n1 * u + n2 * v;
    float len2 = dot(n, n);
    if (len2 < 1e-10f || !isfinite(len2))
        return tris[base + 6].xyz;
    return n / sqrt(len2);
}

)CLC"
R"CLC(
// ---------------------------------------------------------------------------
// Direct lighting (sun / point / spot) with shadow rays
// lightData layout per light (4 float4s):
//   [0] diffuse.rgb, power
//   [1] position.xyz, (float)type
//   [2] direction.xyz, cutOff
//   [3] outerCutOff, constant, linear, quadratic
// ---------------------------------------------------------------------------
inline float3 direct_lighting(SCENE_PARAMS,
                              float3 pos, float3 shadingNormal, float3 geoNormal,
                              uint sampleIndex, uint seed, int dimBase)
{
    float3 sum = (float3)(0.0f);
    float3 origin = pos + geoNormal * RAY_BIAS;
    for (int li = 0; li < lightCount; ++li)
    {
        float4 l0 = lightData[li * 4 + 0];
        float4 l1 = lightData[li * 4 + 1];
        float4 l2 = lightData[li * 4 + 2];
        float4 l3 = lightData[li * 4 + 3];
        float power = l0.w;
        if (power <= 0.0f)
            continue;
        int type = (int)(l1.w + 0.5f);
        float3 diffuse = l0.xyz;

        float3 toLight;
        float radiancePower = 0.0f;
        float maxDistance = 1e30f;

        if (type == 0)
        {
            float3 dir = -l2.xyz;
            float len = length(dir);
            if (len < 1e-8f)
                continue;
            dir /= len;
            float2 u = qmc2(sampleIndex, dimBase + li, seed);
            dir = sample_cone(dir, SUN_COS, u.x, u.y);
            toLight = dir;
            radiancePower = power;
        }
        else
        {
            float3 delta = l1.xyz - pos;
            float dist = length(delta);
            if (dist < 1e-5f)
                continue;
            toLight = delta / dist;
            float denom = l3.y + l3.z * dist + l3.w * dist * dist;
            float att = (denom > 1e-8f) ? (power / denom) : 0.0f;
            if (type == 2)
            {
                float3 spotDir = normalize(-l2.xyz);
                float theta = dot(toLight, spotDir);
                float cutOff = l2.w;
                float outerCutOff = l3.x;
                float eps = cutOff - outerCutOff;
                float spot = (fabs(eps) > 1e-8f)
                    ? clamp((theta - outerCutOff) / eps, 0.0f, 1.0f)
                    : ((theta >= cutOff) ? 1.0f : 0.0f);
                att *= spot;
            }
            radiancePower = att;
            maxDistance = dist - 0.01f;
        }

        if (radiancePower <= 0.0f)
            continue;
        float nDotL = dot(shadingNormal, toLight);
        if (nDotL <= 0.0f)
            continue;
        if (maxDistance > 0.0f &&
            any_hit(tris, bvhMin, bvhMax, bvhMeta,
                    origin, toLight, 0.0005f, maxDistance))
            continue;
        sum += diffuse * radiancePower * (nDotL * INV_PI);
    }
    return sum;
}

// Ambient-equivalent direct lighting captured at a light probe position.
// Uses the spherical-average cosine factor (0.25 / PI) with shadow visibility.
inline float3 probe_direct_lighting(SCENE_PARAMS, float3 pos)
{
    float3 sum = (float3)(0.0f);
    for (int li = 0; li < lightCount; ++li)
    {
        float4 l0 = lightData[li * 4 + 0];
        float4 l1 = lightData[li * 4 + 1];
        float4 l2 = lightData[li * 4 + 2];
        float4 l3 = lightData[li * 4 + 3];
        float power = l0.w;
        if (power <= 0.0f)
            continue;
        int type = (int)(l1.w + 0.5f);
        float3 diffuse = l0.xyz;

        float3 toLight;
        float radiancePower = 0.0f;
        float maxDistance = 1e30f;
        if (type == 0)
        {
            float3 dir = -l2.xyz;
            float len = length(dir);
            if (len < 1e-8f)
                continue;
            toLight = dir / len;
            radiancePower = power;
        }
        else
        {
            float3 delta = l1.xyz - pos;
            float dist = length(delta);
            if (dist < 1e-5f)
                continue;
            toLight = delta / dist;
            float denom = l3.y + l3.z * dist + l3.w * dist * dist;
            float att = (denom > 1e-8f) ? (power / denom) : 0.0f;
            if (type == 2)
            {
                float3 spotDir = normalize(-l2.xyz);
                float theta = dot(toLight, spotDir);
                float cutOff = l2.w;
                float outerCutOff = l3.x;
                float eps = cutOff - outerCutOff;
                float spot = (fabs(eps) > 1e-8f)
                    ? clamp((theta - outerCutOff) / eps, 0.0f, 1.0f)
                    : ((theta >= cutOff) ? 1.0f : 0.0f);
                att *= spot;
            }
            radiancePower = att;
            maxDistance = dist - 0.01f;
        }
        if (radiancePower <= 0.0f)
            continue;
        float3 origin = pos + toLight * RAY_BIAS;
        if (maxDistance > 0.0f &&
            any_hit(tris, bvhMin, bvhMax, bvhMeta,
                    origin, toLight, 0.0005f, maxDistance))
            continue;
        sum += diffuse * radiancePower * (0.25f * INV_PI);
    }
    return sum;
}

// ---------------------------------------------------------------------------
// Emissive triangles as area lights
// emitterData = float4(triIndex, area, luminance, cdf)
// ---------------------------------------------------------------------------
inline float3 emissive_lighting(SCENE_PARAMS,
                                float3 pos, float3 shadingNormal, float3 geoNormal,
                                uint sampleIndex, uint seed, int dimBase,
                                int selfTri)
{
    if (emitterCount <= 0 || emitterTotal <= 0.0f)
        return (float3)(0.0f);

    float2 rndA = qmc2(sampleIndex, dimBase, seed);
    float2 rndB = qmc2(sampleIndex, dimBase + 1, seed);

    float target = rndA.x * emitterTotal;
    int lo = 0;
    int hi = emitterCount - 1;
    while (lo < hi)
    {
        int mid = lo + (hi - lo) / 2;
        if (emitterData[mid].w < target)
            lo = mid + 1;
        else
            hi = mid;
    }
    float4 em = emitterData[lo];
    int emTri = (int)(em.x + 0.5f);
    if (emTri == selfTri || emTri < 0)
        return (float3)(0.0f);

    int tbase = emTri * 9;
    float3 p0 = tris[tbase + 0].xyz;
    float3 p1 = tris[tbase + 1].xyz;
    float3 p2 = tris[tbase + 2].xyz;
    float u1 = rndA.y;
    float u2 = rndB.x;
    float r = sqrt(clamp(u1, 0.0f, 1.0f));
    float b0 = 1.0f - r;
    float b1 = r * (1.0f - u2);
    float b2 = r * u2;
    float3 lightPos = p0 * b0 + p1 * b1 + p2 * b2;

    float3 toLight = lightPos - pos;
    float dist2 = dot(toLight, toLight);
    if (dist2 < 1e-4f)
        return (float3)(0.0f);
    float dist = sqrt(dist2);
    float3 toLightDir = toLight / dist;

    float3 faceN = tris[tbase + 6].xyz;
    float twoSided = tris[tbase + 6].w;
    float cosLight = dot(faceN, -toLightDir);
    if (twoSided > 0.5f)
        cosLight = fabs(cosLight);
    if (cosLight <= 1e-4f)
        return (float3)(0.0f);
    float cosSurface = dot(shadingNormal, toLightDir);
    if (cosSurface <= 1e-4f)
        return (float3)(0.0f);
    if (dot(geoNormal, toLightDir) <= 1e-4f)
        return (float3)(0.0f);

    float3 origin = pos + geoNormal * RAY_BIAS;
    if (any_hit(tris, bvhMin, bvhMax, bvhMeta,
                origin, toLightDir, 0.0005f, dist - 0.002f))
        return (float3)(0.0f);

    float denom = PI * dist2 * max(em.z, 1e-6f);
    if (denom <= 0.0f)
        return (float3)(0.0f);
    float3 emission = tris[tbase + 8].xyz;
    return emission * (cosSurface * cosLight * emitterTotal / denom);
}

)CLC"
R"CLC(
// ---------------------------------------------------------------------------
// Path traced radiance (NEE at every bounce vertex)
// envMode: 0 none, 1 diffuse, 2 probe, 3 reflection
// ---------------------------------------------------------------------------
inline float3 trace_radiance_path(SCENE_PARAMS, int envMode,
                                  float3 rayOrigin, float3 rayDirection,
                                  int hits, uint sampleIndex, uint seed,
                                  int directionDimBase, __private uint *rngState)
{
    float3 radiance = (float3)(0.0f);
    float3 throughput = (float3)(1.0f);

    for (int bounce = 0; bounce < hits; ++bounce)
    {
        int hitTri = -1;
        float hitT = 0.0f, hitU = 0.0f, hitV = 0.0f;
        if (!closest_hit(tris, bvhMin, bvhMax, bvhMeta,
                         rayOrigin, rayDirection, 0.0005f, 1e30f,
                         &hitTri, &hitT, &hitU, &hitV))
        {
            if (envMode == 1)
                radiance += throughput * env_diffuse_radiance(SCENE_ARGS, rayDirection);
            else if (envMode == 2)
                radiance += throughput * env_probe_radiance(SCENE_ARGS, rayDirection);
            else if (envMode == 3)
                radiance += throughput * env_reflection_radiance(SCENE_ARGS, rayDirection);
            break;
        }
        if (hitTri < 0 || hitT < 0.0f)
            break;

        int tbase = hitTri * 9;
        float3 hitPos = rayOrigin + rayDirection * hitT;
        float3 faceN = tris[tbase + 6].xyz;
        if (dot(faceN, rayDirection) > 0.0f)
            faceN = -faceN;

        float3 smoothN = normal_at_hit(tris, hitTri, hitU, hitV);
        if (dot(smoothN, rayDirection) > 0.0f)
            smoothN = -smoothN;
        if (dot(smoothN, faceN) < 0.05f)
            smoothN = faceN;

        float3 albedo = tris[tbase + 7].xyz;
        float3 emission = tris[tbase + 8].xyz;
        float twoSided = tris[tbase + 6].w;

        if (envMode != 1)
        {
            float facing = dot(tris[tbase + 6].xyz, rayDirection);
            if (twoSided > 0.5f || facing < 0.0f)
                radiance += throughput * emission;
        }

        float3 direct = direct_lighting(SCENE_ARGS, hitPos, smoothN, faceN,
                                        sampleIndex, seed, 100 + bounce * 8);
        if (envMode == 1)
            direct += emissive_lighting(SCENE_ARGS, hitPos, smoothN, faceN,
                                        sampleIndex, seed, 104 + bounce * 8, hitTri);
        throughput *= albedo;
        radiance += throughput * direct;

        if (bounce + 1 >= hits)
            break;

        if (bounce >= 1)
        {
            float p = clamp(max(throughput.x, max(throughput.y, throughput.z)),
                            0.05f, 0.95f);
            if (rng_float(rngState) >= p)
                break;
            throughput /= p;
        }

        float2 u = qmc2(sampleIndex, directionDimBase + bounce, seed);
        float3 nextDir = cosine_hemisphere(smoothN, u.x, u.y);
        if (dot(nextDir, faceN) <= 0.0f)
            nextDir = cosine_hemisphere(faceN, u.x, u.y);
        rayOrigin = hitPos + faceN * RAY_BIAS;
        rayDirection = nextDir;
    }
    return radiance;
}
)CLC"

// ---------------------------------------------------------------------------
// Kernels: firefly prefilter
//
// Indirect diffuse light is low frequency, so any texel orders of magnitude
// brighter than its covered 3x3 neighbourhood is Monte Carlo firefly noise.
// A scale-invariant local spatial-median clamp removes those spikes before
// the selected denoiser runs (and sanitises NaN/Inf texels).
// ---------------------------------------------------------------------------
R"CLC(
__kernel void firefly_prefilter(__global const float4 *in, __global float4 *out,
                                __global const int *texelTri, int w, int h,
                                float globalLum)
{
    int gid = (int)get_global_id(0);
    if (gid >= w * h)
        return;
    int x = gid % w;
    int y = gid / w;
    if (texelTri[gid] < 0)
    {
        out[gid] = in[gid];
        return;
    }

    float3 c = in[gid].xyz;
    int finiteC = isfinite(c.x) && isfinite(c.y) && isfinite(c.z);

    float3 cand[9];
    int count = 0;
    for (int oy = -1; oy <= 1; ++oy)
    {
        int ny = y + oy;
        if (ny < 0 || ny >= h)
            continue;
        for (int ox = -1; ox <= 1; ++ox)
        {
            int nx = x + ox;
            if (nx < 0 || nx >= w)
                continue;
            int ni = ny * w + nx;
            if (texelTri[ni] < 0)
                continue;
            float3 v = in[ni].xyz;
            if (!isfinite(v.x) || !isfinite(v.y) || !isfinite(v.z))
                continue;
            cand[count++] = v;
        }
    }
    if (count <= 0)
    {
        out[gid] = (float4)(0.0f);
        return;
    }

    int bestIndex = 0;
    float bestCost = 1e30f;
    for (int i = 0; i < count; ++i)
    {
        float cost = 0.0f;
        for (int j = 0; j < count; ++j)
        {
            float3 d = cand[i] - cand[j];
            cost += dot(d, d);
        }
        if (cost < bestCost)
        {
            bestCost = cost;
            bestIndex = i;
        }
    }
    float3 ref = cand[bestIndex];

    if (!finiteC)
    {
        out[gid] = (float4)(ref, 0.0f);
        return;
    }

    float lumC = 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z;
    float lumR = 0.2126f * ref.x + 0.7152f * ref.y + 0.0722f * ref.z;
    // Relative to the local spatial median but floored by a robust global
    // brightness scale so legitimately lit texels next to dark chart borders
    // are not crushed when the local median happens to be near zero.
    float limit = max(max(lumR * 6.0f, globalLum * 4.0f), lumR + 1e-5f);
    if (lumC > limit && lumC > 0.0f)
        out[gid] = (float4)(c * (limit / lumC), 0.0f);
    else
        out[gid] = in[gid];
}
)CLC"

// ---------------------------------------------------------------------------
// Kernels: baking + simple denoisers
// ---------------------------------------------------------------------------
R"CLC(
inline void atomic_add_f(__global volatile float *addr, float val)
{
    union { uint u; float f; } oldVal;
    union { uint u; float f; } newVal;
    union { uint u; float f; } prevVal;
    oldVal.f = *addr;
    do
    {
        prevVal.u = oldVal.u;
        newVal.f = prevVal.f + val;
        oldVal.u = atomic_cmpxchg((volatile __global unsigned int *)addr,
                                  prevVal.u, newVal.u);
    } while (oldVal.u != prevVal.u);
}

// ---------------------------------------------------------------------------
// Lightmap bake kernel
// ---------------------------------------------------------------------------
__kernel void bake_lightmap(
    SCENE_PARAMS,
    int envMode,
    int w, int h, int rowStart,
    __global const int *texelTri,
    __global const float *texelBaryU,
    __global const float *texelBaryV,
    __global const float4 *texelGeoNormal,
    __global const float4 *meshPositions,
    __global const float4 *meshNormals,
    __global const float2 *meshUVs,
    __global const int *meshIndices,
    int meshIndex,
    int samples,
    int indirectHits,
    __global float4 *directOut,
    __global float4 *indirectOut)
{
    int gid = (int)get_global_id(0);
    int x = gid % w;
    int y = rowStart + gid / w;
    int idx = y * w + x;
    if (x < 0 || x >= w)
        return;
    int tri = texelTri[idx];
    if (tri < 0)
        return;

    int i0 = meshIndices[tri];
    int i1 = meshIndices[tri + 1];
    int i2 = meshIndices[tri + 2];
    float2 uv0 = meshUVs[i0];
    float2 uv1 = meshUVs[i1];
    float2 uv2 = meshUVs[i2];
    float2 e1 = uv1 - uv0;
    float2 e2 = uv2 - uv0;
    float area2 = e1.x * e2.y - e1.y * e2.x;
    float invArea2 = (fabs(area2) > 1e-12f) ? (1.0f / area2) : 0.0f;
    float2 gradB1 = (float2)(e2.y * invArea2, -e2.x * invArea2);
    float2 gradB2 = (float2)(-e1.y * invArea2, e1.x * invArea2);

    float baseB1 = texelBaryU[idx];
    float baseB2 = texelBaryV[idx];
    float3 geoN = texelGeoNormal[idx].xyz;
    uint texelSeed = hash_seed((uint)meshIndex, (uint)idx, (uint)tri);

    float invW = 1.0f / (float)w;
    float invH = 1.0f / (float)h;
    float3 p0 = meshPositions[i0].xyz;
    float3 p1 = meshPositions[i1].xyz;
    float3 p2 = meshPositions[i2].xyz;
    float3 n0 = meshNormals[i0].xyz;
    float3 n1 = meshNormals[i1].xyz;
    float3 n2 = meshNormals[i2].xyz;

    float3 directSum = (float3)(0.0f);
    const int storedSamples = min(samples, 64);
    float3 indirectSamples[64];

    for (int s = 0; s < storedSamples; ++s)
    {
        float2 jitter = qmc2((uint)s, 0, texelSeed);
        float2 duv = (float2)((jitter.x - 0.5f) * invW,
                              (jitter.y - 0.5f) * invH);
        float b1 = baseB1 + dot(duv, gradB1);
        float b2 = baseB2 + dot(duv, gradB2);
        b1 = clamp(b1, 0.0f, 1.0f);
        b2 = clamp(b2, 0.0f, 1.0f);
        if (b1 + b2 > 1.0f)
        {
            float bs = b1 + b2;
            b1 /= bs;
            b2 /= bs;
        }
        float b0 = 1.0f - b1 - b2;

        float3 pos = p0 * b0 + p1 * b1 + p2 * b2;
        float3 shadingN = n0 * b0 + n1 * b1 + n2 * b2;
        float nLen2 = dot(shadingN, shadingN);
        if (nLen2 < 1e-10f)
            shadingN = geoN;
        else
            shadingN /= sqrt(nLen2);
        if (dot(shadingN, geoN) < 0.05f)
            shadingN = geoN;

        directSum += direct_lighting(SCENE_ARGS, pos, shadingN, geoN,
                                     (uint)s, texelSeed, 8);
        float3 sampleIndirect = emissive_lighting(SCENE_ARGS, pos, shadingN, geoN,
                                                  (uint)s, texelSeed, 16, -1);
        {
            float2 u = qmc2((uint)s, 1, texelSeed);
            float3 dir = cosine_hemisphere(shadingN, u.x, u.y);
            if (dot(dir, geoN) <= 0.0f)
                dir = cosine_hemisphere(geoN, u.x, u.y);
            float3 rayOrigin = pos + geoN * RAY_BIAS;

            if (indirectHits > 0)
            {
                uint rngState = hash_seed(texelSeed, (uint)s, 0x9e37u);
                sampleIndirect += trace_radiance_path(SCENE_ARGS, envMode,
                                                      rayOrigin, dir, indirectHits,
                                                      (uint)s, texelSeed, 2, &rngState);
            }
            else
            {
                if (!any_hit(tris, bvhMin, bvhMax, bvhMeta,
                             rayOrigin, dir, 0.0005f, 1e30f))
                    sampleIndirect += env_diffuse_radiance(SCENE_ARGS, dir);
            }
        }
        indirectSamples[s] = sampleIndirect;
    }

    // Per-texel firefly clamp: compare each sample's luminance against the
    // lower median of the positive samples and clamp extreme 1/d^2 emitter
    // spikes. Skips clamping when there is only one positive sample so sparse
    // legitimately lit dark texels are preserved (the spatial prefilter
    // handles isolated cases).
    {
        float lums[64];
        int nz = 0;
        for (int i = 0; i < storedSamples; ++i)
        {
            float3 v = indirectSamples[i];
            if (!isfinite(v.x) || !isfinite(v.y) || !isfinite(v.z))
            {
                indirectSamples[i] = (float3)(0.0f);
                continue;
            }
            float lum = 0.2126f * v.x + 0.7152f * v.y + 0.0722f * v.z;
            if (lum > 0.0f)
                lums[nz++] = lum;
        }
        if (nz >= 2)
        {
            for (int i = 1; i < nz; ++i)
            {
                float key = lums[i];
                int j = i - 1;
                while (j >= 0 && lums[j] > key)
                {
                    lums[j + 1] = lums[j];
                    --j;
                }
                lums[j + 1] = key;
            }
            float med = lums[(nz - 1) / 2];
            float limit = max(med * 4.0f, med + 1e-5f);
            for (int i = 0; i < storedSamples; ++i)
            {
                float3 v = indirectSamples[i];
                float lum = 0.2126f * v.x + 0.7152f * v.y + 0.0722f * v.z;
                if (lum > limit && lum > 0.0f)
                    indirectSamples[i] = v * (limit / lum);
            }
        }
    }

    float3 indirectSum = (float3)(0.0f);
    for (int i = 0; i < storedSamples; ++i)
        indirectSum += indirectSamples[i];

    float invSamples = 1.0f / (float)max(storedSamples, 1);
    directOut[idx] = (float4)(directSum * invSamples, 0.0f);
    indirectOut[idx] = (float4)(indirectSum * invSamples, 0.0f);
}
)CLC"

// ---------------------------------------------------------------------------
// Light probes
// ---------------------------------------------------------------------------
R"CLC(
__kernel void bake_light_probes(
    SCENE_PARAMS,
    int envMode,
    int probeCount, int samples, int hits,
    __global const float4 *positions,
    __global float *accR,
    __global float *accG,
    __global float *accB)
{
    int gid = (int)get_global_id(0);
    int pi = gid / samples;
    int s = gid % samples;
    if (pi >= probeCount)
        return;
    float3 pos = positions[pi].xyz;
    // Coherent direction sequence across all probes keeps neighbouring
    // samples correlated so interpolated probe lighting stays smooth.
    uint seed = hash_seed(0x4c50524fu, 0u, 0u);
    float2 u = qmc2((uint)s, 0, seed);
    float3 dir = uniform_sphere(u.x, u.y);
    uint rngState = hash_seed(seed, (uint)s, 0x1111u);
    float3 radiance = trace_radiance_path(SCENE_ARGS, envMode,
                                          pos, dir, hits,
                                          (uint)s, seed, 2, &rngState);
    radiance += probe_direct_lighting(SCENE_ARGS, pos);
    radiance.x = isfinite(radiance.x) ? fmin(fmax(radiance.x, 0.0f), 8.0f) : 0.0f;
    radiance.y = isfinite(radiance.y) ? fmin(fmax(radiance.y, 0.0f), 8.0f) : 0.0f;
    radiance.z = isfinite(radiance.z) ? fmin(fmax(radiance.z, 0.0f), 8.0f) : 0.0f;
    atomic_add_f(&accR[pi], radiance.x);
    atomic_add_f(&accG[pi], radiance.y);
    atomic_add_f(&accB[pi], radiance.z);
}

// ---------------------------------------------------------------------------
// Reflection probe
// ---------------------------------------------------------------------------
__kernel void bake_reflection_probe(
    SCENE_PARAMS,
    int envMode,
    int size, int samples, int bounces, int probeIndex,
    float px, float py, float pz,
    __global float *accR,
    __global float *accG,
    __global float *accB)
{
    int gid = (int)get_global_id(0);
    int s = gid % samples;
    int tid = gid / samples;
    int faceSize = size * size;
    int face = tid / faceSize;
    int rem = tid % faceSize;
    int x = rem % size;
    int y = rem / size;
    if (face >= 6)
        return;

    uint texelSeed = hash_seed(0x5245464cu + (uint)face,
                               (uint)(x + y * size), (uint)probeIndex);
    float2 jitter = qmc2((uint)s, 0, texelSeed);
    float u = 2.0f * (((float)x + jitter.x) / (float)size) - 1.0f;
    float v = 1.0f - 2.0f * (((float)y + jitter.y) / (float)size);
    float3 dir = cube_direction(face, u, v);
    uint rngState = hash_seed(texelSeed, (uint)s, 0x2222u);
    float3 pos = (float3)(px, py, pz);
    float3 radiance = trace_radiance_path(SCENE_ARGS, envMode,
                                          pos, dir, bounces,
                                          (uint)s, texelSeed, 2, &rngState);
    atomic_add_f(&accR[tid], radiance.x);
    atomic_add_f(&accG[tid], radiance.y);
    atomic_add_f(&accB[tid], radiance.z);
}

// ---------------------------------------------------------------------------
// Denoiser helpers
// ---------------------------------------------------------------------------
__kernel void clear_f4(__global float4 *buf, int count)
{
    int i = (int)get_global_id(0);
    if (i < count)
        buf[i] = (float4)(0.0f);
}

__kernel void clear_f1(__global float *buf, int count)
{
    int i = (int)get_global_id(0);
    if (i < count)
        buf[i] = 0.0f;
}

__kernel void denoise_gaussian(__global const float4 *in, __global float4 *out,
                               __global const int *texelTri, int w, int h)
{
    int gid = (int)get_global_id(0);
    if (gid >= w * h)
        return;
    int x = gid % w;
    int y = gid / w;
    if (texelTri[gid] < 0)
    {
        out[gid] = in[gid];
        return;
    }
    float3 sum = (float3)(0.0f);
    float weightSum = 0.0f;
    for (int oy = -1; oy <= 1; ++oy)
    {
        int ny = y + oy;
        if (ny < 0 || ny >= h)
            continue;
        for (int ox = -1; ox <= 1; ++ox)
        {
            int nx = x + ox;
            if (nx < 0 || nx >= w)
                continue;
            int ni = ny * w + nx;
            if (texelTri[ni] < 0)
                continue;
            float wx = (ox == 0) ? 0.5f : 0.25f;
            float wy = (oy == 0) ? 0.5f : 0.25f;
            float weight = wx * wy;
            sum += in[ni].xyz * weight;
            weightSum += weight;
        }
    }
    out[gid] = (weightSum > 0.0f)
        ? (float4)(sum / weightSum, 0.0f)
        : in[gid];
}

__kernel void denoise_edge_aware(__global const float4 *in, __global float4 *out,
                                 __global const int *texelTri,
                                 __global const float4 *texelPos,
                                 __global const float4 *texelNormal,
                                 __global const float *texelWorldSize,
                                 int w, int h, int step)
{
    int gid = (int)get_global_id(0);
    if (gid >= w * h)
        return;
    int x = gid % w;
    int y = gid / w;
    if (texelTri[gid] < 0)
    {
        out[gid] = in[gid];
        return;
    }
    float3 p0 = texelPos[gid].xyz;
    float3 n0 = texelNormal[gid].xyz;
    float localSize = max(texelWorldSize[gid], 1e-5f);
    float sigmaP = localSize * (float)step * 1.25f;
    float maxDist2 = sigmaP * sigmaP * 9.0f;
    float sigma2 = 2.0f * sigmaP * sigmaP;

    float3 sum = (float3)(0.0f);
    float weightSum = 0.0f;
    for (int ky = -2; ky <= 2; ++ky)
    {
        for (int kx = -2; kx <= 2; ++kx)
        {
            int nx = x + kx * step;
            int ny = y + ky * step;
            if (nx < 0 || ny < 0 || nx >= w || ny >= h)
                continue;
            int nidx = ny * w + nx;
            if (texelTri[nidx] < 0)
                continue;
            float wx = (kx == 0) ? (6.0f / 16.0f) : ((kx == 1 || kx == -1) ? (4.0f / 16.0f) : (1.0f / 16.0f));
            float wy = (ky == 0) ? (6.0f / 16.0f) : ((ky == 1 || ky == -1) ? (4.0f / 16.0f) : (1.0f / 16.0f));
            float wSpatial = wx * wy;
            float nd = dot(n0, texelNormal[nidx].xyz);
            if (nd < 0.5f)
                continue;
            float3 dp = texelPos[nidx].xyz - p0;
            float d2 = dot(dp, dp);
            if (d2 > maxDist2)
                continue;
            float wPos = exp(-d2 / sigma2);
            float wNormal = pow(clamp(nd, 0.0f, 1.0f), 16.0f);
            float weight = wSpatial * wPos * wNormal;
            if (weight <= 0.0f)
                continue;
            sum += in[nidx].xyz * weight;
            weightSum += weight;
        }
    }
    out[gid] = (weightSum > 0.0f)
        ? (float4)(sum / weightSum, 0.0f)
        : in[gid];
}

__kernel void denoise_median(__global const float4 *in, __global float4 *out,
                             __global const int *texelTri, int w, int h)
{
    int gid = (int)get_global_id(0);
    if (gid >= w * h)
        return;
    int x = gid % w;
    int y = gid / w;
    if (texelTri[gid] < 0)
    {
        out[gid] = in[gid];
        return;
    }
    float3 cand[9];
    int count = 0;
    for (int oy = -1; oy <= 1; ++oy)
    {
        int ny = y + oy;
        if (ny < 0 || ny >= h)
            continue;
        for (int ox = -1; ox <= 1; ++ox)
        {
            int nx = x + ox;
            if (nx < 0 || nx >= w)
                continue;
            int ni = ny * w + nx;
            if (texelTri[ni] < 0)
                continue;
            cand[count++] = in[ni].xyz;
        }
    }
    if (count <= 0)
    {
        out[gid] = in[gid];
        return;
    }
    int bestIndex = 0;
    float bestCost = 1e30f;
    for (int i = 0; i < count; ++i)
    {
        float cost = 0.0f;
        for (int j = 0; j < count; ++j)
        {
            float3 d = cand[i] - cand[j];
            cost += dot(d, d);
        }
        if (cost < bestCost)
        {
            bestCost = cost;
            bestIndex = i;
        }
    }
    out[gid] = (float4)(cand[bestIndex], 0.0f);
}

// Patch-based Non-Local Means (adapted from tkarabela/nlmeans): weighted SSD
// of a 5x5 Gaussian-masked support determines the similarity of two texels,
// the weighted average uses exp(-D / h^2) with h^2 derived from the robust
// host noise estimate, and candidates are gated by coverage, normal and world
// position so UV chart borders / depth discontinuities never bleed.
__kernel void denoise_nlm(__global const float4 *in, __global float4 *out,
                          __global const int *texelTri,
                          __global const float4 *texelPos,
                          __global const float4 *texelNormal,
                          __global const float *texelWorldSize,
                          int w, int h,
                          float h2, int searchRadius)
{
    int gid = (int)get_global_id(0);
    if (gid >= w * h)
        return;
    int x = gid % w;
    int y = gid / w;
    if (texelTri[gid] < 0)
    {
        out[gid] = in[gid];
        return;
    }

    const float gauss[5] = {0.0625f, 0.25f, 0.375f, 0.25f, 0.0625f};
    const int patchRadius = 2;
    float3 p0 = texelPos[gid].xyz;
    float3 n0 = texelNormal[gid].xyz;
    float localSize = max(texelWorldSize[gid], 1e-5f);
    float maxDist = (float)searchRadius * 2.0f * localSize;
    float maxDist2 = maxDist * maxDist;

    int sy0 = max(0, y - searchRadius);
    int sy1 = min(h - 1, y + searchRadius);
    int sx0 = max(0, x - searchRadius);
    int sx1 = min(w - 1, x + searchRadius);

    float3 acc = (float3)(0.0f);
    float weightSum = 0.0f;
    for (int ny = sy0; ny <= sy1; ++ny)
    {
        for (int nx = sx0; nx <= sx1; ++nx)
        {
            int nidx = ny * w + nx;
            if (texelTri[nidx] < 0)
                continue;
            float3 dpc = texelPos[nidx].xyz - p0;
            if (dot(dpc, dpc) > maxDist2)
                continue;
            if (dot(n0, texelNormal[nidx].xyz) < 0.5f)
                continue;

            float dsum = 0.0f;
            float wsum = 0.0f;
            for (int dy = -patchRadius; dy <= patchRadius; ++dy)
            {
                int ay = y + dy;
                int by = ny + dy;
                if (ay < 0 || ay >= h || by < 0 || by >= h)
                    continue;
                float wy = gauss[dy + patchRadius];
                for (int dx = -patchRadius; dx <= patchRadius; ++dx)
                {
                    int ax = x + dx;
                    int bx = nx + dx;
                    if (ax < 0 || ax >= w || bx < 0 || bx >= w)
                        continue;
                    int ai = ay * w + ax;
                    int bi = by * w + bx;
                    if (texelTri[ai] < 0 || texelTri[bi] < 0)
                        continue;
                    float wgt = wy * gauss[dx + patchRadius];
                    float3 d = in[ai].xyz - in[bi].xyz;
                    dsum += dot(d, d) * wgt;
                    wsum += wgt;
                }
            }
            if (wsum <= 0.0f)
                continue;
            float d2 = dsum / wsum;
            float f = exp(-d2 / max(h2, 1e-12f));
            acc += in[nidx].xyz * f;
            weightSum += f;
        }
    }
    out[gid] = (weightSum > 0.0f)
        ? (float4)(acc / weightSum, 0.0f)
        : in[gid];
}
)CLC"

// ---------------------------------------------------------------------------
// Kernels: BM3D / LFBM5D collaborative denoiser
// ---------------------------------------------------------------------------
R"CLC(
#define BM3D_BLOCK 4
#define BM3D_PIXELS 16
#define BM3D_MAX_MATCHES 8

__constant float DCT4[16] = {
    0.5f, 0.5f, 0.5f, 0.5f,
    0.65328148f, 0.27059805f, -0.27059805f, -0.65328148f,
    0.5f, -0.5f, -0.5f, 0.5f,
    0.27059805f, -0.65328148f, 0.65328148f, -0.27059805f
};

inline void dct2d4_fwd(__private float *b)
{
    float tmp[16];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
        {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k)
                s += DCT4[i * 4 + k] * b[k * 4 + j];
            tmp[i * 4 + j] = s;
        }
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
        {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k)
                s += tmp[i * 4 + k] * DCT4[j * 4 + k];
            b[i * 4 + j] = s;
        }
}

inline void dct2d4_inv(__private float *b)
{
    float tmp[16];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
        {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k)
                s += DCT4[k * 4 + i] * b[k * 4 + j];
            tmp[i * 4 + j] = s;
        }
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
        {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k)
                s += tmp[i * 4 + k] * DCT4[k * 4 + j];
            b[i * 4 + j] = s;
        }
}

inline void hadamard_n(__private float *arr, int n)
{
    for (int len = 1; len < n; len <<= 1)
    {
        for (int i = 0; i < n; i += (len << 1))
        {
            for (int j = 0; j < len; ++j)
            {
                float a = arr[i + j];
                float b = arr[i + j + len];
                arr[i + j] = a + b;
                arr[i + j + len] = a - b;
            }
        }
    }
    float inv = 1.0f / sqrt((float)n);
    for (int i = 0; i < n; ++i)
        arr[i] *= inv;
}

__kernel void compute_guide(__global const float4 *in,
                            __global const float4 *pilot,
                            __global const int *texelTri,
                            int usePilot, int count,
                            __global float *guide)
{
    int i = (int)get_global_id(0);
    if (i >= count)
        return;
    if (texelTri[i] < 0)
    {
        guide[i] = 0.0f;
        return;
    }
    float4 v = (usePilot != 0) ? pilot[i] : in[i];
    guide[i] = 0.2126f * v.x + 0.7152f * v.y + 0.0722f * v.z;
}

inline void bm3d_shrink_channel(__private float *dst, __private float *pdst,
                                int K, int usePilot,
                                float thr, float sig2,
                                __private float *sumW2, __private float *kept)
{
    float arr[BM3D_MAX_MATCHES];
    float pArr[BM3D_MAX_MATCHES];
    for (int pix = 0; pix < BM3D_PIXELS; ++pix)
    {
        for (int k = 0; k < K; ++k)
        {
            arr[k] = dst[k * BM3D_PIXELS + pix];
            if (usePilot != 0)
                pArr[k] = pdst[k * BM3D_PIXELS + pix];
        }
        hadamard_n(arr, K);
        if (usePilot != 0)
        {
            hadamard_n(pArr, K);
            for (int k = 0; k < K; ++k)
            {
                float p2 = pArr[k] * pArr[k];
                float wien = p2 / (p2 + sig2);
                arr[k] *= wien;
                *sumW2 += wien * wien;
            }
        }
        else
        {
            for (int k = 0; k < K; ++k)
            {
                if (fabs(arr[k]) > thr)
                    *kept += 1.0f;
                else
                    arr[k] = 0.0f;
            }
        }
        hadamard_n(arr, K);
        for (int k = 0; k < K; ++k)
            dst[k * BM3D_PIXELS + pix] = arr[k];
    }
}

__kernel void bm3d_stage(
    __global const float4 *in,
    __global const float4 *pilot,
    __global const float *guide,
    __global const int *texelTri,
    __global const float4 *texelNormal,
    __global const int *xs,
    __global const int *ys,
    int nx, int ny,
    int w, int h,
    int maxMatches,
    int searchRadius,
    float lambda,
    float sigmaR, float sigmaG, float sigmaB,
    float sigmaAvg2,
    int guided,
    int usePilot,
    __global float *accumR,
    __global float *accumG,
    __global float *accumB,
    __global float *weightMap)
{
    int gid = (int)get_global_id(0);
    if (gid >= nx * ny)
        return;
    int bx = xs[gid % nx];
    int by = ys[gid / nx];
    if (bx < 0 || by < 0 || bx + BM3D_BLOCK > w || by + BM3D_BLOCK > h)
        return;

    int mm = min(maxMatches, BM3D_MAX_MATCHES);
    if (mm < 1)
        mm = 1;

    int refValid[BM3D_PIXELS];
    float refVals[BM3D_PIXELS];
    int refCount = 0;
    for (int dy = 0; dy < BM3D_BLOCK; ++dy)
    {
        for (int dx = 0; dx < BM3D_BLOCK; ++dx)
        {
            int o = dy * BM3D_BLOCK + dx;
            int idx = (by + dy) * w + (bx + dx);
            if (texelTri[idx] >= 0)
            {
                refValid[o] = 1;
                refVals[o] = guide[idx];
                ++refCount;
            }
            else
            {
                refValid[o] = 0;
                refVals[o] = 0.0f;
            }
        }
    }
    if (refCount < max(1, BM3D_PIXELS / 4))
        return;

    int mbx[BM3D_MAX_MATCHES];
    int mby[BM3D_MAX_MATCHES];
    float mdist[BM3D_MAX_MATCHES];
    int count = 1;
    mbx[0] = bx;
    mby[0] = by;
    mdist[0] = 0.0f;

    int refHasNormal = 0;
    float3 refNormal = (float3)(0.0f);
    if (guided != 0)
    {
        int rc = (by + BM3D_BLOCK / 2) * w + (bx + BM3D_BLOCK / 2);
        if (texelTri[rc] >= 0)
        {
            refNormal = texelNormal[rc].xyz;
            refHasNormal = 1;
        }
    }

    int x0 = max(0, bx - searchRadius);
    int x1 = min(w - BM3D_BLOCK, bx + searchRadius);
    int y0 = max(0, by - searchRadius);
    int y1 = min(h - BM3D_BLOCK, by + searchRadius);

    for (int cy = y0; cy <= y1; ++cy)
    {
        for (int cx = x0; cx <= x1; ++cx)
        {
            if (cx == bx && cy == by)
                continue;
            if (refHasNormal != 0)
            {
                int cc = (cy + BM3D_BLOCK / 2) * w + (cx + BM3D_BLOCK / 2);
                if (texelTri[cc] >= 0)
                {
                    if (dot(refNormal, texelNormal[cc].xyz) < 0.5f)
                        continue;
                }
            }
            float sum = 0.0f;
            int n = 0;
            for (int dy = 0; dy < BM3D_BLOCK; ++dy)
            {
                for (int dx = 0; dx < BM3D_BLOCK; ++dx)
                {
                    int o = dy * BM3D_BLOCK + dx;
                    if (refValid[o] == 0)
                        continue;
                    int ci = (cy + dy) * w + (cx + dx);
                    if (texelTri[ci] < 0)
                        continue;
                    float d = refVals[o] - guide[ci];
                    sum += d * d;
                    ++n;
                }
            }
            if (n < max(1, refCount / 2))
                continue;
            float dist = sum / (float)n;
            if (count < mm)
            {
                int pos = count++;
                while (pos > 1 && mdist[pos - 1] > dist)
                {
                    mbx[pos] = mbx[pos - 1];
                    mby[pos] = mby[pos - 1];
                    mdist[pos] = mdist[pos - 1];
                    --pos;
                }
                mbx[pos] = cx;
                mby[pos] = cy;
                mdist[pos] = dist;
            }
            else if (dist < mdist[count - 1])
            {
                int pos = count - 1;
                while (pos > 1 && mdist[pos - 1] > dist)
                {
                    mbx[pos] = mbx[pos - 1];
                    mby[pos] = mby[pos - 1];
                    mdist[pos] = mdist[pos - 1];
                    --pos;
                }
                mbx[pos] = cx;
                mby[pos] = cy;
                mdist[pos] = dist;
            }
        }
    }

    int K = 1;
    while ((K << 1) <= count && (K << 1) <= mm)
        K <<= 1;

    float gR[BM3D_MAX_MATCHES * BM3D_PIXELS];
    float gG[BM3D_MAX_MATCHES * BM3D_PIXELS];
    float gB[BM3D_MAX_MATCHES * BM3D_PIXELS];
    float pR[BM3D_MAX_MATCHES * BM3D_PIXELS];
    float pG[BM3D_MAX_MATCHES * BM3D_PIXELS];
    float pB[BM3D_MAX_MATCHES * BM3D_PIXELS];

    for (int k = 0; k < K; ++k)
    {
        for (int dy = 0; dy < BM3D_BLOCK; ++dy)
        {
            for (int dx = 0; dx < BM3D_BLOCK; ++dx)
            {
                int idx = (mby[k] + dy) * w + (mbx[k] + dx);
                int o = k * BM3D_PIXELS + dy * BM3D_BLOCK + dx;
                if (texelTri[idx] >= 0)
                {
                    gR[o] = in[idx].x;
                    gG[o] = in[idx].y;
                    gB[o] = in[idx].z;
                    if (usePilot != 0)
                    {
                        pR[o] = pilot[idx].x;
                        pG[o] = pilot[idx].y;
                        pB[o] = pilot[idx].z;
                    }
                }
                else
                {
                    gR[o] = 0.0f;
                    gG[o] = 0.0f;
                    gB[o] = 0.0f;
                    if (usePilot != 0)
                    {
                        pR[o] = 0.0f;
                        pG[o] = 0.0f;
                        pB[o] = 0.0f;
                    }
                }
            }
        }
    }

    for (int k = 0; k < K; ++k)
    {
        dct2d4_fwd(&gR[k * BM3D_PIXELS]);
        dct2d4_fwd(&gG[k * BM3D_PIXELS]);
        dct2d4_fwd(&gB[k * BM3D_PIXELS]);
        if (usePilot != 0)
        {
            dct2d4_fwd(&pR[k * BM3D_PIXELS]);
            dct2d4_fwd(&pG[k * BM3D_PIXELS]);
            dct2d4_fwd(&pB[k * BM3D_PIXELS]);
        }
    }

    float keptTotal = 0.0f;
    float sumW2Total = 0.0f;
    bm3d_shrink_channel(gR, pR, K, usePilot, lambda * sigmaR, sigmaR * sigmaR,
                        &sumW2Total, &keptTotal);
    bm3d_shrink_channel(gG, pG, K, usePilot, lambda * sigmaG, sigmaG * sigmaG,
                        &sumW2Total, &keptTotal);
    bm3d_shrink_channel(gB, pB, K, usePilot, lambda * sigmaB, sigmaB * sigmaB,
                        &sumW2Total, &keptTotal);

    for (int k = 0; k < K; ++k)
    {
        dct2d4_inv(&gR[k * BM3D_PIXELS]);
        dct2d4_inv(&gG[k * BM3D_PIXELS]);
        dct2d4_inv(&gB[k * BM3D_PIXELS]);
    }

    float weight = 0.0f;
    if (usePilot != 0)
    {
        if (sumW2Total > 1e-12f)
            weight = 1.0f / (sigmaAvg2 * sumW2Total);
    }
    else if (keptTotal > 0.0f)
    {
        weight = 1.0f / (sigmaAvg2 * keptTotal);
    }
    if (weight <= 0.0f)
        return;

    for (int k = 0; k < K; ++k)
    {
        for (int dy = 0; dy < BM3D_BLOCK; ++dy)
        {
            for (int dx = 0; dx < BM3D_BLOCK; ++dx)
            {
                int idx = (mby[k] + dy) * w + (mbx[k] + dx);
                if (texelTri[idx] < 0)
                    continue;
                int o = k * BM3D_PIXELS + dy * BM3D_BLOCK + dx;
                atomic_add_f(&accumR[idx], gR[o] * weight);
                atomic_add_f(&accumG[idx], gG[o] * weight);
                atomic_add_f(&accumB[idx], gB[o] * weight);
                atomic_add_f(&weightMap[idx], weight);
            }
        }
    }
}

__kernel void bm3d_normalize(__global const float *accR,
                             __global const float *accG,
                             __global const float *accB,
                             __global const float *weightMap,
                             __global const float4 *input,
                             __global float4 *output,
                             __global const int *texelTri,
                             int count)
{
    int i = (int)get_global_id(0);
    if (i >= count)
        return;
    if (texelTri[i] >= 0 && weightMap[i] > 0.0f)
    {
        float inv = 1.0f / weightMap[i];
        output[i] = (float4)(accR[i] * inv, accG[i] * inv, accB[i] * inv, 0.0f);
    }
    else
    {
        output[i] = input[i];
    }
}
)CLC";
}
