/* Native race caller owners. Game-code notice: src/game/UPSTREAM_NOTICE. */
#ifndef SHIP_GAME_RACE_H
#define SHIP_GAME_RACE_H
#include <libgte.h>
#include "race_assets.h"
#include "circuit_resources.h"
#include "event_scene.h"
#include "billboards.h"
#include "route_markers.h"
#include "ship_construction.h"
#include "resident_game.h"
#include "weather_simulation.h"
#include "backdrop_storage.h"
#include "birds.h"
#include "output_list.h"
#include "render_resources.h"
#include "race_timing.h"
#include "effect_simulation.h"
#include "full_effects.h"
#include "scene_record.h"
#include "camera_update.h"
#include "gate_hazard.h"
#include "race_rules.h"
#include "ai_control.h"
#include "ship_collision.h"
#include "ship_physics.h"
#include "game_race_menu.h"

/* Independent route state for a spectator. The recorded player camera keeps
 * consuming its input and updating its filters even when it isn't drawn. */
typedef struct {
    ViewCamera camera, *player_camera;
    TransformObject position, rotation;
    CircuitView views[CIRCUIT_VIEW_COUNT];
    ShipCameraBlend blend;
    ShipDirectorBoom boom;
    ShipSoundTracking tracking[2];
    float basis[9];
    int16_t left, right, player_left, player_right;
} ShipWatchCamera;

typedef struct {
    int32_t position[3];
    int16_t left_airbrake, right_airbrake;
    Section *section;
    VECTOR velocity;
    float pitch_fraction;
    int16_t angle[3], forward[3], side[3], up[3];
    int16_t thrust;
    uint16_t speed;
} ShipReplaySample;

typedef struct {
    ShipReplaySample sample;
    Section *last_section;
    ShipWallImpact wall;
    ShipTrackMotion track;
} ShipReplayPose;

/* Approved G-only correction: trail tables over one racer's own first slot
 * model, for the wrecks retail would index past the viewed craft's tables. */
typedef struct {
    int16_t order[128];
    uint8_t spans[128];
    unsigned count; /* 0: the wreck fits the viewed craft's tables */
} ShipTrailTables;

/* Only ships that drew a reflection in this view get a substep pass. */
typedef struct {
    uint32_t seed;
    CVECTOR color;
    uint8_t ship;
    bool sparks, starting, countdown_camera;
} ShipRoadSample;

/* PAL 2X-8X: a world view's effect pass as the PAL update drew it, for the
 * substep blocks (ship_game_race_step_effects). */
typedef struct {
    Gte gte;
    ViewCamera camera;
    ViewObject object;
    ShipSceneCamera scene;
    uint32_t scene_view;
    uint32_t pool_random;
    unsigned buffer;
    unsigned viewed; /* the view's own ship, which has no world ribbon */
    unsigned road_count;
    ShipRoadSample road[SCENE_SHIP_COUNT];
} ShipRaceStepView;

/* Nozzle pose and emitted colour at each simulation step. Each supported
 * step count divides SHIP_TRAIL_UNITS exactly. */
enum { SHIP_TRAIL_SAMPLES = 64, SHIP_TRAIL_UNITS = SHIP_MOTION_UNITS };
typedef struct {
    int32_t center[3], axis_a[3], axis_b[3];
    uint32_t time, rgb;
} ShipTrailSample;
typedef struct {
    ShipTrailSample samples[SHIP_TRAIL_SAMPLES];
    int32_t oriented_fade[2]; /* previous and current PAL thrust fade */
    uint8_t head, count;
} ShipTrailHistory;

/* A detached race's player control at one step, as the live race used it. */
typedef struct {
    ControlState control;
    uint16_t airbrakes;
} ShipReplayInput;
enum { SHIP_REPLAY_STEPS = 8 };

typedef struct {
    int32_t clock;
    size_t substep;    /* first sample group after phase zero */
    uint8_t phases;    /* number of recorded substeps, excluding phase zero */
    uint8_t steps; /* the update's PAL 2X-8X rate; 0 or 1 replays no substeps */
    bool substep_actions; /* later ControlStates carry effective action edges */
    ShipReplayInput input[2][SHIP_REPLAY_STEPS]; /* per port; [0] is the PAL update's */
    ShipReplayPose ship[15];
} ShipReplayFrame;

typedef struct {
    ShipReplayFrame *frames;
    size_t count, capacity, cursor;
    ShipReplaySample (*samples)[SCENE_SHIP_COUNT];
    size_t sample_count, sample_capacity;
    bool checkpoint_running; /* do not reapply actions while the replay clock is stopped */
    ShipReplayInput pending[2]; /* the PAL update's input, until its frame is captured */
    bool capture, detached;
} ShipRaceReplay;

typedef struct {
    uint8_t classes[15];
    int8_t limits[4];
    int32_t result_mode, pickup_level;
    uint16_t base_textures, chunk_count;
    int16_t scene_count, scene_texture_base;
    int16_t (*chunk_indices)[21];
    char path[64];
    heap_blk *allocation_heap;
    ShipRaceModels models;
    ShipRaceAssets assets;
    ShipCircuitResources circuit;
    ShipSceneModels scene;
    ObjectHeader *scene_objects[1];
    ShipAnimationAssets animations;
    ShipEventScene events;
    ShipBillboards billboards;
    ShipShadow *shadows;
    ShipSectionMarker *section_markers;
    int32_t section_marker_count, glow_count;
    uint16_t route_marker_count;
    TrackFace *glow_faces[128];
    Section *start;
    LapSlot *laps;
    ShipRaceTuning tuning;
    ShipRaceConstruction grid;
    int16_t grid_order[16];
    ShipListEntry active[15];
    ViewCamera camera;
    int32_t trail_count;
    int32_t trail_shade;         /* 80176324 */
    uint8_t trails_first;        /* 8012268c's persistent first local */
    int32_t menu_columns[4], menu_rows[16]; /* initialized 80175ef8/80175f08 */
    RacerTrailState trail_state[15];
    RacerTrailPair trail_pairs[15];
    RacerResetBlock scene_trails[15]; /* world history independent of classic visibility */
    ShipTrailHistory scene_trail_samples[15];
    uint32_t scene_trail_clock; /* PAL updates that sampled scene_trails */
    uint32_t gouraud_quad_bytes; /* 80176348, retail accounting */
    int32_t trail_quads;         /* 801e5684 */
    uint32_t glow_pixels[0x1000]; /* 801e57f8, shared StoreImage readback */
    ObjectHeader *trail_models;
    ShipLockOn locks[15];        /* 801e9e74, retained BSS across race restarts */
    ShipLockOnOverlay lock_overlays[15][2];
    uint8_t pickup_profile;
    int16_t pickup_thresholds[2][8];
    uint8_t pad_phases[64]; /* PAL 2X-8X: each pickup pad's collection phase */
    ShipSpawnEffects spawn;
    ShipRecordingInit recording;
    int32_t recording_pending, playback_mode; /* 8018ae84, 801973cc */
    ShipRaceReplay replay;
    /* 801406c4 scene effects. Weather/backdrop only for tracks 4/6. */
    ShipDebrisEffects debris;
    ShipEventStorage *event_records;
    ShipParticleStorage particles;
    ShipWeatherStorage weather;
    ShipBackdropStorage backdrop;
    int16_t *trail_order;  /* 801e2478: viewed craft's trail choices by angle */
    uint8_t *trail_spans;  /* 801e2474 */
    unsigned trail_choices; /* entries in both */
    ShipTrailTables own_trails[14]; /* per backed slot row, native: outside retail's heap */
    RouteMarker route_markers[3];
    ObjectHeader route_models[3];
    ShipRouteMarkerMaterial route_material;
    int16_t route_levels[7];
    uint8_t route_palette[7][4];
    uint8_t config[SHIP_CIRCUIT_CONFIG_BYTES];
    uint8_t config_entries[SHIP_CIRCUIT_ENTRIES_BYTES];
    FaceSlot bonuses[24];
    /* 8012268c's pre-loop setup (800f8464..800edec0). */
    ShipBirds birds;
    ShipTextureBank banks[(0x801e5664 - 0x801e2724) / 504][2]; /* 801e2724 */
    ShipRenderResources render;
    ShipOutputList outputs;
    ShipCircuitRoutes routes;
    int32_t frames; /* 8012268c's fields per race frame: 1, or 2 linked */
    int32_t first_view; /* 80175eb8, cleared after the first submitted view */
    /* 8012268c's frame-loop owners, reset by 8012bb58. */
    ShipRaceTiming timing;        /* 80173ae0/e4/e8 clocks, 801cda30 */
    ViewCamera *active_camera;    /* 80194b94 */
    int32_t frame_clock;          /* 80173aec: race-loop frames, stored in replays */
    int32_t unknown_d75c0;        /* 801d75c0 */
    int32_t wrecks[15];           /* 801e9da4 */
    int32_t energy[15], energy_fraction[15], previous_energy[15]; /* 801ea75c, 801ea798, 801ea844 */
    int32_t unknown_8f0ac, menu_page, dim_value, fade_step, fade_value;
    int32_t menu_state;           /* 80174938 */
    int8_t replay_override;       /* 80175cc0 */
    int8_t exit_pending;         /* 8018f0a4: ends the race loop */
    int16_t attract_idle_ticks;
    uint8_t four_reserved, type8; /* 80178364, 80176328 */
    uint16_t weapon_scene_lifetimes[30];
    SceneWallPlane weapon_scene_impacts[15];
    uint8_t targeted[16];         /* 801ea988 */
    int32_t collision_mode;       /* 80173300 */
    /* 8012268c's per-frame inputs. */
    int32_t speed_scale;          /* 80173af8: fields since the previous frame, 2..6 */
    int8_t speed_class;           /* 801910cc: roster +8 */
    int32_t link_timeout;         /* 80174918 */
    uint32_t quit_claim;          /* 80175f90 */
    ShipEffectBanks effect_banks; /* 8017f838/834/82c tile/dot/quad offsets */
    int32_t effect_aspect;        /* initialized 80173af0, not projection aspect */
    /* Live simulation owners; retained across frames, not PSX address views. */
    int32_t physics_shift, start_timer, collision_probes;
    int32_t energy_display[15];
    ShipEventClock event_clock;
    int16_t controls[15];
    uint8_t elimination_active, round;
    int16_t droid_clock;
    uint32_t text_index;
    int32_t hud_mode;            /* 80173f98 */
    ShipModelQueue model_queue;  /* 801762d0 count; 801e2624 nodes */
    ShipWallImpact wall_impacts[15];
    ShipTrackMotion track_motion[15];
    double pitch_fractions[15]; /* Reduced input at 2×–8×: residual above the retail pitch field */
    uint16_t precise_pitch_players;
    ShipAiMotion ai_motion[15]; /* the PAL update's AI decisions, for its substeps */
    ShipContactTimes contacts;
    uint16_t contact_pushed[15];    /* dev: the same since the last trace sample */
    /* PAL 2X-8X lap crossings: each ship's section and position after its
     * latest step; its latest forward crossing of the lap line, in PAL
     * updates on the frame_clock scale; and the ships whose crossing the
     * next timing pass has not taken yet. */
    const Section *step_sections[15];
    VECTOR step_positions[15];
    double crossings[15];
    uint16_t crossings_pending;
    uint16_t lock_notified;     /* racers that acquired targets this PAL tick */
    uint16_t airbrakes[15];     /* native pressure, per racer: low byte left, high right */
    int64_t next_hyperthrust[2]; /* earliest repeat in simulation time */
    VECTOR ship_tips[2][16];     /* 801e12ac; XYZ only */
    int32_t cockpit_offsets[6];  /* 8017628c..801762a0 */
    uint8_t cockpit_color[3];    /* 801e1b0c */
    SVECTOR hull_workspace[171]; /* 801e1f28, separate from model scratch */
    int32_t wander[15], timers5[15], timers11[15], durations[13];
    uint8_t steering_divisor, energy_cheat, burst_alternation, wave_distance;
    Position gate;
    ShipEffects effects;
    ShipEffectUpdate effects_update;
    ShipFullEffects full_storage, *full_effects;
    ShipRaceStepView step_views[2];
    uint8_t step_view_count;
    ObjectHeader *debris_models[15];
    int32_t glow_level, glow_step;
    int32_t frames_left, dim_step;
    uint8_t pause_initial;
    int32_t pause_frames;
    /* The playing track's banner: 0 before the fly-by, 1 showing, 2 done.
     * music_banner_ns counts the wall clock it has shown, not under the
     * pause menu, from music_banner_at (0 until it first draws). */
    uint8_t music_banner;
    uint64_t music_banner_ns, music_banner_at;
    uint16_t pause_fields; /* pause updates, scrolling its playing track */
    ShipGameRaceMenu results;
    ShipClipInput clip;
    ShipTrackVertex *track_workspace; /* sections too long for the shared words */
    CircuitEntry camera_entries[128];
    CircuitView camera_views[CIRCUIT_VIEW_COUNT];
    int16_t camera_modes[CIRCUIT_ROUTE_MODE_COUNT];
    ShipCameraRoute camera_route;
    ShipCameraBlend camera_blend;
    uint16_t trackside_cameras;
    float trackside_rotation[SCENE_RACE_PLAYERS][9];
    ShipWatchCamera watch[SCENE_RACE_PLAYERS];
    bool director, retail_director, director_clearance;
    struct { uint32_t flags, effects; int32_t distance; uint8_t mask; } watch_cull[15];
} ShipGameRace;
#endif
