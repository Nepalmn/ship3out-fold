/* Game-code notice: src/game/UPSTREAM_NOTICE. */
#ifndef SHIP_GAME_CAMERA_UPDATE_H
#define SHIP_GAME_CAMERA_UPDATE_H
#include "camera_simulation.h"
#include "circuit_resources.h"
#include "sound_geometry.h"

typedef struct {
    int64_t time;
    double pull, lens_scale;
} ShipDirectorBoom;

typedef struct {
    ShipCameraBlend *blend;             /* shared route/views, ships, selected and clock */
    const ShipCircuitResources *circuit;
    ShipSoundTracking *tracking;        /* actual ShipSoundGeometry.tracking[2] */
    const int16_t *route_modes;         /* decoded CircuitConfig.route_mode */
    size_t route_count;
    int32_t enabled;                    /* CircuitConfig.route_camera_gate */
    int32_t section_mode;               /* 801d1b80: exactly one is long walk */
    float *rotation;                   /* optional unquantized R eye matrix in 4.12 units */
    ShipDirectorBoom *boom;            /* Remastered spectator only */
} ShipCameraUpdate;

/* 800f2ff4: route-mode selection, original primary/other sound column and
 * changed flag transition, attached fallback or actual native blend followed by
 * SDK angles, transform placement and nearest/continuing section search.
 * Uses racer->ship_index, not the racer's array index. Does not clear changed;
 * any nonzero retained value selects global search. Reached view indices must
 * be 0..CIRCUIT_VIEW_COUNT-1; reached route indices and all traversed section
 * owners must be backed.
 * Caller binds actual camera/object/full TransformObject and explicit GTE.
 * Only the optional director boom queries the circuit faces. */
void ship_camera_update(ShipCameraUpdate *, ViewCamera *, const Racer *, Gte *);
#endif
