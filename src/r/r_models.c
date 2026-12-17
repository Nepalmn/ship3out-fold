#include "r_models.h"

#include <stdlib.h>
#include <string.h>

typedef struct { uint32_t xy, z; } ModelPoint;
/* PAL 2X-8X: color bit 24: by the next update every corner's colour moves
 * as color[0] moves to the RGB in corner[0..2]'s top bytes. fade (done | total << 8 | U << 16 | V << 24
 * shift, 0: none): the texture fades into fade_material across the frame's
 * PAL updates. */
typedef struct {
    uint32_t pose, material;
    uint32_t corner[4], color[4];
    uint32_t fade_material, fade;
} ModelFace;
/* In the active Reflector, the indexed texture stores a sweep coordinate. */
#define MODEL_REFLECTOR_SWEEP (UINT32_C(1) << 31)
typedef struct { const SceneModelFace *face; uint32_t pose, first; } ModelSemi;
typedef struct { RModelDraws draws; uint32_t pose, semi_first, semi_end; } ModelView;
typedef struct { SDL_GPUBuffer *buffer; uint32_t cap; } ModelBuffer;

/* A scenery face embeds a pose index, so each view needs its own slot.
 * Faces and poses have stable prefixes; only the index stream is in draw
 * order. Keep the expanded corners to splice a moved object back into it. */
typedef struct {
    uint32_t face, pose, frame;
    RModelRange indices, semis;
} SceneryModel;

typedef struct {
    SceneryModel (*models)[SCENE_VIEWS_MAX];
    size_t cap;
    uint32_t *indices;
    uint32_t faces, poses, semis, frame;
    bool fade;
} ModelScenery;

_Static_assert(sizeof(ModelPoint) == 8 && sizeof(ModelFace) == 48 && sizeof(ModelPose) == 64 &&
               sizeof(RWallPlane) == 16 && offsetof(RModelCamera, pal_phase) == 64 && sizeof(RContacts) <= 4096 &&
               R_CONTACT_PLANES < 256,
               "GPU model storage layout");

/* One pair per view, advanced by scene/substep, not by redraws. */
typedef struct {
    uint32_t serial;
    float phase; /* fraction of a PAL tick */
    unsigned ships;
    float from[SCENE_SHIP_COUNT][3], to[SCENE_SHIP_COUNT][3];
} DirectorLift;

struct RModels {
    SDL_GPUDevice *device;
    ModelBuffer points, faces, indices, poses;
    SDL_GPUBuffer *old_points, *old_faces;
    SDL_GPUTransferBuffer *staging;
    uint32_t staging_cap;
    uint8_t *mapped;
    uint32_t pose_offset, face_offset, point_offset, face_bytes, index_bytes;
    uint32_t point_first, point_count, point_bytes, pose_count;
    uint32_t face_first;
    ModelScenery scenery;
    RModelRange *edits;
    RGap *gaps;
    size_t edit_count, edit_cap;
    uint32_t serial, generation;
    uint64_t resource_epoch;
    ModelView view[SCENE_VIEWS_MAX];
    DirectorLift director[SCENE_VIEWS_MAX];
    ModelSemi *semis;
    size_t semi_cap;
};

RModels *r_models_create(SDL_GPUDevice *device)
{
    RModels *r = calloc(1, sizeof *r);
    if (!r) { SDL_OutOfMemory(); return NULL; }
    r->device = device;
    return r;
}

void r_models_destroy(RModels *r)
{
    if (!r) return;
    if (r->points.buffer) SDL_ReleaseGPUBuffer(r->device, r->points.buffer);
    if (r->old_points) SDL_ReleaseGPUBuffer(r->device, r->old_points);
    if (r->faces.buffer) SDL_ReleaseGPUBuffer(r->device, r->faces.buffer);
    if (r->old_faces) SDL_ReleaseGPUBuffer(r->device, r->old_faces);
    if (r->indices.buffer) SDL_ReleaseGPUBuffer(r->device, r->indices.buffer);
    if (r->poses.buffer) SDL_ReleaseGPUBuffer(r->device, r->poses.buffer);
    if (r->staging) SDL_ReleaseGPUTransferBuffer(r->device, r->staging);
    free(r->scenery.models);
    free(r->scenery.indices);
    free(r->edits);
    free(r->gaps);
    free(r->semis);
    free(r);
}

static uint32_t grow(uint32_t cap, uint32_t bytes)
{
    if (!cap) cap = 4096;
    while (cap < bytes) cap *= 2;
    return cap;
}

static bool reserve(RModels *r, ModelBuffer *b, uint32_t bytes, SDL_GPUBufferUsageFlags usage,
                    SDL_GPUBuffer **preserve)
{
    if (bytes <= b->cap) return true;
    const uint32_t cap = grow(b->cap, bytes);
    SDL_GPUBuffer *buffer = SDL_CreateGPUBuffer(r->device, &(SDL_GPUBufferCreateInfo){ .usage = usage, .size = cap });
    if (!buffer) return false;
    if (preserve) *preserve = b->buffer;
    else if (b->buffer) SDL_ReleaseGPUBuffer(r->device, b->buffer);
    *b = (ModelBuffer){ buffer, cap };
    return true;
}

static bool cockpit_owner(uint32_t owner)
{
    const uint32_t part = owner - SCENE_OWNER_SHIP;
    return part < SCENE_SHIP_COUNT * 4 && part % 4 == 3;
}

static SceneryModel *scenery_model(ModelScenery *s, const SceneInstance *instance, unsigned view)
{
    const uint32_t id = instance->owner - SCENE_OWNER_TRACK;
    if (instance->mode != SCENE_MODEL_WORLD || id >= s->cap || id >= INT16_MAX) return NULL;
    return &s->models[id][view];
}

/* Reserve the resident prefix before packing this scene's dynamic suffix.
 * Only walk instance headers here; a referenced model's faces are immutable
 * for the lifetime of the decoder's scenery bank. */
static bool plan_scenery(RModels *r, const DecodedScene *scene, uint32_t *faces)
{
    const RemasteredSceneData *data = &scene->remastered;
    ModelScenery *s = &r->scenery;
    if (scene->scenery_cap > s->cap) {
        SceneryModel (*models)[SCENE_VIEWS_MAX] = realloc(s->models, scene->scenery_cap * sizeof *models);
        if (!models) return SDL_OutOfMemory();
        memset(models + s->cap, 0, (scene->scenery_cap - s->cap) * sizeof *models);
        s->models = models;
        s->cap = scene->scenery_cap;
    }
    for (unsigned v = 0; v < scene->view_count; ++v) {
        const RemasteredViewData *view = &scene->views[v].remastered;
        for (size_t at = view->instances_first; at < view->instances_end;) {
            const SceneInstance *instance = (const void *)(data->instances + at);
            at += instance->head.bytes;
            SceneryModel *model = scenery_model(s, instance, v);
            if (!model) continue;
            const uint32_t count = (instance->head.bytes - sizeof *instance) / sizeof(SceneModelFace);
            *faces -= count;
            --r->pose_count;
            if (!model->indices.count && model->frame != s->frame) {
                const ResidentScenery *item = &scene->scenery[instance->owner - SCENE_OWNER_TRACK];
                model->face = s->faces;
                model->pose = s->poses++;
                model->semis = (RModelRange){s->semis, item->semis};
                model->frame = s->frame;
                s->faces += count;
                s->semis += item->semis;
            }
        }
    }
    *faces += s->faces;
    r->pose_count += s->poses;
    if (s->faces > r->face_first) {
        uint32_t *indices = realloc(s->indices, s->faces * 6 * sizeof *indices);
        if (!indices) return SDL_OutOfMemory();
        s->indices = indices;
    }
    if (data->model_instances > r->edit_cap) {
        RModelRange *edits = realloc(r->edits, data->model_instances * sizeof *edits);
        if (!edits) return SDL_OutOfMemory();
        r->edits = edits;
        RGap *gaps = realloc(r->gaps, data->model_instances * sizeof *gaps);
        if (!gaps) return SDL_OutOfMemory();
        r->gaps = gaps;
        r->edit_cap = data->model_instances;
    }
    return true;
}

/* An index identifies a corner (face * 4 + corner), so a quad's two
 * triangles share shader work without reading unused triangle corners. */
static uint32_t pack_model(RModels *r, const SceneInstance *instance, bool interpolate, uint32_t pose,
                           uint32_t first_face, uint32_t *indices, uint32_t first_index, uint32_t *semi)
{
    static const uint8_t order[6] = { 0, 1, 2, 1, 3, 2 };
    ModelFace *faces = (void *)(r->mapped + r->face_offset);
    const SceneModelFace *src = (const void *)(instance + 1);
    const size_t count = (instance->head.bytes - sizeof *instance) / sizeof *src;
    const uint32_t shell = instance->owner - SCENE_OWNER_SHIP_EFFECT;
    const bool reflector = shell < SCENE_SHIP_COUNT * 2 && shell % 2 == SCENE_SHIP_EFFECT_REFLECTOR;
    uint32_t index_count = 0;
    for (size_t f = 0; f < count; f++, src++) {
        ModelFace *out = &faces[first_face - r->face_first + f];
        out->pose = pose;
        out->material = (src->tpage & 511u) | (src->clut & 32767u) << 9 |
                        (uint32_t)(src->flags & ~(SCENE_DRAW_RAMP | SCENE_DRAW_FADE)) << 24;
        if (r_screen_material(src)) out->material |= 1u << 30;
        const bool ramp = src->flags & SCENE_DRAW_RAMP;
        for (unsigned k = 0; k < src->corners; k++) {
            const uint8_t *rgb = src->color[k];
            out->corner[k] = src->indices[k] | (uint32_t)src->uv[k] << 8;
            out->color[k] = rgb[0] | (uint32_t)rgb[1] << 8 | (uint32_t)rgb[2] << 16 | (ramp ? 1u << 24 : 0);
        }
        if (ramp)
            for (unsigned a = 0; a < 3; a++) out->corner[a] |= (uint32_t)src->next_rgb[a] << 24;
        const bool fade = (src->flags & SCENE_DRAW_FADE) && interpolate;
        out->fade_material = (src->next_tpage & 511u) | (src->next_clut & 32767u) << 9 |
                             (reflector && fade ? MODEL_REFLECTOR_SWEEP : 0);
        out->fade = fade ? src->done | (uint32_t)src->total << 8 |
            (uint32_t)src->next_shift[0] << 16 | (uint32_t)src->next_shift[1] << 24 : 0;
        if (src->flags & SCENE_DRAW_SEMI)
            r->semis[(*semi)++] = (ModelSemi){ src, pose, first_index + index_count };
        const unsigned n = src->corners == 4 ? 6 : 3;
        for (unsigned k = 0; k < n; k++) indices[index_count++] = (first_face + f) * 4 + order[k];
    }
    return index_count;
}

static void stage_faces(RModels *r, const DecodedScene *scene, bool new_indices)
{
    ModelScenery *s = &r->scenery;
    uint32_t *indices = (void *)r->mapped;
    uint32_t face = s->faces, index = 0, pose = s->poses, semi = s->semis;
    size_t gap_base = 0;
    for (unsigned v = 0; v < scene->view_count; v++) {
        const DecodedView *view = &scene->views[v];
        ModelView *gpu = &r->view[v];
        *gpu = (ModelView){ .draws.all.first = index, .pose = pose, .semi_first = semi };
        if (s->faces) gpu->draws.gaps.items = r->gaps + gap_base;
        for (size_t at = view->remastered.instances_first; at < view->remastered.instances_end;) {
            const SceneInstance *instance = (const void *)(scene->remastered.instances + at);
            at += instance->head.bytes;
            const uint32_t first = index;
            SceneryModel *model = scenery_model(s, instance, v);
            if (model) {
                ++gap_base;
                uint32_t *corners = s->indices + model->face * 6;
                if (!model->indices.count) {
                    const ResidentScenery *item = &scene->scenery[instance->owner - SCENE_OWNER_TRACK];
                    uint32_t dst = model->semis.first;
                    model->indices.count = pack_model(r, item->instance, s->fade, model->pose, model->face,
                                                      corners, 0, &dst);
                }
                /* Semi keys follow the current submission order. The cached
                 * faces point into the resident bank, not a recycled scene. */
                for (uint32_t i = 0; i < model->semis.count; ++i) {
                    ModelSemi draw = r->semis[model->semis.first + i];
                    draw.first += index;
                    r->semis[semi++] = draw;
                }
                index += model->indices.count;
                const bool retained = !new_indices && model->frame + 1 == s->frame && model->indices.first == first;
                model->frame = s->frame;
                model->indices.first = first;
                if (retained) continue;
                memcpy(indices + first, corners, model->indices.count * sizeof *indices);
            } else {
                index += pack_model(r, instance, scene->motion.steps > 1, pose++, face, indices + first, first, &semi);
                face += (instance->head.bytes - sizeof *instance) / sizeof(SceneModelFace);
                if (cockpit_owner(instance->owner))
                    gpu->draws.cockpit = (RModelRange){ first, index - first };
            }
            if (s->faces) {
                RModelRange *last = r->edit_count ? &r->edits[r->edit_count - 1] : NULL;
                if (last && last->first + last->count == first) last->count += index - first;
                else r->edits[r->edit_count++] = (RModelRange){first, index - first};
            }
        }
        gpu->draws.all.count = index - gpu->draws.all.first;
        gpu->semi_end = semi;
    }
    if (!s->faces) r->index_bytes = index * sizeof(uint32_t);
}

bool r_models_prepare(RModels *r, const DecodedScene *scene)
{
    const bool reset = r->generation != scene->generation || r->resource_epoch != scene->resource_epoch;
    const bool invalidate = r->scenery.cap && (!scene->resident_world || r->scenery.fade != (scene->motion.steps > 1));
    const bool fresh = reset || invalidate || r->serial != scene->draw_version;
    if (reset) r->point_count = 0;
    if (fresh)
        for (unsigned v = 0; v < SCENE_VIEWS_MAX; ++v)
            if (reset || v >= scene->view_count || !scene->views[v].remastered.director_ships)
                r->director[v].ships = 0;
    ModelScenery *s = &r->scenery;
    if (reset || invalidate) {
        free(s->models);
        free(s->indices);
        *s = (ModelScenery){0};
    }
    r->generation = scene->generation;
    r->resource_epoch = scene->resource_epoch;
    r->serial = scene->draw_version;
    if (!scene->remastered.model_faces) {
        memset(r->view, 0, sizeof r->view);
        return true;
    }

    const SDL_GPUBufferUsageFlags storage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ;
    r->face_bytes = r->index_bytes = r->point_bytes = r->edit_count = 0;
    bool new_indices = false;
    if (fresh) {
        uint32_t faces = scene->remastered.model_faces;
        r->face_first = s->faces;
        r->pose_count = scene->remastered.model_instances;
        if (scene->resident_world && scene->scenery_cap) {
            ++s->frame;
            s->fade = scene->motion.steps > 1;
            if (!plan_scenery(r, scene, &faces)) return false;
        }
        const size_t semis_needed = s->semis + scene->remastered.model_semis;
        if (semis_needed > r->semi_cap) {
            ModelSemi *semis = realloc(r->semis, semis_needed * sizeof *semis);
            if (!semis) return SDL_OutOfMemory();
            r->semis = semis;
            r->semi_cap = semis_needed;
        }
        r->face_bytes = (faces - r->face_first) * sizeof(ModelFace);
        const uint32_t max_indices = scene->remastered.model_faces * 6 * sizeof(uint32_t);
        new_indices = max_indices > r->indices.cap;
        if (!reserve(r, &r->indices, max_indices, SDL_GPU_BUFFERUSAGE_INDEX, NULL) ||
            !reserve(r, &r->faces, faces * sizeof(ModelFace), storage, &r->old_faces) ||
            !reserve(r, &r->poses, r->pose_count * sizeof(ModelPose), storage, NULL) ||
            !reserve(r, &r->points, scene->point_count * sizeof(ModelPoint), storage, &r->old_points))
            return false;
        r->point_first = r->point_count;
        r->point_bytes = (scene->point_count - r->point_first) * sizeof(ModelPoint);
        r->point_count = scene->point_count;
        r->face_offset = max_indices;
    } else {
        r->face_offset = 0;
    }
    r->point_offset = r->face_offset + r->face_bytes;
    r->pose_offset = r->point_offset + r->point_bytes;
    const uint32_t bytes = r->pose_offset + r->pose_count * sizeof(ModelPose);
    if (bytes > r->staging_cap) {
        const uint32_t cap = grow(r->staging_cap, bytes);
        SDL_GPUTransferBuffer *staging = SDL_CreateGPUTransferBuffer(r->device, &(SDL_GPUTransferBufferCreateInfo){
            .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = cap });
        if (!staging) return false;
        if (r->staging) SDL_ReleaseGPUTransferBuffer(r->device, r->staging);
        r->staging = staging;
        r->staging_cap = cap;
    }
    r->mapped = SDL_MapGPUTransferBuffer(r->device, r->staging, true);
    if (!r->mapped) return false;
    if (fresh) stage_faces(r, scene, new_indices);
    ModelPoint *points = (void *)(r->mapped + r->point_offset);
    for (uint32_t i = 0; i < r->point_bytes / sizeof(ModelPoint); i++) {
        const int16_t *p = scene->points[r->point_first + i];
        points[i] = (ModelPoint){ (uint16_t)p[0] | (uint32_t)(uint16_t)p[1] << 16, (uint16_t)p[2] };
    }
    return true;
}


typedef struct {
    float up[3], lift;
    RWallPlane floor[SCENE_DIRECTOR_FLOORS];
    unsigned count;
} HullSupport;

enum { HOVER_EASE = 16, MAX_HOVER_LIFT = 96, LIFT_PER_TICK = 18 }; /* half-world units */

/* Fit all exterior parts as a rigid assembly. Wrecks use the presented
 * pose; director ships use the endpoint so redraws cannot change the fit. */
static void fit_hulls(HullSupport supports[SCENE_SHIP_COUNT], unsigned fit, const DecodedScene *scene,
                      const RemasteredViewData *data, const SceneView *camera,
                      const SceneRacePose *const live[SCENE_SHIP_COUNT], double blend)
{
    for (unsigned mask = fit; mask; mask &= mask - 1) {
        const unsigned ship = __builtin_ctz(mask);
        HullSupport *support = &supports[ship];
        *support = (HullSupport){0};
        if (!data->ship_floor_count[ship]) continue;
        const SceneWallPlane *floors = data->ship_floors[ship];
        const float x = floors->normal[0], y = floors->normal[1], z = floors->normal[2];
        const float length = SDL_sqrtf(x * x + y * y + z * z);
        if (!length) continue;
        for (unsigned a = 0; a < 3; ++a) support->up[a] = floors->normal[a] / length;
        /* Measure every gap along the same axis, even across a bend. */
        for (unsigned i = 0; i < data->ship_floor_count[ship]; ++i) {
            const SceneWallPlane *floor = &floors[i];
            float along = length;
            if (i) {
                along = 0;
                for (unsigned a = 0; a < 3; ++a) along += floor->normal[a] * support->up[a];
                if (along <= 0) continue;
            }
            RWallPlane *plane = &support->floor[support->count++];
            for (unsigned a = 0; a < 3; ++a) {
                const float n = floor->normal[a] / along;
                plane->normal[a] = n;
                plane->distance += n * ((int64_t)floor->point[a] + camera->position[a]) * 0.5f;
            }
        }
    }
    for (size_t at = data->instances_first; at < data->instances_end;) {
        const SceneInstance *part = (const void *)(scene->remastered.instances + at);
        at += part->head.bytes;
        const uint32_t slot = part->owner - SCENE_OWNER_SHIP, ship = slot / 4;
        if (ship >= SCENE_SHIP_COUNT || slot % 4 == 3 || !(fit & (1u << ship))) continue;
        HullSupport *support = &supports[ship];
        if (!support->count) continue;
        const bool racing = data->director_ships & (1u << ship);
        ModelPose pose;
        pose_model(&pose, scene, camera, part, live[ship], NULL, racing ? 1 : blend, true);
        const SceneModelFace *faces = (const void *)(part + 1);
        const size_t count = (part->head.bytes - sizeof *part) / sizeof *faces;
        const SceneBounds *bounds = &scene->models[part->mesh].bounds;
        const float ease = racing ? HOVER_EASE : 0;
        for (unsigned i = 0; i < support->count; ++i) {
            const RWallPlane *plane = &support->floor[i];
            float base = plane->distance + ease, normal[3] = {0};
            for (unsigned a = 0; a < 3; a++) {
                base -= plane->normal[a] * pose.row[a][3];
                for (unsigned k = 0; k < 3; k++) normal[k] += plane->normal[a] * pose.row[a][k];
            }
            /* Most parts clear the road with their entire bounding box. */
            float worst = base;
            for (unsigned k = 0; k < 3; ++k)
                worst -= normal[k] * (normal[k] < 0 ? bounds->hi[k] : bounds->lo[k]);
            if (worst <= support->lift) continue;
            for (size_t f = 0; f < count; f++)
                for (unsigned k = 0; k < faces[f].corners; k++) {
                    const int16_t *p = scene->points[pose.first + faces[f].indices[k]];
                    const float gap = base - (normal[0] * p[0] + normal[1] * p[1] + normal[2] * p[2]);
                    support->lift = SDL_max(support->lift, gap);
                }
        }
    }
}

/* Ease in over the last 32 world units. Bound the whole vector: a change
 * of floor normal can pop even at constant lift height. Airborne targets
 * are zero, so takeoff uses the same rate limit as landing. */
static void advance_director_lift(DirectorLift *director, const HullSupport supports[SCENE_SHIP_COUNT],
                                  unsigned ships, float elapsed)
{
    const float limit = LIFT_PER_TICK * elapsed;
    for (unsigned mask = ships; mask; mask &= mask - 1) {
        const unsigned ship = __builtin_ctz(mask);
        const HullSupport *support = &supports[ship];
        const float gap = support->lift;
        const float amount = gap < HOVER_EASE ? gap * gap / (2 * HOVER_EASE) :
                             SDL_min(gap - HOVER_EASE / 2, MAX_HOVER_LIFT);
        float *from = director->from[ship], *to = director->to[ship];
        const bool continuing = director->ships & (1u << ship);
        float delta[3], distance_sq = 0;
        for (unsigned a = 0; a < 3; ++a) {
            const float target = support->up[a] * amount;
            from[a] = continuing ? to[a] : target;
            delta[a] = target - from[a];
            distance_sq += delta[a] * delta[a];
        }
        const float scale = distance_sq > limit * limit ? limit / SDL_sqrtf(distance_sq) : 1;
        for (unsigned a = 0; a < 3; ++a) to[a] = from[a] + delta[a] * scale;
    }
    director->ships = ships;
}

static void support_hulls(float lift[SCENE_SHIP_COUNT][3], DirectorLift *director, const DecodedScene *scene,
                          const DecodedView *view, const SceneView *camera,
                          const SceneRacePose *const live[SCENE_SHIP_COUNT], float phase, double blend)
{
    const RemasteredViewData *data = &view->remastered;
    const unsigned ships = data->director_ships;
    /* A render may span several substeps or whole PAL ticks. Subtract
     * serials before converting to float to preserve substep precision. */
    const float elapsed = (float)(scene->held - director->serial) + (phase - director->phase);
    const bool advance = ships && (director->ships != ships || elapsed > 0);
    const unsigned fit = data->supported_wrecks | (advance ? ships : 0);
    if (fit) {
        HullSupport supports[SCENE_SHIP_COUNT];
        fit_hulls(supports, fit, scene, data, camera, live, blend);
        for (unsigned mask = data->supported_wrecks; mask; mask &= mask - 1) {
            const unsigned ship = __builtin_ctz(mask);
            const HullSupport *support = &supports[ship];
            for (unsigned a = 0; a < 3; ++a) lift[ship][a] = support->up[a] * support->lift;
        }
        if (advance) {
            advance_director_lift(director, supports, ships, SDL_max(0.0f, elapsed));
            director->serial = scene->held;
            director->phase = phase;
        }
    }
    for (unsigned mask = ships; mask; mask &= mask - 1) {
        const unsigned ship = __builtin_ctz(mask);
        const float t = live[ship] || scene->motion.steps > 1 ? 1 : (float)blend;
        for (unsigned a = 0; a < 3; ++a) {
            const float start = director->from[ship][a];
            lift[ship][a] = start + (director->to[ship][a] - start) * t;
        }
    }
}

static float sort_depth(const DecodedScene *scene, const ModelPose *pose, const SceneModelFace *face,
                        const float z[4], double blend)
{
    const bool resolved = pose->flags & POSE_RESOLVED;
    float depth = 0;
    for (unsigned k = 0; k < face->corners; k++) {
        const unsigned vertex = face->indices[k];
        const int16_t *p = scene->points[pose->first + vertex];
        float x[3] = { p[0], p[1], p[2] };
        if (pose->previous != UINT32_MAX) {
            const int16_t *old = scene->points[pose->previous + vertex];
            for (unsigned a = 0; a < 3; a++) x[a] = (float)(old[a] + (p[a] - old[a]) * blend);
        }
        float point[3];
        for (unsigned a = resolved ? 2 : 0; a < 3; a++) {
            const float *row = pose->row[a];
            point[a] = row[3] + (row[0] * x[0] + row[1] * x[1] + row[2] * x[2]);
        }
        depth += resolved ? point[2] : z[0] * point[0] + z[1] * point[1] + z[2] * point[2] + z[3];
    }
    return depth / face->corners;
}

RModelDraws r_models_view(RModels *r, const DecodedScene *scene, const DecodedView *view, const SceneView *projection,
                         const float rotation[9], const ResolvedView live_view[2], double blend,
                         RModelCamera *camera, const RContactRanges *contacts, float lift[SCENE_SHIP_COUNT][3],
                         SemiDraw *semis, size_t *semi_count)
{
    const ModelView *gpu = &r->view[projection->view];
    if (!gpu->draws.all.count) return gpu->draws;
    for (unsigned a = 0; a < 3; a++) {
        const float scale = a == 1 ? projection->aspect * (1.0f / (256 * 4096)) : 1.0f / 4096;
        for (unsigned k = 0; k < 3; k++) camera->row[a][k] = rotation[a * 3 + k] * scale;
    }
    camera->row[2][3] = projection->distance >> 1;
    RModelDraws draws = gpu->draws;
    RFrustum frustum;
    if (scene->full_world) frustum = r_frustum(camera->projection, camera->row);
    camera->pal_phase = scene->motion.steps > 1 ? (float)scene->motion.phase / scene->motion.steps : 0;
    const SceneRacePose *live_poses[SCENE_SHIP_COUNT];
    for (unsigned ship = 0; ship < SCENE_SHIP_COUNT; ++ship) live_poses[ship] = scene_live_pose(&scene->motion, ship);
    const unsigned supported = view->remastered.director_ships | view->remastered.supported_wrecks;
    if (supported)
        support_hulls(lift, &r->director[projection->view], scene, view, projection, live_poses, camera->pal_phase, blend);
    ModelPose *poses = (void *)(r->mapped + r->pose_offset);
    uint32_t dynamic_pose = gpu->pose, i = gpu->semi_first;
    for (size_t at = view->remastered.instances_first; at < view->remastered.instances_end;) {
        const SceneInstance *instance = (const void *)(scene->remastered.instances + at);
        at += instance->head.bytes;
        const SceneryModel *model = scenery_model(&r->scenery, instance, projection->view);
        const uint32_t pose = model ? model->pose : dynamic_pose++;
        ModelPose transform;
        /* Fourth slot is cockpit geometry, not an exterior hull part. */
        const uint32_t part = instance->owner - SCENE_OWNER_SHIP;
        const uint32_t shell = instance->owner - SCENE_OWNER_SHIP_EFFECT;
        const bool status = shell < SCENE_SHIP_COUNT * 2;
        const uint32_t ship = status ? shell / 2 : part / 4;
        const SceneRacePose *live = ship < SCENE_SHIP_COUNT ? live_poses[ship] : NULL;
        pose_model(&transform, scene, projection, instance, live, live_view, blend, ship < SCENE_SHIP_COUNT);
        if (model && scene->full_world) {
            const SceneBounds *bounds = &scene->models[instance->mesh].bounds;
            float lo[3], hi[3];
            for (unsigned a = 0; a < 3; ++a) {
                lo[a] = transform.row[a][3] + bounds->lo[a] * 0.5f;
                hi[a] = transform.row[a][3] + bounds->hi[a] * 0.5f;
            }
            if (r_outside(&frustum, lo, hi)) {
                r_skip(&draws.gaps, model->indices.first, model->indices.count);
                i += model->semis.count;
                continue;
            }
        }
        const bool hull = status || (part < SCENE_SHIP_COUNT * 4 && part % 4 != 3);
        if (hull && (supported & (1u << ship)))
            for (unsigned a = 0; a < 3; a++) transform.row[a][3] += lift[ship][a];
        const uint32_t range = hull ? contacts->ship[ship] : r_contact_range(contacts, instance->owner);
        transform.flags |= (range & 255u) << 8 | (range & 0xffff0000u);
        if (hull) transform.flags |= 1u << 24; /* opaque depth belongs to a ship */
        if (status) transform.flags |= POSE_SHELL;
        poses[pose] = transform;
        /* Depth keys use the CPU copy, not the write-combined staging map. */
        for (; i < gpu->semi_end && r->semis[i].pose == pose; i++) {
            const ModelSemi *semi = &r->semis[i];
            const SceneModelFace *face = semi->face;
            const float depth = sort_depth(scene, &transform, face, camera->row[2], blend);
            semis[(*semi_count)++] = (SemiDraw){ semi->first, face->corners == 4 ? 6 : 3,
                                               1u + ((face->tpage >> 5) & 3u), depth,
                                               cockpit_owner(instance->owner) ? R_COCKPIT : R_MODEL };
        }
    }
    return draws;
}

static void upload(RModels *r, SDL_GPUCopyPass *copy, ModelBuffer dst, uint32_t at, uint32_t offset,
                   uint32_t bytes, bool cycle)
{
    SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation){ r->staging, at },
                          &(SDL_GPUBufferRegion){ dst.buffer, offset, bytes }, cycle);
}

void r_models_upload(RModels *r, SDL_GPUCopyPass *copy)
{
    if (!r->mapped) return;
    SDL_UnmapGPUTransferBuffer(r->device, r->staging);
    r->mapped = NULL;
    const uint32_t prefix = r->point_first * sizeof(ModelPoint);
    if (r->old_points) {
        if (prefix)
            SDL_CopyGPUBufferToBuffer(copy, &(SDL_GPUBufferLocation){ .buffer = r->old_points },
                &(SDL_GPUBufferLocation){ .buffer = r->points.buffer }, prefix, false);
        SDL_ReleaseGPUBuffer(r->device, r->old_points);
        r->old_points = NULL;
    }
    if (r->point_bytes) upload(r, copy, r->points, r->point_offset, prefix, r->point_bytes, false);
    if (r->index_bytes) upload(r, copy, r->indices, 0, 0, r->index_bytes, true);
    for (size_t i = 0; i < r->edit_count; ++i) {
        const RModelRange edit = r->edits[i];
        const uint32_t offset = edit.first * sizeof(uint32_t);
        upload(r, copy, r->indices, offset, offset, edit.count * sizeof(uint32_t), false);
    }
    const uint32_t face_prefix = r->face_first * sizeof(ModelFace);
    if (r->old_faces) {
        if (face_prefix)
            SDL_CopyGPUBufferToBuffer(copy, &(SDL_GPUBufferLocation){ .buffer = r->old_faces },
                &(SDL_GPUBufferLocation){ .buffer = r->faces.buffer }, face_prefix, false);
        SDL_ReleaseGPUBuffer(r->device, r->old_faces);
        r->old_faces = NULL;
    }
    if (r->face_bytes) upload(r, copy, r->faces, r->face_offset, face_prefix, r->face_bytes, !face_prefix);
    upload(r, copy, r->poses, r->pose_offset, 0, r->pose_count * sizeof(ModelPose), true);
}

void r_models_bind(const RModels *r, SDL_GPURenderPass *pass)
{
    SDL_BindGPUIndexBuffer(pass, &(SDL_GPUBufferBinding){ .buffer = r->indices.buffer }, SDL_GPU_INDEXELEMENTSIZE_32BIT);
    SDL_BindGPUVertexStorageBuffers(pass, 0, (SDL_GPUBuffer *const[]){ r->points.buffer, r->faces.buffer, r->poses.buffer }, 3);
}
