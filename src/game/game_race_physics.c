/* Native race simulation caller. Game-code notice: src/game/UPSTREAM_NOTICE. */
#include "game_main.h"
#include "collision_vectors.h"
#include "game_state.h"
#include "asset.h"
#include "event_data.h"
#include "camera_chase_internal.h"
#include "camera_player.h"
#include "race_rules.h"
#include "racer_state.h"
#include "race_finish.h"
#include "racer_effects.h"
#include "rescue_droid.h"
#include "sound_engine.h"
#include "sound_game.h"
#include "ship_appearance.h"
#include "ship_update.h"
#include "weapon_dispatch.h"
#include "scene_record.h"
#include "pad_native.h"
#include "transform_ops.h"
#include "hud_widgets.h"
#include "wipe/pad.h"
#include <math.h>
#include <stdio.h>
#include "ship_abort.h"
#include <string.h>

/* Only contexts live here: all mutable data belongs to the game/race owners.
 * No retail section, callback, packet or sound snapshots cross this call. */
typedef struct {
    ShipDamage damage;
    ShipPhysics physics;
    ShipCollision collision;
    ShipMarkerEffects markers;
    ShipExpandingBurst burst;
    ShipMine mine;
    ShipDrain drain;
    ShipMissile missile;
    ShipProjectile projectile;
    ShipTrackWave wave;
    ShipHomingUpdate homing;
    ShipGateHazard gate;
    ShipWeapons weapons;
    ShipPickupButtons pickups;
    ShipAvoidance avoidance;
    ShipAiControl ai;
    ShipPlayerControl player;
    ShipTrackReturn rescue;
    ShipStartControl start;
    ShipControllers controllers;
    ShipUpdate update;
} RacePhysics;

void ship_game_race_simulation_init(ShipGame *game)
{
    ShipGameRace *race = &game->race;
    race->precise_pitch_players = 0;
    memset(race->watch, 0, sizeof race->watch);
    race->director = false;
    /* Entry records contain no pointers; decode the fields consumed by the
     * camera rather than installing serialized PSX addresses in native views. */
    for (unsigned i = 0; i < 128; ++i) {
        const uint8_t *wire = race->config_entries + i * 0xe8;
        CircuitEntry *entry = &race->camera_entries[i];
        entry->position_mode = (int16_t)ship_asset_u16(wire + 8);
        entry->distance = (int16_t)ship_asset_u16(wire + 10);
        entry->position_x = (int32_t)ship_asset_u32(wire + 12);
        entry->position_y = (int32_t)ship_asset_u32(wire + 16);
        entry->position_z = (int32_t)ship_asset_u32(wire + 20);
        entry->unknown_1c = (int32_t)ship_asset_u32(wire + 28);
        entry->blend = (int16_t)ship_asset_u16(wire + 44);
        entry->pull = (int16_t)ship_asset_u16(wire + 46);
        entry->viewport_height.word = (int32_t)ship_asset_u32(wire + 48);
        entry->viewport_width.word = (int32_t)ship_asset_u32(wire + 52);
        entry->forward_offset = (int32_t)ship_asset_u32(wire + 56);
        entry->lateral_offset = (int32_t)ship_asset_u32(wire + 60);
        entry->vertical_offset = (int32_t)ship_asset_u32(wire + 64);
        entry->duration = (int32_t)ship_asset_u32(wire + 224);
        entry->next_index = (int32_t)ship_asset_u32(wire + 228);
    }
    for (unsigned i = 0; i < CIRCUIT_VIEW_COUNT; ++i) {
        const uint8_t *wire = race->config + offsetof(CircuitConfigWire, routes) + i * sizeof(CircuitRouteWire);
        CircuitView *view = &race->camera_views[i];
        view->mode = (int32_t)ship_asset_u32(wire + offsetof(CircuitRouteWire, mode));
        view->section = race->routes.routes[i][0];
        const uint8_t *entry_number = wire + offsetof(CircuitRouteWire, entry_number);
        view->entry_a = (int32_t)ship_asset_u32(entry_number);
        view->entry_b = (int32_t)ship_asset_u32(entry_number + 4);
        view->param_a = (int32_t)ship_asset_u32(wire + offsetof(CircuitRouteWire, param_a));
        view->param_b = (int32_t)ship_asset_u32(wire + offsetof(CircuitRouteWire, param_b));
        view->route_duration = (int32_t)ship_asset_u32(wire + offsetof(CircuitRouteWire, duration));
        view->limit = (int32_t)ship_asset_u32(wire + offsetof(CircuitRouteWire, limit));
    }
    for (unsigned i = 0; i < sizeof race->camera_modes / sizeof *race->camera_modes; ++i)
        race->camera_modes[i] = (int16_t)ship_asset_u16(race->config + offsetof(CircuitConfigWire, route_mode) + i * 2);
    race->camera_route.entries = race->camera_entries;
    race->camera_route.entry = NULL; /* 80175eb0 is always zero: no fixed selection. */
    race->camera_route.entry_index = NULL;
    race->camera_route.views = race->camera_views;
    race->camera_route.entry_b_mode = (int32_t)ship_asset_u32(race->config + offsetof(CircuitConfigWire, entry_b_mode));
    race->camera_route.racers = race_racers;
    race->camera_blend.route = &race->camera_route;
    race->camera_blend.ships = race_ships;
    ShipEffects *effects = &race->effects;
    effects->renderer = &game->renderer;
    effects->particle_texture = game->assets.effects.sparks[4]; /* 801d535c + 4*4 */
    effects->event_texture = game->assets.effects.event;
    effects->event_texture_two = game->texture_table[game->models.texture_base + 1];
    effects->particles = race->particles.records;
    effects->particle_walls = race->particles.walls;
    effects->circuit = &race->circuit.circuit;
    effects->particle_lifetimes = race->particles.lifetimes;
    effects->events = &race->event_records->records[0];
    effects->event_lifetimes = race->event_records->lifetimes;
    effects->event_mask = &race->event_records->mask;
    effects->particle_templates[0] = race->particles.templates;
    effects->particle_templates[1] = race->particles.templates + 16;
    race->debris.random_state = &cosmetic_random;
    race->debris.ships = race_ships;
    race->debris.models = race->debris_models;
    for (unsigned i = 0; i < sizeof race->models.slots / (3 * sizeof *race->models.slots); ++i)
        race->debris_models[i] = race->models.slots[3 * i].model;
    ShipEffectUpdate *update = &race->effects_update;
    update->debris = &race->debris;
    update->particles = &race->particles;
    update->events = race->event_records;
    update->weather = &race->weather.state;
    update->backdrop = &race->backdrop.state;
    update->backdrop_lifetimes = &race->backdrop.lifetimes;
    update->mode = game->entry.track_id;
    update->debris_enabled = update->mode == 7 || update->mode == 2 || update->mode == 21;
    update->streak_camera = NULL;
    game->game_renderer.circuit = &race->circuit;
    game->game_renderer.banks = (const ShipTextureBank (*)[2])race->render.banks;
    ShipRaceTiming *timing = &race->timing;
    timing->poll = &game->poll;
    timing->frame = &game->frame;
    timing->gte = &game->gte;
    timing->countdown = &race_countdown_state;
    timing->racers = race_racers;
    timing->positions = race->laps;
    timing->position_count = race->circuit.route_count;
    timing->markers = game->assets.markers;
    timing->order = race->grid_order;
    timing->wrecks = race->wrecks;
    timing->energy_target = race->energy;
    timing->energy_display = race->energy_display;
    timing->timers = game->hud.standing_flash_timers;
    timing->tallies = game->challenge_tallies;
    timing->player_handler = (void (*)())ship_player_control;
    timing->rescue_handler = (void (*)())ship_track_return;
    timing->ai_handler = (void (*)())ship_ai_control;
}
static void race_contact_bind(ShipGame *game, ShipDamage *damage, ShipPhysics *physics)
{
    ShipGameRace *r = &game->race;
    const ViewCamera *first = race_racers[race_primary_racer_index].camera;
    const ViewCamera *second = race_split_screen ? race_racers[race_secondary_racer_index].camera : NULL;
    *damage = (ShipDamage){.racers = race_racers, .ships = race_ships,
        .racer_count = race_racer_count, .walk_mode = game->frontend_result,
        .race_flags = &race_cheat_flags, .challenge = race_roster_ready,
        .phase = race_phase, .target = race_replay_target_index, .thrust_control = (int8_t)game->entry.speed_class,
        .fractions = r->energy_fraction, .energies = r->energy, .wrecks = r->wrecks,
        .timers5 = r->timers5, .timers11 = r->timers11, .previous = r->previous_energy,
        .chase = (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_chase,
        .sound = &game->sound, .spatial = &game->spatial, .energy_cheat = r->energy_cheat,
        .viewed_racer = r->energy_cheat ? race_active_racer->ship_index : 0};
    *physics = (ShipPhysics){
        .wall = {.response = {.damage = damage, .first = first, .second = second,
            .mode = r->collision_mode, .debris = &r->debris.debris, .random = &cosmetic_random},
            .circuit = &r->circuit.circuit, .track = game->entry.track_id, .selected = race_primary_racer_index,
            .levels = game->sound_engine.pulse, .gte = &game->gte,
            .impacts = r->wall_impacts, .now = ship_motion_time(r->frame_clock, game->motion_step)},
        .surface = {.racers = race_racers, .wrecks = r->wrecks, .sound = &game->sound,
            .spatial = &game->spatial, .first = first, .second = second,
            .speed_scale = r->speed_scale, .physics_shift = r->physics_shift},
        .strong_pads = race_cheat_flags.mirror_and_craft_cheats[1], .rescue = (void (*)())ship_track_return};
    if (game->motion_step.count > 1) {
        physics->pitch_fractions = r->pitch_fractions;
        physics->track_motion = r->track_motion;
    }
}

/* The hooks that split their PAL update into substeps. */
static bool race_weapon_flies(void (*hook)(CallbackRecord *, const ShipWeapons *))
{
    return hook == ship_weapon_projectile_update || hook == ship_missile_update ||
           hook == ship_targeted_missile_update || hook == ship_homing_update;
}

static void race_weapons_bind(RacePhysics *x, ShipGame *game)
{
    ShipGameRace *r = &game->race;
    Ship *ships = race_ships;
    Circuit *circuit = &r->circuit.circuit;
    SceneNodeEntry *entries = game->assets.entries;
    Gte *gte = &game->gte;
    uint32_t *random = &cosmetic_random;
    race_contact_bind(game, &x->damage, &x->physics);
    const ViewCamera *first = x->physics.wall.response.first, *second = x->physics.wall.response.second;
    x->collision = (ShipCollision){.response = &x->physics.wall.response,
        .full = r->full_effects, .visibility_mode = r->playback_mode,
        .models = r->models.markers, /* 8017bee0 collision hulls, not visual chains. */
        .probes = &r->collision_probes, .gte = gte,
        .viewed = race_primary_racer_index, .other_viewed = race_secondary_racer_index, .pushed = r->contact_pushed};
    r->effects.camera = r->active_camera;
    r->effects.dither = game->display.dither_enabled;
    x->markers = (ShipMarkerEffects){.textures = (const QuadTextureResource *const *)game->texture_table,
        .phase = r->models.phases, .energy = r->energy, .texture_base = game->models.pickup_base,
        .green = *ship_executable_at(&game->executable, 0x8016eae7, 1),
        .blue = *ship_executable_at(&game->executable, 0x8016eae7, 1),
        .phase_step = !race_countdown_state.halt};
    r->billboards.block_insertion = race_countdown_state.halt == 1;
    x->burst = (ShipExpandingBurst){.effects = &r->effects, .circuit = circuit,
        .billboards = &r->billboards, .racers = race_racers, .entries = game->random_entries,
        .alternation = &r->burst_alternation, .random_state = random,
        .start = r->durations[10], .length = r->durations[7]};
    x->mine = (ShipMine){.damage = &x->damage, .scores = game->challenge_scores,
        .tallies = game->challenge_tallies, .league = game->league, .entries = entries,
        .gte = gte, .first = first, .second = second, .speed_scale = r->speed_scale};
    x->drain = (ShipDrain){.order = r->active, .count = r->grid.active_count,
        .lap_slots = r->laps, .lap_length = r->circuit.lap_length, .targeted = r->targeted,
        .damage = &x->damage, .scores = game->challenge_scores, .tallies = game->challenge_tallies,
        .league = game->league, .effects = &r->effects, .markers = &x->markers};
    x->missile = (ShipMissile){.damage = &x->damage, .scores = game->challenge_scores,
        .tallies = game->challenge_tallies, .league = game->league, .circuit = circuit,
        .birds = &r->birds, .debris = &r->debris.debris, .random = random, .events = r->event_records,
        .gte = gte, .first = first, .second = second, .random_a = game->random_query,
        .random_b = r->frame_clock, .physics_shift = r->physics_shift};
    x->projectile = (ShipProjectile){.damage = &x->damage, .scores = game->challenge_scores,
        .tallies = game->challenge_tallies, .league = game->league, .circuit = circuit,
        .birds = &r->birds, .gte = gte, .first = first, .second = second,
        .random_a = game->random_query, .random_b = r->frame_clock, .speed_scale = r->speed_scale,
        .physics_shift = r->physics_shift, .start = r->durations[10], .length = r->durations[7], .type8 = &r->type8};
    x->wave = (ShipTrackWave){.damage = &x->damage, .scores = game->challenge_scores,
        .tallies = game->challenge_tallies, .league = game->league, .circuit = circuit, .birds = &r->birds,
        .particles = &r->particles, .events = r->event_records, .random = random,
        .random_a = game->random_query, .random_b = r->frame_clock, .first = first, .second = second,
        .weapons = game->assets.weapons, .entries = entries, .reservation = &r->four_reserved,
        .distance = &r->wave_distance, .speed_flag = race_force_class_one, .speed_scale = r->speed_scale};
    x->homing = (ShipHomingUpdate){.circuit = circuit, .walk_mode = game->frontend_result,
        .pulse = (VariableRecordList *)(void *)entries[0].node,
        .steer = {game->random_query, r->frame_clock, (int8_t)game->entry.speed_class,
                  race_force_class_one, r->speed_scale, r->physics_shift},
        .spawn = &r->spawn, .random_state = random, .settle_life = r->durations[4],
        .settle = ship_gate_hazard_launch, .settle_target = &r->gate.target, .gte = gte};
    x->gate = (ShipGateHazard){.gate = &r->gate, .circuit = circuit, .racers = race_racers,
        .first = first, .second = second, .pulse = (VariableRecordList *)(void *)entries[1].node,
        .gte = gte, .random_a = game->random_query, .random_b = r->frame_clock,
        .physics_shift = r->physics_shift, .type8_taken = &r->type8, .four_reserved = &r->four_reserved,
        .step = game->motion_step, .moving = game->motion_players | game->motion_ai};
    x->weapons = (ShipWeapons){.records = game->assets.weapons, .ships = ships, .racers = race_racers,
        .scene_lifetimes = r->weapon_scene_lifetimes,
        .scene_impacts = ship_scene_on ? r->weapon_scene_impacts : NULL,
        .entries = entries, .timers5 = r->timers5, .timers11 = r->timers11, .speed_scale = r->speed_scale,
        .viewed = race_primary_racer_index, .countdown = ship_countdown(race_countdown_state.halt, race_countdown_state.countdown_phase),
        .sound = &game->sound, .spatial = &game->spatial, .control = r->timing.ticks,
        .game = &game->game_renderer, .queue = &r->model_queue,
        .stamp_base = r->assets.alternate_texture_base, .animate_base = r->assets.model_texture_base,
        .textures = (const QuadTextureResource *const *)game->texture_table, .texture_count = game->textures.count,
        .viewed_ship = race_active_racer->ship_index, .mine = &x->mine, .wave = &x->wave,
        .durations = r->durations, .projectile = &x->projectile, .burst = &x->burst, .speed_flag = race_force_class_one,
        .homing = &x->homing, .drain = &x->drain, .missile = &x->missile, .gate_hazard = &x->gate,
        .step = game->motion_step.count > 1 ? game->motion_step : (ShipMotionStep){0},
        .flies = race_weapon_flies, .flying = game->motion_step.count > 1 ? &game->motion_weapons : NULL};
}

static void race_physics_bind(RacePhysics *x, ShipGame *game)
{
    ShipGameRace *r = &game->race;
    Ship *ships = race_ships;
    Circuit *circuit = &r->circuit.circuit;
    Gte *gte = &game->gte;
    const ShipViewToggle view = {.racers = race_racers, .ships = ships,
        .alternate_blocked = race_split_screen, /* 80175eb0 blend_mode is never written. */
        .reverse = (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_reverse,
        .chase = (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_player,
        .attached = (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_attached,
        .alternate = (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_alternate};
    race_weapons_bind(x, game);
    x->pickups = (ShipPickupButtons){.install = {.weapons = &x->weapons, .type8_taken = &r->type8,
        .autopilot = (void (*)())ship_ai_control}, .random = &game->random_pickup,
        .four_reserved = &r->four_reserved, .four_blocked = race_split_screen, .redraw = race_cheat_flags.unlimited_pickups};
    x->avoidance = (ShipAvoidance){.circuit = circuit, .racers = race_racers, .wander = r->wander,
        .random_a = game->random_query, .random_b = r->frame_clock, .step = game->motion_step};
    x->ai = (ShipAiControl){.avoidance = &x->avoidance, .pickups = &x->pickups.install, .view = view,
        .laps = r->laps, .order = r->active, .entrants = r->grid_order, .route_progress = r->energy,
        .speed_class = &race_speed_class, .gte = gte, .player = (void (*)())ship_player_control,
        .speed_scale = r->speed_scale, .physics_shift = r->physics_shift, .split_disabled = race_roster_ready,
        .viewed = race_primary_racer_index, .section_count = r->circuit.lap_length, .order_count = r->grid.active_count,
        .speed = r->speed_class, .entrant_count = game->entry.entrant_count, .triple_speed = race_force_class_one,
        .strong_pads = race_cheat_flags.mirror_and_craft_cheats[1], .finish_lap = (uint8_t)r->limits[r->speed_class],
        .step = game->motion_step, .motion = game->motion_step.count > 1 ? r->ai_motion : NULL};
    x->player = (ShipPlayerControl){.physics = &x->physics, .damage = &x->damage, .view = view,
        .pickups = &x->pickups, .steering_divisor = &r->steering_divisor,
        .airbrakes = r->airbrakes,
        .thrust_multiplier = r->pickup_level, .control = (int8_t)game->entry.speed_class};
    x->rescue = (ShipTrackReturn){.racers = race_racers, .gte = gte, .speed_scale = r->speed_scale,
        .physics_shift = r->physics_shift, .viewed = race_primary_racer_index, .player = (void (*)())ship_player_control};
    x->start = (ShipStartControl){.view = view, .wander = r->wander, .countdown = &r->start_timer,
        .airbrakes = r->airbrakes,
        .launch = &r->timing.ticks, .started = (int8_t *)&race_countdown_state.started,
        .viewed = race_primary_racer_index, .speed_scale = r->speed_scale, .physics_shift = r->physics_shift};
    x->controllers = (ShipControllers){.player = &x->player, .ai = &x->ai, .rescue = &x->rescue, .start = &x->start};
    x->update = (ShipUpdate){.racers = race_racers, .laps = r->laps, .order = r->active,
        .count = &r->grid.active_count, .circuit = circuit, .gte = gte, .controllers = &x->controllers,
        .collision = &x->collision, .viewed = race_primary_racer_index, .selected = race_replay_target_index, .phase = race_phase,
        .player_step = game->motion_step};
    if (game->motion_step.count > 1) {
        x->collision.contacts = &r->contacts;
        x->collision.frame = r->frame_clock;
        x->collision.step = game->motion_step;
    }
}
void ship_game_race_view_notifies(ShipGame *game)
{
    RacePhysics contexts;
    race_weapons_bind(&contexts, game);
    ship_weapon_notifies(&contexts.weapons, &game->hud_packets);
}


static void race_eye_offset(int32_t offset[3], const Racer *racer, bool dashboard)
{
    if (dashboard) {
        for (unsigned a = 0; a < 3; ++a) offset[a] = (int32_t)(0u - (uint32_t)race_camera_tracking.lag_offset[a]);
    } else {
        const ViewCamera *camera = racer->camera;
        offset[0] = -camera->lag[0];
        offset[1] = (int32_t)((uint32_t)racer->camera_sink - (uint32_t)camera->lag[1]);
        offset[2] = -camera->lag[2];
    }
}

/* 800f2ff4 with the race's shared route and blend state. */
static void race_camera_trackside(ShipGame *game, Racer *racer, ShipMotionStep step)
{
    ShipGameRace *r = &game->race;
    r->camera_route.class_width = racer_class_camera_left[racer_class_index];
    r->camera_route.class_height = racer_class_camera_right[racer_class_index];
    r->camera_blend.selected = race_primary_racer_index;
    r->camera_blend.clock = r->frame_clock;
    r->camera_blend.replay = race_countdown_state.started;
    /* A PAL-only recording still has enough information to sample a timed
     * shot. Keep the ordinary PAL interpolation for its ship-driven shots. */
    const CircuitView *first = &r->camera_views[0];
    const bool timed = first->mode == 1 && !racer->destroyed && (first->limit == -1 ||
        (int32_t)((uint32_t)r->frame_clock - (uint32_t)first->limit) < 196);
    if (game->motion_step.count <= 1 && !timed) step.count = 0;
    r->camera_blend.step = step;
    r->camera_blend.timer_delta = race_ships[race_primary_racer_index].handler == ship_start_control
        ? r->speed_scale : 0;
    const unsigned port = racer->ship_index != race_primary_racer_index;
    ShipCameraUpdate update = {.blend = &r->camera_blend, .circuit = &r->circuit,
        .tracking = game->sound_geometry.tracking, .route_modes = r->camera_modes,
        .route_count = sizeof r->camera_modes / sizeof *r->camera_modes,
        .enabled = (int32_t)ship_asset_u32(r->config + offsetof(CircuitConfigWire, route_camera_gate)),
        .section_mode = game->frontend_result,
        .rotation = step.count > 1 ? r->trackside_rotation[port] : NULL};
    ship_camera_update(&update, racer->camera, racer, &game->gte);
    if (update.rotation) r->trackside_cameras |= 1u << racer->ship_index;
}

static void race_camera(ShipGame *game, Racer *racer)
{
    ShipGameRace *r = &game->race;
    void (*handler)(ViewCamera *, Racer *) = racer->f39c;
    ViewCamera *camera = racer->camera;
    const unsigned ship_index = racer->ship_index;
    /* A substepped player's camera filters take the update's phase 0. */
    const ShipMotionStep step = ship_index < SCENE_SHIP_COUNT && (game->motion_players & (1u << ship_index))
        ? game->motion_step : (ShipMotionStep){0};
    if (handler == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_countdown) {
        const ShipCameraStart start = {.ships = race_ships, .circuit = &r->circuit,
            .mode = race_phase, .section_mode = game->frontend_result, .alternate_blocked = race_split_screen,
            .view = game->entry.camera_preset,
            .attached = (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_attached,
            .player = (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_player,
            .alternate = (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_alternate};
        ship_camera_countdown(&start, camera, racer, &game->gte);
    } else if (handler == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_update) {
        race_camera_trackside(game, racer, (ShipMotionStep){game->presentation_steps, 0});
    } else if (handler == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_player) {
        ship_camera_player_step(camera, racer, race_ships, game->frontend_result, &game->gte, step);
    } else if (handler == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_chase)
        ship_camera_chase_step(camera, racer, race_ships, game->frontend_result, 200, &game->gte, step);
    else if (handler == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_reverse)
        ship_camera_reverse_step(camera, racer, race_ships, game->frontend_result, &game->gte, step);
    else if (handler == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_attached)
        ship_camera_attached(camera, racer, race_ships);
    else if (handler == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_alternate)
        ship_camera_alternate_step(camera, racer, race_ships, &race_camera_tracking, &game->gte, step);
    else {
        fprintf(stderr, "[G] unported race camera handler\n");
        abort();
    }
}

static void race_streak_camera(ShipGame *game, ShipEffectUpdate *update)
{
    const Racer *racer = race_active_racer;
    const ViewCamera *camera = game->race.effects.camera;
    /* Sound's retail changed flag is indexed by viewed ship, not by camera.
     * In the stepped path detect actual cuts, even within a PAL tick. */
    const unsigned port = racer->ship_index != race_primary_racer_index;
    const int16_t mode = racer->f39c == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_update
        ? game->sound_geometry.tracking[port].camera_mode : -1;
    update->camera_changed = update->streak_camera != camera ||
        update->streak_handler != racer->f39c || update->streak_mode != mode;
    update->streak_camera = camera;
    update->streak_handler = racer->f39c;
    update->streak_mode = mode;
}

/* Keep the retail replay's cameras, UI and game events, but replay the
 * motion actually recorded at each detached step. Re-running the solver
 * between recorded PAL checkpoints can disagree with the next checkpoint. */
static ShipReplayFrame *race_replay_frame(ShipRaceReplay *replay, int32_t clock)
{
    while (replay->cursor < replay->count && replay->frames[replay->cursor].clock < clock) ++replay->cursor;
    return replay->cursor < replay->count && replay->frames[replay->cursor].clock == clock
        ? &replay->frames[replay->cursor] : NULL;
}

unsigned ship_game_race_replay_steps(const ShipGame *game)
{
    const ShipGameRace *race = &game->race;
    const ShipRaceReplay *replay = &race->replay;
    if (race->playback_mode != 2 || !replay->detached || !replay->count) return 0;
    /* The coming update's clock, as ship_game_race_frame_input advances it. */
    const int32_t clock = race->frame_clock + (race_countdown_state.halt == 0 || race_countdown_state.run_on != 0);
    for (size_t i = replay->cursor; i < replay->count && replay->frames[i].clock <= clock; ++i)
        if (replay->frames[i].clock == clock) return replay->frames[i].steps;
    /* The results camera keeps following the ships after the recording ends.
     * Continue with the same solver and cadence instead of switching to PAL. */
    const ShipReplayFrame *last = &replay->frames[replay->count - 1];
    return clock > last->clock ? last->steps : 0;
}

static ShipReplaySample race_replay_sample(const Ship *ship, double pitch_fraction)
{
    return (ShipReplaySample){
        .position = {ship->pos.vx, ship->pos.vy, ship->pos.vz}, .section = ship->section,
        .velocity = ship->vel, .thrust = ship->thrust_scalar, .speed = ship->speed,
        .left_airbrake = ship->left_airbrake, .right_airbrake = ship->right_airbrake,
        .angle = {ship->angle[0], ship->angle[1], ship->angle[2]}, .pitch_fraction = (float)pitch_fraction,
        .forward = {ship->dir[0], ship->dir[1], ship->dir[2]},
        .side = {ship->lateral_x, ship->lateral_y, ship->lateral_z},
        .up = {ship->up_axis[0], ship->up_axis[1], ship->up_axis[2]},
    };
}

static void race_replay_restore(Ship *ship, const ShipReplaySample *sample, double *pitch_fraction)
{
    ship->pos.vx = sample->position[0];
    ship->pos.vy = sample->position[1];
    ship->pos.vz = sample->position[2];
    ship->section = sample->section;
    ship->vel = sample->velocity;
    ship->thrust_scalar = sample->thrust;
    ship->speed = sample->speed;
    ship->left_airbrake = sample->left_airbrake;
    ship->right_airbrake = sample->right_airbrake;
    memcpy(ship->angle, sample->angle, sizeof sample->angle);
    ship->lateral_x = sample->side[0];
    ship->lateral_y = sample->side[1];
    ship->lateral_z = sample->side[2];
    for (unsigned a = 0; a < 3; ++a) {
        ship->dir[a] = sample->forward[a];
        ship->up_axis[a] = sample->up[a];
    }
    *pitch_fraction = sample->pitch_fraction;
}

static void race_replay_substep(ShipGameRace *race, ShipReplayFrame *taken,
                                const ShipReplayFrame *replayed, unsigned phase)
{
    ShipRaceReplay *replay = &race->replay;
    if (taken) {
        if ((unsigned)taken->phases + 1 != phase) return;
        if (replay->sample_count == replay->sample_capacity) {
            const size_t capacity = replay->sample_capacity ? replay->sample_capacity * 2 : 256;
            void *samples = realloc(replay->samples, capacity * sizeof *replay->samples);
            if (!samples) abort();
            replay->samples = samples;
            replay->sample_capacity = capacity;
        }
        ShipReplaySample *sample = replay->samples[replay->sample_count++];
        for (unsigned i = 0; i < SCENE_SHIP_COUNT; ++i)
            sample[i] = race_replay_sample(&race_ships[i],
                race->precise_pitch_players & (1u << i) ? race->pitch_fractions[i] : 0);
        taken->phases = phase;
    } else if (replayed) {
        const ShipReplaySample *sample = replay->samples[replayed->substep + phase - 1];
        const ShipReplaySample *previous = phase > 1 ? replay->samples[replayed->substep + phase - 2] : NULL;
        for (unsigned i = 0; i < SCENE_SHIP_COUNT; ++i) {
            Ship *ship = &race_ships[i];
            ship->last_section = previous ? previous[i].section : replayed->ship[i].sample.section;
            race_replay_restore(ship, &sample[i], &race->pitch_fractions[i]);
        }
    }
}

static void race_replay_motion(ShipGame *game)
{
    ShipGameRace *race = &game->race;
    ShipRaceReplay *replay = &race->replay;
    if (race->playback_mode == 1 && replay->capture) {
        if (replay->count && replay->frames[replay->count - 1].clock == race->frame_clock) return;
        if (replay->count == replay->capacity) {
            const size_t capacity = replay->capacity ? replay->capacity * 2 : 256;
            ShipReplayFrame *frames = realloc(replay->frames, capacity * sizeof *frames);
            if (!frames) abort();
            replay->frames = frames;
            replay->capacity = capacity;
        }
        replay->detached |= game->frame.fixed_race;
        ShipReplayFrame *frame = &replay->frames[replay->count++];
        frame->clock = race->frame_clock;
        frame->substep = replay->sample_count;
        frame->phases = 0;
        frame->steps = (uint8_t)game->motion_step.count;
        frame->substep_actions = ship_game_race_substep_actions(game);
        memset(frame->input, 0, sizeof frame->input);
        for (unsigned port = 0; port < 2; ++port) frame->input[port][0] = replay->pending[port];
        for (unsigned i = 0; i < 15; ++i) {
            const Ship *ship = &race_ships[i];
            frame->ship[i] = (ShipReplayPose){
                .sample = race_replay_sample(ship,
                    race->precise_pitch_players & (1u << i) ? race->pitch_fractions[i] : 0),
                .last_section = ship->last_section, .wall = race->wall_impacts[i],
                .track = race->track_motion[i],
            };
        }
    } else if (race->playback_mode == 2 && replay->detached) {
        const ShipReplayFrame *frame = race_replay_frame(replay, race->frame_clock);
        if (!frame) return;
        for (unsigned i = 0; i < 15; ++i) {
            Ship *ship = &race_ships[i];
            const ShipReplayPose *pose = &frame->ship[i];
            race_replay_restore(ship, &pose->sample, &race->pitch_fractions[i]);
            ship->last_section = pose->last_section;
            race->wall_impacts[i] = pose->wall;
            race->track_motion[i] = pose->track;
        }
    }
}

static void race_replay_strip_camera_buttons(ControlState *control)
{
    /* Retail recordings omit Change View and Rear View. Replaying either
     * would let live driving inputs interfere with the authored camera. */
    const uint32_t camera_buttons = 0x1000u | 0x10000u;
    control->flags &= ~camera_buttons;
    control->pressed_flags &= ~camera_buttons;
    control->previous_flags &= ~camera_buttons;
}

/* The PAL update's player control: kept for the frame captured after the
 * update, or restored from it before a replayed update moves the ships. */
static void race_replay_controls(ShipGame *game)
{
    ShipGameRace *race = &game->race;
    ShipRaceReplay *replay = &race->replay;
    const int32_t players[] = {race_primary_racer_index, race_secondary_racer_index};
    const unsigned ports = race_split_screen ? 2u : 1u;
    /* A legacy boot recording can hand over live fixed-rate input after grid setup. */
    if (race->playback_mode == 1 && game->frame.fixed_race)
        replay->capture = true;
    if (race->playback_mode == 1 && replay->capture) {
        memset(replay->pending, 0, sizeof replay->pending);
        for (unsigned port = 0; port < ports; ++port) {
            memcpy(&replay->pending[port].control, &race_racers[players[port]].flags_0c, sizeof(ControlState));
            race_replay_strip_camera_buttons(&replay->pending[port].control);
            replay->pending[port].airbrakes = race->airbrakes[players[port]];
        }
    } else if (race->playback_mode == 2 && replay->detached) {
        const ShipReplayFrame *frame = race_replay_frame(replay, race->frame_clock);
        if (!frame) return;
        for (unsigned port = 0; port < ports; ++port) {
            memcpy(&race_racers[players[port]].flags_0c, &frame->input[port][0].control, sizeof(ControlState));
            race->airbrakes[players[port]] = frame->input[port][0].airbrakes;
        }
    }
}

static void race_substep_camera(ShipGame *game, Racer *racer, ShipMotionStep step)
{
    void (*handler)(ViewCamera *, Racer *) = racer->f39c;
    if (handler == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_player)
        ship_camera_player_step(racer->camera, racer, race_ships, game->frontend_result, &game->gte, step);
    else if (handler == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_attached)
        ship_camera_attached(racer->camera, racer, race_ships);
    else if (handler == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_reverse)
        ship_camera_reverse_step(racer->camera, racer, race_ships, game->frontend_result, &game->gte, step);
    else if (handler == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_alternate)
        ship_camera_alternate_step(racer->camera, racer, race_ships, &race_camera_tracking, &game->gte, step);
    else if (handler == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_chase)
        ship_camera_chase_step(racer->camera, racer, race_ships, game->frontend_result, 200, &game->gte, step);
}

/* Nearest-centre distance difference between two sections, as the section
 * search measures it (y quartered): negative while A is nearer. Linear in
 * position, so its zero is the plane where the ship's section turns. */
static double race_bisector(VECTOR at, const Section *a, const Section *b)
{
    const int32_t p[3] = {at.vx, at.vy, at.vz};
    double sum = 0;
    for (unsigned k = 0; k < 3; ++k) {
        const double w = k == 1 ? 0.25 : 1, da = w * ((double)p[k] - a->pos[k]), db = w * ((double)p[k] - b->pos[k]);
        sum += da * da - db * db;
    }
    return sum;
}

static void race_checkpoint(ShipGame *game, unsigned i, bool bonus_only)
{
    ShipGameRace *race = &game->race;
    if (!ship_racer_type_zero(race_racers, (int32_t)i) && !(race_phase == 1 && (int32_t)i == race_replay_target_index))
        return;
    if (!(race_ships[race_racers[i].ship_index].flags & 0x40) || (race_ships[i].flags_ec & 0x8004) == 0x8004)
        return;
    const ShipChallengeCheckpoint checkpoint = {.racers = race_racers, .ships = race_ships,
        .countdown = &race_countdown_state, .wrecks = race->wrecks, .flashes = game->hud.standing_flash_timers,
        .player = (void (*)())ship_player_control, .sound = &game->sound, .spatial = &game->spatial,
        .phase = race_phase, .laps = race->limits[(int8_t)game->entry.speed_class],
        .route_option = game->entry.checkpoints_enabled, .bonus_only = bonus_only};
    const unsigned cls = game->entry.speed_class < 4 ? game->entry.speed_class : 3;
    ship_challenge_checkpoint(&checkpoint, &race->bonuses[cls * 6], (int32_t)i);
}

/* PAL 2X-8X: note a forward lap crossing in the step just run, found as
 * timing finds it (the route position falls by more than half a lap) and
 * timed where the step's straight motion meets the plane between the
 * sections it left and entered. A phase-0 step spans the whole update for
 * a ship the PAL update moved whole. */
static void race_crossings(ShipGame *game, unsigned phase)
{
    ShipGameRace *race = &game->race;
    const ShipRaceTiming *timing = &race->timing;
    const int32_t half = race->circuit.lap_length >> 1;
    const double steps = game->motion_step.count;
    const uint32_t split = game->motion_players | game->motion_ai;
    for (unsigned i = 0; i < 15; ++i) {
        const Ship *ship = &race_ships[i];
        const Section *before = race->step_sections[i], *after = ship->section;
        const VECTOR from = race->step_positions[i];
        race->step_sections[i] = after;
        race->step_positions[i] = ship->pos;
        if (!before || !after || before == after || before->route < 0 || after->route < 0 ||
            (size_t)before->route >= timing->position_count || (size_t)after->route >= timing->position_count)
            continue;
        if (phase && i < race_racer_count && (game->entry.checkpoints_enabled || race_phase == 8))
            race_checkpoint(game, i, true);
        const int16_t fall = (int16_t)((uint16_t)timing->positions[before->route].pos -
                                       (uint16_t)timing->positions[after->route].pos);
        if (fall <= half) continue;
        const double f0 = race_bisector(from, before, after), f1 = race_bisector(ship->pos, before, after);
        const double g = f1 > f0 ? fmin(fmax(f0 / (f0 - f1), 0), 1) : 0.5;
        race->crossings[i] = race->frame_clock + (phase ? (phase + g) / steps : split >> i & 1 ? g / steps : g);
        race->crossings_pending |= (uint16_t)(1u << i);
    }
}

enum {
    RACE_HYPERTHRUST_FLAG = 0x200, RACE_CAMERA_FLAG = 0x1000, RACE_FIRE_FLAG = 0x2000,
    RACE_DROP_FLAG = 0x8000, RACE_REAR_FLAG = 0x10000,
    RACE_EDGE_FLAGS = RACE_CAMERA_FLAG | RACE_FIRE_FLAG | RACE_DROP_FLAG,
    RACE_SUBSTEP_FLAGS = RACE_EDGE_FLAGS | RACE_REAR_FLAG | RACE_HYPERTHRUST_FLAG,
};

/* Preserve a whole PAL interval between repeats, even when the first
 * held sample came late in the update or the multiplier changes. */
static bool race_hyperthrust_due(ShipGameRace *race, unsigned port, ShipMotionStep step)
{
    const int64_t now = ship_motion_time(race->frame_clock, step);
    if (now < race->next_hyperthrust[port]) return false;
    race->next_hyperthrust[port] = now + SHIP_MOTION_UNITS;
    return true;
}

static void race_rear_view(Racer *racer, uint32_t flags, const ShipViewToggle *view, int32_t wreck)
{
    void (*current)(ViewCamera *, Racer *) = racer->f39c;
    if (!(flags & RACE_REAR_FLAG)) {
        if (current == view->reverse) racer->f39c = racer->saved_f39c;
    } else if (wreck == -1 && (current == view->chase || current == view->alternate || current == view->attached)) {
        racer->saved_f39c = current;
        racer->f39c = view->reverse;
    }
}

static void race_sample_control(ShipGame *game, unsigned port, int32_t index, ControlState *control, bool actions)
{
    ShipGameRace *race = &game->race;
    uint8_t pad[8];
    uint16_t start = 0;
    control->flags = 0;
    race->airbrakes[index] = 0;
    if (ship_psyz_pad_snapshot(port, pad)) {
        if (link_settings_brakes(&game->port_settings.values, port) & LINK_BRAKE_ANALOG) {
            race->airbrakes[index] = ship_control_airbrakes(&game->controls, port, pad, ship_psyz_pad_airbrakes(port));
            if (race->airbrakes[index]) race->replay.detached = true;
        }
        if (actions) {
            ship_control_decode_sample(&game->controls, port, pad, control);
        } else {
            control->flags = ship_control_digital(&game->controls, port, (uint16_t)~(pad[2] | pad[3] << 8));
            if (pad[1] == 0x73) {
                control->steer_axis = pad[6];
                control->pitch_axis = pad[7];
            }
        }
        if (pad[1] == 0x73)
            control->flags = ship_control_sticks(control->flags, control->steer_axis, control->pitch_axis);
        start = (uint16_t)~pad[2] & PAD_START;
    }
    if (!actions) return;
    Racer *racer = &race_racers[index];
    /* Carry only action holds back to the PAL latch, not the motion axes
     * or other menu inputs. The next phase (including phase 0) sees the
     * last sample rather than reusing phase 0's edge. */
    control->previous_flags = racer->flags_0c;
    control->pressed_flags = control->flags & ~control->previous_flags & RACE_EDGE_FLAGS;
    racer->flags_0c = (racer->flags_0c & ~RACE_SUBSTEP_FLAGS) | (control->flags & RACE_SUBSTEP_FLAGS);
    racer->pressed_control_flags = (racer->pressed_control_flags & ~RACE_EDGE_FLAGS) | control->pressed_flags;
    racer->pressed_pad_buttons = (racer->pressed_pad_buttons & ~PAD_START) | (start & ~racer->held_pad_buttons);
    racer->held_pad_buttons = (racer->held_pad_buttons & ~PAD_START) | start;
}

static void race_pause_request(ShipGame *game, int32_t index)
{
    const ShipPauseRequest pause = {.racers = race_racers, .wrecks = game->race.wrecks,
        .countdown = &race_countdown_state, .sound = &game->sound, .spatial = &game->spatial,
        .mode = game->race.playback_mode, .clock = game->race.frame_clock};
    ship_pause_request(&pause, index);
}

void ship_game_race_frame_ships(ShipGame *game)
{
    game->motion_players = 0;
    game->motion_ai = 0;
    game->motion_weapons = 0;
    game->race.trackside_cameras = 0;
    for (unsigned i = 0; i < 15; ++i) {
        game->race.ai_motion[i].active = false;
        if (game->motion_step.count <= 1 || race_ships[i].handler != ship_ai_control)
            game->race.ai_motion[i].lift_left = 0;
    }
    const CountdownState *countdown = &race_countdown_state;
    game->race.replay.checkpoint_running = (countdown->halt == 0 && countdown->countdown_phase == 0) || countdown->run_on;
    ShipGameRace *race = &game->race;
    if (ship_scene_classic_full || ship_scene_full_world()) {
        if (!race->full_effects) {
            race->full_effects = &race->full_storage;
            ship_full_effects_init(race->full_effects, &race->debris, 0x6d2b79f5u ^ game->entry.track_id);
        }
        race->full_effects->seen_emitters = 0;
        ship_effect_particle_rebuild(&race->full_effects->particles);
    } else {
        /* A late switch to Full starts cold, never resurrects old history. */
        race->full_effects = NULL;
    }
    if (!game->race.replay.checkpoint_running) return;
    RacePhysics physics;
    race_physics_bind(&physics, game);
    if (game->motion_step.count > 1) {
        if (ship_update_player_active(race_ships, race_primary_racer_index, &physics.update))
            game->motion_players |= 1u << race_primary_racer_index;
        if (race_split_screen && ship_update_player_active(race_ships, race_secondary_racer_index, &physics.update))
            game->motion_players |= 1u << race_secondary_racer_index;
        physics.update.motion_players = game->motion_players;
        game->motion_held = 0;
        for (uint16_t m = game->motion_players; m; m &= m - 1)
            if (race_ships[__builtin_ctz((unsigned)m)].handler == ship_start_control)
                game->motion_held |= (uint16_t)(m & -m);
        physics.collision.substepped = game->motion_players;
        for (unsigned i = 0; i < 15; ++i)
            if (race_ships[i].handler == ship_ai_control) physics.collision.substepped |= 1u << i;
    }
    /* Start a new residual when a ship rejoins player motion after a
     * countdown, rescue, or a switch from the stock solver. */
    uint16_t precise = 0;
    if (physics.physics.pitch_fractions)
        for (uint16_t m = game->motion_players; m; m &= m - 1)
            if (race_ships[__builtin_ctz((unsigned)m)].handler == ship_player_control)
                precise |= (uint16_t)(m & -m);
    for (uint16_t joined = precise & ~race->precise_pitch_players; joined; joined &= joined - 1)
        race->pitch_fractions[__builtin_ctz((unsigned)joined)] = 0;
    race->precise_pitch_players = precise;
    uint16_t suppressed = 0;
    if (ship_game_race_substep_actions(game)) {
        for (uint16_t m = game->motion_players; m; m &= m - 1) {
            const unsigned index = __builtin_ctz((unsigned)m);
            Racer *racer = &race_racers[index];
            if (race_ships[index].handler != ship_player_control || !(racer->flags_0c & RACE_HYPERTHRUST_FLAG)) continue;
            const unsigned port = index != (unsigned)race_primary_racer_index;
            if (!race_hyperthrust_due(race, port, game->motion_step)) {
                racer->flags_0c &= ~RACE_HYPERTHRUST_FLAG;
                suppressed |= 1u << index;
            }
        }
    }
    race_replay_controls(game);
    ship_update(race_ships, &physics.update);
    ++game->physics_steps;
    for (; suppressed; suppressed &= suppressed - 1)
        race_racers[__builtin_ctz((unsigned)suppressed)].flags_0c |= RACE_HYPERTHRUST_FLAG;
    for (unsigned i = 0; i < 15; ++i)
        if (race->ai_motion[i].active) game->motion_ai |= 1u << i;
    /* An autopilot moves a viewed ship per substep; its camera, cockpit
     * and HUD follow like a player's. */
    game->motion_players |= game->motion_ai & ((1u << race_primary_racer_index) | (race_split_screen ? 1u << race_secondary_racer_index : 0));
    if (game->motion_step.count <= 1) memset(race->step_sections, 0, sizeof race->step_sections);
    race_replay_motion(game);
    ship_game_trial_pose(game, 0);
    if (game->motion_step.count > 1) race_crossings(game, 0);
    for (unsigned i = 0; i < race_racer_count; ++i) {
        Racer *racer = &race_racers[i];
        if (!racer->local_view_slot) continue;
        racer->camera_left = racer_class_camera_left[racer_class_index];
        racer->camera_right = racer_class_camera_right[racer_class_index];
        if (race->retail_director) {
            /* Override this call, not the racer's selected driving camera. */
            if (race->camera_views[0].limit == -1) race->camera_views[0].limit = 0;
            race_camera_trackside(game, racer, (ShipMotionStep){game->presentation_steps, 0});
        } else {
            race_camera(game, racer);
        }
        race_pause_request(game, (int32_t)i);
    }
}

static void race_pit_lane(ShipGame *game, const ShipDamage *damage)
{
    ShipGameRace *race = &game->race;
    const CountdownState *countdown = &race_countdown_state;
    const ShipDebrisBurst burst = {.ships = race_ships, .racers = race_racers,
        .full = race->full_effects, .visibility_mode = race->playback_mode,
        .primary_index = race_primary_racer_index, .secondary_index = race_secondary_racer_index,
        .alternate_mode = race_split_screen, .mode = race_link_mode,
        .step = race->effects_update.step, .pit = race->effects_update.births.pit};
    const ShipKillZones zones = {.ships = race_ships, .racers = race_racers,
        .circuit = &race->circuit.circuit, .damage = damage, .sound = &game->sound,
        .spatial = &game->spatial, .debris = &race->debris.debris,
        .random_state = &cosmetic_random, .burst = &burst, .viewed = race_primary_racer_index,
        .countdown = ship_countdown(countdown->halt, countdown->countdown_phase)};
    ship_kill_zones(&zones);
}

/* PAL 2X-8X: step names the update's share (count 0 for stock PAL). */
static void race_pickup_pads(ShipGame *game, ShipMotionStep step)
{
    ShipGameRace *race = &game->race;
    if (race_phase == 1 || !(game->entry.weapons_enabled ||
        (race_phase == 8 && (game->challenge.kind == 1 || game->challenge.kind == 3)) || race_phase == 7))
        return;
    const ShipPickupRoll roll = {.random = &game->random_pickup, .four_reserved = &race->four_reserved,
        .type8_taken = race->type8, .four_first = race_force_class_one, .control = (int8_t)game->entry.speed_class,
        .thresholds = race->pickup_thresholds, .enabled = race_speed_class.pickup_enabled};
    if (race->section_marker_count > (int32_t)sizeof race->pad_phases) {
        fprintf(stderr, "[G] %d pickup pads, past the %zu substep phases\n", race->section_marker_count,
                sizeof race->pad_phases);
        abort();
    }
    const ShipPickupPads pads = {.sound = &game->sound, .spatial = &game->spatial, .gte = &game->gte,
        .faces = race->circuit.circuit.faces, .racers = race_racers, .roll = &roll, .phase = race_phase,
        .speed_scale = race->speed_scale, .speed_class = race->speed_class, .challenge_kind = game->challenge.kind,
        .step = step, .collected = race->pad_phases};
    ship_pickup_pads(&pads, race_ships, game->assets.markers, race->section_marker_count);
}

static void race_targets(ShipGame *game, unsigned i)
{
    ShipGameRace *race = &game->race;
    const unsigned index = race_racers[i].ship_index;
    const Ship *ship = &race_ships[index];
    if (!(ship->flags & 0x40) || (ship->pickup != 7 && ship->pickup != 3) ||
        !ship_racer_type_zero(race_racers, (int32_t)i)) return;
    ShipSoundState *sound = race->lock_notified & (1u << i) ? NULL : &game->sound;
    const bool assigned = ship->pickup == 7
        ? ship_missile_lock_on_refresh(sound, &game->spatial, race_ships, race->active,
            race->grid.active_count, race_racers, race->laps, race->circuit.lap_length, race->locks, index)
        : ship_target_acquire(sound, &game->spatial, race_ships, race->active,
            race->grid.active_count, race_racers, race->laps, race->circuit.lap_length, race->targeted, index);
    if (assigned) race->lock_notified |= 1u << i;
}

bool ship_game_race_substep(ShipGame *game, unsigned phase)
{
    ShipGameRace *race = &game->race;
    const unsigned steps = game->motion_step.count;
    if (steps <= 1) {
        for (uint16_t m = race->trackside_cameras; m; m &= m - 1) {
            const unsigned index = __builtin_ctz((unsigned)m);
            race_camera_trackside(game, &race_racers[index], (ShipMotionStep){game->presentation_steps, phase});
        }
        return false;
    }
    const int32_t players[] = {race_primary_racer_index, race_secondary_racer_index};
    const unsigned ports = race_split_screen ? 2u : 1u;
    const bool live_actions = ship_game_race_substep_actions(game);
    if (live_actions && race_countdown_state.halt == 1) return false;
    /* The update's replay frame: being captured live, or played back. */
    ShipRaceReplay *replay = &race->replay;
    ShipReplayFrame *taken = race->playback_mode == 1 && replay->capture && replay->count &&
        replay->frames[replay->count - 1].clock == race->frame_clock ? &replay->frames[replay->count - 1] : NULL;
    const ShipReplayFrame *replayed = race->playback_mode == 2 && replay->detached
        ? race_replay_frame(replay, race->frame_clock) : NULL;
    if (replayed && replayed->substep_actions && !replay->checkpoint_running) return false;
    if (replayed && phase > replayed->phases) {
        if (replayed->substep_actions) return false; /* the live race paused mid-update */
        replayed = NULL;
    }
    if (phase >= SHIP_REPLAY_STEPS) abort();
    const bool recorded_actions = replayed && replayed->substep_actions;
    RacePhysics ai;
    race_physics_bind(&ai, game);
    ai.physics.surface.step = (ShipMotionStep){steps, phase};
    ai.physics.wall.now = ship_motion_time(race->frame_clock, ai.physics.surface.step);
    ai.player.substep_actions = live_actions || recorded_actions;
    uint32_t installed = 0;
    if (ai.player.substep_actions) ai.weapons.installed = &installed;
    /* Records the views spawned after phase 0's effects count from phase 0. */
    if (phase == 1 && race->effects_update.step.count > 1)
        ship_effect_update_births(&race->effects_update, 0, false);
    bool advanced = false;
    for (unsigned port = 0; port < ports; ++port) {
        const int32_t index = players[port];
        Racer *racer = &race_racers[index];
        Ship *ship = &race_ships[index];
        const bool ai_motion = (game->motion_ai & (1u << index)) != 0;
        /* An autopilot that ran phase 0 keeps its substeps even if it hands
         * the ship back. The countdown's release also waits until phase 0. */
        const bool player_motion = !ai_motion && (game->motion_players & (1u << index)) &&
            ship_update_player_substep_active(race_ships, index, &ai.update) &&
            (!(game->motion_held & (1u << index)) || ship->handler == ship_start_control);
        if (!player_motion && !live_actions && !recorded_actions) continue;

        ControlState control;
        memcpy(&control, &racer->flags_0c, sizeof control);
        if (replayed) {
            control = replayed->input[port][phase].control;
            race->airbrakes[index] = replayed->input[port][phase].airbrakes;
        } else if (game->immediate_race_input) {
            race_sample_control(game, port, index, &control, live_actions);
            if (live_actions) {
                if (ship_racer_type_zero_mode_one(race_racers, index))
                    race_rear_view(racer, control.flags, &ai.player.view, race->wrecks[index]);
                if (ship->handler != ship_player_control || !player_motion ||
                    ((control.flags & RACE_HYPERTHRUST_FLAG) && !race_hyperthrust_due(race, port, ai.physics.surface.step)))
                    control.flags &= ~RACE_HYPERTHRUST_FLAG;
            }
        }
        if (taken) {
            ShipReplayInput *input = &taken->input[port][phase];
            *input = (ShipReplayInput){control, race->airbrakes[index]};
            race_replay_strip_camera_buttons(&input->control);
        }
        if (ai.player.substep_actions && ship->handler == ship_ai_control && ship->autopilot_time_left > 0 &&
            (player_motion || ai_motion) && race->wrecks[index] == -1 && !(ship->flags_ec & 0x8000)) {
            ship_ai_autopilot_actions(race_ships, index, &control, &ai.ai);
            /* Player motion for the firing update does not process the same edge. */
            control.pressed_flags &= ~RACE_EDGE_FLAGS;
        }
        if (!player_motion) continue;
        if (ai.player.substep_actions && ship->handler == ship_start_control)
            ship_view_toggle(index, &control, &ai.start.view);
        ai.physics.steering_rate = ship->rate[0];
        ship_update_player_motion(race_ships, index, &control, &ai.update);
        if (!replayed) race_substep_camera(game, racer, ai.physics.surface.step);
        advanced = true;
    }
    ai.ai.step.phase = ai.avoidance.step.phase = phase;
    ShipListEntry moved[15];
    int32_t count = 0;
    for (int32_t index = 0; index < 15; ++index) {
        if (!(game->motion_ai & (1u << index))) continue;
        Ship *ship = &race_ships[index];
        const VECTOR before = ship->pos;
        if (!ship_ai_motion_substep(race_ships, index, &ai.ai)) continue;
        const int32_t steps = (int32_t)game->motion_step.count;
        const VECTOR motion = {(ship->pos.vx - before.vx) * steps, (ship->pos.vy - before.vy) * steps,
                               (ship->pos.vz - before.vz) * steps, 0};
        ship->update_displacement = (int16_t)ship_vector_magnitude(motion, &game->gte);
        moved[count++] = (ShipListEntry){.ship_index = (int16_t)index};
    }
    advanced |= count != 0;
    /* Probe after all ships move. The pair owns its next response time. */
    if (advanced && race_phase != 1) {
        ai.collision.step.phase = phase;
        ai.collision.substepped = game->motion_players | game->motion_ai;
        race->collision_probes = 0;
        for (int16_t i = 0; i < race->grid.active_count; ++i)
            ship_collision_scan(race_ships, race->active[i].ship_index, race->active,
                                race->grid.active_count, &ai.collision);
    }
    if (count) {
        ship_orientation(race_ships, race_racers, moved, count, race_replay_target_index, race_phase,
                         &race->circuit.circuit, &game->gte);
        if (!replayed)
            for (int32_t i = 0; i < count; ++i) {
                const unsigned index = moved[i].ship_index;
                if (game->motion_players & (1u << index))
                    race_substep_camera(game, &race_racers[index], ai.ai.step);
            }
    }
    race_replay_substep(race, taken, replayed, phase);
    ship_game_trial_pose(game, phase);
    /* Route cameras read the final pose, but the timed flyby doesn't
     * depend on the ship moving or its controller advancing. */
    for (unsigned i = 0; i < race_racer_count; ++i) {
        Racer *racer = &race_racers[i];
        if (!racer->local_view_slot) continue;
        if (racer->f39c == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_update)
            race_camera_trackside(game, racer, ai.physics.surface.step);
        else if (replayed)
            race_substep_camera(game, racer, ai.physics.surface.step);
    }
    /* Weapons after the ships they may hit, as the PAL update runs them.
     * PAL runs them after the effects, so their spawns count an update
     * later than the ships'. */
    ShipEffectUpdate *effects = &race->effects_update;
    if (game->motion_weapons || installed) {
        if (effects->step.count > 1) ship_effect_update_births(effects, phase, false);
        ai.weapons.step.phase = phase;
        /* A reused zero-life slot may still be in the flight mask from
         * phase 0. Dispatch its birth, not another flight of its old owner. */
        ship_weapon_substep(&ai.weapons, game->motion_weapons & ~installed);
        if (installed) ship_weapon_births(&ai.weapons, installed);
        if (effects->step.count > 1) ship_effect_update_births(effects, phase, true);
        advanced = true;
    }
    /* Pickup pads after the weapons, as the PAL update runs them: a pass
     * through a pad's section collects in the step it begins. */
    race_pickup_pads(game, (ShipMotionStep){game->motion_step.count, phase});
    /* Effects after everything that spawns them. */
    if (effects->step.count > 1) {
        effects->step.phase = phase;
        if (!effects->suppressed && effects->debris_enabled) race_streak_camera(game, effects);
        ship_effect_update(&race->effects, effects);
        if (race->full_effects) ship_full_effects_update(race->full_effects, effects->step);
        race_pit_lane(game, &ai.damage);
    }
    /* The next fire edge sees the sections reached in this step. */
    if ((race_countdown_state.halt == 0 && race_countdown_state.countdown_phase == 0) || race_countdown_state.run_on)
        for (unsigned i = 0; i < race_racer_count; ++i) race_targets(game, i);
    race_crossings(game, phase);
    if (live_actions) {
        for (unsigned port = 0; port < ports; ++port)
            if (race_racers[players[port]].local_view_slot) race_pause_request(game, players[port]);
        /* The current share already ran; there is no PAL frame_end left
         * to consume the request's run-on before the pause menu. */
        if (race_countdown_state.halt == 1) race_countdown_state.run_on = 0;
    }
    game->physics_steps += advanced;
    return advanced;
}

/* The camera filters run every substep; ship motion is live. */
static void race_motion_filtered_eye(SceneRacePlayer *motion, SceneRacePlayer *reference,
                                     const Racer *racer, const Ship *ship, bool dashboard, unsigned phase)
{
    int32_t filter[3];
    race_eye_offset(filter, racer, dashboard);
    float offset[3];
    for (unsigned a = 0; a < 3; ++a) offset[a] = (float)filter[a];
    if (!dashboard) {
        /* Aim back along the live ship's direction, with the same unfiltered
         * arm and height as the PAL rear chase. Do not follow body bank. */
        const float x = ship->dir[0] * 0.125f, y = ship->dir[1] * 0.125f - SHIP_REAR_CHASE_HEIGHT,
                    z = ship->dir[2] * 0.125f;
        motion->camera[0] = (int32_t)((uint32_t)lroundf(offset[0] - x) - (uint32_t)motion->pose.position[0]);
        motion->camera[1] = (int32_t)((uint32_t)lroundf(offset[1] - y) - (uint32_t)motion->pose.position[1]);
        motion->camera[2] = (int32_t)((uint32_t)lroundf(offset[2] - z) - (uint32_t)motion->pose.position[2]);
        const float horizontal = sqrtf(x * x + z * z), raised = -y * (77.0f / 64);
        const float pitch_scale = 4096 / sqrtf(horizontal * horizontal + raised * raised);
        const float cp = horizontal * pitch_scale, sp = raised * pitch_scale;
        const float cy = horizontal ? -z / horizontal : -1, sy = horizontal ? -x / horizontal : 0;
        const float basis[9] = {4096 * cy, 0, -4096 * sy, -sp * sy, cp, -sp * cy, cp * sy, sp, cp * cy};
        memcpy(motion->camera_rotation, basis, sizeof basis);
        return;
    }
    if (!phase) {
        const ViewObject *camera = racer->camera->object;
        const TransformObject *root = (const TransformObject *)camera->rotation;
        while (root->parent) root = root->parent;
        const MATRIX *basis = (const MATRIX *)root;
        const int32_t origin[3] = {camera->x, camera->y, camera->z};
        for (unsigned a = 0; a < 3; ++a) {
            reference->camera[a] = (int32_t)((uint32_t)origin[a] - (uint32_t)filter[a]);
            for (unsigned k = 0; k < 3; ++k) reference->camera_rotation[a * 3 + k] = basis->m[a][k];
        }
    }
    /* The dashboard and its eye share the same body delta, including pitch
     * fraction. Rotate the arm with the body, but not the suspension offset. */
    float arm[3];
    for (unsigned a = 0; a < 3; ++a) arm[a] = (float)((int64_t)reference->camera[a] + reference->pose.position[a]);
    for (unsigned a = 0; a < 3; ++a) {
        const float *row = &motion->pose.rotation[a * 3], *eye = &reference->camera_rotation[a * 3];
        const float shifted = (row[0] * arm[0] + row[1] * arm[1] + row[2] * arm[2]) * (1.0f / 4096);
        motion->camera[a] = (int32_t)((uint32_t)lroundf(shifted + offset[a]) - (uint32_t)motion->pose.position[a]);
        for (unsigned k = 0; k < 3; ++k) {
            const float *body = &motion->pose.rotation[k * 3];
            motion->camera_rotation[a * 3 + k] =
                (eye[0] * body[0] + eye[1] * body[1] + eye[2] * body[2]) * (1.0f / 4096);
        }
    }
}

/* A ship's pose relative to its anchor, the retained PAL scene's pose
 * taken at phase zero. The anchor's rotation is the absolute basis. */
static void race_motion_pose(SceneRacePose *motion, SceneRacePose *reference, const Circuit *circuit,
                             const Ship *ship, float fraction, unsigned phase)
{
    motion->position[0] = ship->pos.vx;
    motion->position[1] = ship->pos.vy;
    motion->position[2] = ship->pos.vz;
    motion->pitch_fraction = fraction;
    ship_effect_floor_normal(circuit, ship->section, &ship->pos, motion->floor_normal);
    const int16_t yaw = ship->angle[0], pitch = ship->angle[1], bank = ship->angle[2];
    MATRIX basis, adjacent;
    ViewObject scratch;
    ship_effect_rotation(&basis, &scratch, yaw, pitch, bank);
    if (fraction) ship_effect_rotation(&adjacent, &scratch, yaw, pitch + 1, bank);
    if (!phase) {
        reference->ship = motion->ship;
        memcpy(reference->position, motion->position, sizeof motion->position);
        ship_airbrake_angles(ship, reference->brake_turn);
        for (unsigned a = 0; a < 3; ++a)
            for (unsigned k = 0; k < 3; ++k) reference->rotation[a * 3 + k] = basis.m[a][k];
    } else {
        ship_airbrake_angles(ship, motion->brake_turn);
        for (unsigned side = 0; side < 2; ++side)
            motion->brake_turn[side] -= reference->brake_turn[side];
    }
    memcpy(motion->origin, reference->position, sizeof motion->origin);
    if (!phase && !fraction) {
        motion->rotation[0] = motion->rotation[4] = motion->rotation[8] = 4096;
        return;
    }
    float difference[3][3];
    for (unsigned a = 0; a < 3; ++a)
        for (unsigned k = 0; k < 3; ++k) {
            difference[a][k] = basis.m[a][k] - reference->rotation[a * 3 + k];
            if (fraction) difference[a][k] += (adjacent.m[a][k] - basis.m[a][k]) * fraction;
        }
    /* Subtract the anchor before applying the delta. Multiplying
     * a fixed-point basis by its own transpose is not identity. */
    for (unsigned a = 0; a < 3; ++a)
        for (unsigned k = 0; k < 3; ++k) {
            float dot = 0;
            for (unsigned j = 0; j < 3; ++j) dot += difference[a][j] * reference->rotation[k * 3 + j];
            motion->rotation[a * 3 + k] = (a == k ? 4096 : 0) + dot * (1.0f / 4096);
        }
}
static ShipWatchCamera *watch_camera(ShipGame *game, Racer *racer, ShipMotionStep step)
{
    ShipGameRace *race = &game->race;
    const unsigned port = racer->ship_index != race_primary_racer_index;
    ShipWatchCamera *w = &race->watch[port];
    if (!w->camera.object) {
        w->position = *(TransformObject *)(void *)racer->camera->object;
        w->position.parent = &w->rotation;
        w->camera.object = (ViewObject *)(void *)&w->position;
        w->camera.section = racer->camera->section;
        memcpy(w->views, race->camera_views, sizeof w->views);
        /* Joining mid-race must not start the grid flyby over again. */
        w->views[0].limit = 0;
        /* The timed grid shot uses the authored path, not the trackside
         * distance pull. Only hold its last eye at launch if we saw it. */
        w->blend.blend_mode = w->views[0].mode != 1 || race_countdown_state.started;
        w->tracking[port].camera_mode = -2;
    }
    ShipCameraRoute route = race->camera_route;
    route.views = w->views;
    route.class_width = racer_class_camera_left[racer_class_index];
    route.class_height = racer_class_camera_right[racer_class_index];
    w->blend.route = &route;
    w->blend.ships = race_ships;
    w->blend.clock = race->frame_clock;
    w->blend.selected = race_primary_racer_index;
    w->blend.step = step;
    w->blend.timer_delta = race_ships[race_primary_racer_index].handler == ship_start_control ? race->speed_scale : 0;
    w->blend.replay = race_countdown_state.started;
    ShipCameraUpdate update = {.blend = &w->blend, .circuit = &race->circuit, .tracking = w->tracking,
        .route_modes = race->camera_modes, .route_count = CIRCUIT_ROUTE_MODE_COUNT, .rotation = w->basis,
        .section_mode = game->frontend_result,
        .enabled = (int32_t)ship_asset_u32(race->config + offsetof(CircuitConfigWire, route_camera_gate))};
    if (race->director_clearance) update.boom = &w->boom;
    else w->boom = (ShipDirectorBoom){0};
    w->tracking[port].changed = 0;
    w->player_left = racer->camera_left;
    w->player_right = racer->camera_right;
    racer->camera_left = route.class_width;
    racer->camera_right = route.class_height;
    ship_camera_update(&update, &w->camera, racer, &game->gte);
    w->left = racer->camera_left;
    w->right = racer->camera_right;
    if (update.boom && w->boom.lens_scale < 1.0)
        w->right = (int16_t)(w->left + lround((w->right - w->left) * w->boom.lens_scale));
    racer->camera_left = w->player_left;
    racer->camera_right = w->player_right;
    w->blend.route = NULL;
    return w;
}

void ship_game_watch_draw(ShipGame *game, bool begin)
{
    ShipGameRace *r = &game->race;
    const int ports[2] = {race_primary_racer_index, race_secondary_racer_index};
    if (begin) {
        for (unsigned i = 0; i < game->entry.entrant_count; ++i) {
            const int id = r->grid_order[i];
            const Ship *s = &race_ships[id];
            r->watch_cull[id].flags = s->flags;
            r->watch_cull[id].effects = s->flags_ec;
            r->watch_cull[id].distance = s->camera_distance_sq;
            r->watch_cull[id].mask = s->view_mask;
        }
    }
    for (unsigned p = 0; p < (race_split_screen ? 2u : 1u); ++p) {
        Racer *racer = &race_racers[ports[p]];
        ShipWatchCamera *w = &r->watch[p];
        if (begin) {
            watch_camera(game, racer, (ShipMotionStep){game->presentation_steps, 0});
            w->player_camera = racer->camera;
            racer->camera = &w->camera;
            racer->camera_left = w->left;
            racer->camera_right = w->right;
            race_ships[ports[p]].flags &= ~0x10004u; /* show the hull, never the cockpit */
        } else {
            racer->camera = w->player_camera;
            racer->camera_left = w->player_left;
            racer->camera_right = w->player_right;
        }
    }
    /* Keep spectator visibility stamps distinct from racing stamps. Restore
     * the player's visibility lists before physics consumes the next step. */
    game->game_renderer.frame = ((game->game_renderer.frame & ~3u) ^ 0x40000000u) - 4;
    Racer *first = &race_racers[ports[0]], *second = race_split_screen ? &race_racers[ports[1]] : NULL;
    ship_game_visibility(&game->game_renderer, begin ? 0 : first->visibility_override, first->camera,
                         !begin && second ? second->visibility_override : 0, second ? second->camera : NULL);
    if (begin) {
        const ShipViewProximity proximity = {.ships = race_ships, .racers = race_racers, .order = r->grid_order,
            .count = game->entry.entrant_count, .viewers = race_racer_count, .frame = game->game_renderer.frame, .mode = 2};
        ship_view_proximity(&proximity, &game->gte);
    } else {
        for (unsigned i = 0; i < game->entry.entrant_count; ++i) {
            const int id = r->grid_order[i];
            Ship *s = &race_ships[id];
            s->flags = (s->flags & ~0x18204u) | (r->watch_cull[id].flags & 0x18204u);
            s->flags_ec = (s->flags_ec & ~0x80u) | (r->watch_cull[id].effects & 0x80u);
            s->camera_distance_sq = r->watch_cull[id].distance;
            s->view_mask = r->watch_cull[id].mask;
        }
        r->active_camera = second ? second->camera : first->camera;
        *(TransformObject *)(void *)r->camera.object = *(TransformObject *)(void *)r->active_camera->object;
    }
}


void ship_game_race_motion(ShipGame *game, SceneRaceMotion *out, SceneRaceMotion *anchor, unsigned phase,
                           unsigned steps)
{
    *out = (SceneRaceMotion){.head = {SCENE_RACE_MOTION, 0, sizeof *out}, .phase = phase, .steps = steps};
    if (!phase) {
        for (unsigned p = 0; p < SCENE_RACE_PLAYERS; ++p) anchor->player[p].pose.ship = 0;
        for (unsigned i = 0; i < SCENE_SHIP_COUNT; ++i) anchor->opponent[i].ship = 0;
    }
    ShipGameRace *race = &game->race;
    const ShipReplayFrame *replayed = race->playback_mode == 2 && race->replay.detached
        ? race_replay_frame(&race->replay, race->frame_clock) : NULL;
    const bool recorded = steps > 1 && replayed && replayed->steps == steps && phase <= replayed->phases;
    uint32_t viewed = 0;
    unsigned view = 0;
    for (int32_t index = 0; index < race_racer_count; ++index) {
        const Racer *racer = &race_racers[index];
        if (!racer->local_view_slot) continue;
        ++view;
        if (view > SCENE_RACE_PLAYERS) continue;
        SceneRacePlayer *motion = &out->player[view - 1];
        SceneRacePlayer *reference = &anchor->player[view - 1];
        const bool trackside = race->trackside_cameras & (1u << racer->ship_index);
        if (race->director) {
            ShipWatchCamera *w = phase ? watch_camera(game, &race_racers[index], (ShipMotionStep){steps, phase})
                                       : &race->watch[view - 1];
            motion->view = view;
            motion->camera[0] = w->position.local_tx;
            motion->camera[1] = w->position.local_ty;
            motion->camera[2] = w->position.local_tz;
            memcpy(motion->camera_rotation, w->basis, sizeof w->basis);
            const unsigned cls = racer_class_index;
            const ShipViewProjection lens = ship_game_view_projection(w->left, w->right,
                racer_class_projection_width[cls], racer_class_projection_height[cls], racer_class_projection_scale_x[cls], racer_class_projection_scale_y[cls]);
            motion->camera_screen = lens.screen;
            motion->camera_aspect = lens.aspect;
            motion->camera_distance = lens.distance;
        } else
        if (trackside) {
            const ViewObject *camera = racer->camera->object;
            motion->view = view;
            motion->camera[0] = camera->x;
            motion->camera[1] = camera->y;
            motion->camera[2] = camera->z;
            const unsigned port = racer->ship_index != race_primary_racer_index;
            memcpy(motion->camera_rotation, race->trackside_rotation[port], sizeof motion->camera_rotation);
            const unsigned cls = racer_class_index;
            const ShipViewProjection lens = ship_game_view_projection(racer->camera_left, racer->camera_right,
                racer_class_projection_width[cls], racer_class_projection_height[cls], racer_class_projection_scale_x[cls], racer_class_projection_scale_y[cls]);
            motion->camera_screen = lens.screen;
            motion->camera_aspect = lens.aspect;
            motion->camera_distance = lens.distance;
        }
        if (!recorded && !(game->motion_players & (1u << index))) continue;
        const Ship *ship = &race_ships[index];
        /* An autopilot keeps the player's view and HUD on AI motion; a
         * handover between them waits for the next PAL update. */
        const bool driven = (game->motion_ai & (1u << index)) ||
            ((ship->handler == ship_player_control || ship->handler == ship_ai_control ||
              ship->handler == ship_track_return || ship->handler == ship_start_control) && (ship->flags & 0x40));
        if ((!recorded && !driven) || (ship->flags_ec & 0x8000) || race->wrecks[index] != -1 ||
            (phase && reference->pose.ship != (uint32_t)index + 1)) continue;
        motion->pose.ship = (uint32_t)index + 1;
        viewed |= 1u << index;
        motion->hud_view = view;
        const int8_t control = (int8_t)game->entry.speed_class;
        /* Drift integrates the velocity in 2^(physics_shift + 6) units,
         * then the stock gauge multiplies by 32 / speed_scale. Sampling
         * rounded displacement over 1/8 tick would magnify its quantization. */
        const float vx = ship->vel.vx, vy = ship->vel.vy, vz = ship->vel.vz;
        const float speed = ldexpf(sqrtf(vx * vx + vy * vy + vz * vz),
            5 - ((game->race.physics_shift + 6) & 31));
        motion->gauges[SCENE_GAUGE_SPEED] = speed / (100 * ship_hud_retail_layout.thrust_divisors[control]);
        motion->gauges[SCENE_GAUGE_THRUST] = (float)ship->thrust_scalar / ship->base_max_thrust;
        motion->gauges[SCENE_GAUGE_ENERGY] = (100 - game->race.energy[index]) * 0.01f;
        motion->speed_hundredths = (uint32_t)fminf(speed * 3.0f, 9999999.0f);
        if (phase && race_countdown_state.started &&
            (!race_countdown_state.halt || race_countdown_state.run_on) && !racer->destroyed &&
            ship->lap_number < game->race.timing.laps + 1 && game->race.timing.delta > 0)
            motion->clock_advance = game->race.timing.delta * phase / out->steps;
        const int16_t yaw = ship->angle[0], pitch = ship->angle[1], bank = ship->angle[2];
        const bool precise = recorded || (race->precise_pitch_players & (1u << index));
        const float fraction = precise ? (float)game->race.pitch_fractions[index] : 0;
        race_motion_pose(&motion->pose, &reference->pose, &race->circuit.circuit, ship, fraction, phase);
        const bool follow = racer->f39c == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_player;
        const bool attached = racer->f39c == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_attached;
        const bool chase = racer->f39c == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_chase;
        if (race->director) continue; /* camera sampled independently above */
        const bool cockpit = racer->f39c == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_alternate;
        const bool live_cockpit = cockpit && phase && ship_game_race_substep_actions(game);
        const bool reverse = racer->f39c == (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_reverse;
        const bool reverse_attached = reverse && (ship->flags & 4);
        const bool rear_chase = reverse && !reverse_attached;
        TransformObject rotation;
        const TransformObject *root = NULL;
        if (reverse_attached) {
            motion->view = view;
            ship_camera_attached_origin(motion->camera, ship, true);
            ship_transform_rotation(&rotation, bank, pitch, 2048 - yaw);
            root = &rotation;
        } else if ((cockpit && !live_cockpit) || rear_chase) {
            motion->view = view;
            race_motion_filtered_eye(motion, reference, racer, ship, cockpit, phase);
        } else if (follow || attached || chase || live_cockpit) {
            const ViewObject *camera = racer->camera->object;
            root = (const TransformObject *)camera->rotation;
            while (root->parent) root = root->parent;
            motion->view = view;
            motion->camera[0] = camera->x;
            motion->camera[1] = camera->y;
            motion->camera[2] = camera->z;
        }
        if (root) {
            const float turn = chase ? 0 : fraction;
            TransformObject next;
            if (turn) {
                if (follow) ship_transform_camera_rotation(&next, -pitch - 1, -yaw, 0);
                else if (reverse_attached) ship_transform_rotation(&next, bank, pitch + 1, 2048 - yaw);
                else ship_transform_rotation(&next, -bank, -pitch - 1, -yaw);
            }
            const MATRIX *base = (const MATRIX *)root, *neighbour = (const MATRIX *)&next;
            for (unsigned a = 0; a < 3; ++a)
                for (unsigned k = 0; k < 3; ++k) {
                    const float n = base->m[a][k];
                    motion->camera_rotation[a * 3 + k] = turn ? n + (neighbour->m[a][k] - n) * turn : n;
                }
        }
        if (!phase) {
            reference->view = motion->view;
            if (!cockpit) memcpy(reference->camera, motion->camera, sizeof motion->camera);
        }
    }
    /* Viewed ships, autopilots included, took the player slots above. */
    const uint32_t opponents = (recorded ? UINT32_MAX : game->motion_ai) & ~viewed;
    for (unsigned index = 0; index < SCENE_SHIP_COUNT; ++index) {
        SceneRacePose *reference = &anchor->opponent[index];
        const Ship *ship = &race_ships[index];
        if (!(opponents & (1u << index)) || (!recorded && ship->handler != ship_ai_control) ||
            (ship->flags_ec & 0x8000) || race->wrecks[index] != -1 ||
            (phase && reference->ship != index + 1)) continue;
        out->opponent[index].ship = index + 1;
        race_motion_pose(&out->opponent[index], reference, &race->circuit.circuit, ship, 0, phase);
    }
    /* Weapons that flew this substep, at their live positions. */
    if (phase)
        for (uint32_t m = game->motion_weapons; m; m &= m - 1) {
            const unsigned slot = (unsigned)__builtin_ctz(m);
            const CallbackRecord *record = &game->assets.weapons[slot];
            out->weapon[slot] = (SceneRaceWeapon){
                ship_weapon_slot_owner(game->race.weapon_scene_lifetimes[slot], slot),
                {record->x, record->y, record->z}};
        }
}

void ship_game_race_frame_progress(ShipGame *game)
{
    ShipGameRace *race = &game->race;
    ship_racer_mark_active(race_racers, race_ships, race_racer_count,
                           race->playback_mode, game->frontend_result);
    Racer *primary = &race_racers[race_primary_racer_index];
    Racer *secondary = race_split_screen ? &race_racers[race_secondary_racer_index] : NULL;
    ship_game_visibility(&game->game_renderer, primary->visibility_override, primary->camera,
                         secondary ? secondary->visibility_override : 0, secondary ? secondary->camera : NULL);
    const ShipViewProximity proximity = {.ships = race_ships, .racers = race_racers,
        .order = race->grid_order, .count = game->entry.entrant_count, .viewers = race_racer_count,
        .frame = game->game_renderer.frame, .mode = race->playback_mode};
    ship_view_proximity(&proximity, &game->gte);
    ShipRaceTiming *timing = &race->timing;
    timing->speed_scale = race->speed_scale;
    timing->viewed = race_primary_racer_index;
    timing->selected = race_replay_target_index;
    timing->phase = race_phase;
    timing->positions_per_lap = race->circuit.lap_length;
    timing->disabled_count = race_racer_count;
    timing->ranking_count = game->entry.entrant_count;
    timing->laps = race->limits[(int8_t)game->entry.speed_class];
    /* Each pending crossing goes to this pass only. */
    float crossing[15];
    for (unsigned i = 0; i < 15; ++i)
        crossing[i] = race->crossings_pending >> i & 1 ? (float)(race->crossings[i] - race->frame_clock) : NAN;
    timing->crossing = game->motion_step.count > 1 ? crossing : NULL;
    ship_race_timing(race_ships, timing, race->section_marker_count);
    timing->crossing = NULL;
    race->crossings_pending = 0;
}

void ship_game_race_frame_finish(ShipGame *game)
{
    ShipGameRace *race = &game->race;
    RacePhysics physics;
    race_physics_bind(&physics, game);
    const ShipRaceRecords records = {.ships = race_ships, .profile = &player_profile,
        .entry = &frontend_code_state, .setup = &game->entry, .mode = race_phase,
        .primary = race_primary_racer_index, .secondary = race_secondary_racer_index, .third = race_remote_primary_index,
        .challenge_kind = game->challenge.kind, .laps = race->limits[(int8_t)game->entry.speed_class]};
    const ShipProgressionAwards progression = {.profile = &player_profile, .entry = &frontend_code_state,
        .notes = &game->frontend.notes, .messages = (const uint8_t *const *)game->language.strings,
        .class_ranges = ship_executable_at(&game->executable, 0x80175ca0, 9),
        .special_reward = &game->frontend.special_reward,
        .class_rewards = ship_executable_at(&game->executable, 0x80175eec, 2), .mode = race_phase};
    const ShipRaceAwards awards = {.progression = &progression, .ships = race_ships,
        .racers = race_racers, .selected = race_active_racer, .scores = game->challenge_scores,
        .setup = &game->entry, .challenge = &game->challenge, .split = race_split_screen};
    const ShipRecordingSave recording = {.racers = race_racers, .ships = race_ships,
        .selected = &race_primary_racer_index, .result_pending = &game->frontend.result_pending};
    const ShipRacePoints points = {.ships = race_ships, .racers = race_racers, .order = race->grid_order,
        .count = game->entry.entrant_count, .league = game->league, .league_bytes = sizeof game->league,
        .round = race->round, .mode = race_phase};
    const ShipRaceFinish finish = {.field = &race->grid, .runtime = &game->racers,
        .setup = &game->entry, .playback_mode = race->playback_mode,
        .countdown = &race_countdown_state, .challenge = &game->challenge, .tallies = game->challenge_tallies,
        .wrecks = race->wrecks, .energy = race->energy, .energy_fraction = race->energy_fraction,
        .previous_energy = race->previous_energy, .energy_display = race->energy_display,
        .controls = race->controls, .shade = &game->text_shade, .elimination_active = &race->elimination_active,
        .weapons = &physics.weapons, .records = &records, .awards = &awards, .recording = &recording, .points = &points,
        .restart = {.camera = (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_player,
            .player = (void (*)(Ship *, int32_t, int32_t, ControlState *))(void (*)(void))ship_player_control,
            .ai = (void (*)(Ship *, int32_t))(void (*)(void))ship_ai_hover},
        .autopilot = (void (*)())ship_ai_control,
        .camera = (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_update,
        .chase = (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_chase,
        .replay = (void (*)(ViewCamera *, Racer *))(void (*)(void))ship_camera_replay_select};
    bool racing_trial = race_phase == 1 && race->playback_mode == 1 && !race_racers[race_primary_racer_index].destroyed;
    ship_race_finish(&finish, &game->gte);
    if (!game->race_menu.watching && racing_trial && race_racers[race_primary_racer_index].destroyed &&
        race_ships[race_primary_racer_index].lap_number > records.laps)
        ship_game_trial_save(game);
    event_script_timer = race->animations.timer = ship_event_clock(&race->event_clock, &race->animations.pending,
        &game->poll, &game->frame, race_countdown_state.halt == 1, race->speed_scale);
}

/* 8011dd7c. Keep the independent expiry tests: 2 reaches 1 and then 0
 * in this same call, with both original weapon cancellation passes. */
static void race_wreck_update(ShipGame *game, const ShipWeapons *weapons, unsigned index)
{
    ShipGameRace *race = &game->race;
    Racer *racer = &race_racers[index];
    Ship *ships = race_ships;
    if (racer->ship_index >= 15) abort();
    if (race->wrecks[racer->ship_index] == 100) ships[racer->ship_index].flags &= ~4u;
    if (ship_racer_type_zero(race_racers, (int32_t)index) && race->wrecks[index] >= 49 &&
        !(ships[racer->ship_index].flags_ec & 4) && !(race->wrecks[index] & 7)) {
        ship_sound_effect_play(&game->sound, &game->spatial, 4, (int16_t)(race->wrecks[index] >> 1), 15, 15,
            (ship_effect_random(&cosmetic_random) & 127) + 256, (ShipSoundPhase){0, 0});
        ship_racer_feedback_effect(&racer->feedback, 0x20000, 1, 0xcc);
    }
    if (!race_split_screen && ships[index].grid_participant &&
        (race->wrecks[index] > 0 || (ship_racer_type_zero(race_racers, (int32_t)index) &&
                                   (ships[index].flags_ec & 0x8000)))) {
        /* Retail indexes the viewed craft's tables with the wreck's own count;
         * a larger wreck reads past them, so it uses its own tables instead. */
        const ObjectHeader *model = race->models.slots[3 * index].model;
        const ShipTrailTables *own = &race->own_trails[index];
        const bool fits = model->list.vertex_count <= race->trail_choices;
        const ShipWreckSmoke smoke = {.ships = ships, .racers = race_racers, .viewed = race_active_racer,
            .full = race->full_effects, .visibility_mode = race->playback_mode,
            .particles = &race->particles, .events = race->event_records, .trails = &race->debris.trails,
            .trail_choices = model, .trail_order = fits ? race->trail_order : own->order,
            .trail_spans = fits ? race->trail_spans : own->spans,
            .trail_count = fits ? race->trail_choices : own->count,
            .trails_enabled = race->debris.trails_enabled, .random_a = game->random_query,
            .random_b = race->frame_clock, .random_state = &cosmetic_random};
        ship_effect_wreck_smoke(&smoke, (int32_t)index);
    }
    if (race->wrecks[index] >= 2) {
        ship_pickup_cancel((int32_t)index, weapons);
        --race->wrecks[index];
        ships[index].update_displacement = 0;
    }
    if (race->wrecks[index] == 1) {
        ships[index].flags_ec |= 0x8000;
        ship_pickup_cancel((int32_t)index, weapons);
        --race->wrecks[index];
    }
}

void ship_game_race_frame_post(ShipGame *game)
{
    ShipGameRace *race = &game->race;
    race->text_index = game->frame.index * 300;
    const CountdownState *countdown = &race_countdown_state;
    if (!((countdown->halt == 0 && countdown->countdown_phase == 0) || countdown->run_on)) return;
    RacePhysics physics;
    race_physics_bind(&physics, game);
    if ((game->entry.checkpoints_enabled || race_phase == 8) && race_phase != 7)
        for (unsigned i = 0; i < race->route_marker_count; ++i)
            ship_route_marker_animate(&race->route_markers[i], &race->route_models[i].list, &race->route_material);
    game->sound_geometry.selected[0] = race_primary_racer_index;
    game->sound_geometry.selected[1] = race_secondary_racer_index;
    game->sound_engine.reverb_blocked = race_split_screen;
    const ShipDroidFrame droid = {.sound = &game->sound, .spatial = &game->spatial,
        .clock = &race->droid_clock, .speed_scale = race->speed_scale, .viewed = race_primary_racer_index,
        .countdown = ship_countdown(countdown->halt, countdown->countdown_phase)};
    race->lock_notified = 0;
    for (unsigned i = 0; i < race_racer_count; ++i) {
        Racer *racer = &race_racers[i];
        if (racer->ship_index >= 15) abort();
        Ship *ship = &race_ships[racer->ship_index];
        if (racer->droid.handler) {
            if (racer->droid.handler != (void (*)(void))ship_droid_update) {
                fprintf(stderr, "[G] unported race droid handler\n");
                abort();
            }
            ship_droid_update(&racer->droid, ship, &droid);
        }
        if (ship_racer_type_zero_mode_one(race_racers, (int32_t)i))
            ship_sound_engine_update(&game->sound, &game->spatial, &game->sound_geometry,
                &game->sound_engine, ship, racer->camera->section, droid.countdown, (ShipSoundPhase){0, 0});
        race_targets(game, i);
        race_checkpoint(game, i, false);
        race_wreck_update(game, &physics.weapons, i);
    }
}

void ship_game_race_frame_effects(ShipGame *game)
{
    ShipGameRace *race = &game->race;
    ShipEffectUpdate *update = &race->effects_update;
    update->step = (ShipMotionStep){0};
    race->step_view_count = 0;
    const CountdownState *countdown = &race_countdown_state;
    if (!((countdown->halt == 0 && countdown->countdown_phase == 0) || countdown->run_on)) return;
    race->effects.camera = race->active_camera;
    race->effects.dither = game->display.dither_enabled;
    /* PAL 2X-8X: the pools step with the ships, from phase 0 here. */
    if (game->motion_step.count > 1 && (game->motion_players | game->motion_ai | game->motion_weapons))
        update->step = (ShipMotionStep){game->motion_step.count, 0};
    update->spawns = &race->spawn;
    update->primary = &race_ships[race_primary_racer_index];
    update->viewed = &race_ships[race_active_racer->ship_index];
    update->suppressed = race_split_screen;
    update->race_state = race->playback_mode;
    if (update->step.count <= 1) update->streak_camera = NULL;
    if (!update->suppressed && update->debris_enabled && update->step.count > 1) {
        race_streak_camera(game, update);
    } else if (!update->suppressed && update->debris_enabled) {
        /* 8013c668 reads DAT_80176240[viewed ship].changed for any viewed
         * ship; past the two 0x18-byte entries it reads later retail data.
         * Ships 7..9 land in the constant view-camera index blocks
         * 801762e0/80176300 (bytes 8-9, 0-1, 24-25). */
        static const int16_t past[10] = {[7] = 0x0101, [8] = 0x0100, [9] = 0x0400};
        const uint32_t viewed = (uint32_t)race_active_racer->ship_index;
        if (viewed < 2) {
            update->camera_changed = game->sound_geometry.tracking[viewed].changed;
        } else if (viewed >= 7 && viewed <= 9) {
            update->camera_changed = past[viewed];
        } else {
            fprintf(stderr, "[G] unported camera-debris tracking read at %08x (8013c668, viewed ship %u)\n",
                    0x80176240u + viewed * 0x18, viewed);
            abort();
        }
    }
    ship_effect_update(&race->effects, update);
    if (race->full_effects) ship_full_effects_update(race->full_effects, update->step);
}

void ship_game_race_frame_world(ShipGame *game)
{
    ShipGameRace *race = &game->race;
    const CountdownState *countdown = &race_countdown_state;
    if (!((countdown->halt == 0 && countdown->countdown_phase == 0) || countdown->run_on)) return;
    RacePhysics physics;
    race_physics_bind(&physics, game);
    const ViewCamera *first = race_racers[race_primary_racer_index].camera;
    const ViewCamera *second = race_split_screen ? race_racers[race_secondary_racer_index].camera : NULL;
    const ShipOutputStep output = {.circuit = &race->circuit.circuit, .events = race->event_records,
        .random = &cosmetic_random, .sound = &game->sound, .spatial = &game->spatial,
        .first_camera = first, .second_camera = second, .alternate = race_split_screen,
        .section_suppressed = countdown->halt};
    ship_output_update(&race->outputs, &output);
    race_pit_lane(game, &physics.damage);
    ship_weapon_record_bursts(game->assets.weapons, &race->particles, &cosmetic_random,
        race->weapon_scene_impacts);
    ship_bird_update(&race->birds, race_split_screen, race_ships, race_racers,
        race_active_racer->ship_index, race->active_camera->object, race_ships[race_primary_racer_index].section);
    ship_weapon_callbacks(&physics.weapons);
    race_pickup_pads(game, game->motion_step.count > 1 &&
        (game->motion_players | game->motion_ai | game->motion_weapons) ?
        (ShipMotionStep){game->motion_step.count, 0} : (ShipMotionStep){0});
    ship_face_glow_pulse(race->glow_faces, race->glow_count, &race->glow_level, &race->glow_step);
    /* PAL 2X-8X: R ramps each pit face from this update's colour toward the
     * level the next update writes (to be validated). */
    if (ship_scene_on)
        for (int32_t i = 0; i < race->glow_count; ++i)
            ship_scene_track_pulse((unsigned)(race->glow_faces[i] - race->circuit.circuit.faces),
                                   SCENE_PULSE_GLOW | (uint16_t)race->glow_level);
}
