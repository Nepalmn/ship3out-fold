/* Game machine transport. No interpreter, guest RAM, or guest linker script. */
#define _GNU_SOURCE
#include "game_main.h"
#ifndef __EMSCRIPTEN__
#include "../disc_import.h"
#endif
#include "asset.h"
#include "circuit_ops.h"
#include "camera_player.h"
#include "wipe/config.h"
#include "startup_assets.h"
#include "settings_game.h"
#include "game_state.h"
#include "pal.h"
#include "pad_native.h"
#include "card.h"
#include "racer_effects.h"
#include "semantic_native.h"
#include "scene_record.h"
#include "sound_game.h"
#include "ship_physics.h"
#include "ship_control.h"
#include "player_control.h"
#include "start_control.h"
#include "movie_stream.h"
#include "game_stack.h"
#include "cpu_profile.h"
#include "race_entry.h"
#include "wipe/gpu.h"
#include "raster_worker.h"
#include "wipe/pal.h"
#include "str.h"
#include "wipe/dev.h"
#include "wipe/link.h"
#include "wipe/log.h"
#include "wipe/machine_g.h"
#include "wipe/spu.h"
#include "wipe/platform.h"
#include <libetc.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include "ship_abort.h"
#include <string.h>
#include <inttypes.h>
#ifdef SHIP_PROCESSES
#include <sys/socket.h>
#include <sys/wait.h>
#endif
#include <unistd.h>

static ShipGame game;
static const MachineLink *thread_link; /* NULL in a process of its own */
static LinkPhase phase;
static bool semantic_enabled;
static uint32_t race_view;
static uint32_t boot_music_seed;
static LinkRaceSetup race_to_play, race_to_record;
static ShipTrial *race_ghost;
static bool race_line_ready, race_line_rephase, capture_race;
static bool race_browser_enter, race_browser_stop, race_browser_second_pad;

/* The race uses the recorded options and may run its normal results code,
 * but its progress and options belong to the tape, not the live session. */
static struct {
    PlayerProfile profile;
    CodeState code;
    RaceFlags cheats;
    RosterEntry entry;
    ShipControlMap controls;
    ChallengeResult challenge;
    ShipResultNotes notes;
    uint32_t scores[16];
    uint8_t tallies[0x24], league[0xac], rewards[2];
    uint8_t event_flags, result_pending, special_reward;
} watch_live;
static LinkSpuWrite spu_writes[LINK_MAX_SPU_WRITES];
static uint32_t spu_write_count, spu_uploads;
static bool spu_writes_lost;
/* The ask's recorded start for the next race session, sessions entered and
 * in-race restarts whose race has begun. */
static LinkStart race_start;
static uint32_t race_starts, race_restarts, race_finishes;
/* The ask's recorded `late`, `begun`, `early` (LINK_EARLY_*) and `second`
 * (LINK_SECOND_*) for the next race session, `early` and `second` for the
 * next in-race restart, and the current race's since its line or restart. */
static bool race_late_next, race_begun_next;
static uint32_t race_early_next, race_early_restart_next, race_early;
static uint32_t race_second_next, race_second_restart_next, race_second;
static bool skip_scene_draw;
static unsigned race_steps_requested;
/* The deadline's steps per PAL update. A replay or attract demo replays
 * stock PAL updates (motion_step 0) and only publishes by substep. */
static unsigned race_steps;
static bool immediate_race_input;
static uint32_t race_sample, race_motion_serial;
static SceneRaceMotion race_anchor, race_motion;
static uint64_t race_deadline;
static bool race_tick_busy;
static uint32_t race_remainder;

/* GP0 executes a whole list synchronously; queued SDK draws can dispatch
 * here from outside the game-side draw scope. */
static void profile_raster(bool entering)
{
    static ShipCpuPhase before;
    if (entering) before = ship_cpu_enter(SHIP_CPU_RASTER);
    else ship_cpu_enter(before);
}

static void capture_spu_reg(uint32_t phys, uint16_t value)
{
    if (semantic_enabled) {
        const ShipPsyzClock *clock = ship_psyz_clock();
        if (spu_write_count == LINK_MAX_SPU_WRITES) spu_writes_lost = true;
        else spu_writes[spu_write_count++] = (LinkSpuWrite){
            (uint32_t)(clock->ticks - clock->frame_base), (uint16_t)(phys - 0x1f801c00u), value};
    }
}

static void capture_spu_ram(uint32_t addr, const uint8_t *data, uint32_t size)
{
    (void)addr;
    (void)data;
    if (semantic_enabled && size) ++spu_uploads;
}

static bool transfer(void *data, size_t bytes, bool writing)
{
    if (thread_link) return thread_link->transfer(thread_link->context, data, bytes, writing);
#ifndef SHIP_PROCESSES
    return false; /* the browser and Windows run G only as a thread of the window */
#else
    uint8_t *cursor = data;
    while (bytes) {
        ssize_t n = writing ? send(LINK_FD, cursor, bytes, MSG_NOSIGNAL) : read(LINK_FD, cursor, bytes);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        cursor += n;
        bytes -= (size_t)n;
    }
    return true;
#endif
}

static void field_boundary(void)
{
    if (race_line_rephase) {
        ship_psyz_field_phase_set(race_to_play.pal_phase);
        race_line_rephase = false;
    }
    if (game.frame.fast_menu) ship_frame_frontend_boundary(&game.frame);
    race_sample = 0;
    ship_cpu_yield();
    game_stack_yield();
}

/* --- dev: harness autopilot and snapshots (wipe/dev.h) ------------------- */
static uint32_t dev_bits;
#ifdef SHIP_PROCESSES
static pid_t dev_host;
#endif

/* At the top of a race update, port 0's ship holding nothing and not on
 * autopilot gets pickup 1 (`pickup`: its N); firing it is the game's own
 * work.  On autopilot, `warp` moves it that many sections on. */
static void dev_autopilot(void)
{
    Ship *ship = &race_ships[race_primary_racer_index];
    const unsigned pickup = dev_bits & DEV_AUTOPILOT ? DEV_PICKUP_AUTOPILOT : DEV_PICKUP(dev_bits);
    if (ship->pickup == 0 && ship->autopilot_time_left == 0) ship->pickup = (uint8_t)pickup;
    const unsigned warp = DEV_WARP(dev_bits);
    if (warp && ship->autopilot_time_left > 0) {
        Section *from = ship->section, *to = from;
        for (unsigned i = 0; i < warp; i++) to = to->next;
        const uint32_t dx = (uint32_t)to->pos[0] - (uint32_t)from->pos[0];
        const uint32_t dy = (uint32_t)to->pos[1] - (uint32_t)from->pos[1];
        const uint32_t dz = (uint32_t)to->pos[2] - (uint32_t)from->pos[2];
        ship->pos.vx = (int32_t)((uint32_t)ship->pos.vx + dx);
        ship->pos.vy = (int32_t)((uint32_t)ship->pos.vy + dy);
        ship->pos.vz = (int32_t)((uint32_t)ship->pos.vz + dz);
        ship->vel.vx = ship->vel.vy = ship->vel.vz = 0;
        ship->section = to;
    }
}

/* `rescue`: at the top of a race update, port 0's ship under player control
 * takes the physics step's own rescue install. */
static void dev_rescue(void)
{
    const int32_t index = race_primary_racer_index;
    Ship *ship = &race_ships[index];
    if (ship->handler == ship_player_control)
        ship_physics_install_rescue(ship, &race_racers[index], (void (*)())ship_track_return);
}

#ifdef SHIP_PROCESSES
/* A snapshot is a fork parked until the window wakes it (SIGUSR1) or goes
 * away.  Woken, it forks again: that child is the live machine.  Its open
 * files share offsets with every process since, so it puts them back. */
static volatile sig_atomic_t dev_woken;
static void dev_signal(int sig) { if (sig == SIGUSR1) dev_woken = 1; }
enum { DEV_FDS = 256 };
static off_t dev_offsets[DEV_FDS];

/* False in a restored machine, which takes a fresh ask; else the snapshot. */
static bool dev_save(pid_t *snapshot)
{
    sigset_t wake;
    sigemptyset(&wake);
    sigaddset(&wake, SIGUSR1);
    sigaddset(&wake, SIGALRM);
    sigprocmask(SIG_BLOCK, &wake, NULL);
    fflush(NULL);
    /* A restored process must not inherit a lock or a missing helper. */
    raster_worker_stop();
    pid_t child = fork();
    if (child < 0) { perror("[G] dev: snapshot"); abort(); }
    if (child) {
        *snapshot = child;
        raster_worker_start();
        return true;
    }
    for (int fd = 0; fd < DEV_FDS; fd++)
        dev_offsets[fd] = fd > 2 && fd != LINK_FD ? lseek(fd, 0, SEEK_CUR) : -1;
    struct sigaction sa = { 0 };
    sa.sa_handler = dev_signal;
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGALRM, &sa, NULL);
    sigset_t parked;
    sigprocmask(SIG_BLOCK, NULL, &parked);
    sigdelset(&parked, SIGUSR1);
    sigdelset(&parked, SIGALRM);
    for (;;) {
        alarm(1);
        sigsuspend(&parked);
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        if (!dev_woken) {
            if (kill(dev_host, 0) && errno == ESRCH) _exit(0);
            continue;
        }
        dev_woken = 0;
        alarm(0);
        pid_t live = fork();
        if (live < 0) { perror("[G] dev: load"); abort(); }
        if (live) continue;
        for (int fd = 0; fd < DEV_FDS; fd++)
            if (dev_offsets[fd] >= 0) lseek(fd, dev_offsets[fd], SEEK_SET);
        raster_worker_start();
        return false;
    }
}
#endif
/* --- end dev ------------------------------------------------------------- */

static bool line_hold; /* the last ask's LinkAsk.hold */
static bool at_line;   /* in line_park: the only place a hold is taken */

/* Parked at a race's line or restart (PHASE_LINE): the next field, then as
 * many more as the host holds it while the reference finishes its setup.
 * Blank handlers, pad polls and sound ticks run in them, as under retail's
 * setup work, so their clocks stay level with E's. */
static void line_park(void)
{
    at_line = true;
    do ship_psyz_advance_to(ship_psyz_clock()->next_field); while (line_hold);
    at_line = false;
}

static bool fixed_race_enabled(void)
{
    return race_steps_requested && (game.race.playback_mode == 1 || game.race.playback_mode == 2) &&
           game.frontend_result == 0 && race_countdown_state.halt == 0 && !game.resources.loading;
}

/* One step is exactly two PAL fields divided by the requested count.
 * Carry the residual in virtual CPU clocks; N steps always realign to 1×. */
static void race_advance_deadline(void)
{
    const uint64_t numerator = 2 * PSX_FRAME_PAL_NUM + race_remainder;
    const uint32_t denominator = race_steps * PSX_FRAME_PAL_DEN;
    race_deadline += numerator / denominator;
    race_remainder = numerator % denominator;
}

static void race_wait_deadline(void)
{
    race_tick_busy = false;
    if (ship_psyz_clock()->ticks < race_deadline) ship_psyz_advance_to(race_deadline);
    race_tick_busy = true;
}

/* dev: SHIP3OUT_TRACE=FILE appends one CSV row per racer at every published
 * race sample (PAL checkpoint and detached substeps) and at the end of each
 * stock PAL update, for offline analysis. `deadline` is the virtual
 * clock at which the sample's step ends (0 in stock PAL). `contact` holds
 * the partners pushed apart since the last sample; `ai` is 1 under the AI
 * controller (an autopilot, for a player). Weapon records follow as ship
 * 100 + slot while positive, and once more as they end: speed is their
 * active count, flags their pickup, contact the ship they hit. A ship whose
 * lap count changed follows as 200 + ship: x is the count, y the lap just
 * completed (centiseconds, -1 untimed), z the race time, and vx when the
 * completed lap was credited to end, in thousandths of a PAL update on the
 * frame_clock scale (retail: the update that found the crossing). The viewed
 * racer's camera follows as ship 300: x..z the dashboard offset (8017ed38
 * +0x20), vx..vz the chase lag, yaw..roll the dashboard's first stage
 * (+0x10), speed the chase height filter, flags the camera (0 player, 1
 * dashboard, 2 rear, 3 attached, 4 other). Live effect records follow:
 * particles as 400 + slot (x..z position, vx..vz velocity, yaw progress,
 * pitch size, roll kind, speed generation, flags id), events as 500 + slot
 * (5000 + slot past 254, PAL 2X-8X's wider ring; yaw progress, pitch the
 * first acceleration, contact the sparkle),
 * debris as 800 + slot (yaw life, pitch span, roll kind, flags red) and
 * spawns as 950 + slot (vx..vz a, yaw life, pitch scale, roll size, speed
 * kind, flags state). Pickup pads follow as 1100 + pad: once per new
 * collection (player the collector, x..z its position, pitch its depth past
 * the plane where its section turned to the pad's) and every sample while
 * blocked (player 15, yaw the block count; substeps include a pad held dark
 * until its collection phase). A ship under the track rescue follows as
 * 1200 + ship (player 0): x..z its target, vx..vz its droid's position, yaw rate[0]
 * (the heading error), roll thrust_scalar, flags the droid state. A ship
 * held by the countdown follows as 1300 + ship (player 0): x
 * its timer, y thrust_scalar, z its height, yaw the nose angle[1], pitch
 * the left airbrake, flags its control buttons. A ship under the AI
 * controller follows as 1400 + ship (player 0): x its wander, y its route
 * branch (flags 0x2000), z its pickup, vx its boost, vy..vz rate[0..1],
 * speed its speed. A ship's ribbon follows as 1500 + ship (player 0): x..z
 * its newest trail sample, yaw that sample's time (SHIP_TRAIL_UNITS per PAL
 * update), pitch the samples held. A development tool; goes with the harness. */
static FILE *race_trace;
static void race_trace_sample(unsigned sample)
{
    const uint64_t ticks = ship_psyz_clock()->ticks;
    for (uint32_t i = 0; i < race_racer_count; ++i) {
        const Ship *s = &race_ships[i];
        fprintf(race_trace, "%" PRIu64 ",%" PRIu64 ",%d,%u,%u,%u,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%u,%u,%u,%d\n", ticks,
                race_deadline, game.race.frame_clock, sample - LINK_RACE_CHECKPOINT, game.motion_step.count, i,
                (int)(i == (uint32_t)race_primary_racer_index), s->pos.vx, s->pos.vy, s->pos.vz, s->vel.vx, s->vel.vy, s->vel.vz,
                s->angle[0], s->angle[1], s->angle[2], s->speed, s->flags, i < 15 ? game.race.contact_pushed[i] : 0u,
                (int)(s->handler == ship_ai_control));
    }
    static uint32_t weapons_live;
    const CallbackRecord *records = game.assets.weapons;
    for (unsigned i = 0; records && i < 30; ++i) {
        const CallbackRecord *r = &records[i];
        const bool live = r->active > 0;
        if (!live && !(weapons_live >> i & 1)) continue;
        weapons_live = live ? weapons_live | 1u << i : weapons_live & ~(1u << i);
        fprintf(race_trace, "%" PRIu64 ",%" PRIu64 ",%d,%u,%u,%u,0,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%u,%u,0\n", ticks,
                race_deadline, game.race.frame_clock, sample - LINK_RACE_CHECKPOINT, game.motion_step.count, 100 + i,
                r->x, r->y, r->z, r->vel_x, r->vel_y, r->vel_z, r->angle_x, r->angle_y, r->angle_z,
                r->active, r->kind, r->target_ship);
    }
    static int8_t laps_seen[15];
    for (uint32_t i = 0; i < race_racer_count && i < 15; ++i) {
        const Ship *s = &race_ships[i];
        if (s->lap_number == laps_seen[i]) continue;
        laps_seen[i] = s->lap_number;
        const int32_t done = s->lap_number - 2;
        const bool timed = ship_racer_type_zero(race_racers, (int32_t)i) && done >= 0 && done < 5;
        const double credited = game.motion_step.count > 1 ? game.race.crossings[i] - 0.5 : game.race.frame_clock;
        fprintf(race_trace, "%" PRIu64 ",%" PRIu64 ",%d,%u,%u,%u,0,%d,%d,%d,%ld,0,0,0,0,0,0,0,0,0\n", ticks,
                race_deadline, game.race.frame_clock, sample - LINK_RACE_CHECKPOINT, game.motion_step.count, 200 + i,
                s->lap_number, timed ? s->lap_times[done] : -1, s->race_time, lround(credited * 1000));
    }
    const Racer *viewed = race_active_racer;
    if (viewed && viewed->camera) {
        void (*const handler)(ViewCamera *, Racer *) = viewed->f39c;
#define RACE_TRACE_CAMERA(f) ((void (*)(ViewCamera *, Racer *))(void (*)(void))(f))
        const unsigned kind = handler == RACE_TRACE_CAMERA(ship_camera_player) ? 0
            : handler == RACE_TRACE_CAMERA(ship_camera_alternate) ? 1 : handler == RACE_TRACE_CAMERA(ship_camera_reverse) ? 2
            : handler == RACE_TRACE_CAMERA(ship_camera_attached) ? 3 : 4;
#undef RACE_TRACE_CAMERA
        const CameraTracking *h = &race_camera_tracking;
        const int16_t *lag = viewed->camera->lag;
        fprintf(race_trace, "%" PRIu64 ",%" PRIu64 ",%d,%u,%u,300,0,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%u,0,0\n", ticks,
                race_deadline, game.race.frame_clock, sample - LINK_RACE_CHECKPOINT, game.motion_step.count,
                h->lag_offset[0], h->lag_offset[1], h->lag_offset[2], lag[0], lag[1], lag[2],
                h->velocity_accumulator[0], h->velocity_accumulator[1], h->velocity_accumulator[2], viewed->camera_sink, kind);
    }
    const ShipEffects *effects = &game.race.effects;
    for (unsigned i = 0; effects->particles && i < 31; ++i) {
        const ParticleRecord *p = &effects->particles[i].body;
        if (!p->active) continue;
        fprintf(race_trace, "%" PRIu64 ",%" PRIu64 ",%d,%u,%u,%u,0,%d,%d,%d,%d,%d,%d,%d,%d,%d,%u,%u,0,0\n", ticks,
                race_deadline, game.race.frame_clock, sample - LINK_RACE_CHECKPOINT, game.motion_step.count, 400 + i,
                (int32_t)p->data0, (int32_t)p->data1, (int32_t)p->data2, (int16_t)p->velocity_x, (int16_t)p->velocity_y,
                (int16_t)p->velocity_z, (int32_t)p->progress, (int32_t)p->stack_arg0, (int32_t)p->kind,
                effects->particle_lifetimes ? effects->particle_lifetimes[i] : 0u, p->id);
    }
    for (unsigned i = 0; effects->events && i < *effects->event_mask; ++i) {
        const EventRec48 *e = &effects->events[i];
        if (!e->active) continue;
        fprintf(race_trace, "%" PRIu64 ",%" PRIu64 ",%d,%u,%u,%u,0,%d,%d,%d,%d,%d,%d,%d,%d,0,%u,%u,%u,0\n", ticks,
                race_deadline, game.race.frame_clock, sample - LINK_RACE_CHECKPOINT, game.motion_step.count,
                i < 255 ? 500 + i : 5000 + i,
                (int32_t)e->data[0], (int32_t)e->data[1], (int32_t)e->data[2], (int16_t)e->h_a[0], (int16_t)e->h_a[1],
                (int16_t)e->h_a[2], (int32_t)e->word_24, (int16_t)e->h_b[0],
                effects->event_lifetimes ? effects->event_lifetimes[i] : 0u, e->id, (unsigned)e->pad_2c);
    }
    const DebrisRing *debris = &game.race.debris.debris;
    for (int32_t i = 0; debris->records && i < debris->mask; ++i) {
        const DebrisRecord *d = &debris->records[i];
        if (!d->lifecycle[0]) continue;
        fprintf(race_trace, "%" PRIu64 ",%" PRIu64 ",%d,%u,%u,%d,0,%d,%d,%d,%d,%d,%d,%d,%d,%d,%u,%u,0,0\n", ticks,
                race_deadline, game.race.frame_clock, sample - LINK_RACE_CHECKPOINT, game.motion_step.count, 800 + i,
                d->position[0], d->position[1], d->position[2], d->velocity[0], d->velocity[1], d->velocity[2],
                d->lifecycle[1], d->fade_span_or_direction, d->lifecycle[2], debris->lifetimes[i], d->tail_rgb[0]);
    }
    for (unsigned i = 0; i < 4; ++i) {
        const SpawnRecord *s = &game.race.spawn.records[i];
        if (s->life <= 0) continue;
        fprintf(race_trace, "%" PRIu64 ",%" PRIu64 ",%d,%u,%u,%u,0,%d,%d,%d,%d,%d,%d,%d,%d,%d,%u,%u,0,0\n", ticks,
                race_deadline, game.race.frame_clock, sample - LINK_RACE_CHECKPOINT, game.motion_step.count, 950 + i,
                s->x, s->y, s->z, s->a.vx, s->a.vy, s->a.vz, s->life, s->scale, s->size,
                (unsigned)s->kind, (unsigned)s->state);
    }
    static uint32_t pads_seen[64];
    const SectionMarker *pads = game.assets.markers;
    for (int32_t i = 0; pads && i < game.race.section_marker_count && i < 64; ++i) {
        const SectionMarker *pad = &pads[i];
        const uint32_t mask = (uint32_t)pad->ship_exclusion_mask, fresh = mask & ~pads_seen[i];
        pads_seen[i] = mask;
        const Section *in = pad->section, *from = in->prev;
        for (uint32_t bits = fresh; bits; bits &= bits - 1) {
            const unsigned j = (unsigned)__builtin_ctz(bits);
            const Ship *s = &race_ships[j];
            /* Signed distance past the bisector plane, y quartered as the
             * section search weighs it. */
            double value = 0, gradient = 0;
            const int32_t p[3] = {s->pos.vx, s->pos.vy, s->pos.vz};
            for (unsigned k = 0; k < 3; ++k) {
                const double w = k == 1 ? 0.0625 : 1, da = (double)p[k] - from->pos[k], db = (double)p[k] - in->pos[k];
                value += w * (da * da - db * db);
                gradient += 4 * w * w * ((double)in->pos[k] - from->pos[k]) * ((double)in->pos[k] - from->pos[k]);
            }
            fprintf(race_trace, "%" PRIu64 ",%" PRIu64 ",%d,%u,%u,%d,%u,%d,%d,%d,%d,%d,%d,0,%ld,0,0,0,0,0\n", ticks,
                    race_deadline, game.race.frame_clock, sample - LINK_RACE_CHECKPOINT, game.motion_step.count,
                    1100 + i, j, s->pos.vx, s->pos.vy, s->pos.vz, s->vel.vx, s->vel.vy, s->vel.vz,
                    gradient > 0 ? lround(value / sqrt(gradient)) : 0L);
        }
        if (pad->respawn_timer < 0 || (game.motion_step.count > 1 && (game.race.pad_phases[i] & SHIP_PICKUP_PAD_HELD)))
            fprintf(race_trace, "%" PRIu64 ",%" PRIu64 ",%d,%u,%u,%d,15,%d,%d,%d,0,0,0,%d,0,0,0,%u,0,0\n", ticks,
                    race_deadline, game.race.frame_clock, sample - LINK_RACE_CHECKPOINT, game.motion_step.count,
                    1100 + i, in->pos[0], in->pos[1], in->pos[2], pad->respawn_timer, mask);
    }
    for (uint32_t i = 0; i < race_racer_count && i < 15; ++i) {
        const Ship *s = &race_ships[i];
        if (s->handler != ship_track_return) continue;
        const Racer *racer = &race_racers[i];
        fprintf(race_trace, "%" PRIu64 ",%" PRIu64 ",%d,%u,%u,%u,0,%d,%d,%d,%d,%d,%d,%d,0,%d,0,%u,0,0\n", ticks,
                race_deadline, game.race.frame_clock, sample - LINK_RACE_CHECKPOINT, game.motion_step.count,
                1200 + i, racer->target[0], racer->target[1], racer->target[2],
                racer->droid.pos.vx, racer->droid.pos.vy, racer->droid.pos.vz, s->rate[0], s->thrust_scalar,
                (unsigned)racer->droid.state);
    }
    for (uint32_t i = 0; i < race_racer_count && i < 15; ++i) {
        const Ship *s = &race_ships[i];
        if (s->handler != ship_start_control) continue;
        fprintf(race_trace, "%" PRIu64 ",%" PRIu64 ",%d,%u,%u,%u,0,%d,%d,%d,0,0,0,%d,%d,0,0,%u,0,0\n", ticks,
                race_deadline, game.race.frame_clock, sample - LINK_RACE_CHECKPOINT, game.motion_step.count,
                1300 + i, s->timer, s->thrust_scalar, s->pos.vy, s->angle[1], s->left_airbrake,
                (unsigned)race_racers[i].flags_0c);
    }
    for (uint32_t i = 0; i < race_racer_count && i < 15; ++i) {
        const Ship *s = &race_ships[i];
        if (s->handler != ship_ai_control) continue;
        fprintf(race_trace, "%" PRIu64 ",%" PRIu64 ",%d,%u,%u,%u,0,%d,%u,%u,%d,%d,%d,0,0,0,%u,0,0,1\n", ticks,
                race_deadline, game.race.frame_clock, sample - LINK_RACE_CHECKPOINT, game.motion_step.count,
                1400 + i, game.race.wander[i], (unsigned)(s->flags >> 13 & 1), (unsigned)s->pickup, s->boost,
                s->rate[0], s->rate[1], (unsigned)s->speed);
    }
    for (uint32_t i = 0; i < race_racer_count && i < 15; ++i) {
        const ShipTrailHistory *history = &game.race.scene_trail_samples[i];
        if (!history->count) continue;
        const ShipTrailSample *at = &history->samples[history->head];
        fprintf(race_trace, "%" PRIu64 ",%" PRIu64 ",%d,%u,%u,%u,0,%d,%d,%d,0,0,0,%u,%u,0,0,0,0,0\n", ticks,
                race_deadline, game.race.frame_clock, sample - LINK_RACE_CHECKPOINT, game.motion_step.count,
                1500 + i, at->center[0], at->center[1], at->center[2], at->time, (unsigned)history->count);
    }
    memset(game.race.contact_pushed, 0, sizeof game.race.contact_pushed);
    fflush(race_trace);
}

static void race_publish(unsigned sample)
{
    race_tick_busy = false;
    if (race_trace) race_trace_sample(sample); /* dev: */
    race_sample = sample;
    ship_cpu_yield();
    game_stack_yield();
}

/* A replayed detached race runs each update at its recorded rate. */
static unsigned race_steps_wanted(void)
{
    const unsigned replay_steps = ship_game_race_replay_steps(&game);
    return replay_steps ? replay_steps : race_steps_requested;
}

static void race_wait_tick(void)
{
    if (fixed_race_enabled() && race_steps == race_steps_wanted() && race_deadline)
        race_wait_deadline();
    /* Waiting can cross an SDK field and take a new host request. Latch
     * the next tick's multiplier only after that yield. */
    if (!fixed_race_enabled()) {
        race_deadline = 0;
        race_tick_busy = false;
        race_motion_serial = 0;
        race_steps = 0;
        game.motion_step = (ShipMotionStep){0};
        game.presentation_steps = 0;
        game.immediate_race_input = false;
        game.frame.fixed_race = false;
        return;
    }
    const unsigned replay_steps = ship_game_race_replay_steps(&game);
    const unsigned wanted = replay_steps ? replay_steps : race_steps_requested;
    if (!race_deadline || race_steps != wanted) {
        race_deadline = ship_psyz_clock()->ticks;
        race_remainder = 0;
    }
    race_steps = wanted;
    const bool live = game.race.playback_mode == 1;
    game.motion_step = (ShipMotionStep){live || replay_steps ? race_steps : 0, 0};
    game.presentation_steps = race_steps;
    race_advance_deadline();
    game.immediate_race_input = live && immediate_race_input;
    race_tick_busy = true;
    game.frame.defer_race_flip = race_steps == 1 && !game.immediate_race_input;
    game.frame.fixed_race = true;
}

static void live_race_projection(void)
{
    const LinkSettings *settings = &game.port_settings.values;
    if (!link_video_v3(settings->input_devices)) return;
    const int32_t cls = ship_race_projection_class(settings, race_split_screen, false);
    const int32_t old = racer_class_index;
    if (cls == old) return;
    racer_class_index = cls;
    game.racers.parameters = (ShipRacerClass){
        racer_class_projection_width[cls], racer_class_projection_scale_x[cls], racer_class_camera_left[cls],
        racer_class_camera_right[cls], racer_class_projection_height[cls], racer_class_projection_scale_y[cls],
    };
    /* Paused cameras don't run their update before drawing. Keep their
     * current trackside offset relative to the new lens. */
    const int32_t left = racer_class_camera_left[cls] - racer_class_camera_left[old];
    const int32_t right = racer_class_camera_right[cls] - racer_class_camera_right[old];
    for (unsigned i = 0; i < race_racer_count; ++i) {
        if (!race_racers[i].local_view_slot) continue;
        race_racers[i].camera_left += left;
        race_racers[i].camera_right += right;
    }
}

/* `park`: the line park comes after the first update's sample (`begun`).
 * `late`: a recorded `late` start, where retail's first update (80123250 runs
 * 5 ticks after its start, 8012324c) crossed the line's field before its
 * work; that field passes after the update's sample. A recorded `second
 * late`: retail's first update ran into the field its second should have
 * started in, so a field passes before the second's work, after its sample
 * or (`sample`) before it; VSync keeps the third on its field. */
/* True when an auto-recorded attempt needs a fresh load of the same race. */
static bool race_main(bool park, bool late)
{
    bool finished = false;
    bool reload = false;
    for (uint32_t update = 0;; ++update) {
        const uint32_t second = update == 1 ? race_second : LINK_SECOND_NONE;
        if (second == LINK_SECOND_SAMPLE) ship_psyz_advance_to(ship_psyz_clock()->next_field);
        if (semantic_enabled) semantic_native_sample(&game, SEM_AT_UPDATE);
        /* Latch presentation for the entire update, even across a VBlank. */
        game.race_menu.director = (race_view & LINK_RACE_DIRECTOR) != 0;
        game.race.retail_director = semantic_enabled && game.race_menu.director;
        game.race_menu.hide_hud = (race_view & LINK_RACE_HIDE_HUD) != 0;
        if (second == LINK_SECOND_CLOCK) ship_psyz_advance_to(ship_psyz_clock()->next_field);
        if ((dev_bits & DEV_AUTOPILOT || DEV_PICKUP(dev_bits)) && !fixed_race_enabled()) dev_autopilot(); /* dev: */
        if (dev_bits & DEV_RESCUE && !fixed_race_enabled()) dev_rescue(); /* dev: */
        if (park) {
            park = false;
            line_park();
            phase = PHASE_RACE;
        }
        if (late) {
            late = false;
            ship_psyz_advance_to(ship_psyz_clock()->next_field);
        }
        race_wait_tick();
        if (race_browser_stop) {
            game.frame.fixed_race = false;
            ship_game_race_exit(&game, false);
            break;
        }
        live_race_projection();
        if ((dev_bits & DEV_AUTOPILOT || DEV_PICKUP(dev_bits)) && game.frame.fixed_race) dev_autopilot(); /* dev: */
        if (dev_bits & DEV_RESCUE && game.frame.fixed_race) dev_rescue(); /* dev: */
        const ShipCpuPhase before_physics = ship_cpu_enter(SHIP_CPU_PHYSICS);
        if (!ship_game_race_frame_input(&game)) {
            ship_cpu_enter(before_physics);
            break;
        }
        const bool substep_actions = ship_game_race_substep_actions(&game);
        const bool running = !race_countdown_state.halt || race_countdown_state.run_on;
        ship_game_race_frame_ships(&game);
        ship_game_race_frame_progress(&game);
        ship_game_race_frame_finish(&game);
        if (!finished && !game.frontend_result && game.race.playback_mode == 1 &&
            race_countdown_state.started == 2) {
            bool any = false, active = false;
            for (unsigned i = 0; i < game.racers.count; ++i) {
                if (!ship_racer_type_zero(race_racers, i)) continue;
                const uint8_t status = race_racers[i].destroyed;
                active |= status == 0;
                any |= status == 1 || status == 2 || status == 5;
            }
            if (!active) {
                finished = true;
                race_finishes += any;
            }
        }
        ship_game_race_frame_post(&game);
        ship_game_race_frame_effects(&game);
        ship_game_race_frame_world(&game);
        ship_cpu_enter(before_physics);
        const ShipCpuPhase before_draw = ship_cpu_enter(SHIP_CPU_GRAPHICS);
        if (!ship_game_race_frame_presentation(&game)) {
            ship_cpu_enter(before_draw);
            break;
        }
        /* Mark the picture, not the current halt value observed a field
         * later. A pause action can change halt while building its menu. */
        game.frame.pause_menu = race_countdown_state.halt == 1 && race_countdown_state.run_on == 0 &&
                                race_countdown_state.countdown_phase == 0;
        game.frame.fast_menu = game.frame.pause_menu &&
                               (game.port_settings.values.flags & LINK_SETTINGS_FAST_MENU);
        bool drawn = false;
        game.race.director = game.race_menu.director && !game.race.retail_director;
        if (game.race.director) ship_game_watch_draw(&game, true);
        for (int32_t i = 0; i < race_racer_count; ++i) {
            if (race_racers[i].local_view_slot == 0) continue;
            ship_game_race_view_begin(&game);
            ship_game_race_view_prepare(&game, i);
            Ship *viewed = &race_ships[race_racers[i].ship_index];
            const uint32_t cockpit = viewed->flags & 0x10004u;
            if (game.race.retail_director) viewed->flags &= ~0x10004u;
            /* A retained Legacy picture needs the previous pages for glow
             * sampling. Replaying its commands later cannot recover a missing
             * flare. Classic without a Legacy consumer samples its own pages. */
            const bool glow_view = game.race.playback_mode == 2 || game.race_menu.director ||
                                   (race_active_racer->destroyed && !race_split_screen);
            game.frame.skip_scene_draw = skip_scene_draw &&
                (!glow_view || (ship_scene_classic && !game.frame.retain_picture));
            ship_scene_classic_live = ship_scene_classic && !game.frame.classic_pal &&
                                      game.race.effects_update.step.count > 1;
            ship_game_render_world(&game.game_renderer, race_racers[i].camera);
            if (!game.race_menu.hide_hud) ship_game_race_view_hud(&game, i);
            ship_game_race_view_ships(&game, i);
            ship_game_race_view_shadows(&game);
            ship_game_race_view_trails_update(&game, i, !drawn);
            ship_game_race_view_controller(&game, i);
            ship_bird_project(&game.race.birds, race_split_screen, game.race.active_camera->object,
                               &game.hud_packets, &game.game_renderer, &game.race.model_queue);
            ship_output_render(&game.race.outputs, &game.race.effects, game.race.active_camera,
                               race_active_racer, game.game_renderer.frame);
            ship_game_race_view_droid(&game);
            ship_game_race_view_notifies(&game);
            ship_game_race_view_effects(&game);
            ship_game_race_view_trails_draw(&game);
            ship_game_race_view_tail(&game, i);
            if (game.race.retail_director) viewed->flags |= cockpit;
            ship_game_race_view_flush(&game);
            ship_scene_classic_live = false;
            /* Retail's frame work before its first draw (800eea44) usually
             * spans a PAL field: E's poll callback lands between 8010d808 and
             * that draw on all but 22/208/115/141 updates of race1/race2/
             * race3/minimar. G always takes it, except in the second update
             * of a recorded `early` race or restart: there E drew the first
             * update's picture and ran the second update within one field,
             * so the next VSync flips that picture, with the fields loading
             * left, and the third update starts a field early. With `early
             * next` E's second update still took the field, but its picture
             * was done before the field ended, so the third starts as early.
             * G's GPU work otherwise completes at the next field, after its
             * VSync. Sound commits after it. */
            if (!drawn && !game.frame.fast_menu && !game.frame.fixed_race) {
                const uint32_t flags = game.port_settings.values.flags;
                const bool live_original = (flags & LINK_SETTINGS_GAME_MENU) &&
                    (!(flags & LINK_SETTINGS_PRESENTATION) || (flags & LINK_SETTINGS_PRESENTATION_ORIGINAL));
                const uint32_t early = update == 1 ? race_early : LINK_EARLY_NONE;
                if (early != LINK_EARLY_NONE) ship_psyz_gpu_finish_in_field();
                if (early != LINK_EARLY_SAME) {
                    ship_psyz_advance_to(ship_psyz_clock()->next_field);
                    /* In live Original presentation, retire this draw before the next
                     * VBlank checks the flip barrier. If DMA goes second,
                     * a two-field flip can slip to three on every frame. */
                    if (live_original) ship_psyz_gpu_finish_in_field();
                }
            }
            drawn = true;
            ship_game_race_view_submit(&game, i);
        }
        if (game.race.director) ship_game_watch_draw(&game, false);
        const bool restart = ship_game_race_frame_end(&game);
        ship_cpu_enter(before_draw);
        game.frame.pause_menu = false;
        game.frame.fast_menu = false;
        if (game.frame.fixed_race) {
            if (restart || !fixed_race_enabled()) race_deadline = 0;
            race_motion_serial = 0;
            const unsigned steps = race_steps;
            /* Every substep publishes, moving or not: R carries what the PAL
             * update captured from the previous scene to this one by phase. */
            if (race_deadline && (steps > 1 || (game.motion_players | game.motion_ai | game.motion_weapons))) {
                const ShipCpuPhase before_motion = ship_cpu_enter(SHIP_CPU_SCENE);
                ship_game_race_motion(&game, &race_motion, &race_anchor, 0, steps);
                ship_cpu_enter(before_motion);
                race_motion_serial = game.frame.shown_scene;
            }
            race_publish(LINK_RACE_CHECKPOINT);
            for (unsigned substep = 1; substep < steps && race_deadline; ++substep) {
                race_wait_deadline();
                race_advance_deadline();
                if (race_countdown_state.countdown_phase) continue;
                if (substep_actions && (!running || race_countdown_state.halt == 1)) continue;
                const bool effects = game.motion_step.count > 1 &&
                    (game.race.replay.capture || game.race.trackside_cameras ||
                     (game.motion_players | game.motion_ai | game.motion_weapons));
                if (effects) {
                    const ShipCpuPhase before_step = ship_cpu_enter(SHIP_CPU_PHYSICS);
                    ship_game_race_substep(&game, substep);
                    ship_cpu_enter(before_step);
                    ship_game_race_step_trails(&game, substep);
                } else if (game.race.trackside_cameras) {
                    const ShipCpuPhase before_step = ship_cpu_enter(SHIP_CPU_PHYSICS);
                    ship_game_race_substep(&game, substep);
                    ship_cpu_enter(before_step);
                }
                const ShipCpuPhase before_motion = ship_cpu_enter(SHIP_CPU_SCENE);
                ship_game_race_motion(&game, &race_motion, &race_anchor, substep, steps);
                ship_cpu_enter(before_motion);
                if (effects && !game.frame.classic_pal) ship_game_race_step_effects(&game, &race_motion);
                race_publish(LINK_RACE_CHECKPOINT + substep);
            }
        } else if (race_trace) {
            race_trace_sample(LINK_RACE_CHECKPOINT); /* dev: */
        }
        if (restart) {
            game.frame.fixed_race = false;
            if (capture_race && race_to_record.mode && game.race.playback_mode == 1) {
                reload = true;
                break;
            }
            ship_game_race_restart(&game, game.race.playback_mode == 2 ? 2 : 0);
            finished = false;
            race_early = race_early_restart_next;
            race_second = race_second_restart_next;
            update = UINT32_MAX; /* the next is the restarted race's first */
            /* Retail's restart setup (80123060) is CPU work over several
             * fields, under which VBlank flips everything queued: its race
             * begins on an idle frame queue, as from the line. G runs fields
             * until its queue is idle, then holds at its line until E's
             * restart turn. */
            phase = PHASE_ELSEWHERE;
            while (game.frame.busy) ship_psyz_advance_to(ship_psyz_clock()->next_field);
            phase = PHASE_LINE;
            line_park();
            phase = PHASE_RACE;
            ++race_restarts;
            if (semantic_enabled) semantic_native_sample(&game, SEM_AT_START);
        }
    }
    race_deadline = 0;
    race_tick_busy = false;
    race_motion_serial = 0;
    game.frame.fixed_race = false;
    return reload;
}

static void watch_begin(void)
{
    watch_live.profile = player_profile;
    watch_live.code = frontend_code_state;
    watch_live.cheats = race_cheat_flags;
    watch_live.entry = game.entry;
    watch_live.controls = game.controls;
    watch_live.challenge = game.challenge;
    watch_live.notes = game.frontend.notes;
    watch_live.event_flags = event_script_flags;
    watch_live.result_pending = game.frontend.result_pending;
    watch_live.special_reward = game.frontend.special_reward;
    memcpy(watch_live.scores, game.challenge_scores, sizeof game.challenge_scores);
    memcpy(watch_live.tallies, game.challenge_tallies, sizeof game.challenge_tallies);
    memcpy(watch_live.league, game.league, sizeof game.league);
    memcpy(watch_live.rewards, ship_executable_at(&game.executable, 0x80175eec, 2), 2);
    race_cheat_flags = (RaceFlags){0};
    ship_settings_original_apply(&game, &race_to_play.original);
    game.race_menu.watching = true;
}

static void watch_end(void)
{
    player_profile = watch_live.profile;
    frontend_code_state = watch_live.code;
    race_cheat_flags = watch_live.cheats;
    game.entry = watch_live.entry;
    game.controls = watch_live.controls;
    game.challenge = watch_live.challenge;
    game.frontend.notes = watch_live.notes;
    event_script_flags = watch_live.event_flags;
    game.frontend.result_pending = watch_live.result_pending;
    game.frontend.special_reward = watch_live.special_reward;
    memcpy(game.challenge_scores, watch_live.scores, sizeof game.challenge_scores);
    memcpy(game.challenge_tallies, watch_live.tallies, sizeof game.challenge_tallies);
    memcpy(game.league, watch_live.league, sizeof game.league);
    memcpy(ship_executable_at(&game.executable, 0x80175eec, 2), watch_live.rewards, 2);
    game.race_menu.watching = false;
    race_browser_stop = false;
}

static void race_demo_select(void)
{
    ship_race_demo_select(&game, &race_to_play);
    if (race_ghost) {
        game.frontend.trial = *race_ghost;
        free(race_ghost);
        race_ghost = NULL;
    }
}

static void game_main(void)
{
    bool enter = race_to_play.mode != 0;
    ship_game_boot(&game, boot_music_seed);
    if (!enter) {
        ship_game_movie(&game, 2);
        ship_game_movie(&game, 0);
        ship_game_movie(&game, 1);
    }
    ship_game_startup(&game);
    for (;;) {
        ship_game_frontend_open(&game);
        ship_game_frontend_begin(&game);
        ship_game_frontend_assets(&game);
        ship_game_frontend_finish(&game);
        if (enter) race_demo_select();
        else {
            if (game.frontend.recordings.open) {
                game.frontend.screen = 3;
                ShipFrontendMenuPage *root = &game.frontend.pages[3];
                root->selected = (int16_t)ship_asset_u16(root->title + 0x42) - 3;
            }
            phase = PHASE_MENU;
        }
        while (!enter && !game.frontend.quit) {
            if (race_browser_enter) {
                race_browser_enter = false;
                enter = true;
                watch_begin();
                race_demo_select();
                break;
            }
            const bool fast = game.port_settings.values.flags & LINK_SETTINGS_FAST_MENU;
            if (fast) {
                ship_game_frontend_poll(&game);
                ship_game_frontend_prepare_input(&game);
                ship_game_frontend_input(&game);
                if (game.frontend.quit) break;
                if (!game.frontend.skip_present) {
                    const ShipCpuPhase before_draw = ship_cpu_enter(SHIP_CPU_GRAPHICS);
                    ship_game_frontend_draw(&game);
                    ship_cpu_enter(before_draw);
                    /* A reset may have left the old readiness latch set.
                     * This turn must wait for its own submitted picture. */
                    game.frame.enabled = 0;
                    game.frame.fast_menu = true;
                }
            } else {
                ship_game_frontend_poll(&game);
                const ShipCpuPhase before_draw = ship_cpu_enter(SHIP_CPU_GRAPHICS);
                ship_game_frontend_draw(&game);
                ship_cpu_enter(before_draw);
                ship_game_frontend_input(&game);
                if (game.frontend.quit == SHIP_FRONTEND_EXIT) break;
            }
            const ShipCpuPhase before_present = ship_cpu_enter(SHIP_CPU_GRAPHICS);
            ship_game_frontend_present(&game);
            ship_cpu_enter(before_present);
            game.frame.fast_menu = false;
        }
        while (game.frontend.quit == SHIP_FRONTEND_EXIT) VSync(0);
        phase = PHASE_ELSEWHERE;
        ship_game_frontend_end(&game);
        ship_game_race_session(&game);
        bool restart = false;
        for (;;) {
            const LinkSettings *settings = &game.port_settings.values;
            if (link_video_v3(settings->input_devices))
                racer_class_index = ship_race_projection_class(settings, race_split_screen, false);
            if (semantic_enabled) semantic_native_sample(&game, SEM_AT_SESSION_ENTER);
            if (enter) ship_race_demo_progress(&game, &race_to_play);
            if (!restart && !enter) ship_race_demo_capture(&game, &race_to_record);
            if (game.race_menu.watching) race_to_record = (LinkRaceSetup){0};
            ship_game_race_resources(&game);
            ship_game_race_build(&game);
            ship_game_race_trails(&game);
            ship_circuit_fix_visibility(&game.race.circuit);
            ship_circuit_clear_marks(&game.race.circuit.circuit);
            ship_game_race_begin(&game);
            ship_game_race_scene(&game);
            ship_game_race_setup(&game);
            ship_race_demo_seeds(&game, &race_to_record, enter ? &race_to_play : NULL);
            const bool independent = enter || (capture_race && race_to_record.mode);
            if (independent) ship_race_demo_reset_pulses(&game);
            ship_game_race_restart(&game, game.frontend_result);
            /* Retail enters with whatever page its loading-screen flips left; G's
             * loading presents a different number of frames. A recorded start
             * carries that parity; every later flip is G's own. */
            if (race_start.instructions_lo || race_start.instructions_hi)
                game.presentation.page = (uint16_t)(race_start.word[LINK_START_PAGE] >> 16 & 1);
            if (enter) {
                game.presentation.page = (uint16_t)race_to_play.page;
                race_line_rephase = true;
            }
            enter = false;
            if (!restart) ++race_starts;
            race_early = race_early_next;
            race_second = race_second_next;
            const bool late = race_late_next, begun = race_begun_next;
            /* Retail spends fields between restart and start; G holds at its
             * line so the host can run its start and first update in E's line
             * turn. A recorded `begun` start: retail's start (8012324c) and the
             * top of its first update ran the field before its line, and the
             * work up to that update's clock crossed the blank. The host then
             * releases G in E's start turn, and G holds again after sampling
             * them, until the line. */
            phase = PHASE_LINE;
            race_line_ready = race_to_record.mode != 0;
            line_park();
            if (semantic_enabled) semantic_native_sample(&game, SEM_AT_START);
            if (!begun) phase = PHASE_RACE;
            restart = race_main(begun, late);
            if (semantic_enabled) semantic_native_sample(&game, SEM_AT_SESSION_EXIT);
            phase = PHASE_ELSEWHERE;
            if (restart) {
                /* The usual in-place restart keeps old trails, weather and
                 * scripted objects. Reload for an independent attempt instead. */
                ship_race_demo_line(&game, &race_to_record);
                ship_game_race_exit(&game, false);
            }
            ship_game_race_unload(&game);
            if (game.race_menu.watching) {
                watch_end();
                break;
            }
            if (restart) {
                ++race_restarts;
                ship_race_demo_select(&game, &race_to_record);
                ship_race_demo_progress(&game, &race_to_record);
            } else if (!ship_game_race_next(&game)) {
                break;
            }
        }
        race_link_mode = 2;
        race_phase = 99;
    }
}

typedef struct {
    uint32_t serial, video;
    bool pause, deferred;
} SceneStream;

typedef struct {
    SceneField field;
    const uint8_t *records, *step;
    size_t bytes, step_bytes;
    bool motion, skipped_draw;
} SceneReply;

static void scene_reply(SceneStream *stream, SceneReply *reply, LinkFrame *frame, uint32_t flags, bool motion)
{
    /* Reduced input lag still controls sampling. Classic PAL follows the
     * display flip, not queued draws or the detached player's live pose. */
    if (game.frame.classic_pal) {
        flags &= ~(LINK_SCENE_EARLY_RACE | LINK_SCENE_EARLY_PAUSE);
        motion = false;
    }
    /* The scene on display is the one the frame queue last flipped to,
     * unless something put another display since. */
    const ShipFrame *queue = &game.frame;
    const uint32_t shown = ship_psyz_display_puts() == queue->shown_puts ? queue->shown_scene : 0;
    if (flags & LINK_SCENE_DEFER) {
        const char *error = ship_scene_defer(shown);
        if (error) {
            frame->ok = 0;
            snprintf(frame->detail, sizeof frame->detail, "%s", error);
        }
        stream->deferred = true;
        return;
    }
    if (stream->deferred) {
        /* Don't interpolate across a gap in scene publication. */
        ship_scene_reset();
        *stream = (SceneStream){0};
    }
    if (motion && shown && shown == race_motion_serial && race_motion.phase) {
        const ShipCpuPhase before = ship_cpu_enter(SHIP_CPU_SCENE);
        unsigned view = 0;
        for (int i = 0; i < race_racer_count && view < SCENE_RACE_PLAYERS; ++i) {
            const Racer *racer = &race_racers[i];
            if (!racer->local_view_slot) continue;
            const SceneRacePlayer *player = &race_motion.player[view++];
            if (!player->view) continue;
            const unsigned port = i != race_primary_racer_index;
            const ViewCamera *camera = game.race.director ? &game.race.watch[port].camera : racer->camera;
            ship_game_sample_world(&game.game_renderer, shown, player->view - 1, camera,
                                   !game.race.director && racer->visibility_override, player->camera);
        }
        ship_cpu_enter(before);
    }
    uint32_t ready = 0;
    bool ready_pause = false;
    if ((flags & (LINK_SCENE_EARLY_RACE | LINK_SCENE_EARLY_PAUSE)) &&
        frame->phase == PHASE_RACE && shown && !frame->loading) {
        for (int i = (queue->tail + 1) & 7; i != queue->head; i = (i + 1) & 7) {
            /* A draw may still need its DMA completion, but the R
             * scene is finished. An upload can change its textures. */
            if (queue->commands[i].kind == -2) break;
            if (queue->commands[i].kind != -1) continue;
            const bool pause = queue->queued_pause[i];
            if (!queue->queued_loading[i] &&
                ((flags & LINK_SCENE_EARLY_RACE) || (pause && (flags & LINK_SCENE_EARLY_PAUSE)))) {
                ready = queue->queued_scene[i];
                ready_pause = pause;
            }
            break;
        }
    }
    if (!ship_scene_take(shown, ready, &reply->field, &reply->records, &reply->bytes,
                         &reply->skipped_draw, frame->detail, sizeof frame->detail)) {
        frame->ok = 0;
        return;
    }
    frame->scene_bytes = (uint32_t)(sizeof reply->field + reply->bytes);
    const uint32_t serial = reply->field.serial;
    if (!serial) stream->pause = false;
    else if (serial == shown) stream->pause = queue->shown_pause;
    else if (serial == ready) stream->pause = ready_pause;
    else if (serial != stream->serial) stream->pause = false;
    stream->serial = serial;
    frame->pause_picture = stream->pause;
    if (motion && serial && !stream->pause && serial == race_motion_serial) {
        /* PAL 2X-8X: the effects of this substep travel with the motion. */
        reply->step = ship_scene_step_block(race_motion.phase, &reply->step_bytes);
        if (frame->scene_bytes + reply->step_bytes + sizeof race_motion > LINK_MAX_SCENE) {
            frame->ok = 0;
            snprintf(frame->detail, sizeof frame->detail, "a scene and its substep effects over %u bytes", LINK_MAX_SCENE);
        } else {
            reply->motion = true;
            frame->scene_bytes += reply->step_bytes + sizeof race_motion;
            return;
        }
        reply->step_bytes = 0;
    }
}

static const uint8_t *scene_video(SceneStream *stream, const SceneReply *reply, LinkFrame *frame)
{
    const uint8_t *video = NULL;
    if (frame->rgb24 && frame->scene_bytes && !reply->field.serial) {
        uint32_t stamp, pitch;
        video = ship_video_display(&stamp, &pitch, (int)frame->width, (int)frame->height);
        if (video) {
            frame->video = stamp == stream->video ? LINK_VIDEO_HELD : LINK_VIDEO_NEW;
            if (frame->video == LINK_VIDEO_NEW) frame->video_pitch = pitch;
            stream->video = stamp;
        }
    }
    if (!video) stream->video = 0;
    return video;
}

static bool transfer_scene(const SceneReply *reply, const LinkFrame *frame, const uint8_t *video)
{
    return (!frame->scene_bytes || transfer((void *)&reply->field, sizeof reply->field, true)) &&
           transfer((void *)reply->records, reply->bytes, true) &&
           transfer((void *)reply->step, reply->step_bytes, true) &&
           (!reply->motion || transfer(&race_motion, sizeof race_motion, true)) &&
           transfer((void *)video, (size_t)frame->video_pitch * frame->height, true);
}

int machine_g_main(int argc, char **argv, const MachineLink *link)
{
    if (argc != 6 || strcmp(argv[3], "g") ||
        (strcmp(argv[4], "none") && strcmp(argv[4], "semantic")) ||
        (strcmp(argv[5], "on") && strcmp(argv[5], "off"))) {
        fprintf(stderr, "usage: ship3out-machine-g ASSETS DITHER g none|semantic MUSIC (started by ship3out)\n");
        return 2;
    }
    log_name("g");
    thread_link = link;
#ifdef SHIP_PROCESSES
    if (!link) dev_host = getppid(); /* dev: */
#endif
    semantic_enabled = strcmp(argv[4], "semantic") == 0;
    spu_write_reg_hook = capture_spu_reg;
    spu_write_ram_hook = capture_spu_ram;
    log_install();
#ifndef __EMSCRIPTEN__
    const char *image_path = getenv("SHIP3OUT_GAME_IMAGE");
    if (image_path && *image_path) {
        ShipDisc disc = {0};
        DiscImport job = {0};
        if (!disc_image_open(&job, image_path, &disc)) {
            fprintf(stderr, "[G] cannot open %s: %s\n", image_path, job.error);
            return 1;
        }
        if (!ship_game_open_source(&game, argv[1], &disc)) return 1;
    } else
#endif
    if (!ship_game_open(&game, argv[1])) return 1;
    uint8_t *spu_state = semantic_enabled ? malloc(spu_state_size()) : NULL;
    if (semantic_enabled && !spu_state) { fprintf(stderr, "[G] out of memory\n"); return 1; }
    bool cd_muted = strcmp(argv[5], "off") == 0;
    ColourMode colour = (ColourMode)atoi(argv[2]);
    spu_set_cd_muted(cd_muted);
    gpu_set_colour(colour);
    const char *pads = getenv("SHIP3OUT_PADS");
    if (pads && strcmp(pads, "1") && strcmp(pads, "2")) {
        fprintf(stderr, "[G] SHIP3OUT_PADS must be 1 or 2, not \"%s\"\n", pads);
        abort();
    }
    const bool boot_second_pad = pads && !strcmp(pads, "2");
    ship_psyz_pad_input(0, true, 0, 0, 0, false);
    ship_psyz_pad_input(1, boot_second_pad, 0, 0, 0, false);
    for (unsigned slot = 0; slot < 2; slot++) {
        const char *card = getenv(slot ? "SHIP3OUT_CARD_2" : "SHIP3OUT_CARD");
        if (card && !ship_psyz_card_insert(slot, card)) {
            fprintf(stderr, "[G] cannot insert card at %s\n", card);
            return 1;
        }
    }
    game.frontend.card_auto = getenv("SHIP3OUT_CARD_AUTO") != NULL;
    const char *trace = getenv("SHIP3OUT_TRACE"); /* dev: */
    if (trace) {
        race_trace = fopen(trace, "w");
        if (!race_trace) { fprintf(stderr, "[G] cannot write %s\n", trace); return 1; }
        fputs("ticks,deadline,race_frame,phase,steps,ship,player,x,y,z,vx,vy,vz,yaw,pitch,roll,speed,flags,contact,ai\n",
              race_trace);
    }
    if (!game_stack_start(game_main)) return 1;
    ship_psyz_field_boundary(field_boundary);
    char hello = LINK_GAME_HELLO;
    if (!transfer(&hello, 1, true)) return 1;
    raster_worker_start();

    LinkAsk ask;
    static int16_t spu_pcm[LINK_MAX_AUDIO * 2];
    static int16_t xa_pcm[LINK_MAX_AUDIO * 2];
    uint64_t xa_tick = 0, xa_remainder = 0;
    unsigned xa_serial = 0;
    uint32_t scene_distance = 0;
    SceneStream stream = {0};
    LinkFrame frame = {0};
    uint32_t scene_flags = 0;
    uint32_t music_revision = 0;
    const uint8_t *rgb = NULL;
    size_t rgb_bytes = 0;
    bool skipped_display = false;
    while (transfer(&ask, sizeof ask, false)) {
        if (ask.scene_picture == LINK_PICTURE_CHECKPOINT) {
            /* Check the Legacy scanout, not the possibly newer R scene. */
            if (skipped_display) {
                int origin[2];
                if (!ship_frame_redraw(game.frame.shown_scene, origin)) break;
                skipped_display = false;
            }
            const uint8_t *pixels = gpu_scanout();
            if (!pixels) break;
            uint64_t hash = link_picture_hash(pixels, rgb_bytes);
            if (!transfer(&hash, sizeof hash, true)) break;
            continue;
        }
        if (ask.scene_picture == LINK_PICTURE_FROZEN_RGB) {
            /* The game stack is still suspended at the last reported field.
             * Show the picture R shows; draw it if its draws were skipped. */
            int origin[2];
            if (!rgb) {
                const ShipFrame *queue = &game.frame;
                const uint32_t shown = ship_psyz_display_puts() == queue->shown_puts ? queue->shown_scene : 0;
                if (ship_scene_on && (ship_frame_redraw(stream.serial, origin) || ship_frame_redraw(shown, origin)))
                    rgb = gpu_scanout_at(origin[0], origin[1]);
                else rgb = gpu_scanout();
            }
            if (!rgb || !transfer((void *)rgb, rgb_bytes, true)) break;
            continue;
        }
        if (ask.scene_picture == LINK_PICTURE_FROZEN_SCENE) {
            LinkFrame frozen = {
                .ok = 1, .frame = frame.frame, .phase = frame.phase, .loading = frame.loading,
                .width = frame.width, .height = frame.height, .rgb24 = frame.rgb24,
                .picture = LINK_PICTURE_NONE,
            };
            SceneReply reply = {0};
            if (ship_scene_on)
                scene_reply(&stream, &reply, &frozen, scene_flags & ~LINK_SCENE_DEFER, frame.next_event_ticks != 0);
            const uint8_t *video = scene_video(&stream, &reply, &frozen);
            if (!transfer(&frozen, sizeof frozen, true) || !transfer_scene(&reply, &frozen, video)) break;
            continue;
        }
        ShipRecordingBrowser *browser = &game.frontend.recordings;
        if (ask.race_demo & LINK_RACE_REJECT) browser->notice = "INVALID RECORDING";
        if (ask.race_demo & LINK_RACE_ENTER) {
            if (!transfer(&race_to_play, sizeof race_to_play, false)) break;
            const bool from_browser = (ask.race_demo & LINK_RACE_BROWSER) != 0;
            const unsigned bytes = race_to_play.ghost_bytes;
            bool valid = true;
            if (bytes) {
                if (bytes < LINK_TRIAL_IMAGE_BYTES || bytes > LINK_TRIAL_MAX_BYTES ||
                    (bytes - LINK_TRIAL_IMAGE_BYTES) % LINK_TRIAL_POSE_BYTES) break;
                race_ghost = calloc(1, sizeof *race_ghost);
                if (!race_ghost) break;
                const size_t poses = bytes - LINK_TRIAL_IMAGE_BYTES;
                race_ghost->pose_count = poses / LINK_TRIAL_POSE_BYTES;
                if (!transfer(race_ghost->image, sizeof race_ghost->image, false) ||
                    (poses && (!(race_ghost->poses = malloc(poses)) || !transfer(race_ghost->poses, poses, false)))) break;
                valid = ship_trial_import(race_ghost, (race_to_play.rules & LINK_RACE_DETACHED_GHOST) != 0) &&
                    race_ghost->track == race_to_play.track && race_ghost->speed == race_to_play.speed &&
                    race_ghost->ship == race_to_play.team[0];
            }
            if (!valid) {
                if (!from_browser) {
                    fprintf(stderr, "[G] invalid time trial ghost in race demo\n");
                    break;
                }
                ship_trial_close(race_ghost);
                free(race_ghost);
                race_ghost = NULL;
                browser->notice = "INVALID TIME TRIAL GHOST";
            } else if (from_browser) {
                race_browser_enter = true;
                race_browser_second_pad = (ask.race_demo & LINK_RACE_SECOND_PAD) != 0;
            }
        }
        if ((ask.race_demo & LINK_RACE_STOP) && (game.race_menu.watching || race_browser_enter))
            race_browser_stop = true;
        ship_cpu_begin((ask.scene_flags & LINK_SCENE_PROFILE) != 0);
        gpu_list_profile = ship_cpu_profile.enabled ? profile_raster : NULL;
        scene_flags = ask.scene_flags;
        /* dev: snapshots; a restored machine takes the next ask */
        if (ask.dev & (DEV_SAVE | DEV_LOAD) && DEV_SLOT(ask.dev) >= DEV_SLOTS) abort();
        pid_t snapshot = 0;
        dev_bits = ask.dev;
        /* A fork copies the whole process: only G's own can be a snapshot. */
#ifdef SHIP_PROCESSES
        const bool forks = !thread_link;
#else
        const bool forks = false;
#endif
        if (ask.dev & (DEV_SAVE | DEV_LOAD) && !forks) {
            LinkFrame unsupported = { .detail = "Developer snapshots need G as its own process (--g-process on Linux or macOS)",
                                      .adapter_edit = LINK_ADAPTER_NONE };
            transfer(&unsupported, sizeof unsupported, true);
            break;
        }
#ifdef SHIP_PROCESSES
        if (ask.dev & DEV_SAVE && !dev_save(&snapshot)) {
            ship_scene_reset(); /* the window holds the other timeline's scenes */
            stream.video = 0;
            continue;
        }
#endif
        if (ask.scene_distance != scene_distance) {
            const bool was_on = ship_scene_on;
            scene_distance = ask.scene_distance;
            ship_scene_enable(scene_distance);
            /* A field boundary can fall between two race substeps. Never
             * carry supplemental births into an Original scene. */
            if (!ship_scene_classic_full && !ship_scene_full_world()) game.race.full_effects = NULL;
            if (ship_scene_on != was_on) {
                gpu_texture_hook = ship_scene_on ? ship_scene_texture : NULL;
                if (ship_scene_on) {
                    gpu_observe_vram();
                    /* Capture was off. Clear old trail samples so a strip
                     * can't connect positions from before the gap. */
                    memset(game.race.scene_trails, 0, sizeof game.race.scene_trails);
                    memset(game.race.scene_trail_samples, 0, sizeof game.race.scene_trail_samples);
                }
            }
        }
        skip_scene_draw = ask.scene_picture == LINK_PICTURE_NONE;
        game.frame.skip_scene_ui = skip_scene_draw && !ship_scene_classic;
        game.frame.retain_picture = (ask.scene_flags & LINK_SCENE_RETAIN_PICTURE) != 0;
        game.frame.classic_pal = (ask.scene_flags & LINK_SCENE_CLASSIC_PAL) != 0;
        game.race.director_clearance = (ask.race_demo & LINK_RACE_DIRECTOR_CLEARANCE) != 0;
        race_steps_requested = ask.race_steps;
        if (race_steps_requested > LINK_RACE_MAX_STEPS) abort();
        immediate_race_input = (ask.scene_flags & LINK_SCENE_EARLY_RACE) != 0;
        if (!frame.ok) boot_music_seed = ask.music_seed;
        ShipPortSettings *settings = &game.port_settings;
        settings->values = ask.settings;
        settings->original = ask.original;
        settings->adapters = ask.adapters;
        settings->adapter_edit = LINK_ADAPTER_NONE;
        if (R_VSYNC_REQUIRED) settings->values.flags &= ~LINK_SETTINGS_R_VSYNC_OFF;
        settings->changed = false;
        settings->key_label = ask.key_label;
        settings->key_command = 0;
        settings->update = ask.update;
        settings->input_menu = ask.input_menu;
        settings->music_source_status = (uint8_t)ask.music_sources;
        settings->music_picker = ask.music_picker;
        if (settings->music_source_status && music_revision != ask.music_sources >> 8) {
            music_revision = ask.music_sources >> 8;
            ship_game_music_reload(&game, argv[1]);
        }
        settings->input_command = (LinkInputCommand){0};
        ship_text_put(&game.text, ask.text);
        /* A request may not reach the menu's input handler this field. */
        const bool accepts_tap = phase == PHASE_MENU ||
            (phase == PHASE_RACE && race_countdown_state.halt == 1 && !race_countdown_state.run_on);
        if (!accepts_tap || ask.menu_tap) game.frontend.menu_tap = accepts_tap ? ask.menu_tap : 0;
        if (ask.settings.flags & LINK_SETTINGS_ENABLED) {
            const bool mute = !(ask.settings.flags & LINK_SETTINGS_MUSIC);
            if (mute != cd_muted) spu_set_cd_muted(cd_muted = mute);
            if (ask.settings.dither != (uint32_t)colour)
                gpu_set_colour(colour = (ColourMode)ask.settings.dither);
        } else {
            settings->open = false;
            settings->row = 0;
        }
        if (ask.hold && !at_line) {
            fprintf(stderr, "[G] held while not parked at a line\n");
            abort();
        }
        line_hold = ask.hold != 0;
        /* A recorded LinkStart is never imported into G's clocks or state,
         * except the display page parity at race entry and the recorded
         * `late`/`begun`/`early`/`second` timing of a race's first updates. */
        race_start = ask.start;
        race_early_next = ask.early;
        race_late_next = ask.late != 0;
        race_begun_next = ask.begun != 0;
        race_early_restart_next = ask.early_restart;
        race_second_next = ask.second;
        race_second_restart_next = ask.second_restart;
        const LinkControllers *controllers = &ask.controllers;
        const bool second_pad = game.race_menu.watching || race_browser_enter ? race_browser_second_pad : boot_second_pad;
        if (!second_pad && (ask.pad >> 16 || controllers->axes[1] ||
                            (controllers->airbrakes >> 16) ||
                            (controllers->rumble & 2) || (ask.dev & DEV_UNPLUG(1)))) {
            fprintf(stderr, "[G] port 1 input without a second pad\n");
            abort();
        }
        ship_psyz_pad_input(0, !(ask.dev & DEV_UNPLUG(0)), (uint16_t)ask.pad,
                           controllers->axes[0], (uint16_t)controllers->airbrakes, (controllers->rumble & 1) != 0);
        ship_psyz_pad_input(1, second_pad && !(ask.dev & DEV_UNPLUG(1)), (uint16_t)(ask.pad >> 16),
                           controllers->axes[1], (uint16_t)(controllers->airbrakes >> 16), (controllers->rumble & 2) != 0);
        spu_write_count = spu_uploads = 0;
        spu_writes_lost = false;
        ShipCpuPhase before_audio = ship_cpu_enter(SHIP_CPU_AUDIO);
        if (semantic_enabled && ask.spu_state) spu_state_save(spu_state);
        ship_cpu_enter(before_audio);
        ship_cpu_enter(ship_cpu_profile.game_phase);
        capture_race = (ask.race_demo & LINK_RACE_CAPTURE) != 0;
        game.race_menu.save_status = ask.race_demo & (LINK_RACE_SAVE_READY | LINK_RACE_SAVED | LINK_RACE_SAVE_ERROR);
        if (!game.race_menu.save_status) game.race_menu.save_offered = false;
        race_view = ask.race_demo;
        game.race_menu.blind = (ask.race_demo & LINK_RACE_BLIND) != 0;
        game.race_menu.resume = ask.resume;
        game.race_menu.updates = 0;
        game.physics_steps = 0;
        game.race_menu.resumed = (LinkRaceResume){0};
        game_stack_resume();
        const ShipPsyzClock *clock = ship_psyz_clock();
        /* E's phase reads 80194b90: race exit (8012bffc) setting it to 0x63
         * ends E's race part before the exit's mute and music fade. Menu
         * input waits for G's front end to name a screen. */
        const LinkPhase shown = phase == PHASE_RACE && race_phase == 99 ? PHASE_MENU : phase;
        uint32_t until = 0;
        if (race_tick_busy) {
            /* SDK work in this tick crossed VBlank. Finish the tick before
             * waiting for the next field or simulation deadline. */
            until = 1;
        } else if (race_deadline || race_sample) {
            uint64_t next = clock->next_field;
            if (race_deadline && race_deadline < next) next = race_deadline;
            /* Resume immediately if SDK work crossed the deadline. Zero
             * is reserved for legacy field-only pacing. */
            until = next > clock->ticks ? (uint32_t)(next - clock->ticks) : 1;
        }
        before_audio = ship_cpu_enter(SHIP_CPU_AUDIO);
        const uint32_t spu_frames = (uint32_t)spu_take(spu_pcm, LINK_MAX_AUDIO);
        ship_cpu_enter(before_audio);
        frame = (LinkFrame){
            .ok = 1, .frame = (uint32_t)clock->fields,
            .phase = shown,
            .screen = phase == PHASE_MENU ? browser->open ? LINK_SCREEN_RECORDINGS : (uint32_t)game.frontend.screen
                                         : UINT32_MAX,
            .race_clock = (uint32_t)game.race.timing.ticks,
            .instructions_lo = (uint32_t)clock->ticks,
            .instructions_hi = (uint32_t)(clock->ticks >> 32),
            .spu_frames = spu_frames,
            .spu_writes = spu_write_count, .spu_uploads = spu_uploads,
            .spu_state_bytes = semantic_enabled && ask.spu_state ? (uint32_t)spu_state_size() : 0,
            .race_tick = race_sample, .next_event_ticks = until,
            .physics_steps = game.physics_steps,
            .display_serial = ship_psyz_display_puts(),
            .starts = race_starts, .restarts = race_restarts, .halt = race_countdown_state.halt,
            /* The scanout can still show the menu after halt clears. R's
             * scene reply replaces this with its own (possibly earlier) flip. */
            .pause_picture = ship_psyz_display_puts() == game.frame.shown_puts && game.frame.shown_pause,
            .finishes = race_finishes,
            .loading = game.frame.shown_loading,
            .game_flags = game.frontend.quit == SHIP_FRONTEND_EXIT ? LINK_GAME_EXIT : 0,
            .settings = settings->changed ? settings->values : (LinkSettings){0},
            .adapter_edit = settings->adapter_edit,
            .input_command = settings->input_command,
            .pid = (uint32_t)getpid(), .snapshot = (uint32_t)snapshot, /* dev: */
            .resumed = game.race_menu.resumed,
        };
        if (phase == PHASE_MENU && browser->open && !race_browser_enter) {
            frame.game_flags |= LINK_GAME_RECORDING_BROWSER;
            if (browser->request) frame.game_flags |= LINK_GAME_PLAY_RECORDING;
        }
        if (game.race_menu.watching) frame.game_flags |= LINK_GAME_WATCHING_RECORDING;
        if (game.race_menu.save_requested) {
            frame.game_flags |= LINK_GAME_SAVE_RECORDING;
            game.race_menu.save_requested = false;
        }
        if (race_line_ready) {
            race_line_ready = false;
            if (capture_race) {
                ship_race_demo_line(&game, &race_to_record);
                race_to_record.pal_phase = ship_psyz_field_phase();
                frame.race_setup = 1;
            }
        }
        /* `kept` is set at startup; only changes after it are the player's. */
        if ((ask.original.present & LINK_ORIGINAL_KEEP) && settings->kept.present) {
            LinkOriginal now;
            ship_settings_original_read(&game, &now);
            if (memcmp(&now, &settings->kept, sizeof now)) settings->kept = frame.original = now;
        }
        if (!game.race_menu.watching && !ship_game_autosave(&game))
            log_printf(stderr, LOG_WARNING, "[G] cannot save the game on the card\n");
        const ShipFrontendRuntime *front = &game.frontend;
        const bool paused = phase == PHASE_RACE && frame.halt == 1 && !race_countdown_state.run_on;
        if (second_pad &&
            ((phase == PHASE_MENU && ship_frontend_return(2, front->screen, front->pages[13].selected,
                                                          front->pages[12].selected)) ||
             (paused && race_split_screen && (int8_t)race_countdown_state.pause_owner == race_secondary_racer_index)))
            frame.game_flags |= LINK_GAME_MENU_PAD_2;
        if (phase == PHASE_RACE && !paused &&
            ship_racers_disabled(race_racers, game.race.wrecks, race_racer_count))
            frame.game_flags |= LINK_GAME_RESULTS_MENU;
        const bool typing = ship_text_turn_end(&game.text, !race_sample);
        if ((ask.settings.flags & LINK_SETTINGS_ENABLED) && typing)
            frame.game_flags |= LINK_GAME_TEXT;
        if (settings->open && ((phase == PHASE_MENU && front->screen == 11) || paused) &&
            (settings->page == SHIP_SETTINGS_KEYS_1 || settings->page == SHIP_SETTINGS_KEYS_2))
            frame.key_binding = (1 + settings->key_button +
                (settings->page == SHIP_SETTINGS_KEYS_2) * KEY_BIND_COUNT) | settings->key_command;
        if (settings->open && ((phase == PHASE_MENU && front->screen == 11) || paused) &&
            ship_settings_action_page(settings->page))
            frame.game_flags |= LINK_GAME_ACTION_MENU;
        if (shown == PHASE_RACE && !frame.halt && game.race.playback_mode == 1) {
            if (!game.frontend_result) {
                if (race_active_racer && !race_active_racer->destroyed) frame.game_flags |= LINK_GAME_DRIVING_1;
                if (race_split_screen && race_secondary_racer_index >= 0 && !race_racers[race_secondary_racer_index].destroyed)
                    frame.game_flags |= LINK_GAME_DRIVING_2;
            }
            frame.motors[0] = ship_psyz_pad_motors(0);
            frame.motors[1] = ship_psyz_pad_motors(1);
        }
        /* Move Screen only exists in older exact recordings. A saved offset
         * must not push the live raster outside its viewport. */
        if ((ask.settings.flags & LINK_SETTINGS_CATEGORIES) && !link_video_v3(ask.settings.input_devices) &&
            (phase == PHASE_MENU || phase == PHASE_RACE || phase == PHASE_LINE)) {
            frame.screen_offset[0] = (int16_t)(game.entry.display_offset_x - 16);
            frame.screen_offset[1] = (int16_t)(game.entry.display_offset_y - 18);
        }
        if (spu_writes_lost) {
            frame.ok = 0;
            snprintf(frame.detail, sizeof frame.detail, "more than %u SPU register writes in a field", LINK_MAX_SPU_WRITES);
        }
        before_audio = ship_cpu_enter(SHIP_CPU_AUDIO);
        unsigned serial = str_stream_serial();
        if (serial != xa_serial) {
            xa_serial = serial;
            xa_remainder = 0;
        }
        frame.xa_rate = (uint32_t)str_audio_rate();
        frame.xa_serial = serial;
        xa_remainder += (clock->ticks - xa_tick) * frame.xa_rate;
        uint64_t want = xa_remainder / PSX_CPU_HZ;
        xa_remainder %= PSX_CPU_HZ;
        xa_tick = clock->ticks;
        if (want > LINK_MAX_AUDIO) abort();
        frame.xa_frames = (uint32_t)str_take_audio(xa_pcm, (size_t)want);
        unsigned gain[2];
        for (unsigned i = 0; i < 2; ++i) {
            uint16_t value = spu_read_reg(0x1f801db0u + i * 2);
            gain[i] = value & 0x8000u ? 0x4000u : value & 0x7fffu;
        }
        int volume = (int)(gain[0] + gain[1]) / 2;
        for (uint32_t i = 0; i < frame.xa_frames * 2; ++i)
            xa_pcm[i] = (int16_t)(xa_pcm[i] * volume / 0x4000);
        ship_cpu_enter(before_audio);
        const uint8_t *semantic = NULL;
        if (semantic_enabled)
            frame.semantic_bytes = (uint32_t)semantic_native_take(&semantic);
        SceneReply reply = {0};
        if (ship_scene_on) scene_reply(&stream, &reply, &frame, scene_flags, frame.race_tick != 0);
        skipped_display = reply.skipped_draw;
        /* Still here before this field's pad, DMA and VBlank callbacks. */
        rgb = NULL;
        frame.picture = !ship_scene_on ? LINK_PICTURE_RGB :
                        reply.skipped_draw || ((reply.field.head.flags & SCENE_FIELD_CLASSIC) &&
                                               ask.scene_picture != LINK_PICTURE_RGB) ? LINK_PICTURE_NONE :
                        ship_scene_classic ? LINK_PICTURE_RGB : ask.scene_picture;
        if (frame.picture == LINK_PICTURE_NONE) gpu_discard_scanout();
        else if (!(rgb = gpu_scanout())) {
            frame.picture = LINK_PICTURE_NONE;
            frame.ok = 0;
            snprintf(frame.detail, sizeof frame.detail, "out of memory latching the Legacy picture");
        }
        int x, y, width, height;
        gpu_display_rect(&x, &y, &width, &height);
        if (width < 0 || width > LINK_MAX_W || height < 0 || height > LINK_MAX_H) abort();
        frame.width = (uint32_t)width;
        frame.height = (uint32_t)height;
        frame.rgb24 = gpu_display_rgb24();
        const uint8_t *video = scene_video(&stream, &reply, &frame);
        const ShipFrame *queue = &game.frame;
        const LinkMenu *menu = &queue->menu_shown.menu;
        if (ship_psyz_display_puts() == queue->shown_puts) {
            frame.menu_glyphs = queue->menu_shown.count;
            frame.menu_view = menu->view;
        }
        /* Scene-only R can publish a prepared field ahead of the display flip. */
        if (ask.scene_picture != LINK_PICTURE_RGB && reply.field.serial && reply.field.serial != queue->shown_scene) {
            frame.menu_glyphs = 0;
            frame.menu_view = 0;
            for (int i = (queue->tail + 1) & 7; i != queue->head; i = (i + 1) & 7) {
                if (queue->commands[i].kind == -1 && queue->queued_scene[i] == reply.field.serial) {
                    menu = &queue->menu_queue[i].menu;
                    frame.menu_glyphs = queue->menu_queue[i].count;
                    frame.menu_view = menu->view;
                    break;
                }
            }
        }
        const size_t menu_bytes = link_menu_bytes(frame.menu_glyphs, frame.menu_view);
        rgb_bytes = (size_t)width * height * 3;
        if (frame.picture == LINK_PICTURE_HASH) {
            const uint64_t hash = link_picture_hash(rgb, rgb_bytes);
            frame.hash_lo = (uint32_t)hash;
            frame.hash_hi = (uint32_t)(hash >> 32);
        }
        ship_cpu_finish(&frame.cpu_profile);
        gpu_list_profile = NULL;
        if (!transfer(&frame, sizeof frame, true) ||
            !transfer((void *)rgb, frame.picture == LINK_PICTURE_RGB ? rgb_bytes : 0, true) ||
            !transfer(spu_pcm, frame.spu_frames * 4, true) ||
            !transfer(xa_pcm, frame.xa_frames * 4, true) ||
            !transfer((void *)semantic, frame.semantic_bytes, true) ||
            !transfer(spu_writes, (size_t)frame.spu_writes * sizeof *spu_writes, true) ||
            !transfer(spu_state, frame.spu_state_bytes, true) ||
            !transfer_scene(&reply, &frame, video) ||
            !transfer((void *)menu, menu_bytes, true)) break;
        if (frame.game_flags & LINK_GAME_PLAY_RECORDING) {
            browser->request = false;
            if (!transfer(browser->files[browser->selected].name, LINK_RECORDING_NAME, true)) break;
        }
        if (frame.race_setup) {
            ShipTrial *trial = &game.frontend.trial;
            if (!transfer(&race_to_record, sizeof race_to_record, true) ||
                (race_to_record.ghost_bytes && (!transfer(trial->image, sizeof trial->image, true) ||
                 !transfer(trial->poses, trial->pose_count * sizeof *trial->poses, true)))) break;
        }
    }
    raster_worker_stop();
    if (!game.race_menu.watching && !ship_game_autosave(&game))
        log_printf(stderr, LOG_WARNING, "[G] cannot save the game on the card\n");
    ship_psyz_field_boundary(NULL);
    ship_video_close();
    ship_game_close(&game);
    game_stack_stop();
    free(spu_state);
    if (race_ghost) {
        ship_trial_close(race_ghost);
        free(race_ghost);
    }
    return 0;
}
