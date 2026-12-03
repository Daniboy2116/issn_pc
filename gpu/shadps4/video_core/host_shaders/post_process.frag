// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

layout (location = 0) in vec2 uv;
layout (location = 0) out vec4 color;

layout (binding = 0) uniform sampler2D texSampler;

layout (push_constant) uniform settings {
    float gamma;
    uint hdr;
    float hdr_gain;
    float hdr_peak_nits;
} pp;

const float cutoff = 0.0031308, a = 1.055, b = 0.055, d = 12.92;
vec3 gamma(vec3 rgb) {
    return mix(
        a * pow(rgb, vec3(1.0 / (2.4 + 1.0 - pp.gamma))) - b,
        d * rgb / pp.gamma,
        lessThan(rgb, vec3(cutoff))
    );
}

const float pq_m1 = 2610.0 / 16384.0;
const float pq_m2 = 2523.0 / 32.0;
const float pq_c1 = 3424.0 / 4096.0;
const float pq_c2 = 2413.0 / 128.0;
const float pq_c3 = 2392.0 / 128.0;

vec3 safePow(vec3 x, float e) {
    return mix(pow(max(x, vec3(1e-30)), vec3(e)), vec3(0.0), lessThanEqual(x, vec3(0.0)));
}

vec3 pqToNits(vec3 e) {
    vec3 p = safePow(clamp(e, 0.0, 1.0), 1.0 / pq_m2);
    vec3 num = max(p - pq_c1, vec3(0.0));
    vec3 den = max(pq_c2 - pq_c3 * p, vec3(1e-6));
    return 10000.0 * safePow(num / den, 1.0 / pq_m1);
}

vec3 nitsToPq(vec3 nits) {
    vec3 y = safePow(clamp(nits / 10000.0, 0.0, 1.0), pq_m1);
    return safePow((pq_c1 + pq_c2 * y) / (1.0 + pq_c3 * y), pq_m2);
}

// Gamma slider on a luminance, then paper white / knee rolloff / peak clamp, then PQ.
// y1 is the scaled luminance in nits; nits is the colour scaled to that luminance already.
vec3 finishHdr(vec3 nits, float y1) {
    float peak = max(pp.hdr_peak_nits, 200.0);
    float knee = 0.75 * peak;
    if (y1 > knee) {
        float over = y1 - knee;
        float headroom = peak - knee;
        float y_out = knee + headroom * (over / (over + headroom));
        nits *= y_out / y1;
    }
    nits = clamp(nits, vec3(0.0), vec3(peak));
    return nitsToPq(nits);
}

// Mode 1: input is PQ BT.2020 (the game's own HDR pass).
vec3 remapHdr(vec3 pq) {
    vec3 nits = pqToNits(pq);
    const float W = 100.0;
    float g = 2.4 / (2.4 + 1.0 - clamp(pp.gamma, 0.1, 2.0));
    float y = max(dot(nits, vec3(0.2627, 0.6780, 0.0593)), 1e-6);
    float y1 = W * pow(y / W, g) * pp.hdr_gain;
    nits *= y1 / y;
    return finishHdr(nits, y1);
}

// Mode 2: input is linear BT.709 SDR, 1.0 = SDR white (the DLSS composite).
vec3 sdrToHdr(vec3 lin709) {
    const mat3 to2020 = mat3(0.6274, 0.0691, 0.0164,
                             0.3293, 0.9195, 0.0880,
                             0.0433, 0.0114, 0.8956);
    vec3 rgb = to2020 * max(lin709, vec3(0.0));
    float g = 2.4 / (2.4 + 1.0 - clamp(pp.gamma, 0.1, 2.0));
    float l = max(dot(rgb, vec3(0.2627, 0.6780, 0.0593)), 1e-6);
    float l1 = pow(l, g);
    // Highlight expansion above 0.7 so HDR highlights still reach the display.
    float peak = max(pp.hdr_peak_nits, 200.0);
    float paper = 100.0 * pp.hdr_gain;
    float t = clamp((l1 - 0.7) / 0.3, 0.0, 1.0);
    float y1 = paper * l1 + max(peak - paper, 0.0) * t * t * t;
    return finishHdr(rgb * (y1 / l), y1);
}

void main() {
    vec4 color_linear = texture(texSampler, uv);
    if (pp.hdr == 2u) {
        color = vec4(sdrToHdr(color_linear.rgb), color_linear.a);
    } else if (pp.hdr != 0u) {
        color = vec4(remapHdr(color_linear.rgb), color_linear.a);
    } else {
        color = vec4(gamma(color_linear.rgb), color_linear.a);
    }
}
