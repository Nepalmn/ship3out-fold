#include "../scene/scene_camera.h"
#include "../scene/scene_sprite.h"
#include "r_world.h"
#include "r_track.h"
#include "r_models.h"
#include "r_shader.h"
#include "r_add_vert.h"
#include "r_glow.h"
#include "r_model_frag.h"
#include "r_sky_frag.h"
#include "r_sky_vert.h"
#include "r_model_vert.h"
#include "r_track_frag.h"
#include "r_track_vert.h"
#include "r_world_vert.h"
#include "r_world_frag.h"
#ifdef __SWITCH__
#include "r_sky_early_vert.h"
#include "r_sky_early_frag.h"
#endif

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* R_BACKGROUND is also the base of the depth-free overlay pipelines. */
enum { R_OPAQUE, R_AVERAGE, R_ADD, R_SUBTRACT, R_QUARTER, R_BACKGROUND,
       R_FADE = R_BACKGROUND, R_PIPELINES = R_BACKGROUND * 2 + 1 };
enum { R_SKY = R_PIPELINES };
/* OPAQUE DIAGNOSTIC BEGIN */
enum { R_BACKGROUND_COVERAGE = R_SKY + 1 };
/* OPAQUE DIAGNOSTIC END */
/* The Switch's late sky at cleared depth from its vertex shader, so the depth
 * test runs before shading. Without depth clip: only depth 0 is drawn. */
enum { R_SKY_EARLY = R_SKY + 2 };
/* Runs of late sky quads that alternate between that pipeline and R_SKY. */
enum { R_SKY_RUNS = 16 };
enum { R_CLEAR = 1u << 27, R_RAW = 1u << 28, R_FILTERED = 1u << 29, VRAM_BYTES = SCENE_VRAM_W * SCENE_VRAM_H * 2 };

typedef struct {
    float xyz[3], uv[2];
    uint8_t color[4];
    uint32_t material;
    float volume[4]; /* normalized radial coordinates; depth radius over the centre's depth;
                        1 for particles, which fade out when small, else 0. A flare instead
                        carries its light's centre and, negated, the depth an occluder of
                        that centre must be nearer than */
    uint32_t contact; /* its walls in RContacts, first | count << 16; 0 for none */
} Vertex;

typedef struct {
    uint32_t first, count;
    uint8_t blend, layout;
    bool field;
    uint32_t fade_material, fade_uv;
    float fade_weight, raster_phase;
} OverlayDraw;

typedef struct {
    uint32_t blend, fade_material;
    float raster_scale[2];
    float raster_origin[2];
    uint32_t fade_uv;
    float fade_weight;
} FragmentPass;

typedef struct {
    float projection[4];
    float max_depth;
    uint32_t disks, base;
    float retain;
} WorldCamera;

typedef struct { float centre[4], u[4], v[4]; } RDisk;
typedef struct {
    WorldCamera camera;
    float clip[4];
    RDisk disk[SCENE_SHIP_COUNT];
} RGlowProbe;

typedef struct {
    float center[4], across[4], along[4];
    uint32_t receivers[2][4]; /* low half: first face; high half: face count */
} RRoadGlow;

typedef struct {
    RShadowProjection shadows[SCENE_SHIP_COUNT];
    uint32_t glow_count, pad[3];
    RRoadGlow glows[SCENE_SHIP_COUNT];
} RRoadLighting;

enum { R_LAYOUT_PROJECTED = SCENE_LAYOUT_COUNT, R_LAYOUT_COUNT };
typedef struct { float sx, sy, x, y; } OverlayMap;

typedef struct {
    SDL_Rect clip;
    WorldCamera sky_camera;
    RGlowProbe glow;
    RTrackCamera track_camera;
    RRoadLighting road;
    RTrackRange track;
    RGaps track_gaps;
    RModelCamera model_camera;
    RContacts contacts;
    uint32_t contact_count;
    RContactRanges contact_ranges; /* each ship's walls and keyed contacts in contacts */
    RModelDraws models;
    float lift[SCENE_SHIP_COUNT][3]; /* half-world, then camera space for exhaust */
    unsigned lifted_racers;
    uint32_t first, clear, world, sky, end;
#ifdef __SWITCH__
    /* Where each run of sky quads starts, and whether it takes R_SKY_EARLY.
     * Over R_SKY_RUNS runs, the whole sky takes R_SKY. */
    uint32_t sky_run_first[R_SKY_RUNS];
    bool sky_run_early[R_SKY_RUNS];
    unsigned sky_runs;
#endif
    size_t semi_first, semi_end;
    bool soft; /* translucent smoke, fire or flares read the opaque depth */
    bool flares;
    uint32_t flare_ships;
    uint8_t attachment_clear[3]; /* non-black only for a full-raster solo view */
    size_t overlay_first, overlay_front, overlay_end;
    OverlayMap layout[R_LAYOUT_COUNT];
} DrawView;

struct RWorld {
    SDL_GPUDevice *device;
    SDL_GPUTexture *vram, *scene_depth; /* current depth sampler binding */
    SDL_GPUTexture *empty_screen, *empty_depth;
    SDL_GPUTexture *probe_color, *probe_depth;
    SDL_GPUTextureFormat format;
    int probe_w, probe_h;
    SDL_GPUSampler *sampler;
    SDL_GPUComputePipeline *glow;
    SDL_GPUBuffer *glow_history;
    uint64_t glow_epoch;
    uint32_t glow_generation, glow_serial, glow_disks[SCENE_VIEWS_MAX];
    float glow_phase;
    SDL_GPUGraphicsPipeline *pipeline[R_PIPELINES];
    SDL_GPUGraphicsPipeline *sky;
#ifdef __SWITCH__
    SDL_GPUGraphicsPipeline *sky_early;
#endif
    /* OPAQUE DIAGNOSTIC BEGIN */
    SDL_GPUGraphicsPipeline *coverage;
    /* OPAQUE DIAGNOSTIC END */
    SDL_GPUGraphicsPipeline *resident[R_TRANSIENT][R_BACKGROUND];
    RTrack *track;
    RModels *models;
    SDL_GPUBuffer *vertices;
    SDL_GPUTransferBuffer *vertex_upload, *vram_upload;
    uint32_t vertex_cap;
    SemiDraw *semi;
    size_t semi_cap;
    OverlayDraw *overlays;
    size_t overlay_cap;
    uint64_t uploaded;
};

static SDL_GPUGraphicsPipeline *make_pipeline(RWorld *r, SDL_GPUShader *vert, SDL_GPUShader *frag,
                                              SDL_GPUTextureFormat format, unsigned variant, RGeometry geometry)
{
    const bool world = variant < R_BACKGROUND;
    const bool sky = variant == R_SKY || variant == R_SKY_EARLY;
    /* OPAQUE DIAGNOSTIC BEGIN */
    const bool coverage = variant == R_BACKGROUND_COVERAGE;
    const unsigned blend = sky || coverage ? R_OPAQUE : world ? variant : variant - R_BACKGROUND;
    /* OPAQUE DIAGNOSTIC END */
    const bool semi = blend != R_OPAQUE;
    const bool fade = blend == R_FADE;
    const bool track = geometry == R_TRACK;
    const SDL_GPUVertexAttribute track_attrs[] = {
        { .location = 0, .format = SDL_GPU_VERTEXELEMENTFORMAT_INT3, .offset = offsetof(RTrackVertex, xyz) },
        { .location = 1, .format = SDL_GPU_VERTEXELEMENTFORMAT_UINT, .offset = offsetof(RTrackVertex, fraction) },
        { .location = 2, .format = SDL_GPU_VERTEXELEMENTFORMAT_UINT, .offset = offsetof(RTrackVertex, surface) },
        { .location = 3, .format = SDL_GPU_VERTEXELEMENTFORMAT_UINT, .offset = offsetof(RTrackVertex, uv) },
        { .location = 4, .format = SDL_GPU_VERTEXELEMENTFORMAT_UINT, .offset = offsetof(RTrackVertex, material) },
    };
    return SDL_CreateGPUGraphicsPipeline(r->device, &(SDL_GPUGraphicsPipelineCreateInfo){
        .vertex_shader = vert, .fragment_shader = frag, .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .vertex_input_state = geometry == R_MODEL ? (SDL_GPUVertexInputState){0} : (SDL_GPUVertexInputState){
            .num_vertex_buffers = 1, .vertex_buffer_descriptions = &(SDL_GPUVertexBufferDescription){
                .pitch = track ? sizeof(RTrackVertex) : sizeof(Vertex), .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX },
            .num_vertex_attributes = track ? 5 : 6,
            .vertex_attributes = track ? track_attrs : (SDL_GPUVertexAttribute[]){
                { .location = 0, .format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, .offset = offsetof(Vertex, xyz) },
                { .location = 1, .format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, .offset = offsetof(Vertex, uv) },
                { .location = 2, .format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, .offset = offsetof(Vertex, color) },
                { .location = 3, .format = SDL_GPU_VERTEXELEMENTFORMAT_UINT, .offset = offsetof(Vertex, material) },
                { .location = 4, .format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, .offset = offsetof(Vertex, volume) },
                { .location = 5, .format = SDL_GPU_VERTEXELEMENTFORMAT_UINT, .offset = offsetof(Vertex, contact) },
            },
        },
        .rasterizer_state = { .fill_mode = SDL_GPU_FILLMODE_FILL, .cull_mode = SDL_GPU_CULLMODE_NONE,
                              .front_face = SDL_GPU_FRONTFACE_CLOCKWISE,
                              .enable_depth_clip = variant != R_SKY_EARLY },
        .multisample_state = { .sample_count = SDL_GPU_SAMPLECOUNT_1 },
        /* OPAQUE DIAGNOSTIC BEGIN: probes at far depth pass only over written opaque depth. */
        .depth_stencil_state = { .compare_op = coverage ? SDL_GPU_COMPAREOP_LESS : SDL_GPU_COMPAREOP_GREATER_OR_EQUAL,
                                 .enable_depth_test = world || sky || coverage,
                                 .enable_depth_write = world && blend == R_OPAQUE },
        /* OPAQUE DIAGNOSTIC END */
        .target_info = {
            .color_target_descriptions = &(SDL_GPUColorTargetDescription){ .format = format, .blend_state = {
                /* OPAQUE DIAGNOSTIC BEGIN */
                .enable_color_write_mask = coverage,
                /* OPAQUE DIAGNOSTIC END */
                .enable_blend = semi, .src_color_blendfactor = fade ? SDL_GPU_BLENDFACTOR_ONE : SDL_GPU_BLENDFACTOR_SRC_ALPHA,
                .dst_color_blendfactor = fade || blend == R_AVERAGE ? SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA : SDL_GPU_BLENDFACTOR_ONE,
                .color_blend_op = blend == R_SUBTRACT ? SDL_GPU_BLENDOP_REVERSE_SUBTRACT : SDL_GPU_BLENDOP_ADD,
                .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO, .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
                .alpha_blend_op = SDL_GPU_BLENDOP_ADD } },
            .num_color_targets = 1, .has_depth_stencil_target = true, .depth_stencil_format = R_DEPTH_FORMAT,
        },
    });
}

RWorld *r_world_create(SDL_GPUDevice *device, SDL_GPUTextureFormat format)
{
    RWorld *r = calloc(1, sizeof *r);
    if (!r) { SDL_OutOfMemory(); return NULL; }
    r->device = device;
    r->format = format;
    SDL_GPUShader *vert = r_shader_create(device, R_SHADER_CODE(r_world_vert), (SDL_GPUShaderCreateInfo){
        .stage = SDL_GPU_SHADERSTAGE_VERTEX, .num_uniform_buffers = 2 });
    SDL_GPUShader *frag = vert ? r_shader_create(device, R_SHADER_CODE(r_world_frag), (SDL_GPUShaderCreateInfo){
        .stage = SDL_GPU_SHADERSTAGE_FRAGMENT, .num_samplers = 2, .num_uniform_buffers = 3 }) : NULL;
    SDL_GPUShader *sky_vert = frag ? r_shader_create(device, R_SHADER_CODE(r_sky_vert), (SDL_GPUShaderCreateInfo){
        .stage = SDL_GPU_SHADERSTAGE_VERTEX, .num_uniform_buffers = 2 }) : NULL;
    SDL_GPUShader *sky_frag = sky_vert ? r_shader_create(device, R_SHADER_CODE(r_sky_frag), (SDL_GPUShaderCreateInfo){
        .stage = SDL_GPU_SHADERSTAGE_FRAGMENT, .num_samplers = 1, .num_uniform_buffers = 1 }) : NULL;
    SDL_GPUShader *track_vert = sky_frag ? r_shader_create(device, R_SHADER_CODE(r_track_vert), (SDL_GPUShaderCreateInfo){
        .stage = SDL_GPU_SHADERSTAGE_VERTEX, .num_storage_buffers = 2, .num_uniform_buffers = 2 }) : NULL;
    SDL_GPUShader *track_frag = track_vert ? r_shader_create(device, R_SHADER_CODE(r_track_frag), (SDL_GPUShaderCreateInfo){
        .stage = SDL_GPU_SHADERSTAGE_FRAGMENT, .num_samplers = 1, .num_uniform_buffers = 2 }) : NULL;
    SDL_GPUShader *model_vert = track_frag ? r_shader_create(device, R_SHADER_CODE(r_model_vert), (SDL_GPUShaderCreateInfo){
        .stage = SDL_GPU_SHADERSTAGE_VERTEX, .num_storage_buffers = 3, .num_uniform_buffers = 2 }) : NULL;
    SDL_GPUShader *model_frag = model_vert ? r_shader_create(device, R_SHADER_CODE(r_model_frag), (SDL_GPUShaderCreateInfo){
        .stage = SDL_GPU_SHADERSTAGE_FRAGMENT, .num_samplers = 2, .num_uniform_buffers = 3 }) : NULL;
    SDL_GPUShader *add_vert = model_frag ? r_shader_create(device, R_SHADER_CODE(r_add_vert), (SDL_GPUShaderCreateInfo){
        .stage = SDL_GPU_SHADERSTAGE_VERTEX, .num_storage_buffers = 1, .num_uniform_buffers = 2 }) : NULL;
    bool ok = add_vert &&
              (r->sky = make_pipeline(r, sky_vert, sky_frag, format, R_SKY, R_TRANSIENT));
#ifdef __SWITCH__
    if (ok) {
        SDL_GPUShader *sky_early_vert = r_shader_create(device, R_SHADER_CODE(r_sky_early_vert), (SDL_GPUShaderCreateInfo){
            .stage = SDL_GPU_SHADERSTAGE_VERTEX, .num_uniform_buffers = 2 });
        SDL_GPUShader *sky_early_frag = sky_early_vert ? r_shader_create(device, R_SHADER_CODE(r_sky_early_frag),
            (SDL_GPUShaderCreateInfo){ .stage = SDL_GPU_SHADERSTAGE_FRAGMENT, .num_samplers = 1,
                                       .num_uniform_buffers = 1 }) : NULL;
        ok = sky_early_frag &&
             (r->sky_early = make_pipeline(r, sky_early_vert, sky_early_frag, format, R_SKY_EARLY, R_TRANSIENT));
        if (sky_early_frag) SDL_ReleaseGPUShader(device, sky_early_frag);
        if (sky_early_vert) SDL_ReleaseGPUShader(device, sky_early_vert);
    }
#endif
    for (unsigned i = 0; i < R_PIPELINES && ok; i++)
        ok = (r->pipeline[i] = make_pipeline(r, i == R_ADD ? add_vert : vert, frag, format, i, R_TRANSIENT)) != NULL;
    for (unsigned i = 0; i < R_BACKGROUND && ok; i++)
        ok = (r->resident[R_TRACK][i] = make_pipeline(r, track_vert, track_frag, format, i, R_TRACK)) &&
             (r->resident[R_MODEL][i] = make_pipeline(r, model_vert, model_frag, format, i, R_MODEL));
    /* OPAQUE DIAGNOSTIC BEGIN */
    if (ok && r_profile_opaque_mode() == R_OPAQUE_COVERAGE &&
        !strcmp(SDL_GetGPUDeviceDriver(device), "vulkan"))
        r->coverage = make_pipeline(r, vert, frag, format, R_BACKGROUND_COVERAGE, R_TRANSIENT);
    /* OPAQUE DIAGNOSTIC END */
    if (add_vert) SDL_ReleaseGPUShader(device, add_vert);
    if (model_frag) SDL_ReleaseGPUShader(device, model_frag);
    if (model_vert) SDL_ReleaseGPUShader(device, model_vert);
    if (track_frag) SDL_ReleaseGPUShader(device, track_frag);
    if (track_vert) SDL_ReleaseGPUShader(device, track_vert);
    if (sky_frag) SDL_ReleaseGPUShader(device, sky_frag);
    if (sky_vert) SDL_ReleaseGPUShader(device, sky_vert);
    if (vert) SDL_ReleaseGPUShader(device, vert);
    if (frag) SDL_ReleaseGPUShader(device, frag);
    if (!ok) goto fail;
    if (!(r->track = r_track_create(device))) goto fail;
    if (!(r->models = r_models_create(device))) goto fail;
    const RShaderCode *code = r_shader_code(device, R_SHADER_CODE(r_glow));
    r->glow = SDL_CreateGPUComputePipeline(device, &(SDL_GPUComputePipelineCreateInfo){
        .code = code->code, .code_size = code->size, .entrypoint = code->entrypoint, .format = code->format,
        .num_samplers = 1, .num_readwrite_storage_buffers = 1, .num_uniform_buffers = 1,
        .threadcount_x = 32, .threadcount_y = 1, .threadcount_z = 1 });
    if (!r->glow) goto fail;
    r->glow_history = SDL_CreateGPUBuffer(device, &(SDL_GPUBufferCreateInfo){
        .usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE |
                 SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ,
        .size = SCENE_VIEWS_MAX * SCENE_SHIP_COUNT * 4 * sizeof(float) });
    if (!r->glow_history) goto fail;
    r->vram = SDL_CreateGPUTexture(device, &(SDL_GPUTextureCreateInfo){
        .type = SDL_GPU_TEXTURETYPE_2D, .format = SDL_GPU_TEXTUREFORMAT_R16_UINT, .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER,
        .width = SCENE_VRAM_W, .height = SCENE_VRAM_H, .layer_count_or_depth = 1, .num_levels = 1 });
    if (!r->vram) goto fail;
    /* The model pipeline always binds a second texture, even without screens. */
    r->empty_screen = SDL_CreateGPUTexture(device, &(SDL_GPUTextureCreateInfo){
        .type = SDL_GPU_TEXTURETYPE_2D, .format = format, .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER,
        .width = 1, .height = 1, .layer_count_or_depth = 1, .num_levels = 1 });
    if (!r->empty_screen) goto fail;
    r->sampler = SDL_CreateGPUSampler(device, &(SDL_GPUSamplerCreateInfo){
        .min_filter = SDL_GPU_FILTER_NEAREST, .mag_filter = SDL_GPU_FILTER_NEAREST,
        .mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST,
        .address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE, .address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE });
    if (!r->sampler) goto fail;
    r->vram_upload = SDL_CreateGPUTransferBuffer(device, &(SDL_GPUTransferBufferCreateInfo){
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = VRAM_BYTES });
    if (r->vram_upload) return r;
fail:
    r_world_destroy(r);
    return NULL;
}

void r_world_destroy(RWorld *r)
{
    if (!r) return;
    if (r->vram) SDL_ReleaseGPUTexture(r->device, r->vram);
    if (r->empty_screen) SDL_ReleaseGPUTexture(r->device, r->empty_screen);
    if (r->empty_depth) SDL_ReleaseGPUTexture(r->device, r->empty_depth);
    if (r->probe_color) SDL_ReleaseGPUTexture(r->device, r->probe_color);
    if (r->probe_depth) SDL_ReleaseGPUTexture(r->device, r->probe_depth);
    if (r->sampler) SDL_ReleaseGPUSampler(r->device, r->sampler);
    if (r->glow) SDL_ReleaseGPUComputePipeline(r->device, r->glow);
    if (r->glow_history) SDL_ReleaseGPUBuffer(r->device, r->glow_history);
    if (r->vertices) SDL_ReleaseGPUBuffer(r->device, r->vertices);
    if (r->vertex_upload) SDL_ReleaseGPUTransferBuffer(r->device, r->vertex_upload);
    if (r->vram_upload) SDL_ReleaseGPUTransferBuffer(r->device, r->vram_upload);
    for (unsigned i = 0; i < R_PIPELINES; i++)
        if (r->pipeline[i]) SDL_ReleaseGPUGraphicsPipeline(r->device, r->pipeline[i]);
    if (r->sky) SDL_ReleaseGPUGraphicsPipeline(r->device, r->sky);
#ifdef __SWITCH__
    if (r->sky_early) SDL_ReleaseGPUGraphicsPipeline(r->device, r->sky_early);
#endif
    /* OPAQUE DIAGNOSTIC BEGIN */
    if (r->coverage) SDL_ReleaseGPUGraphicsPipeline(r->device, r->coverage);
    /* OPAQUE DIAGNOSTIC END */
    for (unsigned g = 0; g < R_TRANSIENT; g++)
        for (unsigned i = 0; i < R_BACKGROUND; i++)
            if (r->resident[g][i]) SDL_ReleaseGPUGraphicsPipeline(r->device, r->resident[g][i]);
    r_track_destroy(r->track);
    r_models_destroy(r->models);
    free(r->semi);
    free(r->overlays);
    free(r);
}

static bool prepare_vertices(RWorld *r, uint32_t vertices)
{
    if (vertices > r->vertex_cap) {
        uint32_t cap = r->vertex_cap ? r->vertex_cap : 4096;
        while (cap < vertices) cap *= 2;
        if (r->vertices) SDL_ReleaseGPUBuffer(r->device, r->vertices);
        r->vertices = SDL_CreateGPUBuffer(r->device, &(SDL_GPUBufferCreateInfo){
            .usage = SDL_GPU_BUFFERUSAGE_VERTEX, .size = cap * sizeof(Vertex) });
        if (!r->vertices) return false;
        if (r->vertex_upload) SDL_ReleaseGPUTransferBuffer(r->device, r->vertex_upload);
        r->vertex_upload = SDL_CreateGPUTransferBuffer(r->device, &(SDL_GPUTransferBufferCreateInfo){
            .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = cap * sizeof(Vertex) });
        if (!r->vertex_upload) return false;
        r->vertex_cap = cap;
    }
    return true;
}

static int compare_depth(const void *a, const void *b)
{
    const SemiDraw *left = a, *right = b;
    if ((left->geometry == R_COCKPIT) != (right->geometry == R_COCKPIT))
        return left->geometry == R_COCKPIT ? 1 : -1;
    if (left->depth != right->depth) return left->depth < right->depth ? 1 : -1;
    if (left->geometry != right->geometry) return left->geometry < right->geometry ? -1 : 1;
    return (left->first > right->first) - (left->first < right->first);
}

static void projection(float out[4], unsigned screen, const int16_t geometry[2], const SceneView *view,
                       const SceneField *field, int width, int height, const OverlayMap *map)
{
    out[0] = (2.0f / width) * screen;
    out[1] = (-2.0f / height) * screen;
    out[2] = (2.0f / width) * (geometry[0] + view->offset[0] - field->display[0]) - 1;
    out[3] = 1 - (2.0f / height) * (geometry[1] + view->offset[1] - field->display[1]);
    out[0] *= map->sx;
    out[2] = out[2] * map->sx + map->x;
}

static const uint8_t quad_indices[6] = { 0, 1, 2, 1, 3, 2 };


/* Clip before widening a line: its width is one source pixel even as its
 * endpoints move apart in depth. Interpolate colour at a clipped endpoint. */
static bool effect_line(Vertex out[4], Vertex a, Vertex b, float pixel)
{
    if (a.xyz[2] < 1.0f && b.xyz[2] < 1.0f) return false;
    if (a.xyz[2] < 1.0f || b.xyz[2] < 1.0f) {
        Vertex *near = a.xyz[2] < 1.0f ? &a : &b;
        const Vertex *far = near == &a ? &b : &a;
        const float t = (1.0f - near->xyz[2]) / (far->xyz[2] - near->xyz[2]);
        for (unsigned k = 0; k < 2; k++) near->xyz[k] += t * (far->xyz[k] - near->xyz[k]);
        for (unsigned k = 0; k < 3; k++) near->color[k] += t * ((float)far->color[k] - near->color[k]);
        near->xyz[2] = 1.0f;
    }
    const float dx = b.xyz[0] / b.xyz[2] - a.xyz[0] / a.xyz[2];
    const float dy = b.xyz[1] / b.xyz[2] - a.xyz[1] / a.xyz[2];
    const float length = sqrtf(dx * dx + dy * dy);
    if (length == 0.0f) return false;
    const float scale = 0.5f * pixel / length, x = -dy * scale, y = dx * scale;
    out[0] = out[1] = a;
    out[2] = out[3] = b;
    out[0].xyz[0] -= x * a.xyz[2]; out[1].xyz[0] += x * a.xyz[2];
    out[0].xyz[1] -= y * a.xyz[2]; out[1].xyz[1] += y * a.xyz[2];
    out[2].xyz[0] -= x * b.xyz[2]; out[3].xyz[0] += x * b.xyz[2];
    out[2].xyz[1] -= y * b.xyz[2]; out[3].xyz[1] += y * b.xyz[2];
    return true;
}

typedef struct {
    float rotation[3][3], translation[3], origin[2], magnify;
} EffectProjection;

static EffectProjection effect_projection(const SceneEffectCamera *camera, const SceneView *view,
                                          float pixel)
{
    EffectProjection p;
    for (unsigned a = 0; a < 3; a++) {
        p.translation[a] = camera->translation[a];
        for (unsigned k = 0; k < 3; k++)
            p.rotation[a][k] = camera->rotation[3 * a + k] * (1.0f / 4096);
    }
    for (unsigned a = 0; a < 2; a++)
        p.origin[a] = (camera->geometry[a] * (1.0f / 65536) - view->geometry[a]) * pixel;
    p.magnify = camera->screen * pixel;
    return p;
}

static void effect_live_rotation(EffectProjection *p, const SceneView *base, const SceneView *view,
                                 const float rotation[9])
{
    for (unsigned a = 0; a < 3; a++) {
        const float old_scale = a == 1 ? base->aspect * (1.0f / (256 * 4096)) : 1.0f / 4096;
        const float scale = a == 1 ? view->aspect * (1.0f / (256 * 4096)) : 1.0f / 4096;
        for (unsigned k = 0; k < 3; k++)
            p->rotation[a][k] += rotation[a * 3 + k] * scale - base->rotation[a * 3 + k] * old_scale;
    }
}

static void effect_camera_point(float p[3], const EffectProjection *view, const int32_t xyz[3], float scale)
{
    for (unsigned a = 0; a < 3; a++) {
        const float *m = view->rotation[a];
        p[a] = (m[0] * xyz[0] + m[1] * xyz[1] + m[2] * xyz[2]) * scale + view->translation[a];
    }
}

/* Camera-relative PAL vertex, rigidly attached to a ship's substep pose. */
static void ship_anchor_offset(float offset[3], const int32_t point[3], const SceneRacePose *pose,
                               const SceneView *captured, const SceneView *live)
{
    for (unsigned a = 0; a < 3; ++a) {
        double shift = (double)pose->position[a] + live->position[a] - point[a];
        for (unsigned j = 0; j < 3; ++j)
            shift += pose->rotation[a * 3 + j] * (1.0 / 4096) *
                ((double)point[j] - captured->position[j] - pose->origin[j]);
        offset[a] = (float)shift;
    }
}

static void effect_scene_point(float p[3], const EffectProjection *view, const int32_t point[3],
                                const int32_t *old, const float now_offset[3], const float old_offset[3],
                                float t, float scale)
{
    float relative[3];
    for (unsigned a = 0; a < 3; a++) {
        relative[a] = point[a] + now_offset[a];
        if (old) {
            const float from = old[a] + old_offset[a];
            relative[a] = from + (relative[a] - from) * t;
        }
    }
    for (unsigned a = 0; a < 3; a++) {
        const float *m = view->rotation[a];
        p[a] = (m[0] * relative[0] + m[1] * relative[1] + m[2] * relative[2]) * scale + view->translation[a];
    }
}

static void billboard_offsets(float xy[4][2], const SceneEffect *effect, float roll_delta, float aspect_delta)
{
    const float turn = (effect->billboard.turn - effect->billboard.captured_roll) *
        (SDL_PI_F / 2048) - roll_delta;
    const float w = effect->billboard.width >> 2, h = effect->billboard.height >> 2;
    const float sine = SDL_sinf(turn), cosine = SDL_cosf(turn);
    const float aspect = (effect->billboard.captured_aspect + aspect_delta) * (1.0f / 256);
    const float a = cosine * w, b = sine * w * aspect, c = cosine * h * aspect, d = sine * h;
    xy[0][0] = -a - d; xy[0][1] = c - b;
    xy[1][0] =  a - d; xy[1][1] = b + c;
    xy[2][0] =  d - a; xy[2][1] = -b - c;
    xy[3][0] =  a + d; xy[3][1] = b - c;
}

static void effect_corner(float out[3], const EffectProjection *view, const SceneEffect *effect,
                          const float p[3], unsigned k, const float offset[2], const int32_t pixels[4][2],
                          float pixel, float depth_scale)
{
    float z = p[2] * depth_scale;
    if ((effect->space & SCENE_EFFECT_DECAL) && z > 1.0f)
        z -= SDL_min(8.0f, (z - 1.0f) * 0.02f);
    for (unsigned a = 0; a < 2; a++) {
        float n = p[a] * view->magnify + p[2] * view->origin[a];
        if (offset) n += offset[a] * view->magnify;
        else if (pixels) n += pixels[k][a] * (p[2] * pixel);
        else if (effect->kind == SCENE_EFFECT_FAN) n += effect->sprite.offset[k][a] * view->magnify;
        out[a] = z == p[2] * depth_scale ? n * depth_scale : n * (z / p[2]);
    }
    out[2] = z;
}

/* Moves `centre + shift` along a contact plane's normal until it stands
 * `standoff` inside the plane, if the sprite (of `size`) crosses it. */
static void stand_off(float shift[3], const float centre[3], const RWallPlane *plane, float size, float standoff)
{
    const float *n = plane->normal;
    const float length = SDL_sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (!(length > 0)) return;
    float inside = -plane->distance;
    for (unsigned a = 0; a < 3; a++) inside += n[a] * (centre[a] + shift[a]);
    inside /= length;
    if (inside >= standoff || inside <= -size) return;
    for (unsigned a = 0; a < 3; a++) shift[a] += n[a] / length * (standoff - inside);
}

/* Appends a wall the camera is inside of to the view's contacts. */
static bool add_contact(DrawView *draw, const SceneWallPlane *wall, const SceneView *view, const float rotation[9])
{
    const RWallPlane plane = scene_wall_plane(wall, view, rotation);
    if (!(plane.distance < 0) || draw->contact_count == R_CONTACT_PLANES) return false;
    draw->contacts.plane[draw->contact_count++] = plane;
    return true;
}

/* A key's planes are consecutive. Adjacent particles from one burst
 * usually share the same planes, so reuse the previous range. */
static void add_keyed_contacts(DrawView *draw, const SceneView *view, const float rotation[9],
                               const SceneContact *contacts, size_t count, bool replace_particles)
{
    RContactRanges *ranges = &draw->contact_ranges;
    for (unsigned c = 0, last = 0, last_end = 0, range = 0; c < count && ranges->keyed_count < R_KEYED_CONTACTS;) {
        const uint32_t key = contacts[c].key;
        unsigned end = c + 1;
        while (end < count && contacts[end].key == key) end++;
        if (replace_particles && (key & (15u << 28)) == SCENE_EFFECT_KEY_PARTICLE) {
            c = end;
            continue;
        }
        bool same = end - c == last_end - last;
        for (unsigned k = 0; same && k < end - c; k++)
            same = !memcmp(&contacts[c + k].plane, &contacts[last + k].plane, sizeof(SceneWallPlane));
        if (!same) {
            const uint32_t first = draw->contact_count;
            for (unsigned k = c; k < end; k++) add_contact(draw, &contacts[k].plane, view, rotation);
            range = first | (draw->contact_count - first) << 16;
        }
        if (range >> 16) ranges->keyed[ranges->keyed_count++] = (RKeyedRange){ key, range };
        last = c, last_end = end, c = end;
    }
}

static float road_weight(const DecodedScene *scene, float weight)
{
    if (!scene->remastered.road_previous) return 1;
    if (scene->motion.steps <= 1) return weight;
    if (!scene->remastered.road_paced || scene->step_phase != scene->motion.phase) return 1;
    return SDL_clamp(weight * scene->motion.steps - scene->step_phase, 0, 1);
}

static void road_lighting(RRoadLighting *road, const DecodedScene *scene, const SceneView *view, float weight)
{
    road->glow_count = 0;
    const RRoadSample *sample = &scene->remastered.road_samples[scene->remastered.road_sample][view->view];
    const RRoadSample *previous = &scene->remastered.road_samples[scene->remastered.road_sample ^ 1u][view->view];
    weight = road_weight(scene, weight);
    for (unsigned ship = 0; ship < SCENE_SHIP_COUNT; ++ship) {
        const unsigned bit = 1u << ship;
        if (!(sample->glows & bit)) continue;
        const SceneRoadGlow *now = &sample->glow[ship];
        const SceneRoadGlow *old = weight < 1 && (previous->glows & bit) ? &previous->glow[ship] : now;
        RRoadGlow *glow = &road->glows[road->glow_count];
        float u[3], v[3], uu = 0, uv = 0, vv = 0;
        for (unsigned a = 0; a < 3; ++a) {
            const int64_t origin = (int64_t)old->center[a] + view->position[a];
            glow->center[a] = (float)origin + (float)((int64_t)now->center[a] - old->center[a]) * weight;
            u[a] = (old->across[a] + (now->across[a] - old->across[a]) * weight) * (1.0f / 4096);
            v[a] = (old->along[a] + (now->along[a] - old->along[a]) * weight) * (1.0f / 4096);
            uu += u[a] * u[a];
            uv += u[a] * v[a];
            vv += v[a] * v[a];
        }
        const float det = uu * vv - uv * uv;
        if (det < 0.01f) continue;
        ++road->glow_count;
        /* Dual axes preserve the shape of the fan even on a skewed quad. */
        const float scale = 1.0f / (1280 * det);
        for (unsigned a = 0; a < 3; ++a) {
            glow->across[a] = (vv * u[a] - uv * v[a]) * scale;
            glow->along[a] = (uu * v[a] - uv * u[a]) * scale;
        }
        glow->center[3] = (float)(now->rgb[0] | (uint32_t)now->rgb[1] << 8 | (uint32_t)now->rgb[2] << 16);
        for (unsigned i = 0; i < 4; ++i) {
            glow->receivers[0][i] = now->first[i] | (uint32_t)now->count[i] << 16;
            glow->receivers[1][i] = old != now ? old->first[i] | (uint32_t)old->count[i] << 16 : 0;
        }
    }
}

typedef struct {
    const SceneEffect *glint[SCENE_SHIP_COUNT * SCENE_ROAD_GLINTS];
    float core_radius[SCENE_SHIP_COUNT]; /* projected half-width, before lens scaling */
} RRoadGlints;

static bool road_glint(Vertex quad[4], const DecodedScene *scene, const SceneView *view, const float rotation[9],
                       const SceneEffect *effect, float weight, float core_radius)
{
    const unsigned id = effect->motion_key & 0x0fffffffu;
    const RRoadSample *previous = &scene->remastered.road_samples[scene->remastered.road_sample ^ 1u][view->view];
    const bool blend = weight < 1 && (previous->glints[id % SCENE_ROAD_GLINTS] & (1u << (id / SCENE_ROAD_GLINTS)));
    const int32_t *now = effect->glint.center, *old = blend ? previous->glint[id] : now;
    float relative[3], p[3];
    for (unsigned a = 0; a < 3; ++a)
        relative[a] = ((float)((int64_t)old[a] + view->position[a]) +
                       (float)((int64_t)now[a] - old[a]) * weight) * 0.5f;
    /* Match the track's lens and depth units. No legacy GTE saturation. */
    for (unsigned a = 0; a < 3; ++a) {
        const float *row = rotation + a * 3;
        p[a] = (row[0] * relative[0] + row[1] * relative[1] + row[2] * relative[2]) * (1.0f / 4096);
    }
    p[1] *= view->aspect * (1.0f / 256);
    p[2] += view->distance >> 1;
    if (p[2] < 1.0f) return false;
    const RRoadSample *sample = &scene->remastered.road_samples[scene->remastered.road_sample][view->view];
    /* Keep the authored maximum, but let the far dots shrink at half the
     * exhaust core's rate (equivalent to projecting from half its depth). */
    const float extent = SDL_min(sample->glint_pixels[id] / (float)view->screen, 2 * core_radius) * p[2];
    const uint32_t material = (effect->tpage & 511u) | (effect->clut & 32767u) << 9 |
                              (uint32_t)effect->flags << 24;
    for (unsigned k = 0; k < 4; ++k) {
        quad[k] = (Vertex){
            .xyz = {p[0] + (k & 1 ? extent : -extent), p[1] + (k & 2 ? extent : -extent), p[2]},
            .uv = {effect->uv[k] & 255, effect->uv[k] >> 8},
            .material = material,
        };
        memcpy(quad[k].color, effect->color[0], 3);
    }
    return true;
}

static uint32_t emit_road_glints(RWorld *r, const DecodedScene *scene, const SceneView *view,
                                 const float rotation[9], Vertex *out, uint32_t count,
                                 size_t *semis, float t, const RRoadGlints *road)
{
    const float weight = road_weight(scene, t);
    for (unsigned id = 0; id < SCENE_SHIP_COUNT * SCENE_ROAD_GLINTS; ++id) {
        const SceneEffect *glint = road->glint[id];
        const float radius = road->core_radius[id / SCENE_ROAD_GLINTS];
        Vertex quad[4];
        if (!glint || radius <= 0 || !road_glint(quad, scene, view, rotation, glint, weight, radius))
            continue;
        r->semi[(*semis)++] = (SemiDraw){ count, 6, R_ADD, quad[0].xyz[2], R_TRANSIENT };
        for (unsigned k = 0; k < 6; ++k) out[count++] = quad[quad_indices[k]];
    }
    return count;
}

/* `block`: a substep block's effects, drawn as they are. The scene's
 * SCENE_EFFECT_STEPPED effects are too, unless a block replaces them. */
static uint32_t emit_effects(RWorld *r, const DecodedScene *scene, const DecodedView *rv, const SceneView *view,
                             const float rotation[9], const ResolvedView live_view[2],
                             Vertex *out, uint32_t count, size_t *semis, float t, DrawView *draw,
                             const DecodedEffect *effects, const SceneEffectCamera *cameras,
                             size_t first, size_t end, bool block, RRoadGlints *road)
{
    uint32_t current = UINT32_MAX, scene_camera = UINT32_MAX;
    EffectProjection projection = {0}, scene_projection = {0}, socket_projection = {0};
    const SceneWallPlane *last_wall = NULL;
    RWallPlane wall = {0};
    const SceneView *now = &scene->views[view->view].view;
    const SceneView *past = &scene->previous_views[view->view].view;
    const float pixel = 1.0f / view->screen;
    /* Positive camera roll rotates the billboards in the opposite direction.
     * Read the delta from the same basis that projects their anchors. */
    const float s = rotation[1], c = rotation[4], s0 = now->rotation[1], c0 = now->rotation[4];
    const float roll_delta = s == s0 && c == c0 ? 0 : SDL_atan2f(s * c0 - c * s0, c * c0 + s * s0);
    const bool stepped = scene->motion.steps > 1;
    const float phase = stepped ? (float)scene->motion.phase / scene->motion.steps : 0;
    float now_offset[3], past_offset[3];
    for (unsigned a = 0; a < 3; a++) {
        now_offset[a] = (float)((int64_t)view->position[a] - now->position[a]);
        past_offset[a] = (float)((int64_t)view->position[a] - past->position[a]);
    }
    const bool steps_live = scene->step_phase && scene->step_phase == scene->motion.phase;
    const RStepContacts *floors = &scene->remastered.private_floors[block][rv->view.view];
    size_t floor_at = 0;
    for (size_t i = first; i < end; i++) {
        const DecodedEffect *record = &effects[i];
        const SceneEffect *src = &record->draw;
        const bool fresh = block || (src->space & SCENE_EFFECT_STEPPED);
        if (fresh && !block && steps_live) continue;
        if (src->kind == SCENE_EFFECT_ROAD_GLOW) continue;
        if (src->kind == SCENE_EFFECT_ROAD_GLINT) {
            road->glint[src->motion_key & 0x0fffffffu] = src;
            continue;
        }
        const uint32_t group = src->motion_key & (15u << 28);
        const unsigned layer = (src->motion_key >> 20) & 255u;
        const unsigned ship = layer / SCENE_EXHAUST_LAYERS;
        if (current != record->camera) {
            current = record->camera;
            scene_camera = UINT32_MAX;
            projection = effect_projection(&cameras[current], view, pixel);
        }
        const bool billboard = src->kind == SCENE_EFFECT_BILLBOARD;
        const bool sprite = src->kind >= SCENE_EFFECT_PIXELS;
        const float input_scale = src->space & SCENE_EFFECT_HALF ? 0.5f : 1.0f;
        /* The GTE uses full-scale depth for model matrices and single-point
         * effects. Track geometry uses half-scale coordinates. Normalize
         * before depth testing without changing the projected shape. */
        const float depth_scale = src->space & SCENE_EFFECT_HALF ? 1.0f : 0.5f;
        const uint32_t material = (src->tpage & 511u) | (src->clut & 32767u) << 9 |
                                  (uint32_t)src->flags << 24;
        const bool plasma = group == SCENE_EFFECT_KEY_PLASMA;
        const bool moving_weapon = group == SCENE_EFFECT_KEY_WEAPON || plasma;
        const float weight = fresh ? 1 : stepped && moving_weapon ? 1 + phase :
            stepped && src->motion_key ? phase : t;
        const DecodedEffect *old = weight != 1 && src->motion_key ?
            scene_previous_effect(scene, rv->view.view, src->motion_key) : NULL;
        if (old && (old->draw.kind != src->kind || old->draw.corners != src->corners ||
                    old->draw.space != src->space)) old = NULL;
        const bool wall_effect = src->space & SCENE_EFFECT_WALL;
        const bool volume = src->space & SCENE_EFFECT_VOLUME;
        /* Full emits particles and their floors in ascending slot order.
         * They only affect CPU stand-off, never the GPU's shared planes. */
        const bool supplemental = group == SCENE_EFFECT_KEY_PARTICLE && (src->motion_key & SCENE_EFFECT_PRIVATE);
        if (supplemental)
            while (floor_at < floors->count && floors->planes[floor_at].key < src->motion_key) ++floor_at;
        const bool has_floor = supplemental && floor_at < floors->count && floors->planes[floor_at].key == src->motion_key;
        const uint32_t keyed = plasma ?
            r_contact_range(&draw->contact_ranges, (src->motion_key & ~63u) | SCENE_PLASMA_WALLS) :
            src->motion_key && !supplemental && group != SCENE_EFFECT_KEY_EXHAUST ?
                r_contact_range(&draw->contact_ranges, src->motion_key) : 0;
        const uint32_t floor = plasma ?
            r_contact_range(&draw->contact_ranges, (src->motion_key & ~63u) | SCENE_PLASMA_FLOOR) : 0;
        const unsigned sub = layer % SCENE_EXHAUST_LAYERS;
        const bool engine = group == SCENE_EFFECT_KEY_EXHAUST && ship < SCENE_SHIP_COUNT;
        const uint32_t flare_floor = engine && sub == SCENE_EXHAUST_FLARE ?
            r_contact_range(&draw->contact_ranges, (src->motion_key & 0xfff00000u) | SCENE_EXHAUST_FLOOR) : 0;
        /* A fresh record was drawn at its own substep's pose already. */
        const SceneRacePose *exhaust = group == SCENE_EFFECT_KEY_EXHAUST && !fresh ?
            scene_live_pose(&scene->motion, layer / SCENE_EXHAUST_LAYERS) : NULL;
        const bool wing_strip = engine && (sub == SCENE_EXHAUST_TIP0 || sub == SCENE_EXHAUST_TIP1);
        const bool lifted = engine && (draw->lifted_racers & (1u << ship));
        const bool socket = src->space & SCENE_EFFECT_SOCKET;
        const bool moving_camera = socket || fresh || live_view || exhaust || wall_effect || keyed ||
            billboard || (weight != 1 && src->motion_key);
        if (socket) {
            if (!socket_projection.magnify) {
                /* Exterior hull depth is in half world units. Convert the
                 * lens bias back to full units before projecting the fan. */
                socket_projection.translation[2] = stepped ? 2 * (view->distance >> 1) : view->distance;
                socket_projection.magnify = 1;
                for (unsigned a = 0; a < 3; a++) {
                    const float scale = a == 1 ? view->aspect * (1.0f / (256 * 4096)) : 1.0f / 4096;
                    for (unsigned k = 0; k < 3; k++) socket_projection.rotation[a][k] = rotation[a * 3 + k] * scale;
                }
            }
        } else if (moving_camera && scene_camera != current) {
            scene_camera = current;
            scene_projection = projection;
            if (live_view) {
                effect_live_rotation(&scene_projection, now, view, rotation);
            } else {
                for (unsigned a = 0; a < 3; a++) {
                    const float scale = a == 1 ? view->aspect * (1.0f / (256 * 4096)) : 1.0f / 4096;
                    for (unsigned k = 0; k < 3; k++)
                        scene_projection.rotation[a][k] = rotation[a * 3 + k] * scale;
                }
            }
            scene_projection.translation[2] += (view->distance >> 1) - (now->distance >> 1);
            scene_projection.magnify += (view->screen - now->screen) * pixel;
        }
        Vertex corner[4] = {0};
        if (wall_effect && (!last_wall || memcmp(last_wall, &src->wall, sizeof *last_wall))) {
            last_wall = &src->wall;
            wall = scene_wall_plane(last_wall, view, rotation);
        }
        /* Exhaust shares its ship's walls. */
        const uint32_t contact = group == SCENE_EFFECT_KEY_EXHAUST && ship < SCENE_SHIP_COUNT ?
            draw->contact_ranges.ship[ship] : 0;
        const EffectProjection *project = socket ? &socket_projection : moving_camera ? &scene_projection : &projection;
        float p[3], depth = 0;
        float front_z = INFINITY, radius_sq = 0;
        float shape[4][2];
        int32_t sized[4][2];
        const int32_t (*pixels)[2] = src->kind == SCENE_EFFECT_PIXELS ? src->sprite.offset : NULL;
        /* Only the hot fan pulses with PAL page parity. Blend matching rim
         * vertices in fan space, independently of the live nozzle and lens. */
        const bool pulse = stepped && old && engine && sub == SCENE_EXHAUST_HOT && src->kind == SCENE_EFFECT_FAN;
        if (pulse)
            for (unsigned k = 0; k < src->corners; ++k)
                for (unsigned a = 0; a < 2; ++a) {
                    const float before = old->draw.sprite.offset[k][a];
                    shape[k][a] = before + (src->sprite.offset[k][a] - before) * weight;
                }
        if (billboard) billboard_offsets(shape, src, roll_delta, view->aspect - now->aspect);
        for (unsigned k = 0; k < src->corners; k++) {
            if (!sprite || !k) {
                const int32_t *point = billboard ? src->billboard.anchor : sprite ? src->sprite.anchor : src->xyz[k];
                /* Four quads per link, leading ring first. Only the very
                 * first ring turns with the hull. The wake stays in world space. */
                const bool wing_head = !wing_strip || ((src->motion_key & 0xfffffu) < 4 && k < 2);
                const bool attached = exhaust && (!stepped || wing_head);
                const int32_t *before = !old || attached ? NULL :
                    billboard ? old->draw.billboard.anchor : sprite ? old->draw.sprite.anchor : old->draw.xyz[k];
                if (moving_camera) {
                    /* New effects need the same moving camera as their
                     * source geometry, even without history. */
                    float offset[3];
                    const float *shift = now_offset;
                    if (attached && (scene->motion.phase || exhaust->pitch_fraction)) {
                        ship_anchor_offset(offset, point, exhaust, now, view);
                        shift = offset;
                    }
                    effect_scene_point(p, project, point, before, shift, past_offset, weight, input_scale);
                } else {
                    effect_camera_point(p, &projection, point, input_scale);
                }
                /* Ribbon keys pack one five-bit vertex index per corner.
                 * Only indices 0..3 belong to the current nozzle ring. */
                if (lifted && wing_head && (sub != SCENE_EXHAUST_RIBBON || ((src->motion_key >> (5 * k)) & 31u) < 4))
                    for (unsigned a = 0; a < 3; ++a) p[a] += draw->lift[ship][a] / depth_scale;
                if (src->kind == SCENE_EFFECT_SIZED) {
                    /* Size follows the same interpolated eye and anchor as
                     * the quad. A sprite behind the near plane has no size. */
                    if (p[2] * depth_scale < 1.0f) break;
                    const int32_t z = p[2] >= (float)INT32_MAX ? INT32_MAX : (int32_t)p[2];
                    scene_sprite_offsets(sized, &src->sprite.scale, z, view->screen, -1);
                    pixels = sized;
                }
            }
            effect_corner(corner[k].xyz, project, src, p, k, billboard || pulse ? shape[k] : NULL,
                          pixels, pixel, depth_scale);
            const float z = corner[k].xyz[2];
            if (volume && z > 1.0f) {
                const float x = billboard ? shape[k][0] * project->magnify * depth_scale :
                    pixels[k][0] * z * pixel;
                const float y = billboard ? shape[k][1] * project->magnify * depth_scale :
                    pixels[k][1] * z * pixel;
                front_z = z;
                radius_sq = SDL_max(radius_sq, x * x + y * y);
                corner[k].volume[0] = x;
                corner[k].volume[1] = y;
            }
            corner[k].uv[0] = src->uv[k] & 255;
            corner[k].uv[1] = src->uv[k] >> 8;
            if (old)
                for (unsigned a = 0; a < 3; a++) {
                    const uint8_t from = old->draw.color[k][a];
                    corner[k].color[a] = (uint8_t)(from + (src->color[k][a] - from) * SDL_min(weight, 1.0f) + 0.5f);
                }
            else memcpy(corner[k].color, src->color[k], 3);
            corner[k].color[3] = 0;
            corner[k].material = material;
            corner[k].contact = contact;
            depth += corner[k].xyz[2];
        }
        const unsigned face = src->motion_key & 0xfffffu;
        if (engine && sub == SCENE_EXHAUST_CORE && (face == 0 || face == 3) && src->kind == SCENE_EFFECT_POLY) {
            /* The first fan is the solid white disc. Its first and fourth
             * spokes span the nozzle plane, including live pitch and lift. */
            RDisk *disk = &draw->glow.disk[ship];
            float *axis = face ? disk->v : disk->u;
            for (unsigned a = 0; a < 3; ++a) {
                disk->centre[a] = corner[0].xyz[a];
                axis[a] = corner[1].xyz[a] - corner[0].xyz[a];
            }
            draw->glow.camera.disks |= 1u << ship;
        }
        /* Standalone flares probe the light's centre with 64 GTE units
         * of clearance. A nozzle disc supplies its own brightness taps. */
        if (src->space & SCENE_EFFECT_FLARE) {
            float centre[3] = { corner[0].xyz[0], corner[0].xyz[1], corner[0].xyz[2] };
            if (sprite) {
                for (unsigned a = 0; a < 3; a++) centre[a] = p[a] * depth_scale;
                if (flare_floor) {
                    /* The legacy star keeps its floor-adjusted centre probe. */
                    float shift[3] = {0};
                    const uint32_t first = flare_floor & 65535u;
                    for (uint32_t i = first; i < first + (flare_floor >> 16); ++i)
                        stand_off(shift, centre, &draw->contacts.plane[i], 128.0f, 6.0f);
                    for (unsigned a = 0; a < 3; a++) centre[a] += shift[a];
                }
                for (unsigned a = 0; a < 2; a++)
                    centre[a] = centre[a] * project->magnify + centre[2] * project->origin[a];
            }
            const float occluder = -SDL_max(centre[2] - 64.0f * depth_scale, 1e-3f);
            for (unsigned k = 0; k < src->corners; k++) {
                memcpy(corner[k].volume, centre, sizeof centre);
                corner[k].volume[3] = occluder;
                /* Untextured additive fans have free alpha and UV fields.
                 * Scale about the actual socket, not the floor-biased probe.
                 * The orange outer halo changes brightness but not radius. */
                if (engine && sub <= SCENE_EXHAUST_HOT && src->kind == SCENE_EFFECT_FAN) {
                    draw->flare_ships |= 1u << ship;
                    corner[k].color[3] = ship + 1 + (sub == SCENE_EXHAUST_FLARE ? 0 : SCENE_SHIP_COUNT);
                    for (unsigned a = 0; a < 2; ++a)
                        corner[k].uv[a] = sub == SCENE_EXHAUST_OUTER ? 0 :
                            (pulse ? shape[k][a] : src->sprite.offset[k][a]) * project->magnify * depth_scale;
                }
            }
        }
        if (sprite && corner[0].xyz[2] < 1.0f) continue;
        if ((src->space & SCENE_EFFECT_FLARE) && src->kind == SCENE_EFFECT_FAN &&
            group == SCENE_EFFECT_KEY_EXHAUST && layer % SCENE_EXHAUST_LAYERS == SCENE_EXHAUST_FLARE &&
            ship < SCENE_SHIP_COUNT) {
            /* The first two vertices are the full-brightness base across the
             * core; the long, faded tip is not part of the core's width. */
            const float width = SDL_fabsf((float)src->sprite.offset[1][0] - src->sprite.offset[0][0]);
            road->core_radius[ship] = 0.5f * width * project->magnify / p[2];
        }
        float radius = 0, extent = 0;
        if (front_z != INFINITY && radius_sq > 0) {
            const bool particle = src->space & SCENE_EFFECT_PARTICLE;
            /* Past its native size floor a particle keeps shrinking with
             * perspective instead of holding its floor in source pixels. */
            const float far = particle && src->shrink_depth > 0 ?
                front_z / (depth_scale * (float)src->shrink_depth) : 0;
            const float shrink = far > 1 ? 1 / far : 1;
            extent = SDL_sqrtf(radius_sq);
            if (shrink < 1) {
                float centre[2] = { 0, 0 };
                for (unsigned k = 0; k < src->corners; k++)
                    for (unsigned a = 0; a < 2; a++) centre[a] += corner[k].xyz[a] / src->corners;
                for (unsigned k = 0; k < src->corners; k++)
                    for (unsigned a = 0; a < 2; a++)
                        corner[k].xyz[a] = centre[a] + (corner[k].xyz[a] - centre[a]) * shrink;
            }
            radius = extent * shrink;
        }
        /* Like Unreal's explosions (HitLocation + HitNormal * 16), it stands
         * off the surfaces it touches along their normals, until at most a
         * third of it is past them. Like Unreal's offset, the move is bounded,
         * so a burst's big glow sits low on its flames and the soft fade takes
         * what it leaves past the surface. Depth and the fade do the rest. */
        enum { STAND_OFF_REACH = 150 }; /* half-scale units */
        const bool walled = wall_effect && wall.distance < 0;
        if (walled || keyed || has_floor) {
            float centre[3] = { 0, 0, 0 }, shift[3] = { 0, 0, 0 }, size_sq = 0;
            for (unsigned k = 0; k < src->corners; k++)
                for (unsigned a = 0; a < 3; a++) centre[a] += corner[k].xyz[a] / src->corners;
            for (unsigned k = 0; k < src->corners; k++) {
                float d_sq = 0;
                for (unsigned a = 0; a < 3; a++) {
                    const float d = corner[k].xyz[a] - centre[a];
                    d_sq += d * d;
                }
                size_sq = SDL_max(size_sq, d_sq);
            }
            const float size = SDL_sqrtf(size_sq);
            if (walled) stand_off(shift, centre, &wall, size, size / 3);
            for (uint32_t t = keyed & 65535u; t < (keyed & 65535u) + (keyed >> 16); t++)
                stand_off(shift, centre, &draw->contacts.plane[t], size, size / 3);
            if (has_floor) {
                do {
                    const RWallPlane plane = scene_wall_plane(&floors->planes[floor_at++].plane, view, rotation);
                    if (plane.distance < 0) stand_off(shift, centre, &plane, size, size / 3);
                } while (floor_at < floors->count && floors->planes[floor_at].key == src->motion_key);
            }
            const float moved = SDL_sqrtf(shift[0] * shift[0] + shift[1] * shift[1] + shift[2] * shift[2]);
            const float keep = moved > STAND_OFF_REACH ? STAND_OFF_REACH / moved : 1;
            for (unsigned a = 0; a < 3; a++) shift[a] *= keep;
            for (unsigned k = 0; k < src->corners; k++)
                for (unsigned a = 0; a < 3; a++) corner[k].xyz[a] += shift[a];
            depth += shift[2] * src->corners;
            front_z += shift[2];
        }
        if (floor) {
            /* Unlike a burst, a flying core clears the entire road plane.
             * Test the actual quad in camera space, not its diagonal radius. */
            for (uint32_t t = floor & 65535u; t < (floor & 65535u) + (floor >> 16); t++) {
                const RWallPlane *plane = &draw->contacts.plane[t];
                const float *n = plane->normal;
                const float length_sq = n[0] * n[0] + n[1] * n[1] + n[2] * n[2];
                const float x = n[0] / project->magnify, y = n[1] / project->magnify;
                const float z = n[2] - x * project->origin[0] - y * project->origin[1];
                float lowest = INFINITY;
                for (unsigned k = 0; k < src->corners; k++) {
                    const float *q = corner[k].xyz;
                    lowest = SDL_min(lowest, x * q[0] + y * q[1] + z * q[2] - plane->distance);
                }
                if (lowest >= 0) continue;
                const float lift = -lowest / length_sq, dz = n[2] * lift;
                const float dx = n[0] * lift * project->magnify + project->origin[0] * dz;
                const float dy = n[1] * lift * project->magnify + project->origin[1] * dz;
                for (unsigned k = 0; k < src->corners; k++) {
                    corner[k].xyz[0] += dx;
                    corner[k].xyz[1] += dy;
                    corner[k].xyz[2] += dz;
                }
                depth += dz * src->corners;
                front_z += dz;
            }
            if (corner[0].xyz[2] < 1.0f) continue;
        }
        if (radius > 0) {
            const bool particle = src->space & SCENE_EFFECT_PARTICLE;
            const float thickness = SDL_min(radius, front_z * 0.25f);
            for (unsigned k = 0; k < src->corners; k++) {
                corner[k].volume[0] /= extent;
                corner[k].volume[1] /= extent;
                corner[k].volume[2] = thickness / front_z;
                corner[k].volume[3] = particle ? 1 : 0;
            }
        }
        const uint32_t blend = 1u + ((src->tpage >> 5) & 3u);
        if (src->kind == SCENE_EFFECT_LINE) {
            for (unsigned k = 1; k < src->corners; k++) {
                Vertex quad[4];
                if (!effect_line(quad, corner[k - 1], corner[k], pixel)) continue;
                if (src->flags & SCENE_DRAW_SEMI)
                    r->semi[(*semis)++] = (SemiDraw){ count, 6, blend, (quad[0].xyz[2] + quad[2].xyz[2]) * 0.5f, R_TRANSIENT };
                for (unsigned j = 0; j < 6; j++) out[count++] = quad[quad_indices[j]];
            }
            continue;
        }
        const uint32_t n = src->corners == 4 ? 6 : 3;
        if (src->flags & SCENE_DRAW_SEMI) {
            const bool flare = src->space & SCENE_EFFECT_FLARE;
            /* Flares draw over the world's translucency, far ones first. */
            const float key = flare ? -(float)src->corners / SDL_max(depth, 1e-3f) : depth / src->corners;
            r->semi[(*semis)++] = (SemiDraw){ count, n, blend, key, flare ? R_FLARE : R_TRANSIENT };
            draw->flares |= flare;
            draw->soft |= volume;
        }
        for (unsigned k = 0; k < n; k++) out[count++] = corner[quad_indices[k]];
    }
    return count;
}

static void push_overlay(RWorld *r, size_t start, size_t *used, OverlayDraw draw)
{
    if (*used != start) {
        OverlayDraw *last = &r->overlays[*used - 1];
        if (draw.blend != R_FADE && last->blend == draw.blend && last->field == draw.field && last->layout == draw.layout &&
            last->raster_phase == draw.raster_phase && last->first + last->count == draw.first) {
            last->count += draw.count;
            return;
        }
    }
    r->overlays[(*used)++] = draw;
}

static uint32_t emit_hud_digits(RWorld *r, const SceneHudDigits *digits, const SceneRacePlayer *player,
                                const DecodedScene *scene, const DecodedView *view, const DrawView *frame,
                                Vertex *out, uint32_t count, size_t start, size_t *used, float sx, float sy)
{
    uint32_t value = digits->value;
    if (player) {
        if (digits->source == SCENE_HUD_SPEED)
            value = player->speed_hundredths;
        else if (digits->source == SCENE_HUD_RACE_CLOCK)
            value += player->clock_advance;
        else
            value -= SDL_min(value, player->clock_advance);
    }
    const bool precise = (view->view.hud_flags & SCENE_HUD_PRECISE) && digits->source != SCENE_HUD_SPEED;
    unsigned milliseconds = 0;
    if (precise) {
        uint64_t time_ms = (uint64_t)value * 10;
        if (digits->source == SCENE_HUD_CHECK_CLOCK) {
            if (view->view.hud_flags & SCENE_HUD_CHECK_RUNNING)
                time_ms -= SDL_min(time_ms, scene->remastered.hud_clock_ms);
        } else if (view->view.hud_flags & SCENE_HUD_RACE_RUNNING) {
            time_ms += scene->remastered.hud_clock_ms;
        }
        value = time_ms / 10;
        milliseconds = time_ms % 10;
    }
    uint8_t codes[SCENE_HUD_DIGIT_LIMIT];
    unsigned n, first_digit = 0;
    unsigned fraction = SCENE_HUD_DIGIT_LIMIT;
    if (digits->format == SCENE_HUD_TIME || digits->format == SCENE_HUD_LAP) {
        const uint32_t seconds = value / 100 % 60;
        codes[0] = value / 6000 % 10;
        codes[1] = 10;
        codes[2] = seconds / 10;
        codes[3] = seconds % 10;
        n = 4;
        if (digits->format == SCENE_HUD_LAP) {
            codes[4] = 11;
            codes[5] = value / 10 % 10;
            codes[6] = value % 10;
            n = 7;
            fraction = 5;
        }
    } else if (digits->format == SCENE_HUD_FRACTION) {
        codes[0] = value / 10 % 10;
        codes[1] = value % 10;
        n = 2;
        fraction = 0;
    } else {
        uint32_t whole = SDL_min(value / 100, 99999u);
        first_digit = SCENE_HUD_DIGIT_LIMIT - 3;
        codes[first_digit] = 11;
        codes[first_digit + 1] = value / 10 % 10;
        codes[first_digit + 2] = value % 10;
        do {
            codes[--first_digit] = whole % 10;
            whole /= 10;
        } while (whole || first_digit > SCENE_HUD_DIGIT_LIMIT - 6);
        n = SCENE_HUD_DIGIT_LIMIT;
    }
    if (precise && fraction != SCENE_HUD_DIGIT_LIMIT) codes[n++] = milliseconds;
    // Keep a third digit clear of the adjacent lap markers and split-screen widgets.
    const bool compact = precise && (digits->format == SCENE_HUD_LAP || scene->view_count > 1);
    const uint8_t layout = digits->layout;
    const OverlayMap *map = &frame->layout[layout];
    float x = view->view.offset[0] - scene->field.display[0] + digits->x - 1;
    const float y = view->view.offset[1] - scene->field.display[1] + digits->y;
    const uint32_t material = R_CLEAR | (digits->tpage & 511u) | (digits->clut & 32767u) << 9 |
        (uint32_t)digits->flags << 24;
    const uint32_t first = count;
    for (unsigned d = first_digit; d < n; d++) {
        const uint8_t *glyph = digits->glyph[codes[d]];
        const bool filtered = compact && d >= fraction;
        const float scale = filtered ? 2.0f / 3 : 1;
        for (unsigned k = 0; k < 6; k++) {
            const unsigned corner = quad_indices[k];
            const bool right = corner & 1, bottom = corner & 2;
            const float px = x + (right ? (glyph[2] * 2 + 1) * scale : 0);
            const float py = y + (bottom ? digits->height : 0);
            out[count] = (Vertex){ .material = material | (filtered ? R_FILTERED : 0), .color = {128, 128, 128},
                .xyz = { (px * sx - 1) * map->sx + map->x, (1 - py * sy) * map->sy + map->y, 0 },
                .uv = { (uint8_t)(glyph[0] + (right ? glyph[2] + 1 : 0)),
                        (uint8_t)(glyph[1] + (bottom ? digits->height : 0)) } };
            if (filtered) {
                out[count].color[0] = glyph[0];
                out[count].color[1] = glyph[1];
                out[count].color[2] = glyph[0] + glyph[2] + 1;
                out[count].color[3] = glyph[1] + digits->height;
            }
            count++;
        }
        x += (glyph[2] * 2 + 2) * scale;
    }
    const uint32_t plain_end = compact && fraction != SCENE_HUD_DIGIT_LIMIT ?
        first + 6 * (fraction - first_digit) : count;
    if (plain_end > first) {
        push_overlay(r, start, used, (OverlayDraw){ .first = first, .count = plain_end - first, .layout = layout });
        if (digits->flags & SCENE_DRAW_SEMI)
            push_overlay(r, start, used, (OverlayDraw){ .first = first, .count = plain_end - first,
                .blend = 1u + ((digits->tpage >> 5) & 3u), .layout = layout });
    }
    if (plain_end != count)
        push_overlay(r, start, used, (OverlayDraw){ .first = plain_end, .count = count - plain_end,
            .blend = R_AVERAGE, .layout = layout });
    return count;
}

static uint32_t emit_overlays(RWorld *r, const DecodedScene *scene, const DecodedView *view, Vertex *out,
                              uint32_t count, size_t *used, unsigned bucket, const DrawView *frame, float sx, float sy,
                              const SceneView *camera_view, const float rotation[9], float blend)
{
    const size_t start = *used;
    uint32_t current = UINT32_MAX;
    EffectProjection projection = {0};
    float offset[3];
    for (unsigned a = 0; a < 3; a++)
        offset[a] = (float)((int64_t)camera_view->position[a] - view->view.position[a]);
    const SceneRacePlayer *hud = NULL;
    for (unsigned p = 0; p < SCENE_RACE_PLAYERS; ++p)
        if (scene->motion.player[p].hud_view == view->view.view + 1) {
            hud = &scene->motion.player[p];
            break;
        }
    const DecodedView *previous = &scene->previous_views[view->view.view];
    const bool smooth_gauges = blend < 1 && (view->view.hud_flags & previous->view.hud_flags & SCENE_HUD_PRECISE);
    /* OT inserts at the head of a bucket, so the last submission draws first. */
    for (size_t i = view->remastered.overlays_end; i > view->remastered.overlays_first;) {
        const ROverlay *record = &scene->remastered.overlays[--i];
        if (record->head.type == SCENE_HUD_DIGITS) {
            if (bucket == SCENE_OVERLAY_FRONT)
                count = emit_hud_digits(r, &record->digits, hud, scene, view, frame, out, count, start, used, sx, sy);
            continue;
        }
        const SceneOverlay *src = &record->draw;
        if (src->bucket != bucket) continue;
        const bool field = src->space & SCENE_OVERLAY_FIELD;
        const uint8_t layout = record->camera != UINT32_MAX ? R_LAYOUT_PROJECTED : src->layout;
        const OverlayMap *map = &frame->layout[layout];
        float x = field ? 0 : view->view.offset[0] - scene->field.display[0];
        float y = field ? 0 : view->view.offset[1] - scene->field.display[1];
        if (record->camera != UINT32_MAX) {
            const SceneEffectCamera *camera = &scene->effect_cameras[record->camera];
            if (current != record->camera) {
                current = record->camera;
                projection = effect_projection(camera, camera_view, 1);
                effect_live_rotation(&projection, &view->view, camera_view, rotation);
                projection.translation[2] += (camera_view->distance >> 1) - (view->view.distance >> 1);
                projection.magnify += camera_view->screen - view->view.screen;
            }
            const int32_t point[3] = {src->anchor[0], src->anchor[1], src->anchor[2]};
            float p[3];
            float attached[3];
            const SceneRacePose *target = src->target_ship && scene->motion.steps > 1 ?
                scene_live_pose(&scene->motion, src->target_ship - 1) : NULL;
            if (target) ship_anchor_offset(attached, point, target, &view->view, camera_view);
            effect_scene_point(p, &projection, point, NULL, target ? attached : offset, NULL, 1, 1);
            if (p[2] <= 0) continue;
            const float scale = SDL_min(2.0f, projection.magnify / SDL_min(p[2], 65535.0f));
            const float px = camera->geometry[0] * (1.0f / 65536) + SDL_clamp(p[0], -32768, 32767) * scale;
            const float py = camera->geometry[1] * (1.0f / 65536) + SDL_clamp(p[1], -32768, 32767) * scale;
            x += px;
            y += py;
        }
        const bool textured = src->flags & SCENE_DRAW_TEXTURED;
        const bool semi = src->flags & SCENE_DRAW_SEMI;
        const bool filtered = src->space & SCENE_OVERLAY_FILTERED;
        const uint32_t material = R_CLEAR | (src->tpage & 511u) | (src->clut & 32767u) << 9 |
                                  (uint32_t)(src->flags & ~(SCENE_DRAW_RAMP | SCENE_DRAW_FADE)) << 24 |
                                  (src->space & SCENE_OVERLAY_RAW ? R_RAW : 0) |
                                  (filtered ? R_FILTERED : 0);
        /* PAL 2X-8X: a breathing colour's share of the way to the next update. */
        const float ramp = (src->flags & SCENE_DRAW_RAMP) && scene->motion.steps > 1 ?
            (float)scene->motion.phase / scene->motion.steps : 0;
        const float fade = (src->flags & SCENE_DRAW_FADE) && scene->motion.steps > 1 ?
            (src->fade_time.age + (float)scene->motion.phase / scene->motion.steps) / src->fade_time.span : 0;
        Vertex corner[4];
        float gauge_delta = 0;
        if (src->space & SCENE_OVERLAY_GAUGE) {
            const unsigned i = src->gauge.index % SCENE_GAUGES;
            if (hud) {
                gauge_delta = SDL_clamp(hud->gauges[i], 0.0f, 1.0f) * src->gauge.width - src->gauge.original;
            } else if (smooth_gauges && (previous->remastered.gauges & (1u << i))) {
                const float previous_px = SDL_clamp(previous->remastered.gauge_fill[i], 0.0f, 1.0f) * src->gauge.width;
                gauge_delta = (previous_px - src->gauge.original) * (1 - blend);
            }
        }
        const bool cap = (src->space & SCENE_OVERLAY_GAUGE) && src->gauge.index >= SCENE_GAUGES;
        for (unsigned k = 0; k < src->corners; k++) {
            const float adjust = (src->space & SCENE_OVERLAY_GAUGE) &&
                ((k & 1) || cap) ? gauge_delta : 0;
            const float ndc_x = (x + src->xy[k][0] + adjust) * sx - 1;
            const float ndc_y = 1 - (y + src->xy[k][1]) * sy;
            corner[k] = (Vertex){ .xyz = { ndc_x * map->sx + map->x, ndc_y * map->sy + map->y, 0 },
                                  .uv = { src->uv[k] & 255, src->uv[k] >> 8 }, .material = material };
            if (filtered) {
                corner[k].color[0] = src->uv[0] & 255;
                corner[k].color[1] = src->uv[0] >> 8;
                corner[k].color[2] = src->uv[3] & 255;
                corner[k].color[3] = src->uv[3] >> 8;
            } else if (ramp > 0) {
                for (unsigned a = 0; a < 3; a++)
                    corner[k].color[a] = (uint8_t)SDL_clamp(
                        src->color[k][a] + (src->next_rgb[a] - src->color[0][a]) * ramp + 0.5f, 0.0f, 255.0f);
            } else {
                memcpy(corner[k].color, src->color[k], sizeof src->color[k]);
            }
        }
        const uint32_t n = src->corners == 4 ? 6 : 3;
        OverlayDraw draw = { .first = count, .count = n, .layout = layout, .field = field };
        /* A moving cap can start inside a picture pixel. Sample on its
         * own grid so the first fragment can't read left of its atlas rect. */
        if (cap) draw.raster_phase = gauge_delta - floorf(gauge_delta);
        if (fade > 0) {
            draw.blend = R_FADE;
            draw.fade_material = (src->fade.tpage & 511u) | (src->fade.clut & 32767u) << 9;
            draw.fade_uv = src->fade.uv_shift;
            draw.fade_weight = fade;
            push_overlay(r, start, used, draw);
        } else if (filtered) {
            draw.blend = R_AVERAGE;
            push_overlay(r, start, used, draw);
        } else {
            if (!semi || textured)
                push_overlay(r, start, used, draw);
            if (semi) {
                draw.blend = 1u + ((src->tpage >> 5) & 3u);
                push_overlay(r, start, used, draw);
            }
        }
        for (unsigned k = 0; k < n; k++) out[count++] = corner[quad_indices[k]];
    }
    return count;
}

#ifdef __SWITCH__
static void sky_run(DrawView *draw, uint32_t first, bool early)
{
    if (draw->sky_runs > R_SKY_RUNS || (draw->sky_runs && draw->sky_run_early[draw->sky_runs - 1] == early))
        return;
    if (draw->sky_runs == R_SKY_RUNS) {
        draw->sky_runs++;
        return;
    }
    draw->sky_run_first[draw->sky_runs] = first;
    draw->sky_run_early[draw->sky_runs++] = early;
}
#endif

static void bind_pipeline(RWorld *r, SDL_GPURenderPass *pass, SDL_GPUGraphicsPipeline *pipeline)
{
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
#ifdef __EMSCRIPTEN__
    /* SDL's WebGPU backend clears sampled textures when switching pipelines. */
    SDL_BindGPUFragmentSamplers(pass, 0, &(SDL_GPUTextureSamplerBinding){
        .texture = r->vram, .sampler = r->sampler }, 1);
#else
    (void)r;
#endif
}

/* The transient and background pipelines also sample the opaque depth. */
static void bind_effects(RWorld *r, SDL_GPURenderPass *pass, SDL_GPUGraphicsPipeline *pipeline)
{
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    SDL_BindGPUFragmentSamplers(pass, 0, (SDL_GPUTextureSamplerBinding[]){
        { .texture = r->vram, .sampler = r->sampler },
        { .texture = r->scene_depth, .sampler = r->sampler },
    }, 2);
}

static void draw_overlays(RWorld *r, SDL_GPUCommandBuffer *cmd, SDL_GPURenderPass *pass,
                          size_t first, size_t end, const DrawView *view, const SDL_Rect *clip,
                          SDL_Rect tile, float w, float h, float pixel_w, float pixel_h)
{
    const SDL_Rect field = { 0, 0, tile.w, tile.h };
    const SDL_Rect *current = clip;
    FragmentPass material = { .blend = UINT32_MAX };
    unsigned layout = R_LAYOUT_COUNT;
    float raster_phase = 0;
    for (size_t i = first; i < end; i++) {
        const OverlayDraw *draw = &r->overlays[i];
        const SDL_Rect *next = draw->field ? &field : clip;
        if (current != next) SDL_SetGPUScissor(pass, current = next);
        if (material.blend != draw->blend || layout != draw->layout ||
            raster_phase != draw->raster_phase || draw->blend == R_FADE) {
            if (material.blend != draw->blend)
                bind_effects(r, pass, r->pipeline[R_BACKGROUND + draw->blend]);
            material.blend = draw->blend;
            material.fade_material = draw->fade_material;
            material.fade_uv = draw->fade_uv;
            material.fade_weight = draw->fade_weight;
            layout = draw->layout;
            raster_phase = draw->raster_phase;
            const OverlayMap *map = &view->layout[layout];
            material.raster_scale[0] = pixel_w * map->sx;
            material.raster_scale[1] = pixel_h * map->sy;
            material.raster_origin[0] = (1 - map->sx + map->x) * (w * 0.5f) - tile.x +
                                        raster_phase * material.raster_scale[0];
            material.raster_origin[1] = (1 - map->sy - map->y) * (h * 0.5f) - tile.y;
            SDL_PushGPUFragmentUniformData(cmd, 0, &material, sizeof material);
        }
        SDL_DrawGPUPrimitives(pass, draw->count, 1, draw->first, 0);
    }
    if (current != clip) SDL_SetGPUScissor(pass, clip);
}

static uint32_t emit(RWorld *r, const DecodedScene *scene, Vertex *out, DrawView *draws,
                     double blend, int w, int h, int width, int height, float horizontal, RProfiler *profile)
{
    uint32_t count = 0;
    size_t semis = 0, overlays = 0;
    const float sx = 2.0f / width, sy = 2.0f / height;
    const SceneField *field = &scene->field;
    const bool detached_pair = scene->previous && scene->motion.steps > 1;
    const double view_blend = scene_camera_blend(scene, blend);
    for (unsigned v = 0; v < scene->view_count; v++) {
        const DecodedView *rv = &scene->views[v];
        const SceneView *view;
        SceneView blended;
        const float *live_camera = scene_camera_sample(scene, v, view_blend, &blended, &view);
        float scene_rotation[9];
        const float *rotation = live_camera ? live_camera : scene_rotation;
        if (!live_camera)
            for (unsigned a = 0; a < 9; ++a) scene_rotation[a] = view->rotation[a];
        ResolvedView retained[2];
        if (live_camera) {
            resolved_camera_delta(&retained[0], &rv->view, view, rotation);
            if (blend < 1 || detached_pair)
                resolved_camera_delta(&retained[1], &scene->previous_views[v].view, view, rotation);
        }
        const ResolvedView *live_view = live_camera ? retained : NULL;
        DrawView *draw = &draws[v];
        const int x = view->clip[0] - field->display[0], y = view->clip[1] - field->display[1];
        const int left = (SDL_clamp(x, 0, width) * w + width / 2) / width;
        const int right = (SDL_clamp(x + view->clip[2], 0, width) * w + width / 2) / width;
        const int top = (SDL_clamp(y, 0, height) * h + height / 2) / height;
        const int bottom = (SDL_clamp(y + view->clip[3], 0, height) * h + height / 2) / height;
        if (right <= left || bottom <= top) continue;
        draw->clip = (SDL_Rect){ left, top, right - left, bottom - top };
        draw->glow.clip[0] = (float)left / w;
        draw->glow.clip[1] = (float)top / h;
        draw->glow.clip[2] = (float)right / w;
        draw->glow.clip[3] = (float)bottom / h;
        draw->glow.camera.base = v * SCENE_SHIP_COUNT;
        draw->layout[SCENE_LAYOUT_SCREEN] = (OverlayMap){ 1, 1, 0, 0 };
        {
            const float x0 = SDL_clamp(x, 0, width) * sx - 1;
            const float x1 = SDL_clamp(x + view->clip[2], 0, width) * sx - 1;
            const float y0 = 1 - SDL_clamp(y, 0, height) * sy;
            const float y1 = 1 - SDL_clamp(y + view->clip[3], 0, height) * sy;
            const float center = (x0 + x1) * 0.5f;
            /* Fit the authored UI independently of the camera. Pin each
             * HUD group, not each glyph or quad, to its viewport anchor. */
            const float ui_x = SDL_min(horizontal, 1.0f), ui_y = SDL_min(1.0f / horizontal, 1.0f);
            const float dx = 1 - ui_x, dy = 1 - ui_y;
            draw->layout[SCENE_LAYOUT_MENU] = (OverlayMap){ ui_x, ui_y, 0, 0 };
            draw->layout[SCENE_LAYOUT_TOP_LEFT] = (OverlayMap){ ui_x, ui_y, x0 * dx, y0 * dy };
            draw->layout[SCENE_LAYOUT_TOP_CENTER] = (OverlayMap){ ui_x, ui_y, center * dx, y0 * dy };
            draw->layout[SCENE_LAYOUT_TOP_RIGHT] = (OverlayMap){ ui_x, ui_y, x1 * dx, y0 * dy };
            draw->layout[SCENE_LAYOUT_BOTTOM_LEFT] = (OverlayMap){ ui_x, ui_y, x0 * dx, y1 * dy };
            draw->layout[SCENE_LAYOUT_BOTTOM_CENTER] = (OverlayMap){ ui_x, ui_y, center * dx, y1 * dy };
            draw->layout[SCENE_LAYOUT_BOTTOM_RIGHT] = (OverlayMap){ ui_x, ui_y, x1 * dx, y1 * dy };
            /* Match the retail lens at 4:3, then change horizontal FOV
             * with viewport width. Remove any Classic widescreen squeeze
             * from a retained or recorded view before applying that fit. */
            const float world_x = horizontal * (view->aspect * (1.0f / 160));
            draw->layout[R_LAYOUT_PROJECTED] = (OverlayMap){ world_x, 1, center * (1 - world_x), 0 };
        }
        draw->track = r_track_range(r->track, v);
        RTrackCamera *camera = &draw->track_camera;
        const OverlayMap *projected = &draw->layout[R_LAYOUT_PROJECTED];
        projection(draw->glow.camera.projection, view->screen, view->geometry, view, field, width, height, projected);
        memcpy(camera->projection, draw->glow.camera.projection, sizeof camera->projection);
        for (unsigned a = 0; a < 3; a++) {
            camera->origin[a] = view->position[a];
            for (unsigned k = 0; k < 3; k++) camera->row[a][k] = rotation[a * 3 + k];
        }
        camera->origin[3] = draw->track.surface_base;
        camera->row[1][3] = view->aspect * (1.0f / 256);
        camera->row[2][3] = view->distance >> 1;
        camera->serial = scene->held;
        camera->previous_weight = 1.0f - (float)blend;
        camera->pal_phase = scene->motion.steps ? scene->motion.phase / (float)scene->motion.steps : 0.0f;
        draw->track_gaps = r_track_cull(r->track, v, camera);
        if (draw->track.count) {
            r_track_shadows(draw->road.shadows, view, rv, &scene->previous_views[v], &scene->motion, (float)blend);
            road_lighting(&draw->road, scene, view, (float)blend);
        }
        if (rv->has_sky)
            projection(draw->sky_camera.projection, live_camera ? view->screen : rv->sky.screen,
                       rv->sky.geometry, view, field, width, height, projected);
        draw->first = count;
        if (view->clear_on) {
            if (scene->view_count == 1 && left == 0 && top == 0 && right == w && bottom == h) {
                /* The triangle overwrites every pixel before any other draw.
                 * Clear each tile to its color instead of shading it. */
                memcpy(draw->attachment_clear, view->clear, sizeof draw->attachment_clear);
            } else {
                static const float xy[3][2] = { { -1, -1 }, { 3, -1 }, { -1, 3 } };
                for (unsigned k = 0; k < 3; k++) {
                    out[count] = (Vertex){ .xyz = { xy[k][0], xy[k][1], 0 }, .material = R_CLEAR };
                    memcpy(out[count++].color, view->clear, 3);
                }
            }
        }
        draw->clear = count;
        draw->overlay_first = overlays;
        count = emit_overlays(r, scene, rv, out, count, &overlays, SCENE_OVERLAY_BACK, draw, sx, sy,
                              view, rotation, (float)blend);
        draw->overlay_front = overlays;
        draw->world = count;
        draw->semi_first = semis;
        uint32_t gap = 0;
        for (size_t i = rv->first; i < rv->sky_first; i++) {
            const SceneDraw *src = &scene->draws[i];
            if (!(src->flags & SCENE_DRAW_SEMI)) continue;
            const uint32_t first = r_track_first(r->track, i);
            while (gap < draw->track_gaps.count && draw->track_gaps.items[gap].end <= first) ++gap;
            if (gap < draw->track_gaps.count && draw->track_gaps.items[gap].first <= first) continue;
            const SceneMesh *mesh = &scene->meshes[src->mesh];
            float depth = 0;
            for (unsigned k = 0; k < 3; k++) {
                float p[3];
                for (unsigned a = 0; a < 3; a++)
                    p[a] = 0.5f * (float)((int64_t)mesh->xyz[k][a] + view->position[a]);
                depth += (rotation[6] * p[0] + rotation[7] * p[1] + rotation[8] * p[2])
                         * (1.0f / 4096) + camera->row[2][3];
            }
            r->semi[semis++] = (SemiDraw){ first, 12, 1u + ((src->tpage >> 5) & 3u),
                                           depth / 3, R_TRACK };
        }
        memcpy(draw->model_camera.projection, camera->projection, sizeof camera->projection);
        draw->contact_count = 0;
        RContactRanges *ranges = &draw->contact_ranges;
        for (unsigned ship = 0; ship < SCENE_SHIP_COUNT; ++ship) {
            const uint32_t first = draw->contact_count;
            for (unsigned k = 0; k < rv->remastered.ship_wall_count[ship]; ++k)
                add_contact(draw, &rv->remastered.ship_walls[ship][k], view, rotation);
            ranges->ship[ship] = first | (draw->contact_count - first) << 16;
        }
        const bool steps_live = scene->step_phase && scene->step_phase == scene->motion.phase;
        ranges->keyed_count = 0;
        add_keyed_contacts(draw, view, rotation, rv->remastered.contacts, rv->remastered.contact_count, steps_live);
        if (steps_live) {
            const RStepContacts *step = &scene->remastered.step_contacts[rv->view.view];
            add_keyed_contacts(draw, view, rotation, step->planes, step->count, false);
        }
        const uint64_t models_started = r_profile_clock(profile);
        draw->models = r_models_view(r->models, scene, rv, view, rotation, live_view, blend, &draw->model_camera,
                                     ranges, draw->lift, r->semi, &semis);
        for (unsigned mask = rv->remastered.director_ships; mask; mask &= mask - 1) {
            const unsigned ship = __builtin_ctz(mask);
            RShadowProjection *shadow = &draw->road.shadows[ship];
            float *lift = draw->lift[ship];
            if (!lift[0] && !lift[1] && !lift[2]) continue;
            draw->lifted_racers |= 1u << ship;
            if (shadow->material[2]) {
                for (unsigned a = 0; a < 3; ++a) {
                    const float shift = 2 * lift[a];
                    shadow->caster_plane[3] -= shadow->caster_plane[a] * shift;
                    for (unsigned k = 0; k < 2; ++k) shadow->uv[k][3] -= shadow->uv[k][a] * shift;
                }
            }
            const float x = lift[0], y = lift[1], z = lift[2];
            for (unsigned a = 0; a < 3; ++a) {
                const float *row = draw->model_camera.row[a];
                lift[a] = row[0] * x + row[1] * y + row[2] * z;
            }
        }
        draw->glow.camera.max_depth = draw->models.cockpit.count ? 0.5f : 1.0f;
        r_profile_cpu(profile, R_CPU_TRACK_MODELS, models_started);
        RRoadGlints glints = {0};
        count = emit_effects(r, scene, rv, view, rotation, live_view, out, count, &semis, (float)blend, draw,
                             scene->effects, scene->effect_cameras, rv->effects_first, rv->effects_end, false, &glints);
        if (steps_live)
            count = emit_effects(r, scene, rv, view, rotation, live_view, out, count, &semis, (float)blend, draw,
                                 scene->step_effects, scene->step_effect_cameras,
                                 scene->step_first[rv->view.view], scene->step_end[rv->view.view], true, &glints);
        draw->glow.camera.disks &= draw->flare_ships;
        count = emit_road_glints(r, scene, view, rotation, out, count, &semis, (float)blend, &glints);
        draw->sky = count;
        float sky_matrix[2][3][4];
        if (rv->has_sky) {
            if (live_camera) {
                sky_live_camera(sky_matrix[0], &rv->sky, view, rotation);
            } else {
                const DecodedView *old = &scene->previous_views[v];
                sky_transform(sky_matrix, &rv->sky, view_blend < 1 && old->has_sky ? &old->sky : NULL,
                              (float)view_blend);
            }
        }
        for (size_t i = rv->sky_first; i < rv->end; i++) {
            const SceneDraw *src = &scene->draws[i];
            const SceneMesh *mesh = &scene->meshes[src->mesh];
            Vertex corner[4] = {0};
            float depth = 0;
            const bool first_column = !live_camera && (src->mesh - SCENE_MESH_SKY) % SCENE_SKY_COLUMNS == 0;
            for (unsigned k = 0; k < 4; k++) {
                Vertex *vertex = &corner[k];
                for (unsigned a = 0; a < 3; a++) {
                    const float *m = sky_matrix[first_column && !(k & 1)][a];
                    const int32_t *p = mesh->xyz[k];
                    vertex->xyz[a] = m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3];
                }
                vertex->uv[0] = src->uv[k] & 255;
                vertex->uv[1] = src->uv[k] >> 8;
                memcpy(vertex->color, src->color[k], 4);
                vertex->material = (src->tpage & 511u) | (src->clut & 32767u) << 9 | (uint32_t)src->flags << 24;
                depth += vertex->xyz[2];
            }
            if (src->flags & SCENE_DRAW_SEMI)
                r->semi[semis++] = (SemiDraw){ count, 6, 1u + ((src->tpage >> 5) & 3u), depth / 4, R_TRANSIENT };
#ifdef __SWITCH__
            /* Clip w is the vertex's depth. The late pipeline's near plane
             * is at w = 1, so a quad wholly beyond it is never clipped there. */
            bool early = !(corner[0].material & R_CLEAR);
            for (unsigned k = 0; k < 4; k++) early = early && corner[k].xyz[2] > 1.0f;
            sky_run(draw, count, early);
#endif
            for (unsigned k = 0; k < 6; k++) out[count++] = corner[quad_indices[k]];
        }
        draw->semi_end = semis;
        draw->end = count;
        count = emit_overlays(r, scene, rv, out, count, &overlays, SCENE_OVERLAY_FRONT, draw, sx, sy,
                              view, rotation, (float)blend);
        draw->overlay_end = overlays;
        if (semis - draw->semi_first > 1)
            qsort(r->semi + draw->semi_first, semis - draw->semi_first, sizeof *r->semi, compare_depth);
    }
    return count;
}

static void bind_world(RWorld *r, SDL_GPUCommandBuffer *cmd, SDL_GPURenderPass *pass,
                       const RWorldTarget *target, const DrawView *view, RGeometry geometry, unsigned blend)
{
    if (geometry == R_TRACK) {
        bind_pipeline(r, pass, r->resident[R_TRACK][blend]);
        r_track_bind(r->track, pass);
        SDL_PushGPUVertexUniformData(cmd, 0, &view->track_camera, sizeof view->track_camera);
        SDL_PushGPUFragmentUniformData(cmd, 1, &view->road,
            offsetof(RRoadLighting, glows) + view->road.glow_count * sizeof(RRoadGlow));
    } else if (geometry == R_MODEL || geometry == R_COCKPIT) {
        bind_pipeline(r, pass, r->resident[R_MODEL][blend]);
        SDL_BindGPUFragmentSamplers(pass, 0, (SDL_GPUTextureSamplerBinding[]){
            { .texture = r->vram, .sampler = r->sampler },
            { .texture = target->screen ? target->screen : r->empty_screen, .sampler = r->sampler },
        }, 2);
        SDL_PushGPUFragmentUniformData(cmd, 1, target->screen_display, sizeof target->screen_display);
        r_models_bind(r->models, pass);
        SDL_PushGPUVertexUniformData(cmd, 0, &view->model_camera, sizeof view->model_camera);
    } else {
        bind_effects(r, pass, r->pipeline[blend]);
        if (blend == R_ADD) SDL_BindGPUVertexStorageBuffers(pass, 0, &r->glow_history, 1);
        SDL_BindGPUVertexBuffers(pass, 0, &(SDL_GPUBufferBinding){ .buffer = r->vertices }, 1);
        SDL_PushGPUVertexUniformData(cmd, 0, &view->glow.camera, sizeof view->glow.camera);
    }
}

static void draw_semis(RWorld *r, SDL_GPUCommandBuffer *cmd, SDL_GPURenderPass *pass,
                       const RWorldTarget *target, const DrawView *view, size_t first, size_t end)
{
    RGeometry geometry = R_TRANSIENT;
    FragmentPass material = { .blend = UINT32_MAX };
    for (size_t i = first; i < end; i++) {
        const SemiDraw *semi = &r->semi[i];
        if (geometry != semi->geometry || material.blend != semi->blend) {
            geometry = semi->geometry;
            material.blend = semi->blend;
            bind_world(r, cmd, pass, target, view, geometry, material.blend);
            if (geometry == R_FLARE && (target->w > target->tile_w || target->h > target->tile_h))
                SDL_BindGPUFragmentSamplers(pass, 1, &(SDL_GPUTextureSamplerBinding){
                    .texture = r->probe_depth, .sampler = r->sampler }, 1);
            SDL_PushGPUFragmentUniformData(cmd, 0, &material, sizeof material);
        }
        if (geometry != R_TRANSIENT && geometry != R_FLARE) SDL_DrawGPUIndexedPrimitives(pass, semi->count, 1, semi->first, 0, 0);
        else SDL_DrawGPUPrimitives(pass, semi->count, 1, semi->first, 0);
    }
}

/* The opaque picture is shared by every layer and, for tiled output, every
 * tile. Never cycle the buffer: each workgroup updates its own history. */
static void sample_glows(RWorld *r, SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *depth,
                         const DrawView *draws, unsigned views)
{
    SDL_GPUComputePass *pass = NULL;
    for (unsigned v = 0; v < views; ++v) {
        const RGlowProbe *probe = &draws[v].glow;
        if (!probe->camera.disks) continue;
        if (!pass) {
            pass = SDL_BeginGPUComputePass(cmd, NULL, 0,
                &(SDL_GPUStorageBufferReadWriteBinding){ .buffer = r->glow_history }, 1);
            SDL_BindGPUComputePipeline(pass, r->glow);
            SDL_BindGPUComputeSamplers(pass, 0, &(SDL_GPUTextureSamplerBinding){
                .texture = depth, .sampler = r->sampler }, 1);
        }
        SDL_PushGPUComputeUniformData(cmd, 0, probe, sizeof *probe);
        SDL_DispatchGPUCompute(pass, SCENE_SHIP_COUNT, 1, 1);
    }
    if (pass) SDL_EndGPUComputePass(pass);
}

typedef enum { R_DEPTH_UNUSED, R_DEPTH_COPY, R_DEPTH_READ_ONLY, R_DEPTH_PROBE } RDepthMode;

/* OPAQUE DIAGNOSTIC BEGIN */
static void draw_tile(RWorld *r, SDL_GPUCommandBuffer *cmd, const RWorldTarget *target,
                      const DecodedScene *scene, const DrawView draws[SCENE_VIEWS_MAX], SDL_Rect tile, int width, int height,
                      RDepthMode depth_mode, uint32_t coverage_vertex);
/* OPAQUE DIAGNOSTIC END */

/* The VRAM rows written since the texture held version uploaded: all of them
 * unless every write since is still in the scene's log. */
static void vram_rows(const DecodedScene *scene, uint64_t uploaded, uint32_t *first, uint32_t *end)
{
    if (!uploaded || uploaded >= scene->texture_version || scene->texture_version - uploaded > R_VRAM_LOG)
        return;
    uint32_t low = SCENE_VRAM_H, high = 0;
    for (uint64_t version = uploaded + 1; version <= scene->texture_version; version++) {
        const RVramWrite *write = &scene->remastered.vram_log[version % R_VRAM_LOG];
        if (write->version != version || write->first >= write->end || write->end > SCENE_VRAM_H) return;
        low = SDL_min(low, write->first);
        high = SDL_max(high, write->end);
    }
    *first = low;
    *end = high;
}

bool r_world_draw(RWorld *r, SDL_GPUCommandBuffer *cmd, const RWorldTarget *target,
                  const DecodedScene *scene, double blend, int width, int height, float horizontal)
{
    RProfiler *profile = target->profile;
    uint64_t started = r_profile_clock(profile);
    const size_t effect_faces = scene->remastered.effect_faces + scene->remastered.step_effect_faces;
    const size_t faces = scene->remastered.model_semis + effect_faces + scene->remastered.world_semis;
    const size_t capacity = scene->remastered.sky_vertices + (effect_faces + scene->remastered.overlay_quads) * 6;
    /* OPAQUE DIAGNOSTIC BEGIN */
    const bool coverage = r->coverage && profile->gpu_opaque == R_OPAQUE_COVERAGE;
    if (!prepare_vertices(r, (uint32_t)capacity + SCENE_VIEWS_MAX * 3 + (coverage ? 3 : 0)))
        return false;
    /* OPAQUE DIAGNOSTIC END */
    if (faces > r->semi_cap) {
        SemiDraw *semi = realloc(r->semi, faces * sizeof *semi);
        if (!semi) return SDL_OutOfMemory();
        r->semi = semi;
        r->semi_cap = faces;
    }
    if (scene->remastered.overlay_count * 2 > r->overlay_cap) {
        const size_t cap = scene->remastered.overlay_count * 2;
        OverlayDraw *overlays = realloc(r->overlays, cap * sizeof *overlays);
        if (!overlays) return SDL_OutOfMemory();
        r->overlays = overlays;
        r->overlay_cap = cap;
    }
    r_profile_cpu(profile, R_CPU_PREPARE, started);
    started = r_profile_clock(profile);
    const bool update_vram = r->uploaded != scene->texture_version;
    uint32_t vram_first = 0, vram_end = SCENE_VRAM_H;
    if (update_vram) {
        vram_rows(scene, r->uploaded, &vram_first, &vram_end);
        const size_t row_bytes = SCENE_VRAM_W * sizeof *scene->vram, offset = vram_first * row_bytes;
        uint8_t *vram = SDL_MapGPUTransferBuffer(r->device, r->vram_upload, true);
        if (!vram) return false;
        memcpy(vram + offset, (const uint8_t *)scene->vram + offset, (vram_end - vram_first) * row_bytes);
        SDL_UnmapGPUTransferBuffer(r->device, r->vram_upload);
    }
    Vertex *vertices = SDL_MapGPUTransferBuffer(r->device, r->vertex_upload, true);
    if (!vertices) return false;
    r_profile_cpu(profile, R_CPU_UPLOAD, started);
    started = r_profile_clock(profile);
    r_profile_gpu_stage(profile, R_GPU_UPLOAD);
    if (!r_track_prepare(r->track, scene) || !r_models_prepare(r->models, scene)) {
        SDL_UnmapGPUTransferBuffer(r->device, r->vertex_upload);
        return false;
    }
    r_profile_cpu(profile, R_CPU_TRACK_MODELS, started);
    started = r_profile_clock(profile);
    DrawView draws[SCENE_VIEWS_MAX] = { 0 };
    const double models_before = profile->value.cpu_ms[R_CPU_TRACK_MODELS];
    uint32_t count = emit(r, scene, vertices, draws, blend, target->w, target->h, width, height, horizontal, profile);
    /* OPAQUE DIAGNOSTIC BEGIN */
    const uint32_t coverage_vertex = count;
    if (coverage) {
        static const float xy[3][2] = {{ -1, -1 }, { 3, -1 }, { -1, 3 }};
        for (unsigned i = 0; i < 3; i++)
            vertices[count++] = (Vertex){ .xyz = { xy[i][0], xy[i][1], 0 }, .material = R_CLEAR };
    }
    /* OPAQUE DIAGNOSTIC END */
    SDL_UnmapGPUTransferBuffer(r->device, r->vertex_upload);
    r_profile_cpu(profile, R_CPU_EFFECTS, started);
    if (profile->value.enabled)
        profile->value.cpu_ms[R_CPU_EFFECTS] -= profile->value.cpu_ms[R_CPU_TRACK_MODELS] - models_before;

    RDepthMode depth_mode = R_DEPTH_UNUSED;
    bool can_sample_attachment = target->read_only_depth;
    const bool tiled = target->w > target->tile_w || target->h > target->tile_h;
    bool shared_probe = false;
    for (unsigned v = 0; v < scene->view_count; v++) {
        const DrawView *draw = &draws[v];
        if (!draw->clip.w) continue;
        shared_probe |= tiled && draw->flares;
        if (draw->soft || (!tiled && draw->flares))
            depth_mode = can_sample_attachment ? R_DEPTH_READ_ONLY : R_DEPTH_COPY;
        /* Later views must sample the original opaque depth, not an earlier cockpit. */
        if (draw->models.cockpit.count) can_sample_attachment = false;
    }
    if (depth_mode == R_DEPTH_COPY && !*target->depth_copy) {
        *target->depth_copy = r_depth_texture(r->device, target->tile_w, target->tile_h, true);
        if (!*target->depth_copy) return false;
    }
    if (!*target->depth_copy && !r->empty_depth) {
        /* Opaque and overlay pipelines require the sampler even when they don't read it. */
        r->empty_depth = r_depth_texture(r->device, 1, 1, true);
        if (!r->empty_depth) return false;
    }
    /* A nozzle and its halo can land in different tiles. Rasterize opaque
     * depth once at picture resolution instead of retaining supersampled tiles. */
    if (shared_probe && (width != r->probe_w || height != r->probe_h)) {
        if (r->probe_color) SDL_ReleaseGPUTexture(r->device, r->probe_color);
        if (r->probe_depth) SDL_ReleaseGPUTexture(r->device, r->probe_depth);
        r->probe_w = r->probe_h = 0;
        r->probe_color = SDL_CreateGPUTexture(r->device, &(SDL_GPUTextureCreateInfo){
            .type = SDL_GPU_TEXTURETYPE_2D, .format = r->format, .usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
            .width = width, .height = height, .layer_count_or_depth = 1, .num_levels = 1 });
        r->probe_depth = r_depth_texture(r->device, width, height, true);
        if (!r->probe_color || !r->probe_depth) return false;
        r->probe_w = width;
        r->probe_h = height;
    }
    started = r_profile_clock(profile);
    /* The track's staged uploads share this copy pass. Its index expansion
     * follows the pass, before any draw reads the indices. */
    if (r_track_pending(r->track) || update_vram || count || scene->remastered.model_faces) {
        SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(cmd);
        r_track_upload(r->track, copy);
        r_models_upload(r->models, copy);
        /* Whole rows, at their place in the transfer buffer. A partial
         * upload keeps the texture's other rows, so it doesn't cycle. */
        const bool whole = vram_first == 0 && vram_end == SCENE_VRAM_H;
        if (update_vram) SDL_UploadToGPUTexture(copy, &(SDL_GPUTextureTransferInfo){ .transfer_buffer = r->vram_upload,
                .offset = vram_first * SCENE_VRAM_W * 2, .pixels_per_row = SCENE_VRAM_W, .rows_per_layer = SCENE_VRAM_H },
            &(SDL_GPUTextureRegion){ .texture = r->vram, .y = vram_first, .w = SCENE_VRAM_W,
                                     .h = vram_end - vram_first, .d = 1 }, whole);
        if (count) SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation){ .transfer_buffer = r->vertex_upload },
            &(SDL_GPUBufferRegion){ .buffer = r->vertices, .size = count * sizeof(Vertex) }, true);
        SDL_EndGPUCopyPass(copy);
    }
    r_track_expand(r->track, cmd);
    r_profile_cpu(profile, R_CPU_UPLOAD, started);
    /* One half-life per PAL tick, not per presented frame. Repeated frames
     * keep their value; a new scene, view or nozzle starts with this sample. */
    const float phase = scene->motion.steps > 1 ? (float)scene->motion.phase / scene->motion.steps : (float)blend;
    const float elapsed = (float)(scene->held - r->glow_serial) + (phase - r->glow_phase);
    const bool continuous = scene->resource_epoch == r->glow_epoch && scene->generation == r->glow_generation &&
                            elapsed >= 0 && elapsed < 8;
    const float retain = continuous && elapsed > 0 ? SDL_powf(0.5f, elapsed) : continuous;
    for (unsigned v = 0; v < SCENE_VIEWS_MAX; ++v) {
        RGlowProbe *probe = &draws[v].glow;
        probe->camera.retain = retain;
        for (unsigned mask = probe->camera.disks & r->glow_disks[v]; mask; mask &= mask - 1)
            probe->disk[__builtin_ctz(mask)].centre[3] = 1;
        r->glow_disks[v] = probe->camera.disks;
    }
    r->glow_serial = scene->held;
    r->glow_phase = phase;
    r->glow_generation = scene->generation;
    r->glow_epoch = scene->resource_epoch;
    if (shared_probe) {
        RWorldTarget probe = *target;
        probe.texture = r->probe_color;
        probe.depth = r->probe_depth;
        draw_tile(r, cmd, &probe, scene, draws, (SDL_Rect){ 0, 0, width, height },
                  width, height, R_DEPTH_PROBE, coverage_vertex);
        sample_glows(r, cmd, r->probe_depth, draws, scene->view_count);
    }
    /* Re-use the recorded draw list and the physical colour/depth attachments.
     * Tiles start on resolve-pixel boundaries and do not overlap. */
    for (int y = 0; y < target->h; y += target->tile_h)
        for (int x = 0; x < target->w; x += target->tile_w) {
            const SDL_Rect tile = { x, y, SDL_min(target->tile_w, target->w - x),
                                         SDL_min(target->tile_h, target->h - y) };
            started = r_profile_clock(profile);
            /* OPAQUE DIAGNOSTIC BEGIN */
            draw_tile(r, cmd, target, scene, draws, tile, width, height, depth_mode, coverage_vertex);
            /* OPAQUE DIAGNOSTIC END */
            r_profile_cpu(profile, R_CPU_ENCODE, started);
            if (target->finish_tile) target->finish_tile(target->context, cmd, tile);
        }
    r->uploaded = scene->texture_version;
    return true;
}

/* D3D12 and WebGPU copy depth only as whole textures. */
static void copy_depth(SDL_GPUCommandBuffer *cmd, const RWorldTarget *target, SDL_GPUTexture *copy)
{
    SDL_GPUCopyPass *copy_pass = SDL_BeginGPUCopyPass(cmd);
    r_profile_gpu_stage(target->profile, R_GPU_DEPTH);
    if (target->profile->value.enabled) target->profile->value.depth_copies++;
    SDL_CopyGPUTextureToTexture(copy_pass, &(SDL_GPUTextureLocation){ .texture = target->depth },
        &(SDL_GPUTextureLocation){ .texture = copy }, (Uint32)target->tile_w, (Uint32)target->tile_h, 1, false);
    SDL_EndGPUCopyPass(copy_pass);
}

static SDL_GPURenderPass *load_world_pass(SDL_GPUCommandBuffer *cmd, const RWorldTarget *target, bool read_only)
{
    if (target->profile->value.enabled) target->profile->value.render_passes++;
    return SDL_BeginGPURenderPass(cmd,
        &(SDL_GPUColorTargetInfo){ .texture = target->texture, .load_op = SDL_GPU_LOADOP_LOAD,
                                   .store_op = SDL_GPU_STOREOP_STORE }, 1,
        &(SDL_GPUDepthStencilTargetInfo){ .texture = target->depth, .load_op = SDL_GPU_LOADOP_LOAD,
            .store_op = read_only ? SDL_GPU_STOREOP_STORE : SDL_GPU_STOREOP_DONT_CARE,
#ifdef SDL_PROP_GPU_DEVICE_READ_ONLY_DEPTH_BOOLEAN
            .depth_read_only = read_only,
#endif
            .stencil_load_op = SDL_GPU_LOADOP_DONT_CARE, .stencil_store_op = SDL_GPU_STOREOP_DONT_CARE });
}

/* OPAQUE DIAGNOSTIC BEGIN */
static void probe_backdrop(RWorld *r, SDL_GPUCommandBuffer *cmd, SDL_GPURenderPass *pass, RProfiler *profile,
                           const DrawView *draw, SDL_Rect clip, SDL_Rect tile, uint32_t probe, bool after_track)
{
    if (clip.w <= 0 || clip.h <= 0) return;
    SDL_SetGPUViewport(pass, &(SDL_GPUViewport){ .w = tile.w, .h = tile.h });
    SDL_SetGPUScissor(pass, &clip);
    bind_effects(r, pass, r->coverage);
    SDL_BindGPUVertexBuffers(pass, 0, &(SDL_GPUBufferBinding){ .buffer = r->vertices }, 1);
    SDL_PushGPUVertexUniformData(cmd, 0, &draw->sky_camera, sizeof draw->sky_camera);
    SDL_PushGPUFragmentUniformData(cmd, 0, &(FragmentPass){0}, sizeof(FragmentPass));
    SDL_PushGPUFragmentUniformData(cmd, 2, &draw->contacts, sizeof draw->contacts);

    if (after_track) r_profile_gpu_opaque_view_area(profile, (uint64_t)clip.w * clip.h);
    r_profile_gpu_opaque_group(profile, after_track ? R_COVER_VIEW_TRACK : R_COVER_VIEW_WORLD);
    SDL_DrawGPUPrimitives(pass, 3, 1, probe, 0);
    r_profile_gpu_opaque_group(profile, R_OPAQUE_GROUPS);

    if (draw->sky != draw->end) {
        r_profile_gpu_opaque_group(profile, after_track ? R_COVER_SKY_TRACK : R_COVER_SKY_WORLD);
        SDL_DrawGPUPrimitives(pass, draw->end - draw->sky, 1, draw->sky, 0);
        r_profile_gpu_opaque_group(profile, R_OPAQUE_GROUPS);
    }
}
/* OPAQUE DIAGNOSTIC END */

static void draw_sky(SDL_GPURenderPass *pass, const DrawView *draw, RProfiler *profile, bool coverage)
{
    if (draw->sky == draw->end) return;
    /* OPAQUE DIAGNOSTIC BEGIN */
    const bool measure = coverage || profile->gpu_opaque == R_OPAQUE_TIMINGS || profile->gpu_opaque == R_OPAQUE_COUNTERS;
    if (measure) r_profile_gpu_opaque_group(profile, coverage ? R_COVER_SKY_TOTAL : R_OPAQUE_SKY);
    /* OPAQUE DIAGNOSTIC END */
    SDL_DrawGPUPrimitives(pass, draw->end - draw->sky, 1, draw->sky, 0);
    /* OPAQUE DIAGNOSTIC BEGIN */
    if (measure) r_profile_gpu_opaque_group(profile, R_OPAQUE_GROUPS);
    /* OPAQUE DIAGNOSTIC END */
}

#ifdef __SWITCH__
/* The late sky on Switch, in its original order. Quads wholly beyond the near
 * plane take R_SKY_EARLY: the same x, y and w, at cleared depth from the
 * vertex shader, so covered pixels are rejected before shading. The rest keep
 * R_SKY, whose fragment shader writes that depth, so the near plane still
 * clips them where it did. Either way a fragment tests depth 0 and nothing
 * writes depth. */
static void draw_late_sky(RWorld *r, SDL_GPUCommandBuffer *cmd, SDL_GPURenderPass *pass,
                          const DrawView *draw, RProfiler *profile)
{
    const unsigned runs = draw->sky_runs <= R_SKY_RUNS ? draw->sky_runs : 0;
    /* OPAQUE DIAGNOSTIC BEGIN */
    const bool measure = profile->gpu_opaque == R_OPAQUE_TIMINGS || profile->gpu_opaque == R_OPAQUE_COUNTERS;
    if (measure) r_profile_gpu_opaque_group(profile, R_OPAQUE_SKY);
    /* OPAQUE DIAGNOSTIC END */
    for (unsigned i = 0; i < (runs ? runs : 1); i++) {
        const uint32_t first = runs ? draw->sky_run_first[i] : draw->sky;
        const uint32_t end = i + 1 < runs ? draw->sky_run_first[i + 1] : draw->end;
        SDL_BindGPUGraphicsPipeline(pass, runs && draw->sky_run_early[i] ? r->sky_early : r->sky);
        SDL_BindGPUFragmentSamplers(pass, 0, &(SDL_GPUTextureSamplerBinding){
            .texture = r->vram, .sampler = r->sampler }, 1);
        SDL_BindGPUVertexBuffers(pass, 0, &(SDL_GPUBufferBinding){ .buffer = r->vertices }, 1);
        SDL_PushGPUVertexUniformData(cmd, 0, &draw->sky_camera, sizeof draw->sky_camera);
        SDL_DrawGPUPrimitives(pass, end - first, 1, first, 0);
    }
    /* OPAQUE DIAGNOSTIC BEGIN */
    if (measure) r_profile_gpu_opaque_group(profile, R_OPAQUE_GROUPS);
    /* OPAQUE DIAGNOSTIC END */
}
#endif

/* OPAQUE DIAGNOSTIC BEGIN */

static void draw_tile(RWorld *r, SDL_GPUCommandBuffer *cmd, const RWorldTarget *target,
                      const DecodedScene *scene, const DrawView draws[SCENE_VIEWS_MAX], SDL_Rect tile, int width, int height,
                      RDepthMode depth_mode, uint32_t coverage_vertex)
/* OPAQUE DIAGNOSTIC END */
{
    const int w = target->w, h = target->h;
    const bool probe = depth_mode == R_DEPTH_PROBE;
    const float scale_x = probe ? 1 : w / (float)tile.w, scale_y = probe ? 1 : h / (float)tile.h;
    const float transform[4] = { scale_x, scale_y, scale_x - 1 - 2.0f * tile.x / tile.w,
                                               1 - scale_y + 2.0f * tile.y / tile.h };
    SDL_PushGPUVertexUniformData(cmd, 1, transform, sizeof transform);
    const bool soft = depth_mode != R_DEPTH_UNUSED;
    bool read_only = depth_mode == R_DEPTH_READ_ONLY;
    SDL_GPUTexture *inactive_depth = *target->depth_copy ? *target->depth_copy : r->empty_depth;
    r->scene_depth = inactive_depth;
    r_profile_gpu_stage(target->profile, R_GPU_OPAQUE);
    if (target->profile->value.enabled) target->profile->value.render_passes++;
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmd,
        &(SDL_GPUColorTargetInfo){ .texture = target->texture,
            .clear_color = { draws[0].attachment_clear[0] / 255.0f, draws[0].attachment_clear[1] / 255.0f,
                             draws[0].attachment_clear[2] / 255.0f, 1 },
            .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = probe ? SDL_GPU_STOREOP_DONT_CARE : SDL_GPU_STOREOP_STORE }, 1,
        &(SDL_GPUDepthStencilTargetInfo){ .texture = target->depth, .clear_depth = 0, .load_op = SDL_GPU_LOADOP_CLEAR,
            .store_op = soft ? SDL_GPU_STOREOP_STORE : SDL_GPU_STOREOP_DONT_CARE,
            .stencil_load_op = SDL_GPU_LOADOP_DONT_CARE, .stencil_store_op = SDL_GPU_STOREOP_DONT_CARE });
    const float pixel_w = w / (float)width, pixel_h = h / (float)height;
    SDL_Rect clips[SCENE_VIEWS_MAX] = { 0 };
    /* OPAQUE DIAGNOSTIC BEGIN */
    RProfiler *const profile = target->profile;
    const bool opaque_profile = !probe && (profile->gpu_opaque == R_OPAQUE_TIMINGS || profile->gpu_opaque == R_OPAQUE_COUNTERS);
    const bool coverage = !probe && r->coverage && profile->gpu_opaque == R_OPAQUE_COVERAGE;
    /* OPAQUE DIAGNOSTIC END */
    /* Multiple views may overlap. Coverage mode needs the original, unoccluded sky sample count. */
    const bool sky_last = scene->view_count == 1 && !coverage;
    for (unsigned v = 0; v < scene->view_count; v++) {
        const DrawView *draw = &draws[v];
        if (!draw->clip.w) continue;
        SDL_Rect *clip = &clips[v];
        if (probe) {
            const SDL_Rect c = draw->clip;
            const int left = ((int64_t)c.x * tile.w + w / 2) / w, top = ((int64_t)c.y * tile.h + h / 2) / h;
            *clip = (SDL_Rect){ left, top, ((int64_t)(c.x + c.w) * tile.w + w / 2) / w - left,
                                           ((int64_t)(c.y + c.h) * tile.h + h / 2) / h - top };
        } else if (SDL_GetRectIntersection(&draw->clip, &tile, clip)) {
            clip->x -= tile.x;
            clip->y -= tile.y;
        }
        SDL_SetGPUViewport(pass, &(SDL_GPUViewport){ .w = tile.w, .h = tile.h, .max_depth = draw->glow.camera.max_depth });
        SDL_SetGPUScissor(pass, clip);
        FragmentPass material = { 0 };
        bind_effects(r, pass, r->pipeline[R_BACKGROUND]);
        SDL_BindGPUVertexBuffers(pass, 0, &(SDL_GPUBufferBinding){ .buffer = r->vertices }, 1);
        SDL_PushGPUFragmentUniformData(cmd, 0, &material, sizeof material);
        /* Slot 2 of the transient and model fragment shaders; the track's slot 1 holds shadows. */
        SDL_PushGPUFragmentUniformData(cmd, 2, &draw->contacts, sizeof draw->contacts);
        SDL_PushGPUVertexUniformData(cmd, 0, &draw->sky_camera, sizeof draw->sky_camera);
        /* OPAQUE DIAGNOSTIC BEGIN */
        if (!probe && draw->first != draw->clear) {
            if (opaque_profile) r_profile_gpu_opaque_group(profile, R_OPAQUE_CLEAR);
            SDL_DrawGPUPrimitives(pass, draw->clear - draw->first, 1, draw->first, 0);
            if (opaque_profile) r_profile_gpu_opaque_group(profile, R_OPAQUE_GROUPS);
        }
        /* OPAQUE DIAGNOSTIC END */
        if (!probe && draw->overlay_first != draw->overlay_front) {
            /* OPAQUE DIAGNOSTIC BEGIN */
            if (opaque_profile) r_profile_gpu_opaque_group(profile, R_OPAQUE_REAR_OVERLAYS);
            /* OPAQUE DIAGNOSTIC END */
            draw_overlays(r, cmd, pass, draw->overlay_first, draw->overlay_front, draw, clip, tile, w, h, pixel_w, pixel_h);
            bind_effects(r, pass, r->pipeline[R_BACKGROUND]);
            SDL_PushGPUFragmentUniformData(cmd, 0, &material, sizeof material);
            /* OPAQUE DIAGNOSTIC BEGIN */
            if (opaque_profile) r_profile_gpu_opaque_group(profile, R_OPAQUE_GROUPS);
            /* OPAQUE DIAGNOSTIC END */
        }
        if (!probe && !sky_last) draw_sky(pass, draw, profile, coverage);
        if (draw->track.count) {
            /* OPAQUE DIAGNOSTIC BEGIN */
            if (opaque_profile) r_profile_gpu_opaque_group(target->profile, R_OPAQUE_TRACK);
            /* OPAQUE DIAGNOSTIC END */
            bind_world(r, cmd, pass, target, draw, R_TRACK, R_OPAQUE);
            r_draw_visible(pass, draw->track.first, draw->track.count, draw->track_gaps);
            /* OPAQUE DIAGNOSTIC BEGIN */
            if (opaque_profile) r_profile_gpu_opaque_group(target->profile, R_OPAQUE_GROUPS);
            /* OPAQUE DIAGNOSTIC END */
        }
        /* OPAQUE DIAGNOSTIC BEGIN */
        if (coverage) probe_backdrop(r, cmd, pass, profile, draw, *clip, tile, coverage_vertex, true);
        /* OPAQUE DIAGNOSTIC END */
    }
    for (unsigned v = 0; v < scene->view_count; v++) {
        const DrawView *draw = &draws[v];
        if (!draw->clip.w) continue;
        const RModelRange all = draw->models.all, cockpit = draw->models.cockpit;
        SDL_SetGPUViewport(pass, &(SDL_GPUViewport){ .w = tile.w, .h = tile.h, .max_depth = draw->glow.camera.max_depth });
        SDL_SetGPUScissor(pass, &clips[v]);
        SDL_PushGPUFragmentUniformData(cmd, 0, &(FragmentPass){ 0 }, sizeof(FragmentPass));
        SDL_PushGPUFragmentUniformData(cmd, 2, &draw->contacts, sizeof draw->contacts);
        if (all.count != cockpit.count) {
            /* OPAQUE DIAGNOSTIC BEGIN */
            if (opaque_profile) r_profile_gpu_opaque_group(target->profile, R_OPAQUE_MODELS);
            /* OPAQUE DIAGNOSTIC END */
            bind_world(r, cmd, pass, target, draw, R_MODEL, R_OPAQUE);
            const uint32_t first_count = cockpit.count ? cockpit.first - all.first : all.count;
            if (first_count) r_draw_visible(pass, all.first, first_count, draw->models.gaps);
            const uint32_t rest = all.count - first_count - cockpit.count;
            if (rest) r_draw_visible(pass, cockpit.first + cockpit.count, rest, draw->models.gaps);
            /* OPAQUE DIAGNOSTIC BEGIN */
            if (opaque_profile) r_profile_gpu_opaque_group(target->profile, R_OPAQUE_GROUPS);
            /* OPAQUE DIAGNOSTIC END */
        }
        if (draw->world != draw->sky) {
            /* OPAQUE DIAGNOSTIC BEGIN */
            if (opaque_profile) r_profile_gpu_opaque_group(target->profile, R_OPAQUE_TRANSIENTS);
            /* OPAQUE DIAGNOSTIC END */
            bind_world(r, cmd, pass, target, draw, R_TRANSIENT, R_OPAQUE);
            SDL_DrawGPUPrimitives(pass, draw->sky - draw->world, 1, draw->world, 0);
            /* OPAQUE DIAGNOSTIC BEGIN */
            if (opaque_profile) r_profile_gpu_opaque_group(target->profile, R_OPAQUE_GROUPS);
            /* OPAQUE DIAGNOSTIC END */
        }
        if (!probe && sky_last && draw->sky != draw->end) {
#ifdef __SWITCH__
            draw_late_sky(r, cmd, pass, draw, profile);
#else
            /* Collapse only the viewport's depth range, preserving XY clipping
             * and interpolation. Reverse-Z depth zero passes in untouched pixels. */
            SDL_SetGPUViewport(pass, &(SDL_GPUViewport){ .w = tile.w, .h = tile.h });
            SDL_BindGPUGraphicsPipeline(pass, r->sky);
            SDL_BindGPUFragmentSamplers(pass, 0, &(SDL_GPUTextureSamplerBinding){
                .texture = r->vram, .sampler = r->sampler }, 1);
            SDL_BindGPUVertexBuffers(pass, 0, &(SDL_GPUBufferBinding){ .buffer = r->vertices }, 1);
            SDL_PushGPUVertexUniformData(cmd, 0, &draw->sky_camera, sizeof draw->sky_camera);
            draw_sky(pass, draw, profile, false);
#endif
        }
    }
    if (probe) {
        SDL_EndGPURenderPass(pass);
        return;
    }
    /* OPAQUE DIAGNOSTIC BEGIN */
    if (coverage)
        for (unsigned v = 0; v < scene->view_count; v++)
            probe_backdrop(r, cmd, pass, profile, &draws[v], clips[v], tile, coverage_vertex, false);
    /* OPAQUE DIAGNOSTIC END */
    if (soft) {
        SDL_EndGPURenderPass(pass);
        if (!read_only) copy_depth(cmd, target, inactive_depth);
        else r->scene_depth = target->depth;
        if (w <= target->tile_w && h <= target->tile_h)
            sample_glows(r, cmd, r->scene_depth, draws, scene->view_count);
    }
    r_profile_gpu_stage(target->profile, R_GPU_TRANSPARENCY);
    if (soft) pass = load_world_pass(cmd, target, read_only);
    for (unsigned v = 0; v < scene->view_count; v++) {
        const DrawView *draw = &draws[v];
        if (!draw->clip.w) continue;
        const SDL_Rect *clip = &clips[v];
        const RModelRange cockpit = draw->models.cockpit;
        SDL_GPUViewport viewport = { .w = tile.w, .h = tile.h, .max_depth = draw->glow.camera.max_depth };
        SDL_SetGPUViewport(pass, &viewport);
        SDL_SetGPUScissor(pass, clip);
        SDL_PushGPUFragmentUniformData(cmd, 2, &draw->contacts, sizeof draw->contacts);
        size_t cockpit_semi = draw->semi_end;
        while (cockpit_semi > draw->semi_first && r->semi[cockpit_semi - 1].geometry == R_COCKPIT)
            cockpit_semi--;
        draw_semis(r, cmd, pass, target, draw, draw->semi_first, cockpit_semi);
        if (cockpit.count) {
            if (read_only) {
                SDL_EndGPURenderPass(pass);
                pass = load_world_pass(cmd, target, false);
                read_only = false;
                r->scene_depth = inactive_depth;
                SDL_SetGPUScissor(pass, clip);
            }
            /* Keep normal model depth within the cockpit, isolated from the world. */
            viewport.min_depth = viewport.max_depth;
            viewport.max_depth = 1.0f;
            SDL_SetGPUViewport(pass, &viewport);
            bind_world(r, cmd, pass, target, draw, R_COCKPIT, R_OPAQUE);
            SDL_PushGPUFragmentUniformData(cmd, 0, &(FragmentPass){ 0 }, sizeof(FragmentPass));
            SDL_DrawGPUIndexedPrimitives(pass, cockpit.count, 1, cockpit.first, 0, 0);
            draw_semis(r, cmd, pass, target, draw, cockpit_semi, draw->semi_end);
        }
        if (draw->overlay_front != draw->overlay_end)
            SDL_BindGPUVertexBuffers(pass, 0, &(SDL_GPUBufferBinding){ .buffer = r->vertices }, 1);
        draw_overlays(r, cmd, pass, draw->overlay_front, draw->overlay_end, draw, clip, tile, w, h, pixel_w, pixel_h);
    }
    SDL_EndGPURenderPass(pass);
}
