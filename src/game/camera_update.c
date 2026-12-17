/* Derived from ag3-decomp; game-code notice: src/game/UPSTREAM_NOTICE. */
#include "camera_update.h"
#include "effects.h"
#include "gte_math.h"
#include "transform_ops.h"
#include <libgte.h>
#include <math.h>
#include "ship_abort.h"

/* Intersect the actual face, not its infinite plane. Tunnel sides can be
 * banked, twisted and made of several panels above one another. */
static double panel_hit(const double origin[3], const double ray[3],
                        const TrackPoint *a, const TrackPoint *b, const TrackPoint *c)
{
    const double x = (double)b->vx - a->vx, y = (double)b->vy - a->vy, z = (double)b->vz - a->vz;
    const double u = (double)c->vx - a->vx, v = (double)c->vy - a->vy, w = (double)c->vz - a->vz;
    const double hx = ray[1]*w - ray[2]*v, hy = ray[2]*u - ray[0]*w, hz = ray[0]*v - ray[1]*u;
    const double det = x*hx + y*hy + z*hz;
    if (det == 0) return INFINITY;
    const double dx = origin[0] - a->vx, dy = origin[1] - a->vy, dz = origin[2] - a->vz;
    const double s = (dx*hx + dy*hy + dz*hz) / det;
    if (s < 0 || s > 1) return INFINITY;
    const double qx = dy*z - dz*y, qy = dz*x - dx*z, qz = dx*y - dy*x;
    const double t = (ray[0]*qx + ray[1]*qy + ray[2]*qz) / det;
    if (t < 0 || s + t > 1) return INFINITY;
    const double hit = (u*qx + v*qy + w*qz) / det;
    return hit > 0 ? hit : INFINITY;
}

static double director_trace(const Circuit *circuit, const Section *section,
                             const double origin[3], const double ray[3])
{
    const Section *nearby[] = { section, section->prev, section->next };
    double first = INFINITY;
    for (unsigned i = 0; i < 3; ++i) {
        const Section *s = nearby[i];
        if (!s) continue;
        for (int k = 0; k < s->face_count; ++k) {
            const TrackFace *face = &circuit->faces[s->face + k];
            const Normal n = face->normal;
            if (n.vx*ray[0] + n.vy*ray[1] + n.vz*ray[2] >= 0) continue;
            const TrackPoint *points = circuit->points;
            const TrackPoint *a = &points[face->point[0]], *c = &points[face->point[2]];
            first = fmin(first, panel_hit(origin, ray, a, &points[face->point[1]], c));
            first = fmin(first, panel_hit(origin, ray, a, c, &points[face->point[3]]));
        }
    }
    return first;
}

static void director_clearance(ShipCameraUpdate *state, const Ship *ship, int lens,
                               int32_t start[3], const int32_t target[3], bool cut)
{
    ShipDirectorBoom *boom = state->boom;
    const int64_t now = ship_motion_time(state->blend->clock, state->blend->step);
    const double elapsed = (now - boom->time) / (double)SHIP_MOTION_UNITS;
    const double previous = !cut && elapsed >= 0 && elapsed <= 1 ? boom->pull : 0;
    *boom = (ShipDirectorBoom){.time = now, .lens_scale = 1};

    /* The projection adds `lens` to camera Z. Trace to the optical centre,
     * not the transform origin, and put the offset back after re-aiming. */
    double aim[3], ray[3], length2 = 0;
    for (unsigned i = 0; i < 3; ++i) {
        aim[i] = (double)target[i] - start[i];
        length2 += aim[i]*aim[i];
    }
    const double length = sqrt(length2);
    if (length == 0 || length + lens <= 0) return;
    const double centre[] = { ship->pos.vx, ship->pos.vy, ship->pos.vz };
    double range2 = 0;
    for (unsigned i = 0; i < 3; ++i) {
        ray[i] = start[i] - centre[i] - aim[i] * lens / length;
        range2 += ray[i]*ray[i];
    }
    const double range = sqrt(range2);
    const Circuit *circuit = &state->circuit->circuit;
    /* Leave intervening hills and distant trackside shots alone. Only
     * recover an eye crossing the local track shell, with a short lead-in. */
    enum { REACH = 1024, CLEARANCE = 48, LEAD = 2 * CLEARANCE };
    if (range < LEAD) return;
    if (!previous) {
        const double gap = (director_trace(circuit, ship->section, centre, ray) - 1) * range;
        if (gap < -REACH || gap >= LEAD) return;
    }

    /* Swing up as the boom shortens. A straight pull can put the lens
     * inside a ship hugging the wall. Limit the pivot by the roof too. */
    const double up[] = { 0, -1, 0 };
    const double roof = director_trace(circuit, ship->section, centre, up);
    const double rise = fmax(0, fmin(fmin(400, range * 0.5), roof - CLEARANCE));
    const double pivot[] = { centre[0], centre[1] - rise, centre[2] };
    ray[1] += rise;
    const double span = sqrt(ray[0]*ray[0] + ray[1]*ray[1] + ray[2]*ray[2]);
    const double wall = (director_trace(circuit, ship->section, pivot, ray) - 1) * span;
    /* Round the onset of contact, but never ease through a solid wall.
     * Release on the motion clock, independent of redraws and PAL rate. */
    double pull = 0;
    if (wall <= 0) pull = CLEARANCE - wall;
    else if (wall < LEAD) pull = (LEAD - wall) * (LEAD - wall) / (2 * LEAD);
    if (pull < previous) pull = fmax(pull, previous * exp2(-elapsed / 1.5));
    boom->pull = pull < 0.5 ? 0 : fmin(pull, span);
    if (!boom->pull) return;
    double eye[3], distance2 = 0;
    for (unsigned i = 0; i < 3; ++i) {
        eye[i] = pivot[i] + ray[i] * (1 - boom->pull / span);
        aim[i] = target[i] - eye[i];
        distance2 += aim[i]*aim[i];
    }
    const double distance = sqrt(distance2);
    if (distance <= fmax(lens, 0)) return;
    for (unsigned i = 0; i < 3; ++i)
        start[i] = (int32_t)lround(eye[i] + aim[i] * lens / distance);
    /* Keep the near side of the hull in frame, not just its centre.
     * Limit the widening on very close shots. */
    const double range_to_target = length + lens;
    const double hull_depth = fmin(128, range_to_target * 0.25);
    boom->lens_scale = fmax(0.35, fmin(1, (distance - hull_depth) / (range_to_target - hull_depth)));
}

void ship_camera_update(ShipCameraUpdate *state, ViewCamera *camera,
                         const Racer *racer, Gte *gte)
{
    ShipCameraBlend *blend = state->blend;
    if (racer->ship_index >= 15) abort();
    const Ship *ship = &blend->ships[racer->ship_index];
    CircuitView *first = &blend->route->views[0];
    int32_t mode;
    if (!state->enabled) {
        mode = -1;
    } else if (!racer->destroyed && (first->limit == -1 ||
               (int32_t)((uint32_t)blend->clock - (uint32_t)first->limit) < 196) &&
               first->mode == 1) {
        mode = 0;
    } else {
        if (!ship->section || ship->section->route < 0 ||
            (size_t)ship->section->route >= state->route_count) abort();
        mode = state->route_modes[ship->section->route];
    }
    ShipSoundTracking *tracking = &state->tracking[racer->ship_index != blend->selected];
    if (tracking->camera_mode != mode) {
        tracking->changed = 1;
        tracking->camera_mode = (int16_t)mode;
    }
    TransformObject *transform = (TransformObject *)camera->object->rotation;
    if (mode == -1) {
        if (state->boom) *state->boom = (ShipDirectorBoom){.lens_scale = 1};
        ship_camera_attached(camera, racer, blend->ships);
        if (state->rotation) {
            const MATRIX *basis = (const MATRIX *)transform;
            for (unsigned a = 0; a < 3; ++a)
                for (unsigned k = 0; k < 3; ++k) state->rotation[a * 3 + k] = basis->m[a][k];
        }
    } else {
        if ((uint32_t)mode >= CIRCUIT_VIEW_COUNT) abort();
        int32_t start[3], target[3], unused[3], roll;
        ship_camera_blend(blend, start, target, unused, &roll, ship, mode, gte);
        if (state->boom)
            director_clearance(state, ship, racer->camera_left, start, target, tracking->changed);
        int32_t delta[3];
        for (unsigned axis = 0; axis < 3; ++axis)
            delta[axis] = (int32_t)((uint32_t)target[axis] - (uint32_t)start[axis]);
        uint32_t x = (uint32_t)(delta[0] >> 3), z = (uint32_t)(delta[2] >> 3);
        int32_t horizontal = (int32_t)(ship_square_root0(gte, (int32_t)(x * x + z * z)) * 8u);
        camera->rot[0] = (int16_t)ratan2(delta[0], delta[2]);
        camera->rot[1] = (int16_t)ratan2(delta[1], horizontal);
        camera->rot[2] = (int16_t)roll;
        ship_transform_rotation(transform, (int16_t)roll, camera->rot[1], camera->rot[0]);
        if (state->rotation) {
            const double ground = hypot((double)delta[0], delta[2]);
            const double length = hypot(ground, delta[1]);
            const double sx = ground ? delta[0] / ground : 0;
            const double cx = ground ? delta[2] / ground : 1;
            const double sy = length ? delta[1] / length : 0;
            const double cy = length ? ground / length : 1;
            const double sz = rsin(roll), cz = rcos(roll);
            const double p = sz * sy, f = cz * sy;
            const float rotation[9] = {
                cx * cz - p * sx, sz * cy, -sx * cz - p * cx,
                -sz * cx - f * sx, cz * cy, sz * sx - f * cx,
                4096 * cy * sx, 4096 * sy, 4096 * cy * cx,
            };
            for (unsigned k = 0; k < 9; ++k) state->rotation[k] = rotation[k];
        }
        ship_view_position(camera->object, (int32_t)(0u - (uint32_t)start[0]),
            (int32_t)(0u - (uint32_t)start[1]), (int32_t)(0u - (uint32_t)start[2]));
        if (tracking->changed) {
            camera->section = ship_circuit_nearest_section(state->circuit, gte, start);
        } else {
            camera->section = ship_effect_walk_section(camera->section,
                (VECTOR){start[0],start[1],start[2],0}, state->section_mode);
        }
    }
    transform->transform_dirty = 1;
}
