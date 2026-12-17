#version 450
#ifdef WEBGPU
#extension GL_EXT_samplerless_texture_functions : require
#endif
layout(location = 0) in vec2 texcoord;
layout(location = 1) in vec3 rgb;
layout(location = 2) flat in uint state;
layout(location = 0) out vec4 result;

#ifdef WEBGPU
layout(set = 2, binding = 0) uniform utexture2D vram;
#else
layout(set = 2, binding = 0) uniform usampler2D vram;
#endif
layout(set = 3, binding = 0, std140) uniform Pass {
    uint blend, fade_material;
    vec2 raster_scale, raster_origin;
    uint fade_uv;
    float fade_weight;
} pass;

uint pixel(ivec2 at) {
    return texelFetch(vram, at & ivec2(1023, 511), 0).r;
}

uint texture_index(ivec2 page, ivec2 uv, int mode) {
    int shift = 2 - mode;
    uint word = pixel(page + ivec2(uv.x >> shift, uv.y));
    return (word >> ((uv.x & ((1 << shift) - 1)) * (4 << mode))) & uint(mode == 0 ? 15 : 255);
}

ivec2 texture_page(uint material) {
    return ivec2(int(material & 15u) * 64, int((material >> 4) & 1u) * 256);
}

ivec2 palette_origin(uint material) {
    return ivec2(int((material >> 9) & 63u) * 16, int((material >> 15) & 511u));
}

uint texture_word(uint material, ivec2 uv) {
    int mode = int((material >> 7) & 3u);
    ivec2 page = texture_page(material);
    if (mode >= 2) return pixel(page + uv);
    return pixel(palette_origin(material) + ivec2(int(texture_index(page, uv, mode)), 0));
}

vec3 rgb555(uint word) {
    uvec3 channels = (uvec3(word) >> uvec3(0, 5, 10)) & 31u;
    return vec3(channels * 8u + (channels >> 2));
}

#ifdef TRACK_SHADOWS
layout(location = 3) in vec3 shadow_position;
layout(location = 4) flat in uint shadow_receivers;
struct Shadow { vec4 u, v, caster_plane; uvec4 material; };
struct Glow { vec4 center, across, along; uvec4 receivers, previous_receivers; };
layout(set = 3, binding = 1, std140) uniform RoadLighting {
    Shadow ship[15];
    uint glow_count;
    Glow glows[15];
} road;

vec3 road_shadows(vec3 color) {
    vec4 point = vec4(shadow_position, 1.0);
    for (uint mask = shadow_receivers & 65535u; mask != 0u; mask &= mask - 1u) {
        Shadow shadow = road.ship[findLSB(mask)];
        if (shadow.material.z == 0u || dot(shadow.caster_plane, point) > 0.0) continue;
        vec2 uv = vec2(dot(shadow.u, point), dot(shadow.v, point));
        if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) continue;
        uvec2 bounds = shadow.material.xy;
        vec2 low = vec2(bounds.x & 255u, bounds.x >> 8);
        vec2 high = vec2(bounds.y & 255u, bounds.y >> 8);
        uint word = texture_word(shadow.material.z, ivec2(floor(mix(low, high, uv) + 0.5)) & 255);
        if (word == 0u) continue;
        uvec3 modulation = (uvec3(shadow.material.w) >> uvec3(0, 8, 16)) & 255u;
        vec3 shade = rgb555(word) * vec3(modulation) * (1.0 / (255.0 * 128.0));
        color = (word & 32768u) != 0u ? max(color - shade, vec3(0.0)) : clamp(shade, 0.0, 1.0);
    }
    return color;
}

bool receives_glow(uint face, uvec4 ranges) {
    return any(lessThan(uvec4(face) - (ranges & 65535u), ranges >> 16));
}

vec3 road_glows(vec3 color) {
    uint face = (shadow_receivers >> 16) - 1u;
    for (uint i = 0u; i < road.glow_count; ++i) {
        Glow glow = road.glows[i];
        if (!receives_glow(face, glow.receivers) && !receives_glow(face, glow.previous_receivers)) continue;
        vec3 delta = shadow_position - glow.center.xyz;
        // The four triangles fade linearly from their shared centre.
        float falloff = 1.0 - abs(dot(delta, glow.across.xyz)) - abs(dot(delta, glow.along.xyz));
        if (falloff <= 0.0) continue;
        uvec3 rgb = (uvec3(uint(glow.center.w)) >> uvec3(0, 8, 16)) & 255u;
        color += vec3(rgb) * (falloff / 255.0);
    }
    return color;
}
#endif
#ifndef TRACK_SHADOWS
layout(location = 5) flat in uint atlas_bounds;

ivec4 glyph_bounds() {
    return ivec4((uvec4(atlas_bounds) >> uvec4(0, 8, 16, 24)) & 255u);
}

// Integrate the glyph footprint with transparent texels contributing no
// colour. Clamp to the glyph's own atlas rectangle, not its neighbours.
// At magnification, a one-texel footprint reconstructs smoother edges;
// at minification the screen-pixel footprint integrates every covered texel.
vec4 glyph(uint material, vec2 uv, vec2 width) {
    vec2 lo = uv - width * 0.5, hi = uv + width * 0.5;
    ivec4 bounds = glyph_bounds();
    ivec2 first = max(ivec2(floor(lo)), bounds.xy);
    ivec2 end = min(ivec2(ceil(hi)), bounds.zw);
    vec4 sum = vec4(0.0);
    for (int y = first.y; y < end.y; ++y) {
        for (int x = first.x; x < end.x; ++x) {
            ivec2 p = ivec2(x, y);
            uint word = texture_word(material, p);
            if (word == 0u) continue;
            vec2 cover = min(hi, vec2(p + 1)) - max(lo, vec2(p));
            sum += vec4(rgb555(word) / 255.0, 1.0) * (cover.x * cover.y);
        }
    }
    return sum.a == 0.0 ? vec4(0.0) : vec4(sum.rgb / sum.a, sum.a / (width.x * width.y));
}
#endif
#ifdef MODEL_BLEND
#ifdef WEBGPU
/* SDL's WebGPU backend gives every bound texture two bindings: the texture
 * at 2*slot and a sampler at 2*slot+1. This is fragment sampler slot 1. */
layout(set = 2, binding = 2) uniform texture2D previous_picture;
#else
layout(set = 2, binding = 1) uniform sampler2D previous_picture;
#endif
layout(set = 3, binding = 1, std140) uniform Screen { ivec4 display; } screen;
layout(location = 6) flat in uint fade_state;
layout(location = 7) flat in float fade_weight;
layout(location = 8) flat in uint fade_shift;
#endif
#if !defined(MODEL_BLEND) && !defined(TRACK_SHADOWS) && !defined(SKY_DRAW)
// Smoke and fire: radial position on the sprite, the volume's depth radius
// over its centre's depth, and w: 1 for particles, 0 for other volumes.
layout(location = 6) in vec4 volume;
#ifdef WEBGPU
layout(set = 2, binding = 2) uniform texture2D scene_depth; // fragment sampler slot 1
layout(set = 2, binding = 4) uniform texture2D tile_depth;
#else
layout(set = 2, binding = 1) uniform sampler2D scene_depth;
layout(set = 2, binding = 2) uniform sampler2D tile_depth;
#endif

// The volume's half depth along this sight line, over the centre's depth.
// Near its rim the volume keeps a quarter of its radius, so the rim fades too.
float volume_half() {
    return volume.z * max(0.25, sqrt(max(0.0, 1.0 - dot(volume.xy, volume.xy))));
}

// Soft particles: fade in as the opaque scene falls behind the volume's
// front surface, over a full diameter at any point of the disc, so geometry
// crossing smoke or fire fades it gradually instead of cutting it.
float volume_visible(float scene, float half_depth) {
    return smoothstep(0.0, 1.0, (gl_FragCoord.z / scene - 1.0 + half_depth) / (2.0 * volume.z));
}

layout(location = 12) flat in vec4 flare;

// Standalone lights and stars without an emitting disc.
float flare_visible() {
    ivec2 size = textureSize(scene_depth, 0);
    vec2 centre = (flare.xy * vec2(0.5, -0.5) + 0.5) * vec2(size);
    float spacing = flare.w * 0.5 * float(size.y);
    float open = 0.0, taps = 0.0;
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++) {
            vec2 at = floor(centre + vec2(x, y) * (x * y != 0 ? 0.35355339 : 0.5) * spacing);
            if (any(lessThan(at, vec2(0.0))) || any(greaterThanEqual(at, vec2(size)))) continue;
            taps += 1.0;
            open += float(texelFetch(scene_depth, ivec2(at), 0).r <= flare.z);
        }
    if (taps > 0.0) return open / taps;
    ivec2 edge = ivec2(clamp(centre, vec2(0.0), vec2(size - 1)));
    return float(texelFetch(scene_depth, edge, 0).r <= flare.z);
}
#endif
#if !defined(TRACK_SHADOWS) && !defined(SKY_DRAW)
layout(location = 9) flat in uint contact_range;
layout(location = 10) in vec3 contact_point;
// RContacts: camera-space contact planes (normal, distance) the camera is
// inside of, so distance < 0 and inside is dot(normal, p) > distance.
layout(set = 3, binding = 2, std140) uniform Contacts { vec4 plane[240]; } contacts;
// Contact walls and the volume proxy only bring fragments closer in reverse Z.
// Not on D3D12: DXC requires a centroid SV_Position beside conservative
// depth, and SPIRV-Cross declares it plain.
#ifndef D3D12
layout(depth_greater) out float gl_FragDepth;
#endif

// The depth ratio at which this fragment's ray crosses the nearest of its
// contacts that it lies past or within 1% of; 0 if none. Nothing outside that
// plane may hide it. Crossings at the near end of the depth range are left alone.
float wall_ratio() {
    uint first = contact_range & 65535u, end = first + ((contact_range >> 16) & 255u);
    float nearest = 0.0, limit = 0.97 / gl_FragCoord.z;
    for (uint t = first; t < end; t++) {
        vec4 wall = contacts.plane[t];
        // The ray meets the wall at p / ratio; ratio > 1 is in front of p.
        float ratio = dot(wall.xyz, contact_point) / wall.w;
        if (ratio > 0.99 && ratio > nearest && ratio < limit) nearest = ratio;
    }
    return nearest;
}
#endif

// Reserve the low mantissa bit of D32_FLOAT for visible ship hulls. Track
// rounds down so reverse-Z can still reject hidden fragments early; model
// and effect depth already use depth_greater, so round those up instead.
#if defined(TRACK_SHADOWS) && !defined(D3D12)
layout(depth_less) out float gl_FragDepth;
#endif

#if defined(SKY_DRAW) && defined(DEKO3D) && !defined(SKY_EARLY_Z)
// Keep the regular viewport for clipping on Maxwell. Place the late sky at
// cleared depth explicitly; nearer opaque pixels still occlude it.
layout(depth_less) out float gl_FragDepth;
#endif

void main() {
#ifdef TRACK_SHADOWS
    gl_FragDepth = uintBitsToFloat(floatBitsToUint(gl_FragCoord.z) & ~1u);
#endif
#if defined(SKY_DRAW) && defined(DEKO3D) && !defined(SKY_EARLY_Z)
    gl_FragDepth = 0.0;
#endif
#if !defined(TRACK_SHADOWS) && !defined(SKY_DRAW)
    gl_FragDepth = gl_FragCoord.z;
    // Just in front of the wall it touches. Strictly increasing in the
    // fragment's own depth, so the hull and trails keep their order,
    // coverage, and perspective-correct attributes.
    float wall_depth = wall_ratio() * gl_FragCoord.z;
    if (wall_depth > 0.0)
        gl_FragDepth = max(gl_FragCoord.z, 1.005 * wall_depth + 0.015 * gl_FragCoord.z);
#ifdef MODEL_BLEND
    uint hull = contact_range >> 31;
    gl_FragDepth = uintBitsToFloat(((floatBitsToUint(gl_FragDepth) + (1u - hull)) & ~1u) | hull);
#endif
#endif
    vec3 color = rgb;
#if !defined(MODEL_BLEND) && !defined(TRACK_SHADOWS) && !defined(SKY_DRAW)
    // Smoke and fire test depth at the front of their volume. Translucent
    // ones fade into geometry inside it. Particles fade out from 12 to 8
    // output pixels across.
    float visible = 1.0;
    float across = 1.41421356 / max(length(vec2(dFdx(volume.x), dFdy(volume.x))), 1e-6);
    if (volume.z > 0.0) {
        if (volume.w > 0.0) visible = smoothstep(8.0, 12.0, across);
        float half_depth = volume_half();
        gl_FragDepth = max(gl_FragDepth, min(1.0, gl_FragCoord.z / (1.0 - half_depth)));
        float scene = pass.blend != 0u ? texelFetch(scene_depth, ivec2(gl_FragCoord.xy), 0).r : 0.0;
        if (scene > 0.0) visible *= volume_visible(scene, half_depth);
    }
    if (flare.w > 0.0 && pass.blend != 0u) {
        if (texcoord.y > 0.5) visible *= flare_visible();
        // Scenery affects the source, not individual rays. Only a hull
        // keeps the ordinary depth comparison against the star.
        if (texcoord.x < 0.5 || (floatBitsToUint(texelFetch(tile_depth, ivec2(gl_FragCoord.xy), 0).r) & 1u) == 0u)
            gl_FragDepth = 1.0;
    }
    if (pass.blend == 0u)
        gl_FragDepth = uintBitsToFloat((floatBitsToUint(gl_FragDepth) + 1u) & ~1u);
#endif
#if defined(WEBGPU) && !defined(TRACK_SHADOWS)
    // WGSL requires derivatives before branching on per-primitive state.
    vec2 dx = dFdx(texcoord), dy = dFdy(texcoord);
#endif
#ifndef TRACK_SHADOWS
    if ((state & (1u << 29)) != 0u) {
#ifdef WEBGPU
        result = glyph(state, texcoord, max(abs(dx) + abs(dy), vec2(1.0)));
#else
        result = glyph(state, texcoord, max(fwidth(texcoord), vec2(1.0)));
#endif
        return;
    }
#endif
    vec2 sample_at = texcoord;
    if (pass.raster_scale.x != 0.0) {
        // Sample the same integer picture pixel at any output resolution.
        // Picture-pixel edges are where the rasterizer put the primitives'
        // edges: snapped to 1/256 pixel, a centre on an edge belonging to the
        // cell below or right of it. Rounding error alone must not move a
        // fragment into a neighbouring cell, outside its primitive's texels.
        vec2 at = gl_FragCoord.xy;
        vec2 cell = floor((at - pass.raster_origin) / pass.raster_scale);
        vec2 start = round((pass.raster_origin + cell * pass.raster_scale) * 256.0) * (1.0 / 256.0);
        vec2 end = round((pass.raster_origin + (cell + 1.0) * pass.raster_scale) * 256.0) * (1.0 / 256.0);
        cell += step(end, at) - (1.0 - step(start, at));
        vec2 delta = at - (pass.raster_origin + cell * pass.raster_scale);
#if defined(WEBGPU) && !defined(TRACK_SHADOWS)
        sample_at -= dx * delta.x + dy * delta.y;
#else
        sample_at -= dFdx(texcoord) * delta.x + dFdy(texcoord) * delta.y;
#endif
    }
    const uint TEXTURED = 1u << 24;
    const uint SEMI = 1u << 25;
    const uint CULL = 1u << 26;
    const uint RAW = 1u << 28;
    if ((state & CULL) != 0u && !gl_FrontFacing) discard;
    bool semi = (state & SEMI) != 0u;
    if ((state & TEXTURED) != 0u) {
        vec2 nearest = floor(sample_at + 0.5);
        ivec2 uv = ivec2(nearest) & 255;
#ifdef MODEL_BLEND
        const uint SCREEN = 1u << 30;
        if ((state & SCREEN) != 0u) {
            if (pass.blend != 0u) discard;
            // Both VRAM bank numbers refer to the same previous R picture.
            ivec2 at = ivec2(texture_page(state).x, 0) + uv - screen.display.xy;
            vec3 picture = vec3(0.0);
            if (all(greaterThanEqual(at, ivec2(0))) && all(lessThan(at, screen.display.zw))) {
                vec2 st = (vec2(at) + 0.5) / vec2(screen.display.zw);
                ivec2 p = ivec2(st * vec2(textureSize(previous_picture, 0)));
                picture = texelFetch(previous_picture, p, 0).rgb;
            }
            result = vec4(clamp(picture * rgb * (255.0 / 128.0), 0.0, 1.0), 1.0);
            return;
        }
#endif
        uint word;
        vec3 texel;
#ifdef MODEL_BLEND
        const uint REFLECTOR_SWEEP = 1u << 31;
        bool reflector = (fade_state & REFLECTOR_SWEEP) != 0u;
        if (reflector) {
            // Within each strip of the retail 4-bit map, an index decreases
            // by one per V texel. Recover the fractional position within
            // that strip, then advance it one texel per palette step.
            uint index = texture_index(texture_page(state), uv, 0);
            float band = float(index) + (nearest.y - sample_at.y) + fade_weight;
            int base = int(floor(band));
            ivec2 clut = palette_origin(state);
            vec3 a = rgb555(pixel(clut + ivec2(base & 15, 0)));
            vec3 b = rgb555(pixel(clut + ivec2((base + 1) & 15, 0)));
            texel = mix(a, b, fract(band));
            word = 32768u; // All 16 entries are additive, including black.
        } else
#endif
        {
            word = texture_word(state, uv);
            texel = rgb555(word);
        }
#if !defined(MODEL_BLEND) && !defined(TRACK_SHADOWS) && !defined(SKY_DRAW)
        if (pass.fade_weight > 0.0) {
            ivec2 shift = ivec2(pass.fade_uv & 255u, pass.fade_uv >> 8);
            uint next = texture_word(pass.fade_material, (uv + shift) & 255);
            vec3 shade = (state & RAW) != 0u ? vec3(1.0 / 255.0) : rgb * (1.0 / 128.0);
            // Additive texels leave the backdrop intact; opaque texels cover
            // it in proportion to their weight. Zero contributes neither.
            vec3 colors = mix(clamp(texel * shade, 0.0, 1.0),
                              clamp(rgb555(next) * shade, 0.0, 1.0), pass.fade_weight);
            float cover = mix(float(word != 0u && (word & 32768u) == 0u),
                              float(next != 0u && (next & 32768u) == 0u), pass.fade_weight);
            result = vec4(colors, cover) * visible;
            return;
        }
#endif
#ifdef MODEL_BLEND
        if (!reflector && fade_weight > 0.0) {
            uint next = texture_word(fade_state, (uv + ivec2(fade_shift & 255u, fade_shift >> 8)) & 255);
            if (word != 0u && next != 0u) texel = mix(texel, rgb555(next), fade_weight);
            else if (fade_weight > 0.5) texel = rgb555(next);
            if (fade_weight > 0.5) word = next;
        }
#endif
        if (word == 0u) discard;
        semi = semi && (word & 32768u) != 0u;
        color = texel;
        color *= (state & RAW) != 0u ? vec3(1.0 / 255.0) : rgb * (1.0 / 128.0);
    }
    if (semi != (pass.blend != 0u)) discard;
#ifdef TRACK_SHADOWS
    color = clamp(color, 0.0, 1.0);
    if (gl_FrontFacing) color = road_shadows(color);
    if (shadow_receivers >> 16 != 0u && !semi) color = road_glows(color);
#endif
    float alpha = pass.blend == 1u ? 0.5 : pass.blend == 4u ? 0.25 : 1.0;
#if !defined(MODEL_BLEND) && !defined(TRACK_SHADOWS) && !defined(SKY_DRAW)
    alpha *= visible;
#endif
    result = vec4(clamp(color, 0.0, 1.0), alpha);
}
