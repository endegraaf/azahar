// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

//? #version 450

layout(location = 0) in vec2 texcoord;
layout(location = 0) out vec4 color;

layout(set = 0, binding = 0) uniform sampler2D prev_frame;
layout(set = 0, binding = 1) uniform sampler2D curr_frame;
layout(set = 0, binding = 2) uniform sampler2D flow_tex;

layout(push_constant) uniform PushConstants {
    vec2 tex_scale;
    vec2 tex_offset;
    float alpha;
    int mode; // 0 = passthrough (curr), 1 = optical flow, 2 = motion blend, 3 = RIFE composite
    vec2 inv_flow_size;
};

// Component-wise 3-value median for clean outlier rejection.
vec2 median3(vec2 a, vec2 b, vec2 c) {
    return max(min(a, b), min(max(a, b), c));
}

void main() {
    vec4 curr = texture(curr_frame, texcoord);
    if (mode == 0) {
        color = curr;
        return;
    }

    vec4 prev = texture(prev_frame, texcoord);
    float zero_diff = length(curr.rgb - prev.rgb);

    // Static HUD / UI / black border preservation at full native resolution.
    if (zero_diff < 0.012) {
        color = curr;
        return;
    }

    if (mode == 3) {
        // RIFE neural interpolated frame bound in flow_tex (binding 2), composited with
        // full-res static HUD preservation and smooth blending near static/moving edges.
        vec3 rife_rgb = texture(flow_tex, texcoord).rgb;
        float motion_mask = smoothstep(0.012, 0.045, zero_diff);
        color = vec4(mix(curr.rgb, rife_rgb, motion_mask), 1.0);
        return;
    }

    if (mode == 2) {
        // Ultra-light motion blend with scene-cut fallback.
        float cut = smoothstep(0.45, 0.80, zero_diff);
        vec3 blended = mix(prev.rgb, curr.rgb, alpha);
        color = vec4(mix(blended, curr.rgb, cut), 1.0);
        return;
    }

    // Mode 1: Hierarchical Optical Flow bidirectional warp with outlier smoothing.
    vec4 f_c = texture(flow_tex, texcoord);
    vec2 f_l = texture(flow_tex, texcoord + vec2(-inv_flow_size.x, 0.0)).xy;
    vec2 f_r = texture(flow_tex, texcoord + vec2( inv_flow_size.x, 0.0)).xy;
    vec2 f_u = texture(flow_tex, texcoord + vec2(0.0, -inv_flow_size.y)).xy;
    vec2 f_d = texture(flow_tex, texcoord + vec2(0.0,  inv_flow_size.y)).xy;

    // Cross-median removes isolated block mismatches while keeping object edges sharp.
    vec2 med_h = median3(f_l, f_c.xy, f_r);
    vec2 med_v = median3(f_u, f_c.xy, f_d);
    vec2 flow = 0.5 * (med_h + med_v);

    // Respect static-region confidence from flow pass.
    if (f_c.w > 0.75) {
        color = curr;
        return;
    }

    // Clamp max displacement to prevent wild UV excursions on sudden scene transitions.
    float mag = length(flow);
    if (mag > 0.12) {
        flow *= (0.12 / mag);
    }

    vec2 uv_prev = clamp(texcoord - flow * alpha, vec2(0.0), vec2(1.0));
    vec2 uv_curr = clamp(texcoord + flow * (1.0 - alpha), vec2(0.0), vec2(1.0));

    vec3 c_prev = texture(prev_frame, uv_prev).rgb;
    vec3 c_curr = texture(curr_frame, uv_curr).rgb;

    float warp_err = length(c_prev - c_curr);

    // If bidirectional warp disagrees strongly (disocclusion or scene cut), fall back smoothly
    // to the unoccluded current frame to avoid ghosting/tearing.
    float disocc = smoothstep(0.16, 0.42, warp_err);
    // Also check if warping actually improved or matched consistency vs static frame.
    float bad_warp = smoothstep(0.20, 0.45, warp_err - zero_diff * 0.85);
    float fallback = max(disocc, bad_warp);

    vec3 synth = mix(c_prev, c_curr, alpha);
    vec3 out_rgb = mix(synth, curr.rgb, fallback);
    color = vec4(out_rgb, 1.0);
}
