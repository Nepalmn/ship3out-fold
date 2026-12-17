#version 450
layout(location = 0) in vec3 position;
layout(location = 1) in vec2 uv;
layout(location = 2) in vec4 color;
layout(location = 3) in uint material;
#ifndef SKY_DRAW
layout(location = 4) in vec4 volume_point;
layout(location = 5) in uint contact;
#endif
#ifdef ADDITIVE_DRAW
layout(set = 0, binding = 0, std430) readonly buffer History { vec4 value[]; } glow;
#endif

layout(set = 1, binding = 0, std140) uniform View {
    vec2 scale;
    vec2 origin;
    float max_depth;
    uint disks, base;
} view;
layout(set = 1, binding = 1, std140) uniform Tile { vec2 scale, shift; } tile;

layout(location = 0) out vec2 texcoord;
layout(location = 1) out vec3 rgb;
layout(location = 2) flat out uint state;
layout(location = 5) flat out uint atlas_bounds;
// DXC packs SV_Position after the varyings. The sky pixel shader must
// see it in the same register, so omit the world-only outputs for sky.
#ifndef SKY_DRAW
layout(location = 6) out vec4 volume;
layout(location = 9) flat out uint contact_range;
layout(location = 10) out vec3 contact_point;
// A flare's light centre on screen, the depth an occluder of it must
// exceed, and its light's radius in screen units; w is 0 for others.
layout(location = 12) flat out vec4 flare;
#endif

void main() {
    texcoord = uv;
    rgb = color.rgb;
    state = material;
    atlas_bounds = packUnorm4x8(color);
#ifndef SKY_DRAW
    volume = volume_point;
    flare = vec4(0.0);
    if (volume_point.w < 0.0) {
        vec4 c = vec4(view.scale * volume_point.xy + view.origin * volume_point.z, 1.0, volume_point.z);
        // The light is a ball as deep as its occlusion tolerance. Compare
        // against copied depth in the world's viewport range, not clip depth.
        float radius = (volume_point.z + volume_point.w) / volume_point.z;
        flare = vec4(c.w > 0.0 ? c.xy / c.w : vec2(1e9), view.max_depth / -volume_point.w,
                     max(abs(view.scale.y) * radius, 1e-9));
        volume = vec4(0.0);
    }
    contact_range = contact;
    contact_point = position;
#endif
    vec4 clip;
    if ((material & (1u << 27)) != 0u) {
        clip = vec4(position, 1.0);
    } else {
        // SDL GPU clip space has depth 0..1. Reverse Z and use an infinite far plane.
        clip = vec4(view.scale * position.xy + view.origin * position.z, 1.0, position.z);
    }
#ifdef ADDITIVE_DRAW
    if (volume_point.w < 0.0) {
        // Alpha encodes stars 1..15, halos 16..30, or a standalone flare.
        int id = int(round(color.a * 255.0));
        bool star = id > 0 && id <= 15;
        uint ship = uint(id - (star ? 1 : 16));
        // These untextured fans reuse UVs for two independent flags:
        // clip rays against hulls, and probe the light centre directly.
        texcoord = vec2(float(star), 1.0);
        if (id != 0 && (view.disks & (1u << ship)) != 0u) {
            float intensity = min(glow.value[view.base + ship].x * 8.0, 1.0);
            rgb *= intensity * (star ? 2.0 : 1.0);
            vec2 shift = uv * (intensity - 1.0);
            clip.xy += view.scale * shift;
            contact_point.xy += shift;
            texcoord.y = 0.0;
        } else if (id > 15) {
            // No emitting disc. Only the star has a fallback.
            rgb = vec3(0.0);
            texcoord.y = 0.0;
        }
    }
#endif
    clip.xy = clip.xy * tile.scale + tile.shift * clip.w;
#ifdef SKY_EARLY_Z
    // The late sky at cleared depth, reverse Z's far value: only untouched
    // pixels pass, and the depth test can run before shading. Drawn only
    // where every vertex is beyond depth 1, so no primitive is clipped.
    clip.z = 0.0;
#endif
    gl_Position = clip;
}
