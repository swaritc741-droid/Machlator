// SPDX-License-Identifier: Apache-2.0
// Machlator's own pass. The game does not say how its camera moved between two pictures, but its vectors do: for all that
// stands still, the place in the picture before is x' = (a.p) / (c.p), y' = (b.p) / (c.p) with p = (x, y, depth, 1), because the
// projection is reversed with an infinite far plane. 512 points of the picture, least squares, and again with less and less
// weight for the points that do not fit (what moves by itself): the 11 numbers of a, b and c (c.w = 1).
#version 450

#include "nfru_common.h"

layout (set = 0, binding = 1) uniform texture2D r_dilated_depth;
layout (set = 0, binding = 2) uniform texture2D r_dilated_motion_vectors;
layout (set = 0, binding = 3, std430) buffer rw_nf_camera_t
{
    mat4 mToBefore;
    mat4 mToNow;
    vec4 vInfo;     // the share of the points that stand still
} rw_nf_camera;

#extension GL_EXT_samplerless_texture_functions : require

layout (local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

const int   kPerThread = 8;                 // 64 x 8 points: 32 x 16
const int   kSums = 52;
const int   kRounds = 12;
const float kScale[8] = float[8](4.0f, 2.0f, 1.0f, 0.5f, 0.25f, 0.1f, 0.1f, 0.1f);  // pixels: how far off still counts half

shared float s_part[64][kSums];
shared float s_sum[kSums];
shared float s_way[11];     // a, b, c.xyz
shared float s_unit;        // of the depth, so that it weighs as much as x and y

int Pair(int i, int j)      // the place of (i, j), i <= j < 4, among ten
{
    return i * 4 - i * (i - 1) / 2 + (j - i);
}

void Solve()
{
    float n[11][11];
    float r[11];
    for (int i = 0; i < 11; ++i)
    {
        for (int j = 0; j < 11; ++j)
        {
            n[i][j] = 0.0f;
        }
    }
    for (int i = 0; i < 4; ++i)
    {
        for (int j = i; j < 4; ++j)
        {
            const float v = s_sum[Pair(i, j)];
            n[i][j] = v;
            n[j][i] = v;
            n[i + 4][j + 4] = v;
            n[j + 4][i + 4] = v;
        }
        for (int j = 0; j < 3; ++j)
        {
            n[8 + j][i] = -s_sum[10 + i * 3 + j];
            n[8 + j][i + 4] = -s_sum[22 + i * 3 + j];
        }
    }
    int k = 34;
    for (int i = 0; i < 3; ++i)
    {
        for (int j = i; j < 3; ++j)
        {
            n[8 + i][8 + j] = s_sum[k];
            n[8 + j][8 + i] = s_sum[k];
            ++k;
        }
    }
    for (int i = 0; i < 11; ++i)
    {
        r[i] = s_sum[40 + i];
        n[i][i] += 1.0e-7f * s_sum[9];
    }
    // Cholesky, in the lower half.
    for (int j = 0; j < 11; ++j)
    {
        float d = n[j][j];
        for (int m = 0; m < j; ++m)
        {
            d -= n[j][m] * n[j][m];
        }
        const float root = sqrt(max(d, 1.0e-12f));
        n[j][j] = root;
        for (int i = j + 1; i < 11; ++i)
        {
            float v = n[i][j];
            for (int m = 0; m < j; ++m)
            {
                v -= n[i][m] * n[j][m];
            }
            n[i][j] = v / root;
        }
    }
    for (int i = 0; i < 11; ++i)
    {
        float v = r[i];
        for (int m = 0; m < i; ++m)
        {
            v -= n[i][m] * r[m];
        }
        r[i] = v / n[i][i];
    }
    for (int i = 10; i >= 0; --i)
    {
        float v = r[i];
        for (int m = i + 1; m < 11; ++m)
        {
            v -= n[m][i] * r[m];
        }
        r[i] = v / n[i][i];
        s_way[i] += r[i];
    }
}

void main()
{
    const int  t = int(gl_LocalInvocationIndex);
    vec3 at[kPerThread];    // x, y, depth
    vec2 move[kPerThread];  // to the picture before, in the same units
    float weight[kPerThread];
    float depth = 0.0f;
    for (int i = 0; i < kPerThread; ++i)
    {
        const int   k = t * kPerThread + i;
        const ivec2 q = ivec2((vec2(k & 31, k >> 5) + 0.5f) * vec2(cbNF.iRenderSize) / vec2(32.0f, 16.0f));
        const vec2  uv = (vec2(q) + 0.5f) / vec2(cbNF.iRenderSize);
        const vec2  v = texelFetch(r_dilated_motion_vectors, q, 0).xy;
        const float d = texelFetch(r_dilated_depth, q, 0).x;
        at[i] = vec3(2.0f * uv.x - 1.0f, 1.0f - 2.0f * uv.y, d);
        move[i] = vec2(2.0f * v.x, -2.0f * v.y);
        weight[i] = 1.0f;
        depth += d;
    }
    s_part[t][0] = depth;
    if (t < 11)
    {
        s_way[t] = 0.0f;
    }
    barrier();
    if (t == 0)
    {
        float all_depth = 0.0f;
        for (int i = 0; i < 64; ++i)
        {
            all_depth += s_part[i][0];
        }
        s_unit = 512.0f / max(all_depth, 512.0e-9f);
    }
    barrier();
    for (int i = 0; i < kPerThread; ++i)
    {
        at[i].z *= s_unit;
    }

    const vec2 half_size = vec2(cbNF.iRenderSize) * 0.5f;
    for (int round = 0; round <= kRounds; ++round)
    {
        for (int i = 0; i < kSums; ++i)
        {
            s_part[t][i] = 0.0f;
        }
        const vec4 a = vec4(s_way[0], s_way[1], s_way[2], s_way[3]);
        const vec4 b = vec4(s_way[4], s_way[5], s_way[6], s_way[7]);
        const vec3 c = vec3(s_way[8], s_way[9], s_way[10]);
        for (int i = 0; i < kPerThread; ++i)
        {
            const vec4 p = vec4(at[i], 1.0f);
            const vec2 to = p.xy + move[i];
            const vec2 e = move[i] - vec2(dot(a, p) - to.x * dot(c, p.xyz), dot(b, p) - to.y * dot(c, p.xyz));
            const float off = length(e * half_size);
            if (round > 0)
            {
                const float s = off / kScale[min(round - 1, 7)];
                weight[i] = 1.0f / (1.0f + s * s);
            }
            const float w = weight[i];
            for (int m = 0; m < 4; ++m)
            {
                for (int n = m; n < 4; ++n)
                {
                    s_part[t][Pair(m, n)] += w * p[m] * p[n];
                }
                for (int n = 0; n < 3; ++n)
                {
                    s_part[t][10 + m * 3 + n] += w * to.x * p[m] * p[n];
                    s_part[t][22 + m * 3 + n] += w * to.y * p[m] * p[n];
                }
                s_part[t][40 + m] += w * p[m] * e.x;
                s_part[t][44 + m] += w * p[m] * e.y;
            }
            int k = 34;
            for (int m = 0; m < 3; ++m)
            {
                for (int n = m; n < 3; ++n)
                {
                    s_part[t][k++] += w * dot(to, to) * p[m] * p[n];
                }
                s_part[t][48 + m] -= w * p[m] * dot(to, e);
            }
            s_part[t][51] += off < 0.1f ? 1.0f : 0.0f;
        }
        barrier();
        if (t < kSums)
        {
            float v = 0.0f;
            for (int i = 0; i < 64; ++i)
            {
                v += s_part[i][t];
            }
            s_sum[t] = v;
        }
        barrier();
        if (t == 0 && round < kRounds)
        {
            Solve();
        }
        barrier();
    }

    if (t == 0)
    {
        // Columns: what x, y, depth and 1 are multiplied by.
        mat4 m = mat4(vec4(1.0f + s_way[0], s_way[4], 0.0f, s_way[8]),
                      vec4(s_way[1], 1.0f + s_way[5], 0.0f, s_way[9]),
                      vec4(s_way[2] * s_unit, s_way[6] * s_unit, 1.0f, s_way[10] * s_unit),
                      vec4(s_way[3], s_way[7], 0.0f, 1.0f));
        const float d = determinant(m);
        bool ok = d > 1.0e-3f && d < 1.0e3f;  // false for a NaN too
        if (!ok)
        {
            m = mat4(1.0f);
        }
        rw_nf_camera.mToBefore = m;
        rw_nf_camera.mToNow = inverse(m);
        rw_nf_camera.vInfo = vec4(s_sum[51] / 512.0f, ok ? 1.0f : 0.0f, 0.0f, 0.0f);
    }
}