// Copyright 2022-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#version 450 core
#extension GL_ARB_separate_shader_objects : enable

#ifndef PP_MODE
#define PP_MODE 0
#endif

layout (location = 0) in vec2 frag_tex_coord;
layout (location = 0) out vec4 color;

layout (push_constant, std140) uniform DrawInfo {
    mat4 modelview_matrix;
    vec4 i_resolution;
    vec4 o_resolution;
    int screen_id_l;
    int screen_id_r;
    int layer;
    int reverse_interlaced;
};

layout (set = 0, binding = 0) uniform sampler2D screen_textures[3];

vec4 SampleScreen(int screen_id, vec2 uv) {
#ifdef ARRAY_DYNAMIC_INDEX
    return texture(screen_textures[screen_id], uv);
#else
    switch (screen_id) {
    case 0:
        return texture(screen_textures[0], uv);
    case 1:
        return texture(screen_textures[1], uv);
    default:
        return texture(screen_textures[2], uv);
    }
#endif
}

ivec2 GetScreenSize(int screen_id) {
#ifdef ARRAY_DYNAMIC_INDEX
    return textureSize(screen_textures[screen_id], 0);
#else
    switch (screen_id) {
    case 0:
        return textureSize(screen_textures[0], 0);
    case 1:
        return textureSize(screen_textures[1], 0);
    default:
        return textureSize(screen_textures[2], 0);
    }
#endif
}

float Luma(vec3 rgb) {
    return dot(rgb, vec3(0.299, 0.587, 0.114));
}

#if PP_MODE == 1 || PP_MODE == 3
// FXAA 3.11 (Quality) operating in texture UV space (orientation-independent)
vec4 ApplyFXAA(int id, vec2 uv, vec2 rcp) {
    vec4 center_rgba = SampleScreen(id, uv);
    vec3 rgb_m = center_rgba.rgb;
    float luma_m = Luma(rgb_m);

    float luma_n = Luma(SampleScreen(id, uv + vec2(0.0, -rcp.y)).rgb);
    float luma_s = Luma(SampleScreen(id, uv + vec2(0.0,  rcp.y)).rgb);
    float luma_w = Luma(SampleScreen(id, uv + vec2(-rcp.x, 0.0)).rgb);
    float luma_e = Luma(SampleScreen(id, uv + vec2( rcp.x, 0.0)).rgb);

    float luma_min = min(luma_m, min(min(luma_n, luma_s), min(luma_w, luma_e)));
    float luma_max = max(luma_m, max(max(luma_n, luma_s), max(luma_w, luma_e)));
    float luma_range = luma_max - luma_min;

    if (luma_range < max(0.0312, luma_max * 0.125)) {
        return center_rgba;
    }

    float luma_nw = Luma(SampleScreen(id, uv + vec2(-rcp.x, -rcp.y)).rgb);
    float luma_ne = Luma(SampleScreen(id, uv + vec2( rcp.x, -rcp.y)).rgb);
    float luma_sw = Luma(SampleScreen(id, uv + vec2(-rcp.x,  rcp.y)).rgb);
    float luma_se = Luma(SampleScreen(id, uv + vec2( rcp.x,  rcp.y)).rgb);

    float luma_ns = luma_n + luma_s;
    float luma_we = luma_w + luma_e;
    float subpixel_luma = (2.0 * (luma_ns + luma_we) + (luma_nw + luma_ne + luma_sw + luma_se)) / 12.0;
    float subpixel_offset = clamp(abs(subpixel_luma - luma_m) / luma_range, 0.0, 1.0);
    subpixel_offset = (-2.0 * subpixel_offset + 3.0) * subpixel_offset * subpixel_offset;
    float subpixel_blend = subpixel_offset * subpixel_offset * 0.75;

    float edge_horz = abs(-2.0 * luma_w + luma_nw + luma_sw) +
                      abs(-2.0 * luma_m + luma_n + luma_s) * 2.0 +
                      abs(-2.0 * luma_e + luma_ne + luma_se);
    float edge_vert = abs(-2.0 * luma_n + luma_nw + luma_ne) +
                      abs(-2.0 * luma_m + luma_w + luma_e) * 2.0 +
                      abs(-2.0 * luma_s + luma_sw + luma_se);
    bool is_horz = edge_horz >= edge_vert;

    float luma_neg = is_horz ? luma_n : luma_w;
    float luma_pos = is_horz ? luma_s : luma_e;
    float grad_neg = abs(luma_neg - luma_m);
    float grad_pos = abs(luma_pos - luma_m);
    float step_len = is_horz ? rcp.y : rcp.x;
    float luma_local_avg;

    if (grad_neg >= grad_pos) {
        step_len = -step_len;
        luma_local_avg = 0.5 * (luma_neg + luma_m);
    } else {
        luma_local_avg = 0.5 * (luma_pos + luma_m);
    }
    float grad_scaled = 0.25 * max(grad_neg, grad_pos);

    vec2 cur_uv = uv;
    vec2 offset = is_horz ? vec2(rcp.x, 0.0) : vec2(0.0, rcp.y);
    if (is_horz) {
        cur_uv.y += step_len * 0.5;
    } else {
        cur_uv.x += step_len * 0.5;
    }

    vec2 uv1 = cur_uv - offset;
    vec2 uv2 = cur_uv + offset;
    float luma_end1 = Luma(SampleScreen(id, uv1).rgb) - luma_local_avg;
    float luma_end2 = Luma(SampleScreen(id, uv2).rgb) - luma_local_avg;
    bool reached1 = abs(luma_end1) >= grad_scaled;
    bool reached2 = abs(luma_end2) >= grad_scaled;

    const float steps[7] = float[](1.0, 1.5, 2.0, 2.0, 2.0, 4.0, 8.0);
    for (int i = 0; i < 7 && !(reached1 && reached2); ++i) {
        if (!reached1) {
            uv1 -= offset * steps[i];
            luma_end1 = Luma(SampleScreen(id, uv1).rgb) - luma_local_avg;
            reached1 = abs(luma_end1) >= grad_scaled;
        }
        if (!reached2) {
            uv2 += offset * steps[i];
            luma_end2 = Luma(SampleScreen(id, uv2).rgb) - luma_local_avg;
            reached2 = abs(luma_end2) >= grad_scaled;
        }
    }

    float dist1 = is_horz ? (uv.x - uv1.x) : (uv.y - uv1.y);
    float dist2 = is_horz ? (uv2.x - uv.x) : (uv2.y - uv.y);
    bool is_dir1 = dist1 < dist2;
    float dist_final = min(dist1, dist2);
    float edge_thickness = max(dist1 + dist2, 1e-5);
    float pixel_offset = -dist_final / edge_thickness + 0.5;

    bool is_luma_smaller = luma_m < luma_local_avg;
    bool correct_var = ((is_dir1 ? luma_end1 : luma_end2) < 0.0) != is_luma_smaller;
    float final_offset = max(correct_var ? pixel_offset : 0.0, subpixel_blend);

    vec2 final_uv = uv;
    if (is_horz) {
        final_uv.y += final_offset * step_len;
    } else {
        final_uv.x += final_offset * step_len;
    }
    return vec4(SampleScreen(id, final_uv).rgb, center_rgba.a);
}
#endif

#if PP_MODE == 2 || PP_MODE == 3 || PP_MODE == 4
// AMD FidelityFX Contrast Adaptive Sharpening (CAS)
vec3 ApplyCAS(int id, vec2 uv, vec2 rcp, vec3 center_rgb, float sharpness) {
    vec3 n  = SampleScreen(id, uv + vec2(0.0, -rcp.y)).rgb;
    vec3 s  = SampleScreen(id, uv + vec2(0.0,  rcp.y)).rgb;
    vec3 w  = SampleScreen(id, uv + vec2(-rcp.x, 0.0)).rgb;
    vec3 e  = SampleScreen(id, uv + vec2( rcp.x, 0.0)).rgb;

    vec3 nw = SampleScreen(id, uv + vec2(-rcp.x, -rcp.y)).rgb;
    vec3 ne = SampleScreen(id, uv + vec2( rcp.x, -rcp.y)).rgb;
    vec3 sw = SampleScreen(id, uv + vec2(-rcp.x,  rcp.y)).rgb;
    vec3 se = SampleScreen(id, uv + vec2( rcp.x,  rcp.y)).rgb;

    vec3 min_rgb = min(min(min(n, s), min(w, e)), center_rgb);
    vec3 min_rgb2 = min(min_rgb, min(min(nw, ne), min(sw, se)));
    min_rgb += min_rgb2;

    vec3 max_rgb = max(max(max(n, s), max(w, e)), center_rgb);
    vec3 max_rgb2 = max(max_rgb, max(max(nw, ne), max(sw, se)));
    max_rgb += max_rgb2;

    vec3 rcp_max = 1.0 / max(max_rgb, vec3(1e-5));
    vec3 amp = clamp(min(min_rgb, 2.0 - max_rgb) * rcp_max, 0.0, 1.0);
    amp = sqrt(amp);

    float peak = -1.0 / mix(8.0, 5.0, clamp(sharpness, 0.0, 1.0));
    vec3 weight = amp * peak;
    vec3 rcp_weight = 1.0 / (1.0 + 4.0 * weight);

    vec3 out_rgb = ((n + s + w + e) * weight + center_rgb) * rcp_weight;
    return clamp(out_rgb, 0.0, 1.0);
}
#endif

#if PP_MODE == 4
// AMD FidelityFX FSR 1.0 EASU (12-tap directional Lanczos2 spatial upscaling) + RCAS
void FsrEasuSet(inout vec2 dir, inout float len, vec2 pp, bool biS, bool biT, bool biU, bool biV,
                float lA, float lB, float lC, float lD, float lE) {
    float w = 0.0;
    if (biS) w = (1.0 - pp.x) * (1.0 - pp.y);
    if (biT) w = pp.x * (1.0 - pp.y);
    if (biU) w = (1.0 - pp.x) * pp.y;
    if (biV) w = pp.x * pp.y;

    float dc = lD - lC;
    float cb = lC - lB;
    float lenX = max(abs(dc), abs(cb));
    lenX = lenX > 1e-5 ? (1.0 / lenX) : 0.0;
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = clamp(abs(dirX) * lenX, 0.0, 1.0);
    lenX *= lenX;
    len += lenX * w;

    float ec = lE - lC;
    float ca = lC - lA;
    float lenY = max(abs(ec), abs(ca));
    lenY = lenY > 1e-5 ? (1.0 / lenY) : 0.0;
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = clamp(abs(dirY) * lenY, 0.0, 1.0);
    lenY *= lenY;
    len += lenY * w;
}

void FsrEasuTap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len, float lob, float clp,
                vec3 c) {
    vec2 v;
    v.x = (off.x * dir.x) + (off.y * dir.y);
    v.y = (off.x * -dir.y) + (off.y * dir.x);
    v *= len;
    float d2 = min(dot(v, v), clp);
    float wB = (2.0 / 5.0) * d2 - 1.0;
    float wA = lob * d2 - 1.0;
    wB *= wB;
    wA *= wA;
    wB = (25.0 / 16.0) * wB - (25.0 / 16.0 - 1.0);
    float w = wB * wA;
    aC += c * w;
    aW += w;
}

vec4 ApplyFSR1(int id, vec2 uv, vec2 tex_size, vec2 rcp) {
    vec2 pp = uv * tex_size - 0.5;
    vec2 fp = floor(pp);
    pp -= fp;

    vec2 p0 = (fp + 0.5) * rcp;
    // 12-tap cross-plus-corners neighborhood around (fp)
    vec3 b = SampleScreen(id, p0 + vec2( 0.0, -1.0) * rcp).rgb;
    vec3 c = SampleScreen(id, p0 + vec2( 1.0, -1.0) * rcp).rgb;
    vec3 e = SampleScreen(id, p0 + vec2(-1.0,  0.0) * rcp).rgb;
    vec3 f = SampleScreen(id, p0 + vec2( 0.0,  0.0) * rcp).rgb;
    vec3 g = SampleScreen(id, p0 + vec2( 1.0,  0.0) * rcp).rgb;
    vec3 h = SampleScreen(id, p0 + vec2( 2.0,  0.0) * rcp).rgb;
    vec3 i = SampleScreen(id, p0 + vec2(-1.0,  1.0) * rcp).rgb;
    vec3 j = SampleScreen(id, p0 + vec2( 0.0,  1.0) * rcp).rgb;
    vec3 k = SampleScreen(id, p0 + vec2( 1.0,  1.0) * rcp).rgb;
    vec3 l = SampleScreen(id, p0 + vec2( 2.0,  1.0) * rcp).rgb;
    vec3 n = SampleScreen(id, p0 + vec2( 0.0,  2.0) * rcp).rgb;
    vec3 o = SampleScreen(id, p0 + vec2( 1.0,  2.0) * rcp).rgb;

    float bL = Luma(b), cL = Luma(c), eL = Luma(e), fL = Luma(f);
    float gL = Luma(g), hL = Luma(h), iL = Luma(i), jL = Luma(j);
    float kL = Luma(k), lL = Luma(l), nL = Luma(n), oL = Luma(o);

    vec2 dir = vec2(0.0);
    float len = 0.0;
    FsrEasuSet(dir, len, pp, true,  false, false, false, bL, eL, fL, gL, jL);
    FsrEasuSet(dir, len, pp, false, true,  false, false, cL, fL, gL, hL, kL);
    FsrEasuSet(dir, len, pp, false, false, true,  false, fL, iL, jL, kL, nL);
    FsrEasuSet(dir, len, pp, false, false, false, true,  gL, jL, kL, lL, oL);

    float dir_r = dot(dir, dir);
    bool zro = dir_r < (1.0 / 32768.0);
    dir = zro ? vec2(1.0, 0.0) : (dir * inversesqrt(dir_r));

    len = len * 0.5;
    len *= len;
    float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));
    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
    float clp = 1.0 / lob;

    vec3 min4 = min(min(f, g), min(j, k));
    vec3 max4 = max(max(f, g), max(j, k));

    vec3 aC = vec3(0.0);
    float aW = 0.0;
    FsrEasuTap(aC, aW, vec2( 0.0, -1.0) - pp, dir, len2, lob, clp, b);
    FsrEasuTap(aC, aW, vec2( 1.0, -1.0) - pp, dir, len2, lob, clp, c);
    FsrEasuTap(aC, aW, vec2(-1.0,  0.0) - pp, dir, len2, lob, clp, e);
    FsrEasuTap(aC, aW, vec2( 0.0,  0.0) - pp, dir, len2, lob, clp, f);
    FsrEasuTap(aC, aW, vec2( 1.0,  0.0) - pp, dir, len2, lob, clp, g);
    FsrEasuTap(aC, aW, vec2( 2.0,  0.0) - pp, dir, len2, lob, clp, h);
    FsrEasuTap(aC, aW, vec2(-1.0,  1.0) - pp, dir, len2, lob, clp, i);
    FsrEasuTap(aC, aW, vec2( 0.0,  1.0) - pp, dir, len2, lob, clp, j);
    FsrEasuTap(aC, aW, vec2( 1.0,  1.0) - pp, dir, len2, lob, clp, k);
    FsrEasuTap(aC, aW, vec2( 2.0,  1.0) - pp, dir, len2, lob, clp, l);
    FsrEasuTap(aC, aW, vec2( 0.0,  2.0) - pp, dir, len2, lob, clp, n);
    FsrEasuTap(aC, aW, vec2( 1.0,  2.0) - pp, dir, len2, lob, clp, o);

    vec3 easu_rgb = clamp(aC / max(aW, 1e-5), min4, max4);
    // Gentle RCAS sharpening pass on top of EASU
    vec3 final_rgb = ApplyCAS(id, uv, rcp, easu_rgb, 0.45);
    return vec4(final_rgb, 1.0);
}
#endif

#if PP_MODE == 5
// Subtle Nintendo 3DS LCD pixel grid + RGB subpixel mask
vec4 ApplyLCDGrid(int id, vec2 uv, vec2 tex_size) {
    vec4 src = SampleScreen(id, uv);
    // 3DS textures are rotated 90 deg: top is 240x400 (aspect > 1.5), bottom is 240x320
    vec2 lcd_res = (tex_size.y / max(tex_size.x, 1.0) > 1.5) ? vec2(240.0, 400.0)
                                                             : vec2(240.0, 320.0);
    vec2 cell = fract(uv * lcd_res);
    // Soft grid border mask along pixel boundaries
    float gx = smoothstep(0.0, 0.12, cell.x) * smoothstep(1.0, 0.88, cell.x);
    float gy = smoothstep(0.0, 0.12, cell.y) * smoothstep(1.0, 0.88, cell.y);
    float grid = mix(0.82, 1.0, gx * gy);

    // Subtle RGB subpixel triad along the horizontal screen axis (UV y-axis on rotated 3DS FB)
    vec3 subpixel = vec3(1.0);
    if (cell.y < 0.333) {
        subpixel = vec3(1.04, 0.98, 0.98);
    } else if (cell.y < 0.666) {
        subpixel = vec3(0.98, 1.04, 0.98);
    } else {
        subpixel = vec3(0.98, 0.98, 1.04);
    }

    vec3 out_rgb = clamp(src.rgb * grid * subpixel * 1.08, 0.0, 1.0);
    return vec4(out_rgb, src.a);
}
#endif

#if PP_MODE == 6
// 3DS Color Correction calibrated for modern sRGB / OLED displays
vec4 Apply3DSColorCorrection(int id, vec2 uv) {
    vec4 src = SampleScreen(id, uv);
    // Linearize from 3DS display gamma (~2.0) to linear light
    vec3 lin = pow(max(src.rgb, vec3(0.0)), vec3(2.05));
    // Authentic handheld gamut taming matrix (column-major; each output row sums to 1.00)
    const mat3 color_mat = mat3(
        0.92, 0.05, 0.03,
        0.04, 0.90, 0.06,
        0.04, 0.05, 0.91
    );
    lin = clamp(color_mat * lin, 0.0, 1.0);
    // Encode to sRGB (~2.2) with gentle shadow depth
    vec3 out_rgb = pow(lin, vec3(1.0 / 2.2));
    return vec4(clamp(out_rgb, 0.0, 1.0), src.a);
}
#endif

void main() {
#if PP_MODE == 0
    color = SampleScreen(screen_id_l, frag_tex_coord);
#elif PP_MODE == 1
    vec2 rcp = 1.0 / max(vec2(GetScreenSize(screen_id_l)), vec2(1.0));
    color = ApplyFXAA(screen_id_l, frag_tex_coord, rcp);
#elif PP_MODE == 2
    vec2 rcp = 1.0 / max(vec2(GetScreenSize(screen_id_l)), vec2(1.0));
    vec4 src = SampleScreen(screen_id_l, frag_tex_coord);
    color = vec4(ApplyCAS(screen_id_l, frag_tex_coord, rcp, src.rgb, 0.70), src.a);
#elif PP_MODE == 3
    vec2 rcp = 1.0 / max(vec2(GetScreenSize(screen_id_l)), vec2(1.0));
    vec4 aa = ApplyFXAA(screen_id_l, frag_tex_coord, rcp);
    color = vec4(ApplyCAS(screen_id_l, frag_tex_coord, rcp, aa.rgb, 0.45), aa.a);
#elif PP_MODE == 4
    vec2 tex_size = max(vec2(GetScreenSize(screen_id_l)), vec2(1.0));
    color = ApplyFSR1(screen_id_l, frag_tex_coord, tex_size, 1.0 / tex_size);
#elif PP_MODE == 5
    vec2 tex_size = max(vec2(GetScreenSize(screen_id_l)), vec2(1.0));
    color = ApplyLCDGrid(screen_id_l, frag_tex_coord, tex_size);
#elif PP_MODE == 6
    color = Apply3DSColorCorrection(screen_id_l, frag_tex_coord);
#else
    color = SampleScreen(screen_id_l, frag_tex_coord);
#endif
}
