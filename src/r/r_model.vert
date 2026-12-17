#version 450

struct Face {
    uint pose;
    uint material;
    uint corner[4]; // local vertex index, U, V
    uint color[4];
    uint fade_material; // PAL 2X-8X: the next texture frame
    uint fade;          // done | total << 8 PAL updates of this frame | UV shift << 16; 0: none
};
struct Pose {
    vec4 row[3]; // local basis and camera-relative translation
    uint first;
    uint previous;
    float blend;
    uint flags; // resolved (1), shell (32), contact first << 8 | count << 16, hull bit 24
};
layout(set = 0, binding = 0, std430) readonly buffer Points { uvec2 point[]; } points;
layout(set = 0, binding = 1, std430) readonly buffer Faces { Face face[]; } faces;
layout(set = 0, binding = 2, std430) readonly buffer Poses { Pose pose[]; } poses;
layout(set = 1, binding = 0, std140) uniform View {
    vec2 scale;
    vec2 origin;
    vec4 row[3];
    float pal_phase;
} view;
layout(set = 1, binding = 1, std140) uniform Tile { vec2 scale, shift; } tile;

layout(location = 0) out vec2 texcoord;
layout(location = 1) out vec3 rgb;
layout(location = 2) flat out uint state;
layout(location = 5) flat out uint atlas_bounds;
layout(location = 6) flat out uint fade_state;
layout(location = 7) flat out float fade_weight;
layout(location = 8) flat out uint fade_shift;
layout(location = 9) flat out uint contact_range;
layout(location = 10) out vec3 contact_point;

vec3 local_point(uint index) {
    ivec2 w = ivec2(points.point[index]);
    return vec3(bitfieldExtract(w.x, 0, 16), bitfieldExtract(w.x, 16, 16), bitfieldExtract(w.y, 0, 16));
}

void main() {
    uint id = uint(gl_VertexIndex);
    uint face = id >> 2;
    uint k = id & 3u;
    uint corner = faces.face[face].corner[k];
    uint color = faces.face[face].color[k];
    Pose pose = poses.pose[faces.face[face].pose];
    uint vertex = corner & 255u;
    vec3 local = local_point(pose.first + vertex);
    if (pose.previous != 0xffffffffu) {
        vec3 old = local_point(pose.previous + vertex);
        precise vec3 morph = old + (local - old) * pose.blend;
        local = morph;
    }
    precise vec3 p;
    for (int a = 0; a < 3; a++) {
        vec4 r = pose.row[a];
        p[a] = r.w + (r.x * local.x + r.y * local.y + r.z * local.z);
    }
    if ((pose.flags & 1u) == 0u) {
        precise vec3 projected;
        for (int a = 0; a < 3; a++) {
            vec4 r = view.row[a];
            projected[a] = (r.x * p.x + r.y * p.y + r.z * p.z) + r.w;
        }
        p = projected;
    }
    texcoord = vec2((corner >> 8) & 255u, (corner >> 16) & 255u);
    rgb = vec3(uvec3(color, color >> 8, color >> 16) & 255u) * (1.0 / 255.0);
    // PAL 2X-8X: the colour ramps toward its next PAL update; every corner
    // moves as corner 0 does.
    if ((color & (1u << 24)) != 0u) {
        uint first = faces.face[face].color[0];
        vec3 next = vec3(uvec3(faces.face[face].corner[0], faces.face[face].corner[1],
                               faces.face[face].corner[2]) >> 24u);
        rgb += (next - vec3(uvec3(first, first >> 8, first >> 16) & 255u)) * (view.pal_phase / 255.0);
    }
    // Status shells coincide with hull faces. Break the depth tie without
    // bypassing depth tests against the track or the far side of the ship.
    if ((pose.flags & 32u) != 0u && p.z > 1.0)
        p *= max(1.0, p.z - 2.0) / p.z;
    state = faces.face[face].material;
    atlas_bounds = 0u;
    // PAL 2X-8X: the texture frame fades into the next across its PAL updates.
    uint fade = faces.face[face].fade;
    fade_state = faces.face[face].fade_material;
    fade_weight = fade != 0u ? (float(fade & 255u) + view.pal_phase) / float((fade >> 8) & 255u) : 0.0;
    fade_shift = fade >> 16;
    contact_range = ((pose.flags >> 8) & 255u) | (pose.flags & 0xff0000u);
    contact_range |= (pose.flags & (1u << 24)) << 7;
    contact_point = p;
    vec4 clip = vec4(view.scale * p.xy + view.origin * p.z, 1.0, p.z);
    clip.xy = clip.xy * tile.scale + tile.shift * clip.w;
    gl_Position = clip;
}
