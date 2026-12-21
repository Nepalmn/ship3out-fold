/* Ship3out runs the game (G) in a thread or, with --g-process or beside
 * the emulator (E), in a separate process. E always runs in its own process.
 * The reference machine sets the clock. The other waits for it at the menu
 * and at the line, then runs frame for frame for comparison.
 * Legacy (L), Classic (C) and Remastered (R) are views of G, not separate
 * simulations to compare against each other. */

#define _GNU_SOURCE
#include "cli.h"
#include "host_input.h"
#ifdef SHIP_RELEASE
#include "update/host.h"
#endif
#include "shot_png.h"
#include "menu_ink.h"
#include "menu_touch.h"
#include "osd.h"
#include "wipe/card_image.h"
#include "wipe/config.h"
#include "wipe/demo.h"
#include "wipe/dev.h"
#include "wipe/link.h"
#include "link_pipe.h"
#include "wipe/log.h"
#include "wipe/machine_g.h"
#include "wipe/pad.h"
#include "wipe/pal.h"
#include "wipe/platform.h"
#include "wipe/semantic.h"
#include "r/r_gpu.h"
#include "r/r_profile.h"
#include "scene/scene.h"
#include "classic/classic_present.h"
#include "r/r_shader.h"
#include "r/r_trace.h"

#ifdef __EMSCRIPTEN__
#include "web/window.h"
#include <emscripten.h>
#include <pthread.h>
#else
#include "disc_import.h"
#include "disc_source.h"
#include "disc_setup.h"
#include "music_setup.h"
#endif
#ifdef __SWITCH__
#include <switch/services/applet.h>
#endif

/* SDL drains independently of G's PAL replies and the window's present waits.
 * On Switch allow two fields plus one 10 ms device request before submission. */
#ifdef __SWITCH__
#define SHIP_AUDIO_QUEUE_MS 50
#elif defined(__ANDROID__)
#define SHIP_AUDIO_QUEUE_MS 24
#endif

#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
#define SHIP_TOUCH_PAD
#include "touch_pad.h"
#endif
#ifdef __ANDROID__
#include "android/back.h"
#include "android/perf_hint.h"
#include <jni.h>
#endif
#include <SDL3/SDL.h>
#ifdef SHIP_WAYLAND_ACTIVATION
#include "xdg-activation-client.h"
#endif
#include <SDL3/SDL_main.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#ifdef SHIP_PROCESSES
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <windows.h>
#endif
#ifdef __SWITCH__
#include <switch/types.h>
#include <switch/kernel/svc.h>
/* Timed form of SDL_WaitForGPUSwapchain in the Switch SDL backend. */
extern int ship_switch_wait_present(SDL_GPUDevice *device, SDL_Window *window, Sint64 timeout_ns);
#endif

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#ifdef __FreeBSD__
#include <sys/sysctl.h>
#endif

#ifdef SHIP_PROCESSES
extern char **environ;
#endif

#ifdef __ANDROID__
static SDL_AtomicInt android_back;
static SDL_AtomicInt android_display_event;
/* Fold flex mode: half-opened with a horizontal hinge. Game above flex_top, touch controls below flex_bottom. */
static SDL_AtomicInt android_flex_top, android_flex_bottom;

JNIEXPORT void JNICALL Java_org_ship3out_game_ShipActivity_flexFold(JNIEnv *env, jclass activity, jint top, jint bottom)
{
    (void)env;
    (void)activity;
    SDL_SetAtomicInt(&android_flex_bottom, bottom);
    SDL_SetAtomicInt(&android_flex_top, top);
}

JNIEXPORT void JNICALL Java_org_ship3out_game_ShipActivity_systemBack(JNIEnv *env, jclass activity)
{
    (void)env;
    (void)activity;
    SDL_SetAtomicInt(&android_back, 1);
}

bool ship_android_take_back(void)
{
    return SDL_SetAtomicInt(&android_back, 0) != 0;
}

JNIEXPORT void JNICALL Java_org_ship3out_game_ShipActivity_displayFrame(JNIEnv *env, jclass activity, jlong age_ns)
{
    (void)env;
    (void)activity;
    const Uint32 type = SDL_GetAtomicInt(&android_display_event);
    if (!type) return;
    const uint64_t now = SDL_GetTicksNS();
    /* Convert Choreographer's frame time to the simulation timer's epoch. */
    const uint64_t frame_ns = age_ns > 0 && (uint64_t)age_ns < now ? now - (uint64_t)age_ns : now;
    SDL_Event ev = {.common = {.type = type, .timestamp = frame_ns}};
    SDL_PushEvent(&ev);
}

static bool android_set_frame_rate(float rate)
{
    JNIEnv *env = SDL_GetAndroidJNIEnv();
    if (!env) return false;
    if ((*env)->PushLocalFrame(env, 2) < 0) {
        (*env)->ExceptionClear(env);
        return false;
    }
    jobject activity = SDL_GetAndroidActivity();
    jclass cls = activity ? (*env)->GetObjectClass(env, activity) : NULL;
    jmethodID method = cls ? (*env)->GetMethodID(env, cls, "setGameFrameRate", "(F)V") : NULL;
    if (method) (*env)->CallVoidMethod(env, activity, method, rate);
    const bool failed = (*env)->ExceptionCheck(env);
    if (failed) (*env)->ExceptionClear(env);
    (*env)->PopLocalFrame(env, NULL);
    return method && !failed;
}
#endif

#ifdef _WIN32
/* The C runtime's environment, which G's getenv reads. */
static int setenv(const char *name, const char *value, int overwrite)
{
    return !overwrite && getenv(name) ? 0 : _putenv_s(name, value);
}

static int unsetenv(const char *name) { return _putenv_s(name, ""); }
#endif

static void gamepad_rumble(HostGamepad *pad, uint16_t motors, uint64_t now)
{
    if (!pad->handle || (motors == pad->motors && (!motors || now < pad->renew))) return;
    SDL_RumbleGamepad(pad->handle, (motors >> 8) * 257, (motors & 255) ? UINT16_MAX : 0, motors ? 100 : 0);
    pad->renew = now + 60 * SDL_NS_PER_MS;
    pad->motors = motors;
}

static void gamepad_adaptive_airbrakes(HostGamepad *pad, unsigned mode, unsigned triggers)
{
    const unsigned state = mode ? mode << 2 | triggers : 0;
    if (!pad->handle || pad->adaptive == state || SDL_GetRealGamepadType(pad->handle) != SDL_GAMEPAD_TYPE_PS5) return;
    /* SDL's DualSense HIDAPI backend adds the USB/BT framing. Only the two
     * trigger update bits are set, leaving the independent rumble untouched. */
    enum { RIGHT_TRIGGER = 10, LEFT_TRIGGER = 21, TRIGGER_BYTES = 11 };
    uint8_t report[LEFT_TRIGGER + TRIGGER_BYTES] = {[0] = 0x0c, [RIGHT_TRIGGER] = 0x05, [LEFT_TRIGGER] = 0x05};
    if (state) {
        uint8_t effect[TRIGGER_BYTES] = {0x21}; /* ten-zone feedback */
        static const uint8_t force[2][10] = {
            /* The hardware minimum is 1. Use it only near full travel
             * for Light; Strong keeps the previous Light ramp. */
            {0, 0, 0, 0, 0, 0, 0, 1, 1, 1},
            {0, 0, 1, 1, 1, 2, 2, 3, 3, 4},
        };
        uint32_t zones = 0, strengths = 0;
        for (unsigned i = 0; i < 10; ++i) {
            const unsigned level = force[mode - 1][i];
            if (!level) continue;
            zones |= 1u << i;
            strengths |= (level - 1) << (3 * i);
        }
        effect[1] = (uint8_t)zones;
        effect[2] = (uint8_t)(zones >> 8);
        for (unsigned i = 0; i < 4; ++i) effect[3 + i] = (uint8_t)(strengths >> (8 * i));
        if (triggers & 1) memcpy(report + LEFT_TRIGGER, effect, sizeof effect);
        if (triggers & 2) memcpy(report + RIGHT_TRIGGER, effect, sizeof effect);
    }
    if (!SDL_SendGamepadEffect(pad->handle, report, sizeof report) && state)
        log_printf(stderr, LOG_WARNING, "DualSense adaptive airbrakes require SDL's PS5 HIDAPI backend: %s\n",
                   SDL_GetError());
    pad->adaptive = state;
}

/* Keys tie to a named keyboard only when SDL tells several apart. */
static bool keyboards_distinct(void)
{
    int n = 0;
    SDL_free(SDL_GetKeyboards(&n));
    return n > 1;
}

typedef struct {
    int port;
    uint16_t blocked;
} InputRoute;

static uint32_t route_buttons(InputRoute *route, int port, uint16_t held)
{
    /* Moving a device must not turn a held menu button into a new press. */
    if (port != route->port) route->blocked = held;
    else route->blocked &= held;
    route->port = port;
    return port < 0 ? 0 : (uint32_t)(held & ~route->blocked) << (16 * port);
}

/* While a text field is up the keyboard types into it: only the arrows still
 * press buttons, and Enter, Backspace, letters, digits and Space are text,
 * never Start, Select, a hotkey or a held button once the field closes. */
#define TEXT_BUTTONS (PAD_UP | PAD_DOWN | PAD_LEFT | PAD_RIGHT)
#define TYPED_MAX 32

/* Held menu navigation repeats like a typed key: after a pause it lets go and
 * presses again at a steady rate, timed on the wall clock. Each release lasts
 * until the reference has run two fields, so the game always sees it. */
#define MENU_REPEAT_BUTTONS (PAD_UP | PAD_DOWN | PAD_L1 | PAD_R1)
#define MENU_REPEAT_MASK (MENU_REPEAT_BUTTONS | (uint32_t)MENU_REPEAT_BUTTONS << 16)
enum { MENU_REPEAT_DELAY_MS = 400, MENU_REPEAT_RATE_MS = 60, MENU_REPEAT_RELEASE = 2 };

typedef struct {
    uint32_t held, released_at;
    uint64_t next;
    bool releasing;
} MenuRepeat;

static uint32_t menu_repeat(MenuRepeat *r, uint32_t live, uint64_t now, uint32_t frame)
{
    const uint32_t held = live & MENU_REPEAT_MASK;
    if (held != r->held) {
        *r = (MenuRepeat){ .held = held, .next = now + MENU_REPEAT_DELAY_MS * SDL_NS_PER_MS };
        return live;
    }
    if (!held) return live;
    if (r->releasing) {
        if (frame - r->released_at < MENU_REPEAT_RELEASE) return live & ~held;
        r->releasing = false;
        r->next = now + MENU_REPEAT_RATE_MS * SDL_NS_PER_MS;
        return live;
    }
    if (now < r->next) return live;
    r->releasing = true;
    r->released_at = frame;
    return live & ~held;
}

typedef struct {
    uint8_t key[TYPED_MAX];
    unsigned count;
} TypedKeys;

static void typed_push(TypedKeys *typed, unsigned key)
{
    if (typed->count < TYPED_MAX) typed->key[typed->count++] = (uint8_t)key;
}

static bool text_scancode(SDL_Scancode key)
{
    return (key >= SDL_SCANCODE_A && key <= SDL_SCANCODE_0) || key == SDL_SCANCODE_SPACE ||
           key == SDL_SCANCODE_RETURN || key == SDL_SCANCODE_KP_ENTER || key == SDL_SCANCODE_BACKSPACE;
}

/* ---- the machines ------------------------------------------------------- */

enum { SRC_SPU, SRC_CD, SRC_XA, SRC_COUNT };
typedef enum { ROUTE_MUTE, ROUTE_STEREO, ROUTE_LEFT, ROUTE_RIGHT } Route;

/* Frames with the pad let go once the menu is up, so the picture parked on
 * is the menu and not the loading screen still being shown. */
#define MENU_SETTLE 20

/* Arrival times of the last few seconds' events, for a rate measured between
 * events rather than counted over a window. */
#define RATE_RING    256
#define RATE_SPAN_NS 4000000000ull
#define RATE_DEAD_NS 500000000ull

typedef struct { uint64_t ns[RATE_RING]; size_t n, at; } RateRing;

static void rate_push(RateRing *r, uint64_t now)
{
    r->ns[r->at] = now;
    r->at = (r->at + 1) % RATE_RING;
    if (r->n < RATE_RING) r->n++;
}

static double rate_hz(const RateRing *r, uint64_t now)
{
    if (r->n < 2) return 0;
    size_t newest = (r->at + RATE_RING - 1) % RATE_RING, idx = newest, spanned = 0;
    if (now - r->ns[newest] > RATE_DEAD_NS) return 0;
    uint64_t oldest = r->ns[newest];
    for (size_t k = 1; k < r->n; k++) {
        idx = (idx + RATE_RING - 1) % RATE_RING;
        if (r->ns[newest] - r->ns[idx] > RATE_SPAN_NS) break;
        oldest = r->ns[idx];
        spanned = k;
    }
    return spanned && r->ns[newest] != oldest ? spanned * 1e9 / (double)(r->ns[newest] - oldest) : 0;
}

/* --- a debug tool, not part of the emulator -------------------------------
 * `SHIP3OUT_PHASES=1 ./build/ship3out ...` splits each turn of the main loop
 * into input, the wait for the machines, race synchronization, the state
 * comparison and present, and writes the mean milliseconds per frame of each
 * to stderr as the program stops.  It answers one question, which nothing
 * else does: how much of a frame this process spends itself and how much it
 * spends waiting.  The wait is a whole machine frame, so expect it to hold
 * almost all of the total; compare also holds the --screenshot-at writes, and
 * present holds the pacing sleep, so a paused or --turbo run reads nothing
 * like a paced one.  Unset, empty or "0" measures and prints nothing.
 *
 * `grep -n phase src/main.c` shows every line of it.  To remove it, delete
 * this block, the phase_begin and phase_split calls in the loop, and the
 * phase_report call just below the loop.
 */
enum { PHASE_DBG_INPUT, PHASE_DBG_WAIT, PHASE_DBG_SYNC, PHASE_DBG_COMPARE, PHASE_DBG_PRESENT, PHASE_DBG_COUNT };
static const char *const phase_names[PHASE_DBG_COUNT] =
    { "input", "wait", "sync", "compare", "present" };
static uint64_t phase_ns[PHASE_DBG_COUNT], phase_mark;
static unsigned long phase_frames;
static bool phase_on;

static void phase_begin(void) /* the turn's first phase starts here */
{
    if (!phase_on) return;
    phase_mark = SDL_GetTicksNS();
    phase_frames++;
}

static void phase_split(int phase) /* `phase` ends; the next one starts */
{
    if (!phase_on) return;
    uint64_t now = SDL_GetTicksNS();
    phase_ns[phase] += now - phase_mark;
    phase_mark = now;
}

static void phase_report(void)
{
    if (!phase_on || !phase_frames) return;
    uint64_t total = 0;
    for (int i = 0; i < PHASE_DBG_COUNT; i++) total += phase_ns[i];
    fputs("phases:", stderr);
    for (int i = 0; i < PHASE_DBG_COUNT; i++)
        fprintf(stderr, " %s %.2f", phase_names[i], phase_ns[i] / 1e6 / (double)phase_frames);
    fprintf(stderr, " ms/frame, total %.2f over %lu frames\n",
            total / 1e6 / (double)phase_frames, phase_frames);
}

typedef struct MachineThread MachineThread;

typedef struct {
    ClassicPresent *renderer;
    const DecodedScene *scene;
    uint8_t *native;
    size_t native_cap;
    uint64_t motion, texture, epoch;
    uint32_t serial, width, height;
    unsigned scale, requested;
    double blend;
    ColourMode color;
    bool pal, dirty;
} ClassicCache;

typedef struct {
    const char *name;
    MachineKind kind;
    pid_t       pid;
    int         fd;
    MachineThread *thread;     /* G in this process, instead of pid and fd */
    LinkFrame   last;
    uint8_t    *rgb;
    size_t      rgb_cap;
    uint8_t    *video;
    size_t      video_cap;
    uint64_t    video_version;
    uint32_t    video_pitch;
    int         settle;        /* -1 until the menu is first seen */
    int         seam;          /* seams passed: the first menu, then every line and every menu after a race */
    DemoPart    part;
    uint32_t    race_k;        /* race frames since the line */
    bool        asked;
    uint32_t    sent;          /* port 0 low half, port 1 high half */
    uint32_t    input_delay;   /* non-E pad from the previous field */
    LinkControllers controllers, delayed_controllers;
    bool        sent_race_actions, delayed_race_actions;
    LinkPhase   sent_phase;    /* where it was when `sent` was read */
    uint32_t    sent_screen;
    uint32_t    line_frame, line_clock;
    uint32_t    start_clock;   /* the race clock on race frame 0 */
    uint32_t    start_sounds;  /* E's sound updates on race frame 0 */
    uint32_t    start_updates; /* E's update samples on race frame 0 */
    uint32_t    restarts;      /* in-race restarts seen */
    bool        resuming;      /* in the first race frames after the last restart */
    uint32_t    resume_k;      /* the race frame the last restart's race began on */
    uint32_t    resume_clock[2]; /* the race clock then and on the next race frame */
    uint32_t    resume_sounds; /* E's sound updates on that next race frame */
    uint32_t    resume_updates; /* E's update samples on that next race frame */
    bool        catch_up;      /* runs the next turn as an extra field, the reference held */
    bool        wait;          /* parked the next turn, ahead of the reference's race clock */
    uint32_t    starts;        /* race session starts seen */
    DemoCursor  cursor;
    SDL_AudioStream *stream[SRC_COUNT];
    uint32_t    xa_rate, xa_serial;
#ifdef SHIP_AUDIO_QUEUE_MS
    struct {
        bool spu_primed;
        unsigned pending_underruns, underruns, clipped;
        int lead_us, min_us, max_us;
        float filtered_us, correction;
        uint64_t report_ns;
    } audio;
#endif
    SDL_Texture *texture;
    int         tex_w, tex_h;
    uint32_t    tex_display;   /* nonzero only for a reusable Classic race page */
    uint64_t    hash;          /* computed only for explicit picture verification */
    bool        hash_valid;
    ClassicCache *classic_rgb; /* Rendered RGB; LinkFrame dimensions stay native. */
    RateRing    frames, physics;
    uint8_t    *semantic;      /* the frame's semantic samples, last.semantic_bytes long */
    int16_t    *pcm[SRC_COUNT]; /* the frame's sound per source, as the link sent it */
    LinkSpuWrite *spu_writes;  /* the frame's SPU writes, last.spu_writes long */
    uint8_t    *spu_state;     /* last.spu_state_bytes long */
    uint8_t    *scene;         /* last.scene_bytes long */
    LinkMenu    *menu;          /* output-resolution binding rows, game only */
    LinkRaceSetup race_setup;  /* last.race_setup, at the line of a live race */
    uint8_t    *race_ghost;
    char recording_name[LINK_RECORDING_NAME];
    size_t      race_ghost_cap;
    bool        entered;       /* race demo: reached the line */
    uint32_t    sent_dev;            /* dev: DEV_* bits sent with `sent` */
    uint32_t    unplug_delay;        /* dev: non-E DEV_UNPLUG bits from the previous field */
} Machine;

enum {
    PERF_INPUT, PERF_MACHINE, PERF_DECODE, PERF_ANALYSIS, PERF_RENDER, PERF_COMPOSE, PERF_PRESENT, PERF_PACE,
    PERF_GAME = 8, PERF_R = 24, PERF_GPU = 40
};

enum { PERF_BATCH_FRAMES = 256, PERF_HOST_COUNT = PERF_PACE + 1, PERF_GAME_COUNT = 7 };
typedef struct {
    uint64_t elapsed, frame_time, budget, ticks, r_frame, gpu_frame, submitted, gpu_dropped, replies;
    uint32_t field, race_clock;
    unsigned steps, tiles, passes, depth_copies;
    int raster_w, raster_h, output_w, output_h, tile_w, tile_h;
    bool racing, turbo, vsync, cached;
    uint64_t host[PERF_HOST_COUNT], game[PERF_GAME_COUNT];
    uint64_t cpu[R_CPU_STAGES + 1], gpu[R_GPU_STAGES + 1];
} PerfSample;

typedef struct PerfBatch {
    struct PerfBatch *next;
    unsigned count;
    PerfSample samples[PERF_BATCH_FRAMES];
    /* OPAQUE DIAGNOSTIC BEGIN: allocated only for opt-in captures. */
    ROpaqueProfile opaque[];
    /* OPAQUE DIAGNOSTIC END */
} PerfBatch;

typedef struct {
    FILE *file;
    PerfBatch *first, *last;
    uint64_t origin, gpu_frame;
    /* OPAQUE DIAGNOSTIC BEGIN */
    bool opaque;
    /* OPAQUE DIAGNOSTIC END */
} PerfCapture;

static bool perf_capture_sample(PerfCapture *capture, const Osd *osd, uint64_t now, uint64_t budget,
                                const LinkFrame *f, uint64_t replies, unsigned steps, bool turbo, bool vsync,
                                const RProfile *r)
{
    if (!capture->origin) capture->origin = now;
    if (!osd->last_present) return true;
    if (!capture->last || capture->last->count == PERF_BATCH_FRAMES) {
        /* OPAQUE DIAGNOSTIC BEGIN */
        const size_t extra = capture->opaque ? PERF_BATCH_FRAMES * sizeof(ROpaqueProfile) : 0;
        PerfBatch *batch = malloc(sizeof *batch + extra);
        /* OPAQUE DIAGNOSTIC END */
        if (!batch) return SDL_OutOfMemory();
        batch->next = NULL;
        batch->count = 0;
        if (capture->last) capture->last->next = batch;
        else capture->first = batch;
        capture->last = batch;
    }
    PerfSample *s = &capture->last->samples[capture->last->count++];
    /* OPAQUE DIAGNOSTIC BEGIN */
    ROpaqueProfile *opaque = capture->opaque ? &capture->last->opaque[capture->last->count - 1] : NULL;
    if (opaque) *opaque = (ROpaqueProfile){0};
    /* OPAQUE DIAGNOSTIC END */
    *s = (PerfSample){
        .elapsed = now - capture->origin, .frame_time = now - osd->last_present, .budget = budget,
        .ticks = ((uint64_t)f->instructions_hi << 32) | f->instructions_lo,
        .field = f->frame, .race_clock = f->race_clock, .replies = replies,
        .steps = steps, .turbo = turbo, .vsync = vsync,
        .racing = f->phase == PHASE_RACE && f->race_clock && !f->halt && !f->loading,
    };
    memcpy(s->host, osd->pending, sizeof s->host);
    memcpy(s->game, osd->pending + PERF_GAME, sizeof s->game);
    if (r) {
        s->r_frame = r->frame;
        s->submitted = r->submissions;
        s->gpu_dropped = r->gpu_dropped;
        s->cached = r->cache_reused;
        s->raster_w = r->raster_w; s->raster_h = r->raster_h;
        s->output_w = r->output_w; s->output_h = r->output_h;
        s->tile_w = r->tile_w; s->tile_h = r->tile_h;
        s->tiles = r->tiles; s->passes = r->render_passes; s->depth_copies = r->depth_copies;
        memcpy(s->cpu, osd->pending + PERF_R, sizeof s->cpu);
        /* GPU results are sparse and refer to an earlier R frame, not this present. */
        if (r->gpu_state == R_GPU_READY && r->gpu_frame != capture->gpu_frame) {
            s->gpu_frame = capture->gpu_frame = r->gpu_frame;
            for (unsigned n = 0; n < R_GPU_STAGES; n++) s->gpu[n] = (uint64_t)(r->gpu_ms[n] * 1e6);
            s->gpu[R_GPU_STAGES] = (uint64_t)(r->gpu_total_ms * 1e6);
            /* OPAQUE DIAGNOSTIC BEGIN */
            if (opaque) *opaque = r->opaque;
            /* OPAQUE DIAGNOSTIC END */
        }
    }
    return true;
}

static bool perf_capture_close(PerfCapture *capture)
{
    FILE *out = capture->file;
    fputs("elapsed_ms,frametime_ms,budget_ms,field,race_clock,machine_ticks,machine_replies,sim_steps,racing,turbo,vsync,"
          "r_frame,r_cached,r_submissions,gpu_frame,gpu_dropped,raster_w,raster_h,output_w,output_h,tile_w,tile_h,"
          "tiles,passes,depth_copies,"
          "input_ms,machine_roundtrip_ms,decode_ms,analysis_ms,render_ms,compose_ms,present_ms,pace_ms,"
          "g_game_ms,g_physics_ms,g_draw_ms,g_raster_ms,g_scene_ms,g_audio_ms,g_reply_ms,"
          "r_prepare_ms,r_track_models_ms,r_effects_ms,r_upload_ms,r_encode_ms,r_resolve_encode_ms,r_submit_ms,r_cpu_ms,"
          "gpu_upload_ms,gpu_opaque_ms,gpu_depth_ms,gpu_transparency_ms,gpu_resolve_ms,gpu_other_ms,gpu_total_ms", out);
    /* OPAQUE DIAGNOSTIC BEGIN */
    if (capture->opaque) {
        const char *const group[R_OPAQUE_GROUPS] = {
            [R_OPAQUE_CLEAR] = "clear", [R_OPAQUE_REAR_OVERLAYS] = "rear_overlays", [R_OPAQUE_SKY] = "sky",
            [R_OPAQUE_TRACK] = "track",
            [R_OPAQUE_MODELS] = "models", [R_OPAQUE_TRANSIENTS] = "transients",
        };
        for (unsigned g = 0; g < R_OPAQUE_GROUPS; g++)
            fprintf(out, ",gpu_opaque_%s_ms,gpu_opaque_%s_vertex,gpu_opaque_%s_fragment", group[g], group[g], group[g]);
        fputs(",gpu_cover_view_samples,gpu_cover_view_track,gpu_cover_view_world,"
              "gpu_cover_sky_total,gpu_cover_sky_track,gpu_cover_sky_world", out);
    }
    /* OPAQUE DIAGNOSTIC END */
    fputc('\n', out);
    while (capture->first) {
        PerfBatch *batch = capture->first;
        for (unsigned i = 0; i < batch->count; i++) {
            const PerfSample *s = &batch->samples[i];
            fprintf(out, "%.6f,%.6f,%.6f,%u,%u,%llu,%llu,%u,%d,%d,%d,%llu,%d,%llu,%llu,%llu,"
                         "%d,%d,%d,%d,%d,%d,%u,%u,%u",
                    s->elapsed / 1e6, s->frame_time / 1e6, s->budget / 1e6, s->field, s->race_clock,
                    (unsigned long long)s->ticks, (unsigned long long)s->replies, s->steps, s->racing, s->turbo, s->vsync,
                    (unsigned long long)s->r_frame, s->cached, (unsigned long long)s->submitted,
                    (unsigned long long)s->gpu_frame, (unsigned long long)s->gpu_dropped, s->raster_w, s->raster_h,
                    s->output_w, s->output_h, s->tile_w, s->tile_h, s->tiles, s->passes, s->depth_copies);
            for (unsigned n = 0; n < PERF_HOST_COUNT; n++) fprintf(out, ",%.6f", s->host[n] / 1e6);
            for (unsigned n = 0; n < PERF_GAME_COUNT; n++) fprintf(out, ",%.6f", s->game[n] / 1e6);
            for (unsigned n = 0; n <= R_CPU_STAGES; n++) fprintf(out, ",%.6f", s->cpu[n] / 1e6);
            for (unsigned n = 0; n <= R_GPU_STAGES; n++) {
                if (s->gpu_frame) fprintf(out, ",%.6f", s->gpu[n] / 1e6);
                else fputc(',', out);
            }
            /* OPAQUE DIAGNOSTIC BEGIN */
            if (capture->opaque) {
                const ROpaqueProfile *opaque = &batch->opaque[i];
                for (unsigned g = 0; g < R_OPAQUE_GROUPS; g++) {
                    if (opaque->timed) fprintf(out, ",%.6f", opaque->ms[g]);
                    else fputc(',', out);
                    if (opaque->counted)
                        fprintf(out, ",%llu,%llu", (unsigned long long)opaque->vertex[g],
                                (unsigned long long)opaque->fragment[g]);
                    else fputs(",,", out);
                }
                if (opaque->covered) {
                    fprintf(out, ",%llu", (unsigned long long)opaque->view_area);
                    for (unsigned g = 0; g < R_COVER_METRICS; g++)
                        fprintf(out, ",%llu", (unsigned long long)opaque->coverage[g]);
                } else {
                    for (unsigned g = 0; g <= R_COVER_METRICS; g++) fputc(',', out);
                }
            }
            /* OPAQUE DIAGNOSTIC END */
            fputc('\n', out);
        }
        capture->first = batch->next;
        free(batch);
    }
    const bool ok = !ferror(out);
    return fclose(out) == 0 && ok;
}

static MenuInk classic_menu, remastered_menu;

/* --compare off: a live pad stamped with G's clock (CPU ticks). */
typedef struct {
    uint64_t ticks;
    uint32_t pad, unplug;
    LinkControllers devices;
} HeldPad;
#define HELD_PADS 64u

/* Every line about one machine carries its initial, so a log the two wrote
 * together can be read, and filtered, by machine. */
static char tag_of(const Machine *m)
{
    return (char)toupper((unsigned char)m->name[0]);
}

/* The race clock counts 4 an update. From the turn a race began on, its
 * second update started on the next turn and its third on the one after,
 * not two later: G cannot time that (machine_main.c), so it is
 * recorded. */
static bool third_update_early(uint32_t begin, uint32_t next, uint32_t after)
{
    return begin / 4 <= 1 && next / 4 == 2 && after / 4 == 3;
}

/* From the turn a race began on (its first update's), its second update
 * started two turns later, not on the next, and its third on the one after. */
static bool second_update_late(uint32_t begin, uint32_t next, uint32_t after)
{
    return begin / 4 == 1 && next / 4 == 1 && after / 4 == 2;
}

/* An early race or restart: whether E's second update committed its sound
 * with the first's, `sounds` being E's sound updates on race frame 0 (or the
 * frame after a restart). Recorded for G, checked against a recording. */
static void race_early(const Machine *m, Demo *recording, const Demo *played, uint32_t restart, uint32_t sounds)
{
    static const char *const names[] = { "none", "same field", "next field" };
    const uint32_t early = m->kind != MACHINE_E || sounds >= 2 ? LINK_EARLY_SAME : LINK_EARLY_NEXT;
    if (recording) demo_record_early(recording, restart, early);
    if (!played || m->kind != MACHINE_E) return;
    const uint32_t recorded = restart ? demo_restart_early(played, restart) : demo_race_early(played, m->starts - 1);
    if (recorded != early)
        log_printf(stdout, LOG_DIFFERENCE, "[%c] demo: the recording's early second update is %s, E's %s\n",
                   tag_of(m), names[recorded], names[early]);
}

/* A race or restart whose second update came a field late: whether that
 * field passed after E's second update sample, `updates` being E's update
 * samples (80123250) on race frame 0 (or the frame after a restart). */
static void race_second(const Machine *m, Demo *recording, const Demo *played, uint32_t restart, uint32_t updates)
{
    static const char *const names[] = { "none", "after its sample", "before its sample" };
    const uint32_t second = m->kind != MACHINE_E || updates ? LINK_SECOND_CLOCK : LINK_SECOND_SAMPLE;
    if (recording) demo_record_second(recording, restart, second);
    if (!played || m->kind != MACHINE_E) return;
    const uint32_t recorded = restart ? demo_restart_second(played, restart) : demo_race_second(played, m->starts - 1);
    if (recorded != second)
        log_printf(stdout, LOG_DIFFERENCE, "[%c] demo: the recording's late second update field is %s, E's %s\n",
                   tag_of(m), names[recorded], names[second]);
}

/* G as a thread of this process; the window owns this and frees it. */
struct MachineThread {
    SDL_Thread *handle;
    LinkPipe *pipe;
    char *argv[7];
    char exe[1024], dither[8];
    bool quiet;
    int status;
    SDL_AtomicInt finished;
};

static bool io_full(Machine *m, void *buf, size_t len, bool writing)
{
    if (m->thread) return link_pipe_transfer(m->thread->pipe, false, buf, len, writing);
#ifndef SHIP_PROCESSES
    return false; /* the browser and Windows run G only as a thread */
#else
    uint8_t *p = buf;
    while (len) {
        ssize_t n = writing ? send(m->fd, p, len, MSG_NOSIGNAL) : read(m->fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
#endif
}

static bool thread_transfer(void *pipe, void *data, size_t bytes, bool writing)
{
    return link_pipe_transfer(pipe, true, data, bytes, writing);
}

static int machine_thread(void *data)
{
    MachineThread *t = data;
#ifdef __SWITCH__
    /* libnx starts every thread on core 0, the window's: G takes core 1. */
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 1, 1u << 1);
#endif
    if (t->quiet) log_quiet();
#ifdef __ANDROID__
    ship_hint_join();
#endif
    const MachineLink link = { t->pipe, thread_transfer };
    t->status = machine_g_main(6, t->argv, &link);
#ifdef __ANDROID__
    ship_hint_leave();
#endif
    link_pipe_close(t->pipe); /* the window then reads what is left and stops */
    SDL_SetAtomicInt(&t->finished, 1);
#ifdef __EMSCRIPTEN__
    /* G's fibers unwound this thread's entry, so returning would not end it. */
    pthread_exit(NULL);
#endif
    return t->status;
}

/* G's host side; the game runs on a stack G allocates. */
static bool start_thread(Machine *m, char **argv, bool quiet)
{
    MachineThread *t = calloc(1, sizeof *t);
    if (!t || !(t->pipe = link_pipe_create())) {
        free(t);
        log_printf(stderr, LOG_DIFFERENCE, "[G] cannot create the link: %s\n", SDL_GetError());
        return false;
    }
    snprintf(t->exe, sizeof t->exe, "%s", argv[0]);
    snprintf(t->dither, sizeof t->dither, "%s", argv[2]);
    memcpy(t->argv, argv, sizeof t->argv);
    t->argv[0] = t->exe;
    t->argv[2] = t->dither;
    t->quiet = quiet;
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER, (void *)machine_thread);
    SDL_SetStringProperty(props, SDL_PROP_THREAD_CREATE_NAME_STRING, m->name);
    SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_USERDATA_POINTER, t);
    SDL_SetNumberProperty(props, SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER, 8 << 20);
    t->handle = props ? SDL_CreateThreadWithProperties(props) : NULL;
    SDL_DestroyProperties(props);
    if (t->handle) {
        m->thread = t;
        return true;
    }
    log_printf(stderr, LOG_DIFFERENCE, "[G] cannot start the machine thread: %s\n", SDL_GetError());
    link_pipe_destroy(t->pipe);
    free(t);
    return false;
}

static void stop_thread(Machine *m, bool failed)
{
    MachineThread *t = m->thread;
    link_pipe_close(t->pipe);
#ifdef __EMSCRIPTEN__
    /* G may be waiting on the page, which needs the browser's event loop. */
    while (!SDL_GetAtomicInt(&t->finished)) emscripten_sleep(1);
#endif
    SDL_WaitThread(t->handle, NULL);
    if (t->status != 0 || failed)
        fprintf(stderr, "[%c] machine thread exited with status %d; last received frame %u\n",
                tag_of(m), t->status, m->last.frame);
    link_pipe_destroy(t->pipe);
    free(t);
    m->thread = NULL;
}

#ifdef SHIP_PROCESSES
static bool set_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFD);
    return flags >= 0 && fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

static bool spawn_machine(Machine *m, const char *exe, char **argv, bool quiet)
{
    int sv[2];
    int type = SOCK_STREAM;
#ifdef SOCK_CLOEXEC
    type |= SOCK_CLOEXEC;
#endif
    if (socketpair(AF_UNIX, type, 0, sv) != 0) {
        perror("socketpair");
        return false;
    }
    /* SOCK_CLOEXEC is missing on some platforms; set both ends by hand. */
    if (!set_cloexec(sv[0]) || !set_cloexec(sv[1])) {
        perror("fcntl");
        close(sv[0]);
        close(sv[1]);
        return false;
    }
    /* Kept off LINK_FD itself, where dup2 onto it would leave close-on-exec. */
    int child = fcntl(sv[1], F_DUPFD, 10);
    close(sv[1]);
    if (child < 0 || !set_cloexec(child)) {
        perror("fcntl");
        if (child >= 0) close(child);
        close(sv[0]);
        return false;
    }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, child, LINK_FD);
    if (quiet) posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    int err = posix_spawn(&m->pid, exe, &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(child);
    if (err) {
        log_printf(stderr, LOG_DIFFERENCE, "cannot start %s: %s\n", exe, strerror(err));
        if (err == ENOENT && m->kind == MACHINE_G)
            log_printf(stderr, LOG_DIFFERENCE, "Build the optional G worker with 'make machine-g'.\n");
        close(sv[0]);
        return false;
    }
    m->fd = sv[0];
    return true;
}

static void stop_process(Machine *m, bool failed)
{
    close(m->fd);
    int child_status = 0;
    pid_t reaped;
    do reaped = waitpid(m->pid, &child_status, 0);
    while (reaped < 0 && errno == EINTR);
    if (reaped == m->pid) {
        if (WIFSIGNALED(child_status))
            fprintf(stderr, "[%c] child pid %ld died from signal %d (%s)%s; last received frame %u\n",
                    tag_of(m), (long)reaped, WTERMSIG(child_status),
                    strsignal(WTERMSIG(child_status)),
#ifdef WCOREDUMP
                    WCOREDUMP(child_status) ? ", core dumped" : "",
#else
                    "",
#endif
                    m->last.frame);
        else if (WIFEXITED(child_status) && (WEXITSTATUS(child_status) != 0 || failed))
            fprintf(stderr, "[%c] child pid %ld exited with status %d; last received frame %u\n",
                    tag_of(m), (long)reaped, WEXITSTATUS(child_status), m->last.frame);
    } else if (reaped < 0)
        fprintf(stderr, "[%c] cannot reap child pid %ld: %s\n", tag_of(m), (long)m->pid, strerror(errno));
}
#endif

static bool start_machine(Machine *m, const char *exe, const Config *cfg, bool quiet, const char *comparison,
                          bool thread)
{
    char path[1024];
    int n = snprintf(path, sizeof path, "%s-%s", exe, m->name);
    if (n < 0 || (size_t)n >= sizeof path) return false;
    exe = path;
    char dither[8];
    snprintf(dither, sizeof dither, "%d", (int)cfg->video[TIMING_C].color);
    char *argv[] = {
        (char *)exe, (char *)cfg->assets, dither, (char *)m->name, (char *)comparison,
        m->kind == MACHINE_G ? (cfg->music ? "on" : "off") : NULL, NULL
    };
#ifndef SHIP_PROCESSES
    (void)thread; /* G runs only as a thread here */
    if (!start_thread(m, argv, quiet)) return false;
#else
    if (!(thread ? start_thread(m, argv, quiet) : spawn_machine(m, exe, argv, quiet))) return false;
#endif
    m->settle = -1;

    char byte;
    const bool got = io_full(m, &byte, 1, false);
    if (m->kind == MACHINE_G) {
        if (got && byte == LINK_GAME_HELLO) return true;
        log_printf(stderr, LOG_DIFFERENCE, "[G] game did not start\n");
        return false;
    }
    if (got && byte == LINK_EMULATOR_HELLO) return true;
    log_printf(stderr, LOG_DIFFERENCE, "[E] emulator machine did not start\n");
    return false;
}

/* Scaled pixels are for presentation only. Read the native feedback page
 * before another scene can draw over it, and only for explicit checks. */
static const uint8_t *native_picture(const Machine *m)
{
    ClassicCache *cache = m->classic_rgb;
    if (!cache || cache->scale == 1) return m->rgb;
    const size_t bytes = (size_t)cache->width * cache->height * 3;
    if (cache->native_cap < bytes) {
        uint8_t *native = realloc(cache->native, bytes);
        if (!native) return NULL;
        cache->native = native;
        cache->native_cap = bytes;
    }
    classic_present_native(cache->scene, cache->color, cache->native, cache->width, cache->height);
    return cache->native;
}

static bool verification_hash(Machine *m)
{
    if (m->hash_valid) return true;
    if (m->last.picture == LINK_PICTURE_HASH) {
        m->hash = (uint64_t)m->last.hash_hi << 32 | m->last.hash_lo;
    } else if (m->last.picture == LINK_PICTURE_RGB || m->classic_rgb) {
        const uint8_t *rgb = native_picture(m);
        if (!rgb) return false;
        m->hash = link_picture_hash(rgb, (size_t)m->last.width * m->last.height * 3);
    } else {
        LinkAsk ask = {.scene_picture = LINK_PICTURE_CHECKPOINT};
        if (!io_full(m, &ask, sizeof ask, true) || !io_full(m, &m->hash, sizeof m->hash, false)) return false;
    }
    m->hash_valid = true;
    return true;
}

/* ---- sound --------------------------------------------------------------
 * SDL mixes a stream per source and resamples from the machine's clock
 * into the format of the currently bound playback device. */

static SDL_AudioDeviceID device;
static bool music = true;

#ifdef SHIP_AUDIO_QUEUE_MS
enum { AUDIO_LEAD_US = SHIP_AUDIO_QUEUE_MS * 1000, AUDIO_LIMIT_US = AUDIO_LEAD_US + 36000 };

static void SDLCALL sound_request(void *userdata, SDL_AudioStream *stream, int missing, int total)
{
    (void)stream;
    (void)total;
    Machine *m = userdata;
    if (missing > 0 && m->audio.spu_primed) {
        m->audio.spu_primed = false;
        ++m->audio.pending_underruns;
    }
}

static void submit_buffered_sound(Machine *m, int src, int rate, const int16_t *pcm, int frames)
{
    SDL_AudioStream *stream = m->stream[src];
    /* Serialize priming with the SDL reader: it must not drain the prefix before
     * the packet arrives or mark the stream dry while we are refilling it. */
    SDL_LockAudioStream(stream);
    SDL_AudioSpec output;
    SDL_GetAudioStreamFormat(stream, NULL, &output);
    const int queued_us = (int)((int64_t)(SDL_GetAudioStreamAvailable(stream) /
                                          (int)SDL_AUDIO_FRAMESIZE(output)) * 1000000 / output.freq);
    const bool primed = src == SRC_SPU ? m->audio.spu_primed : queued_us > 0;
    if (src == SRC_SPU) {
        /* Keep the scheduling reserve; correct only the slow difference
         * between the machine and playback clocks. */
        if (!primed) m->audio.filtered_us = AUDIO_LEAD_US;
        else m->audio.filtered_us += (queued_us - m->audio.filtered_us) * (2.0f * frames / rate);
        m->audio.correction = SDL_clamp((m->audio.filtered_us - AUDIO_LEAD_US) / 4000000.0f, -0.01f, 0.01f);
    }
    SDL_SetAudioStreamFrequencyRatio(stream, 1.0f + m->audio.correction);

    /* Align new/restarted side streams with the SPU packet from this reply.
     * CD-DA is already in the game SPU mix; XA arrives at its own rate. */
    const int target_us = src == SRC_SPU ? AUDIO_LEAD_US : m->audio.lead_us;
    int lead_us = queued_us;
    if (!primed && queued_us < target_us) {
        static const int16_t silence[2 * (LINK_RATE * (AUDIO_LIMIT_US / 1000) / 1000)];
        const int pad = (int)((int64_t)(target_us - queued_us) * rate / 1000000);
        if (!SDL_PutAudioStreamData(stream, silence, pad * 4)) {
            SDL_UnlockAudioStream(stream);
            return;
        }
        lead_us = target_us;
    }
    if (src == SRC_SPU) m->audio.lead_us = SDL_min(lead_us, AUDIO_LIMIT_US);
    const int room = (int)((int64_t)SDL_max(0, AUDIO_LIMIT_US - lead_us) * rate / 1000000);
    const int keep = SDL_min(room, frames);
    m->audio.clipped += frames - keep;
    const bool submitted = keep && SDL_PutAudioStreamData(stream, pcm + (frames - keep) * 2, keep * 4);
    unsigned underruns = 0;
    if (src == SRC_SPU) {
        if (submitted) m->audio.spu_primed = true;
        underruns = m->audio.pending_underruns;
        m->audio.pending_underruns = 0;
    }
    SDL_UnlockAudioStream(stream);

    if (src != SRC_SPU) return;
    const uint64_t now = SDL_GetTicksNS();
    if (!m->audio.report_ns) {
        m->audio.report_ns = now + 5 * SDL_NS_PER_SECOND;
        m->audio.min_us = queued_us;
    }
    m->audio.min_us = SDL_min(m->audio.min_us, queued_us);
    m->audio.max_us = SDL_max(m->audio.max_us, queued_us);
    m->audio.underruns += underruns;
    if (now >= m->audio.report_ns) {
        log_printf(stderr, LOG_NEUTRAL,
                   "audio [%s] SPU queue %d–%d ms before submit; %u underruns, %u clipped frames, %+d ppm\n",
                   m->name, m->audio.min_us / 1000, m->audio.max_us / 1000,
                   m->audio.underruns, m->audio.clipped, (int)(m->audio.correction * 1000000.0f));
        m->audio.report_ns = now + 5 * SDL_NS_PER_SECOND;
        m->audio.min_us = INT_MAX;
        m->audio.max_us = 0;
        m->audio.underruns = m->audio.clipped = 0;
    }
}
#else
enum { AUDIO_LEAD_US = 24000 };
#define AHEAD_FRAMES (LINK_RATE / 10)
#endif

static SDL_AudioStream *bind_stream(int rate)
{
    SDL_AudioSpec src = { SDL_AUDIO_S16LE, 2, rate };
    SDL_AudioStream *stream = SDL_CreateAudioStream(&src, NULL);
    const bool bound = stream && SDL_BindAudioStream(device, stream);
    if (!bound) {
        log_printf(stderr, LOG_DIFFERENCE, "SDL audio stream: %s\n", SDL_GetError());
        if (stream) SDL_DestroyAudioStream(stream);
        return NULL;
    }
    return stream;
}

static void clear_stream(Machine *m, int src)
{
    SDL_AudioStream *stream = m->stream[src];
    if (!stream) return;
#ifdef SHIP_AUDIO_QUEUE_MS
    if (src == SRC_SPU) SDL_LockAudioStream(stream);
#endif
    SDL_ClearAudioStream(stream);
#ifdef SHIP_AUDIO_QUEUE_MS
    if (src == SRC_SPU) {
        m->audio.spu_primed = false;
        SDL_UnlockAudioStream(stream);
    }
#endif
}

static void play(Machine *m, int src, const int16_t *pcm, uint32_t frames, Route route, bool display_sync)
{
    if (src == SRC_XA) {
        if (m->last.xa_serial != m->xa_serial) clear_stream(m, SRC_XA);
        m->xa_serial = m->last.xa_serial;
    }
    if (!device || route == ROUTE_MUTE || !frames) return;
    int rate = src == SRC_XA ? (int)m->last.xa_rate : LINK_RATE;
    SDL_AudioStream **stream = &m->stream[src];
    if (!*stream) {
        *stream = bind_stream(rate);
        if (!*stream) return;
#ifdef SHIP_AUDIO_QUEUE_MS
        if (src == SRC_SPU) SDL_SetAudioStreamGetCallback(*stream, sound_request, m);
        if (src == SRC_XA)
            log_printf(stderr, LOG_NEUTRAL, "audio [%s] XA source: %d Hz\n", m->name, rate);
#endif
        if (src == SRC_XA) m->xa_rate = (uint32_t)rate;
    }
    if (src == SRC_XA && m->xa_rate != (uint32_t)rate) {
        SDL_AudioSpec spec = { SDL_AUDIO_S16LE, 2, rate };
        if (!SDL_SetAudioStreamFormat(*stream, &spec, NULL)) return;
        m->xa_rate = (uint32_t)rate;
#ifdef SHIP_AUDIO_QUEUE_MS
        log_printf(stderr, LOG_NEUTRAL, "audio [%s] XA source: %d Hz\n", m->name, rate);
#endif
    }
#ifndef SHIP_AUDIO_QUEUE_MS
    if (SDL_GetAudioStreamQueued(*stream) / 4 > AHEAD_FRAMES) return;
#endif
    SDL_SetAudioStreamGain(*stream, src == SRC_SPU || music ? 1.0f : 0.0f);
    /* Routing writes a copy: the machine's samples stay as emitted, for the comparison. */
    static int16_t routed[LINK_MAX_AUDIO * 2];
    if (route == ROUTE_LEFT || route == ROUTE_RIGHT) {
        int keep = route == ROUTE_LEFT ? 0 : 1;
        for (uint32_t i = 0; i < frames; i++) {
            routed[2 * i + keep] = (int16_t)((pcm[2 * i] + pcm[2 * i + 1]) / 2);
            routed[2 * i + (1 - keep)] = 0;
        }
        pcm = routed;
    }
#ifdef SHIP_AUDIO_QUEUE_MS
    (void)display_sync;
    submit_buffered_sound(m, src, rate, pcm, (int)frames);
#else
    if (display_sync) {
        /* Presentation can block the producer for a refresh. Prime a dry
         * stream with one PAL field plus slack before resuming playback. */
        SDL_LockAudioStream(*stream);
        if (SDL_GetAudioStreamAvailable(*stream) == 0) {
            static const int16_t silence[2 * (LINK_RATE * (AUDIO_LEAD_US / 1000) / 1000)];
            const int pad = SDL_min(rate, LINK_RATE) * (AUDIO_LEAD_US / 1000) / 1000;
            SDL_PutAudioStreamData(*stream, silence, pad * 4);
        }
        SDL_PutAudioStreamData(*stream, pcm, (int)(frames * 4));
        SDL_UnlockAudioStream(*stream);
    } else {
        SDL_PutAudioStreamData(*stream, pcm, (int)(frames * 4));
    }
#endif
}

static void clear_sound(Machine *machines, int count)
{
    for (int i = 0; i < count; i++)
        for (int s = 0; s < SRC_COUNT; s++)
            clear_stream(&machines[i], s);
}

static bool receive_rgb(Machine *m, size_t bytes)
{
    if (bytes && m->classic_rgb) m->classic_rgb->serial = 0;
    m->classic_rgb = NULL;
    if (bytes > m->rgb_cap) {
        uint8_t *p = realloc(m->rgb, bytes);
        if (!p) return false;
        m->rgb = p;
        m->rgb_cap = bytes;
    }
    return io_full(m, m->rgb, bytes, false);
}

static bool receive_scene(Machine *m, const LinkFrame *f, uint32_t last_width, uint32_t last_height)
{
    if (f->scene_bytes && !m->scene && !(m->scene = malloc(LINK_MAX_SCENE))) return false;
    if (f->scene_bytes > LINK_MAX_SCENE || !io_full(m, m->scene, f->scene_bytes, false)) return false;
    if (f->video == LINK_VIDEO_NEW) {
        const uint32_t pitch = f->video_pitch;
        if (!f->rgb24 || !f->width || !f->height ||
            pitch < f->width * 3 || pitch > LINK_MAX_W * 3) return false;
        const size_t video_bytes = (size_t)pitch * f->height;
        if (video_bytes > m->video_cap) {
            uint8_t *p = realloc(m->video, video_bytes);
            if (!p) return false;
            m->video = p;
            m->video_cap = video_bytes;
        }
        if (!io_full(m, m->video, video_bytes, false)) return false;
        m->video_pitch = pitch;
        ++m->video_version;
    } else if (f->video_pitch ||
               (f->video != LINK_VIDEO_NONE &&
                (f->video != LINK_VIDEO_HELD || !m->video_pitch || !f->rgb24 ||
                 f->width != last_width || f->height != last_height))) {
        return false;
    } else if (f->video == LINK_VIDEO_NONE) {
        m->video_pitch = 0;
    }
    if (!f->ok) {
        log_printf(stderr, LOG_DIFFERENCE, "[%c] stopped: %s\n", tag_of(m), f->detail);
        return false;
    }
    return true;
}

static bool receive(Machine *m, Route route, const Demo *playback, bool display_sync)
{
    const uint32_t last_width = m->last.width, last_height = m->last.height;
    const uint32_t previous_frame = m->last.frame;
    if (!io_full(m, &m->last, sizeof m->last, false)) {
        log_printf(stderr, LOG_DIFFERENCE, "[%c] the machine went away\n", tag_of(m));
        return false;
    }
    if (m->last.width > LINK_MAX_W || m->last.height > LINK_MAX_H ||
        m->last.picture > LINK_PICTURE_NONE) return false;
    m->hash_valid = false;
    if (m->last.frame != previous_frame || m->last.physics_steps) {
        const uint64_t now = SDL_GetTicksNS();
        if (m->last.frame != previous_frame) rate_push(&m->frames, now);
        for (uint32_t step = 0; step < m->last.physics_steps; ++step) rate_push(&m->physics, now);
    }
    const size_t bytes = m->last.picture == LINK_PICTURE_RGB ? (size_t)m->last.width * m->last.height * 3 : 0;
    if (!receive_rgb(m, bytes)) return false;
    const uint32_t frames[SRC_COUNT] = { m->last.spu_frames, m->last.cd_frames, m->last.xa_frames };
    const bool mute = demo_frame_hidden(playback, m->entered, &m->last);
    for (int s = 0; s < SRC_COUNT; s++) {
        if (!m->pcm[s] && !(m->pcm[s] = malloc(LINK_MAX_AUDIO * 4))) return false;
        if (frames[s] > LINK_MAX_AUDIO || !io_full(m, m->pcm[s], frames[s] * 4, false)) return false;
        if (!mute) play(m, s, m->pcm[s], frames[s], route, display_sync);
    }
    if (m->last.semantic_bytes && !m->semantic && !(m->semantic = malloc(LINK_MAX_SEMANTIC))) return false;
    if (m->last.semantic_bytes > LINK_MAX_SEMANTIC || !io_full(m, m->semantic, m->last.semantic_bytes, false))
        return false;
    if (m->last.spu_writes && !m->spu_writes && !(m->spu_writes = malloc(LINK_MAX_SPU_WRITES * sizeof *m->spu_writes)))
        return false;
    if (m->last.spu_writes > LINK_MAX_SPU_WRITES
        || !io_full(m, m->spu_writes, m->last.spu_writes * sizeof *m->spu_writes, false))
        return false;
    if (m->last.spu_state_bytes && !m->spu_state && !(m->spu_state = malloc(LINK_MAX_SPU_STATE))) return false;
    if (m->last.spu_state_bytes > LINK_MAX_SPU_STATE || !io_full(m, m->spu_state, m->last.spu_state_bytes, false))
        return false;
    if (!receive_scene(m, &m->last, last_width, last_height)) return false;
    const unsigned count = m->last.menu_glyphs;
    if (count > LINK_MENU_GLYPHS) return false;
    if (count || m->last.menu_view) {
        if (!m->menu && !(m->menu = malloc(sizeof *m->menu))) return false;
        const size_t menu_bytes = link_menu_bytes(count, m->last.menu_view);
        if (!io_full(m, m->menu, menu_bytes, false)) return false;
        for (unsigned i = 0; i < count; ++i) {
            const LinkMenuGlyph *g = &m->menu->glyphs[i];
            if (!g->w || !g->h || g->shape >= LINK_MENU_SHAPES || g->style >= LINK_MENU_STYLES ||
                !m->menu->shapes[g->shape].width || m->menu->shapes[g->shape].width > 32 ||
                g->x > LINK_MAX_W || g->y > LINK_MAX_H) return false;
        }
    }
    if (m->last.game_flags & LINK_GAME_PLAY_RECORDING &&
        (!io_full(m, m->recording_name, sizeof m->recording_name, false) ||
         !memchr(m->recording_name, 0, sizeof m->recording_name))) return false;
    if (!m->last.race_setup) return true;
    if (!io_full(m, &m->race_setup, sizeof m->race_setup, false)) return false;
    const uint32_t ghost_bytes = m->race_setup.ghost_bytes;
    if (ghost_bytes > LINK_TRIAL_MAX_BYTES) return false;
    if (ghost_bytes > m->race_ghost_cap) {
        uint8_t *ghost = realloc(m->race_ghost, ghost_bytes);
        if (!ghost) return false;
        m->race_ghost = ghost;
        m->race_ghost_cap = ghost_bytes;
    }
    return io_full(m, m->race_ghost, ghost_bytes, false);
}

/* ---- the window --------------------------------------------------------- */

static void window_size(const Config *cfg, int *w, int *h)
{
    *w = 512 * cfg->scale;
    *h = 384 * cfg->scale;
}

static void set_fullscreen(SDL_Window *window, Config *cfg, bool fullscreen)
{
#if defined(__SWITCH__) || defined(__ANDROID__)
    (void)window, (void)cfg, (void)fullscreen; /* the window is the screen */
#elif defined(__EMSCRIPTEN__)
    /* Emscripten restyles and resizes the canvas before the browser decides,
     * and keeps it so when the browser refuses (no recent key press or
     * click). The page asks for the screen itself; cfg follows the outcome. */
    (void)window, (void)cfg;
    ship_web_set_fullscreen(fullscreen);
#else
    if (SDL_SetWindowFullscreen(window, fullscreen))
        cfg->fullscreen = fullscreen;
    else
        log_printf(stderr, LOG_WARNING, "fullscreen: %s\n", SDL_GetError());
#endif
}

static void apply_window_size(SDL_Window *window, const Config *cfg)
{
#if defined(__SWITCH__) || defined(__ANDROID__)
    (void)window, (void)cfg;
#else
    int w, h;
    window_size(cfg, &w, &h);
    SDL_SetWindowSize(window, w, h);
#endif
}

static uint64_t refresh_period(SDL_Window *window)
{
    const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
    if (mode && mode->refresh_rate_numerator > 0 && mode->refresh_rate_denominator > 0)
        return SDL_NS_PER_SECOND * (uint64_t)mode->refresh_rate_denominator / mode->refresh_rate_numerator;
    return (uint64_t)(SDL_NS_PER_SECOND / (mode && mode->refresh_rate > 0 ? (double)mode->refresh_rate : 60));
}

static uint64_t r_present_period(RFpsMode mode, uint64_t field_period, uint64_t refresh, bool vsync)
{
    switch (mode) {
    case R_FPS_PAL: return 2 * field_period;
    case R_FPS_60: return SDL_NS_PER_SECOND / 60;
    case R_FPS_120: return SDL_NS_PER_SECOND / 120;
    case R_FPS_144: return SDL_NS_PER_SECOND / 144;
    case R_FPS_240: return SDL_NS_PER_SECOND / 240;
    case R_FPS_UNCAPPED: return 0;
    default: return vsync ? 0 : refresh;
    }
}

static bool r_menu_picture(const LinkFrame *frame)
{
    return frame->pause_picture ||
           (frame->phase == PHASE_MENU && frame->screen != UINT32_MAX && !frame->loading && !frame->rgb24);
}

static int r_grid_width(int width, float horizontal, int texture_limit)
{
    return SDL_clamp((int)SDL_roundf(width / horizontal), 1, texture_limit);
}

static int r_raster_limit(int width, int height, int texture_limit)
{
    return SDL_clamp(texture_limit / SDL_max(width, height), 1, R_SCALE_MAX);
}

/* -1 shows every cell side by side, the first machine heard on the left;
 * else that cell alone, with its machine's sound. */
static Route route_for(const ViewList *view, int focus, int index)
{
    if (focus < 0) return index == 0 ? ROUTE_LEFT : ROUTE_RIGHT;
    return (int)view->cells[focus].machine == index ? ROUTE_STEREO : ROUTE_MUTE;
}

/* The machine with the least advanced seam other than `self`, so a cell knows
 * whether it is waiting for the others. */
static const Machine *slowest_other(const Machine *machines, int count, int self)
{
    const Machine *other = NULL;
    for (int i = 0; i < count; i++) {
        if (i == self) continue;
        if (!other || machines[i].seam < other->seam) other = &machines[i];
    }
    return other;
}

static const char *scanout_name(const Machine *machine)
{
    return machine->kind == MACHINE_E ? "e" : "l";
}

static const char *cell_name(const ViewList *view, const Machine *machines, int cell)
{
    const ViewCell *v = &view->cells[cell];
    return v->r ? "r" : v->classic ? "c" : scanout_name(&machines[v->machine]);
}

static char cell_tag(const ViewList *view, const Machine *machines, int cell)
{
    const char *name = cell_name(view, machines, cell);
    return (char)toupper((unsigned char)name[0]);
}

#if !defined(__EMSCRIPTEN__) && !defined(__ANDROID__) && !defined(__SWITCH__)
/* The taskbar and dock icon; Windows also gets it from the .exe resource. */
static void set_window_icon(SDL_Window *window)
{
    static const unsigned char png[] = {
#include "icon/ship3out_png.inc"
    };
    SDL_Surface *icon = SDL_LoadPNG_IO(SDL_IOFromConstMem(png, sizeof png), true);
    if (!icon || !SDL_SetWindowIcon(window, icon))
        log_printf(stderr, LOG_DIFFERENCE, "window icon: %s\n", SDL_GetError());
    SDL_DestroySurface(icon);
}
#endif

static void set_window_title(SDL_Window *window, const Machine *machines, const ViewList *view, int focus)
{
    char title[256];
    if (focus >= 0)
        snprintf(title, sizeof title, "ship3out - %s", cell_name(view, machines, focus));
    else {
        int at = snprintf(title, sizeof title, "ship3out");
        for (unsigned c = 0; c < view->cell_count && at > 0 && (size_t)at < sizeof title; c++)
            at += snprintf(title + at, sizeof title - (size_t)at, " - %s", cell_name(view, machines, (int)c));
    }
    SDL_SetWindowTitle(window, title);
}

/* Where a picture goes in a cell, which is the whole cell under ASPECT_OFF. */
static int flex_top(int oh)
{
#ifdef __ANDROID__
    const int top = SDL_GetAtomicInt(&android_flex_top);
    return top > oh / 4 && top < oh ? top : 0;
#else
    (void)oh;
    return 0;
#endif
}

static SDL_FRect fit(SDL_FRect cell, AspectMode aspect)
{
    if (aspect == ASPECT_OFF) return cell;
    float ratio = aspect == ASPECT_4_3 ? 4.0f / 3.0f : 16.0f / 9.0f;
    float fw = cell.w, fh = cell.w / ratio;
    if (fh > cell.h) { fh = cell.h; fw = cell.h * ratio; }
    return (SDL_FRect){ cell.x + (cell.w - fw) / 2, cell.y + (cell.h - fh) / 2, fw, fh };
}

static unsigned r_view_box_limit(SDL_Renderer *renderer, AspectMode aspect, int width, int height, int texture_limit,
                                 SDL_FRect *viewport)
{
    int w, h;
    if (!SDL_GetRenderOutputSize(renderer, &w, &h) || w <= 0 || h <= 0) return 1;
    const SDL_FRect at = fit((SDL_FRect){0, 0, w, h}, aspect);
    if (viewport) *viewport = at;
    const int grid = r_grid_width(width, (4 * at.h) / (3 * at.w), texture_limit);
    return SDL_min(R_SCALE_MAX, 2 * r_raster_limit(grid, height, texture_limit));
}

/* GooseStation's FMV Zoom 16:9: center-crop 24-bit scanout in picture
 * pixels, before the window applies the aspect ratio. */
static bool movie_crop(const LinkFrame *frame, AspectMode aspect, SDL_FRect *source)
{
    if (aspect != ASPECT_16_9 || !frame->rgb24) return false;
    const uint32_t height = (frame->width * 9 + 8) / 16;
    if (!height || height >= frame->height) return false;
    *source = (SDL_FRect){ 0, (float)((frame->height - height) / 2),
                         (float)frame->width, (float)height };
    return true;
}

/* Screen positioning translates the finished picture, not the camera or the
 * aspect fit. Clip it to the original fit so it cannot enter another view. */
static bool render_picture(SDL_Renderer *renderer, SDL_Texture *picture, const SDL_FRect *source,
                           SDL_FRect destination, SDL_FRect area, const LinkFrame *frame, bool responsive)
{
    if ((!frame->screen_offset[0] && !frame->screen_offset[1]) || !frame->width || !frame->height || frame->rgb24)
        return SDL_RenderTexture(renderer, picture, source, &destination);
    const float width = responsive ? (4 * area.h / 3) : area.w;
    destination.x += SDL_clamp(frame->screen_offset[0], -16, 16) * width / frame->width;
    destination.y += SDL_clamp(frame->screen_offset[1], -16, 16) * area.h / frame->height;
    const SDL_Rect clip = {SDL_ceilf(area.x), SDL_ceilf(area.y), SDL_floorf(area.w), SDL_floorf(area.h)};
    SDL_SetRenderClipRect(renderer, &clip);
    const bool drawn = SDL_RenderTexture(renderer, picture, source, &destination);
    SDL_SetRenderClipRect(renderer, NULL);
    return drawn;
}

/* SDL's renderers have no 24-bit texture: SDL stores RGB24 in the renderer's
 * first format and converts with a generic blit on every upload. Where that
 * is BGRA32, write those same bytes directly. */
static SDL_PixelFormat picture_format(SDL_Renderer *renderer)
{
    const SDL_PixelFormat *formats = SDL_GetPointerProperty(SDL_GetRendererProperties(renderer),
                                                            SDL_PROP_RENDERER_TEXTURE_FORMATS_POINTER, NULL);
    if (!formats || formats[0] != SDL_PIXELFORMAT_BGRA32) return SDL_PIXELFORMAT_RGB24;
    for (const SDL_PixelFormat *f = formats; *f != SDL_PIXELFORMAT_UNKNOWN; ++f)
        if (*f == SDL_PIXELFORMAT_RGB24) return SDL_PIXELFORMAT_RGB24;
    return SDL_PIXELFORMAT_BGRA32;
}

/* Packed RGB rows to BGRA32 rows `pitch` bytes apart. */
static void picture_rows(uint8_t *pixels, int pitch, const uint8_t *rgb, int w, int h)
{
    for (int y = 0; y < h; ++y) {
        const uint8_t *src = rgb + (size_t)y * (size_t)w * 3;
        uint8_t *dst = pixels + (size_t)y * (size_t)pitch;
        int x = 0;
#ifdef __ARM_NEON
        /* Sixteen pixels per step, deinterleaved and reinterleaved. */
        const uint8x16_t opaque = vdupq_n_u8(255);
        for (; x + 16 <= w; x += 16, src += 48, dst += 64) {
            const uint8x16x3_t in = vld3q_u8(src);
            const uint8x16x4_t out = { { in.val[2], in.val[1], in.val[0], opaque } };
            vst4q_u8(dst, out);
        }
#endif
        for (; x < w; ++x, src += 3, dst += 4) {
            dst[0] = src[2];
            dst[1] = src[1];
            dst[2] = src[0];
            dst[3] = 255;
        }
    }
}

static bool upload_picture(SDL_Texture *texture, const uint8_t *rgb, int w, int h)
{
    if (texture->format != SDL_PIXELFORMAT_BGRA32)
        return SDL_UpdateTexture(texture, NULL, rgb, w * 3);
    void *pixels;
    int pitch;
    if (!SDL_LockTexture(texture, NULL, &pixels, &pitch)) return false;
    picture_rows(pixels, pitch, rgb, w, h);
    SDL_UnlockTexture(texture);
    return true;
}

static bool draw(SDL_Renderer *renderer, Machine *m, SDL_FRect cell, AspectMode aspect,
                 MenuTouchPicture *touch, bool upload, uint32_t display)
{
    const unsigned scale = m->classic_rgb ? m->classic_rgb->scale : 1;
    const int w = (int)(m->last.width * scale), h = (int)(m->last.height * scale);
    if (!w || !h || !m->rgb) return false;
    if (!m->texture || w != m->tex_w || h != m->tex_h) {
        if (m->texture) SDL_DestroyTexture(m->texture);
        m->texture = SDL_CreateTexture(renderer, picture_format(renderer), SDL_TEXTUREACCESS_STREAMING, w, h);
        if (!m->texture) return false;
        SDL_SetTextureScaleMode(m->texture, SDL_SCALEMODE_NEAREST);
        /* RGB24's default: the picture replaces what is under it. */
        SDL_SetTextureBlendMode(m->texture, SDL_BLENDMODE_NONE);
        m->tex_w = w;
        m->tex_h = h;
        upload = true;
    }
    if (upload) {
        m->tex_display = 0;
        if (!upload_picture(m->texture, m->rgb, w, h)) return false;
        m->tex_display = display;
    }
    SDL_FRect source;
    if (!render_picture(renderer, m->texture, movie_crop(&m->last, aspect, &source) ? &source : NULL,
                        cell, cell, &m->last, false)) return false;
    if (m->kind == MACHINE_G) {
        SDL_FRect layout = cell;
        layout.x += SDL_clamp(m->last.screen_offset[0], -16, 16) * cell.w / m->last.width;
        layout.y += SDL_clamp(m->last.screen_offset[1], -16, 16) * cell.h / m->last.height;
        menu_ink_draw(&classic_menu, renderer, m->texture, cell, layout, &m->last, m->menu);
        if (touch) menu_touch_picture(touch, cell, layout, &m->last, m->menu);
    }
    return true;
}

typedef enum { AT_TOP_LEFT, AT_TOP_RIGHT, AT_BOTTOM } TextAt;

/* SDL's debug font is 8x8 render units, unreadable in a half-window cell
 * unless scaled up for the text and put back afterwards.  Bottom bars stack
 * upwards by row. */
static void text_box(SDL_Renderer *renderer, SDL_FRect cell, TextAt at, int row, const char *text)
{
    const float zoom = 1.5f, glyph = SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE * zoom;
    const float pad = 1.5f * zoom; /* the 3 units of border the 2x text carried */
    float w = at == AT_BOTTOM ? cell.w
                              : (float)SDL_utf8strlen(text) * glyph + 2.0f * pad,
          h = glyph + 2.0f * pad;
    SDL_FRect bar = { at == AT_TOP_RIGHT ? cell.x + cell.w - w : cell.x,
                      at == AT_BOTTOM ? cell.y + cell.h - h * (float)(row + 1) : cell.y, w, h };
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 170);
    SDL_RenderFillRect(renderer, &bar);
    SDL_SetRenderDrawColor(renderer, 255, 220, 80, 255);
    SDL_SetRenderScale(renderer, zoom, zoom);
    SDL_RenderDebugText(renderer, (bar.x + pad) / zoom, (bar.y + pad) / zoom, text);
    SDL_SetRenderScale(renderer, 1.0f, 1.0f);
}

/* Top left: new pictures and measured game physics steps per second.
 * Top right: machine and its frame, counted from the line once reached.
 * Bottom: pause/hold and desync diagnostics. */
static void overlay(SDL_Renderer *renderer, SDL_FRect cell, const Machine *m, double fps,
                    char tag, const char *const *lines, int n)
{
    uint64_t now = SDL_GetTicksNS();
    char text[64];
    osd_rate_text(text, sizeof text, fps, m->kind == MACHINE_G ? rate_hz(&m->physics, now) : -1);
    text_box(renderer, cell, AT_TOP_LEFT, 0, text);
    if (m->part == DEMO_RACE)
        snprintf(text, sizeof text, "%c·%u/%u", tag, m->last.frame - m->line_frame, m->last.frame);
    else
        snprintf(text, sizeof text, "%c·%u", tag, m->last.frame);
    text_box(renderer, cell, AT_TOP_RIGHT, 0, text);
    for (int i = 0, row = 0; i < n; i++)
        if (lines[i] && *lines[i]) text_box(renderer, cell, AT_BOTTOM, row++, lines[i]);
}

static void cell_note(char *out, size_t n, const Machine *m, const Machine *other, bool paused, bool turbo)
{
    const char *where = NULL;
    if (m->part == DEMO_BOOT) where = "BOOTING";
    else if (other && m->seam > other->seam)
        where = m->part == DEMO_RACE ? "HOLDING AT THE LINE" : "AT THE MENU - WAITING";
    else if (m->part == DEMO_MENU) where = "IN THE MENU";
    const char *parts[] = { paused ? "PAUSED" : NULL, turbo && !paused ? "TURBO" : NULL, where };
    size_t at = 0;
    out[0] = 0;
    for (size_t i = 0; i < sizeof parts / sizeof *parts && at < n; i++)
        if (parts[i] && *parts[i]) at += (size_t)snprintf(out + at, n - at, "%s%s", at ? " - " : "", parts[i]);
}

static bool write_ppm(const char *path, const Machine *m)
{
    if (m->last.picture != LINK_PICTURE_RGB) return false;
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    fprintf(f, "P6\n%u %u\n255\n", m->last.width, m->last.height);
    size_t n = (size_t)m->last.width * m->last.height * 3;
    bool ok = fwrite(m->rgb, 1, n, f) == n;
    return fclose(f) == 0 && ok;
}

static bool write_rgb_shot(const char *path, const Machine *m)
{
    if (!m->classic_rgb && m->last.picture != LINK_PICTURE_RGB) return false;
    const unsigned scale = m->classic_rgb ? m->classic_rgb->scale : 1;
    return ship_shot_png(path, m->last.width * scale, m->last.height * scale, 3, m->rgb);
}

static bool write_shot(const char *dir, const Machine *m, const char *name)
{
    char path[1024];
    int len = snprintf(path, sizeof path, "%s/%s-%u.png", dir, name, m->last.frame);
    if (len >= 0 && len < (int)sizeof path && SDL_CreateDirectory(dir) &&
        ((m->kind == MACHINE_G && menu_ink_shot(&classic_menu, path, m->last.frame)) ||
         write_rgb_shot(path, m))) return true;
    log_printf(stderr, LOG_DIFFERENCE, "cannot write %s/%s-%u.png\n", dir, name, m->last.frame);
    return false;
}

/* R's picture read back from its target. */
static bool write_r_shot(RGpu *r, const char *dir, uint32_t frame)
{
    char path[1024];
    int len = snprintf(path, sizeof path, "%s/r-%u.png", dir, frame);
    if (len < 0 || len >= (int)sizeof path) {
        log_printf(stderr, LOG_DIFFERENCE, "cannot write %s/r-%u.png: path too long\n", dir, frame);
        return false;
    }
    if (SDL_CreateDirectory(dir) &&
        (menu_ink_shot(&remastered_menu, path, frame) || r_gpu_shot(r, path))) return true;
    log_printf(stderr, LOG_DIFFERENCE, "cannot write %s: %s\n", path, SDL_GetError());
    return false;
}

/* Whether machine `index`'s own picture is on view; an R cell shows R's. */
static bool picture_on_view(const ViewList *view, int focus, int index)
{
    for (unsigned c = 0; c < view->cell_count; c++)
        if ((focus < 0 || focus == (int)c) && !view->cells[c].r && !view->cells[c].classic &&
            (int)view->cells[c].machine == index)
            return true;
    return false;
}

/* One picture divergence: both machines as they drew the frame it began on,
 * so the pair can be diffed afterwards.  Named by episode, so a run's files
 * sort in the order the desyncs happened: e001-E.ppm, e001-G.ppm. */
static void desync_shoot(const char *dir, unsigned n, const Machine *ref, const Machine *port, uint32_t race)
{
    char path[1024];
    for (int i = 0; i < 2; i++) {
        const Machine *m = i ? port : ref;
        if (!m->last.width) continue;
        snprintf(path, sizeof path, "%s/e%03u-%c.ppm", dir, n, tag_of(m));
        if (write_ppm(path, m)) printf("wrote %s\n", path);
        else log_printf(stderr, LOG_DIFFERENCE, "cannot write %s\n", path);
    }
    snprintf(path, sizeof path, "%s/index.txt", dir);
    FILE *f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "e%03u race %u frames %u %u\n", n, race, ref->last.frame, port->last.frame);
    fclose(f);
}

/* A comparison can render the endpoint before the window needs it. Keep
 * the RGB result and texture upload state separate, including across F7. */
static bool render_classic(ClassicCache *cache, Machine *out, const DecodedScene *scene, double blend,
                           bool pal, ColourMode color, unsigned requested, int texture_limit)
{
    const uint32_t w = out->last.width, h = out->last.height;
    if (!w || !h) return false;
    const unsigned limit = texture_limit > 0 ? texture_limit / SDL_max(w, h) : CLASSIC_SCALE_MAX;
    const unsigned scale = SDL_min(requested, limit);
    if (!scale) return false;
    if (scale < requested && (cache->requested != requested || cache->scale != scale))
        log_printf(stderr, LOG_WARNING, "[C] %ux raster limited to %ux by GPU texture size\n", requested, scale);
    if (cache->serial == scene->held && cache->epoch == scene->resource_epoch &&
        cache->motion == scene->motion_version && cache->texture == scene->texture_version &&
        cache->blend == blend && cache->pal == pal && cache->color == color &&
        cache->width == w && cache->height == h && cache->scale == scale) {
        cache->requested = requested;
        out->classic_rgb = cache;
        return true;
    }
    const size_t bytes = (size_t)w * h * 3 * scale * scale;
    if (out->rgb_cap < bytes) {
        uint8_t *rgb = realloc(out->rgb, bytes);
        if (!rgb) return false;
        out->rgb = rgb;
        out->rgb_cap = bytes;
    }
    if (!classic_present_picture(&cache->renderer, scene, blend, pal, color, out->rgb, w, h, scale)) return false;
    *cache = (ClassicCache){.renderer = cache->renderer, .serial = scene->held, .epoch = scene->resource_epoch,
                       .scene = scene, .native = cache->native, .native_cap = cache->native_cap,
                       .requested = requested, .scale = scale,
                       .motion = scene->motion_version, .texture = scene->texture_version,
                       .blend = blend, .pal = pal, .color = color, .width = w, .height = h, .dirty = true};
    out->classic_rgb = cache;
    return true;
}

typedef struct {
    unsigned compared, different;
    uint64_t pixels;
} ClassicComparison;

static void compare_classic(ClassicComparison *stats, const Machine *m, const uint8_t *replay, const char *dir)
{
    const unsigned w = m->last.width, h = m->last.height;
    const size_t bytes = (size_t)w * h * 3;
    stats->compared++;
    if (!memcmp(m->rgb, replay, bytes)) return;
    const bool first = stats->different++ == 0;
    uint8_t *diff = first ? malloc(bytes) : NULL;
    unsigned pixels = 0;
    for (size_t i = 0; i < bytes; i += 3) {
        const bool changed = memcmp(m->rgb + i, replay + i, 3) != 0;
        pixels += changed;
        if (diff) memset(diff + i, changed ? 255 : 0, 3);
    }
    stats->pixels += pixels;
    if (!first) return;
    log_printf(stderr, LOG_DIFFERENCE, "L vs C: first difference at G frame %u, differing pixels: %u\n",
               m->last.frame, pixels);
    const char *names[] = {"l", "c", "diff"};
    const uint8_t *images[] = {m->rgb, replay, diff};
    for (unsigned i = 0; i < 3; i++) {
        char path[1024];
        if (snprintf(path, sizeof path, "%s/l-c-%u-%s.png", dir, m->last.frame, names[i]) >= (int)sizeof path ||
            !images[i] || !ship_shot_png(path, w, h, 3, images[i]))
            log_printf(stderr, LOG_DIFFERENCE, "cannot write %s\n", path);
        else printf("wrote %s\n", path);
    }
    free(diff);
}

/* Replace the previous run's capture pairs without touching other files. */
static void wipe_shots(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        const char *name = e->d_name;
        if (strcmp(name, "index.txt")) {
            if (name[0] != 'e') continue;
            const size_t digits = strspn(name + 1, "0123456789");
            const char *tag = name + 1 + digits;
            if (!digits || strlen(tag) != 6 || tag[0] != '-' || strcmp(tag + 2, ".ppm")) continue;
        }
        char path[1024];
        if (snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path) continue;
        if (remove(path)) log_printf(stderr, LOG_DIFFERENCE, "cannot remove %s\n", path);
    }
    closedir(d);
}


static bool in_frames(const FrameRange *r, size_t n, uint32_t frame)
{
    for (size_t i = 0; i < n; i++)
        if (frame >= r[i].lo && frame <= r[i].hi) return true;
    return false;
}

static bool machine_path(char *out, size_t len)
{
#ifndef SHIP_PROCESSES
    return (size_t)snprintf(out, len, "ship3out-machine") < len;
#else
#ifdef __APPLE__
    uint32_t size = (uint32_t)len;
    if (_NSGetExecutablePath(out, &size) != 0) return false;
    char resolved[PATH_MAX];
    if (!realpath(out, resolved)) return false;
    size_t resolved_len = strlen(resolved);
    if (resolved_len >= len) return false;
    memcpy(out, resolved, resolved_len + 1);
#elif defined(__FreeBSD__)
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1 };
    size_t size = len;
    if (sysctl(mib, 4, out, &size, NULL, 0) != 0 || size == 0 || size > len) return false;
    out[size - 1] = 0;
#else
    ssize_t n = readlink("/proc/self/exe", out, len - 1);
    if (n <= 0) return false;
    out[n] = 0;
#endif
    char *slash = strrchr(out, '/');
    if (!slash) return false;
    size_t room = len - (size_t)(slash + 1 - out);
    return (size_t)snprintf(slash + 1, room, "ship3out-machine") < room;
#endif
}

/* --- dev: the harness's window side (wipe/dev.h) ------------------------- */
enum { DEV_MACHINES = MACHINE_COUNT }; /* main's MAX_MACHINES; the reference is machine 0 */
typedef struct {
    char      name[300];
    bool      used, live;
    Machine   machine[DEV_MACHINES];
    pid_t     snapshot[DEV_MACHINES]; /* G's parked process */
    bool      marked;
    DemoMark  mark;
} DevSlot;

typedef enum { DEV_UNTIL_NONE, DEV_UNTIL_FRAME, DEV_UNTIL_RACE, DEV_UNTIL_SCREEN, DEV_UNTIL_PHASE, DEV_UNTIL_MENU,
               DEV_UNTIL_FINISH, DEV_UNTIL_DIFFER } DevUntil;

typedef struct {
    bool      on, live, autopilot, rescue;
    unsigned  warp;      /* `warp` sections per race update; 0 off */
    unsigned  pickup;    /* `pickup` given to port 0's ship; 0 off */
    unsigned  unplugged; /* `unplug` port mask */
    uint32_t  pad;
    int       pad_turns;              /* turns `pad` is held; -1: until the next */
    unsigned  steps;
    DevUntil  until;
    uint32_t  until_value;
    unsigned long until_left;         /* turns `until` may still run */
    uint32_t  until_pictures;         /* `differ`: picture differences when it began */
    char      until_note[DEV_MACHINES][64]; /* and each semantic comparison's note */
    char      until_text[64];
    uint32_t  ask[DEV_MACHINES];      /* DEV_SAVE/DEV_LOAD for each machine's next ask */
    int       saving[DEV_MACHINES];   /* the slot its DEV_SAVE fills, or -1 */
    DevSlot   slot[DEV_SLOTS];
    uint32_t  loads;                  /* snapshots loaded: a race demo being recorded ends at one */
} Dev;

#ifdef SHIP_PROCESSES
/* The window's own state goes back; what belongs to the process and the
 * screen (pid, socket, buffers, sound, the picture on show) stays. */
static void dev_restore_machine(Machine *m, const Machine *saved)
{
    const Machine now = *m;
    *m = *saved;
    m->pid = now.pid;
    m->fd = now.fd;
    m->thread = now.thread;
    m->rgb = now.rgb;
    m->rgb_cap = now.rgb_cap;
    m->classic_rgb = now.classic_rgb;
    m->video = now.video;
    m->video_cap = now.video_cap;
    m->video_version = now.video_version;
    m->video_pitch = now.video_pitch;
    m->last.video = now.last.video;
    m->last.width = now.last.width;
    m->last.height = now.last.height;
    memcpy(m->stream, now.stream, sizeof m->stream);
    m->xa_rate = now.xa_rate;
    m->xa_serial = now.xa_serial;
    m->texture = now.texture;
    m->tex_w = now.tex_w;
    m->tex_h = now.tex_h;
    m->hash_valid = false;
    m->frames = now.frames;
    m->physics = now.physics;
    m->tex_display = 0;
    m->semantic = now.semantic;
    memcpy(m->pcm, now.pcm, sizeof m->pcm);
    m->spu_writes = now.spu_writes;
    m->spu_state = now.spu_state;
    m->scene = now.scene;
    m->race_ghost = now.race_ghost;
    m->race_ghost_cap = now.race_ghost_cap;
}

/* A snapshot is a fork of G's process, so G needs one of its own. */
static bool dev_forks(const Machine *machines, int count)
{
    for (int i = 0; i < count; i++)
        if (machines[i].thread) {
            dev_say("fork-based snapshots need --g-process\n");
            return false;
        }
    return true;
}

static bool dev_busy(const Dev *dev, int count)
{
    for (int i = 0; i < count; i++)
        if (dev->saving[i] >= 0 || dev->ask[i]) {
            dev_say("busy: a save or load has not reached every machine yet\n");
            return true;
        }
    return false;
}

static void dev_save(Dev *dev, const char *name, const Machine *machines, int count, Demo *recording)
{
    if (!dev_forks(machines, count) || dev_busy(dev, count)) return;
    DevSlot *s = NULL;
    for (int i = 0; i < DEV_SLOTS && !s; i++)
        if (dev->slot[i].used && !strcmp(dev->slot[i].name, name)) s = &dev->slot[i];
    for (int i = 0; i < DEV_SLOTS && !s; i++)
        if (!dev->slot[i].used) s = &dev->slot[i];
    if (!s) {
        dev_say("all %d snapshots are taken\n", DEV_SLOTS);
        return;
    }
    for (int i = 0; i < count; i++)
        if (s->used && s->snapshot[i] > 0) kill(s->snapshot[i], SIGKILL);
    const int index = (int)(s - dev->slot);
    snprintf(s->name, sizeof s->name, "%s", name);
    s->used = true;
    s->live = dev->live;
    memcpy(s->machine, machines, (size_t)count * sizeof *machines);
    s->marked = recording && demo_record_mark(recording, &s->mark);
    for (int i = 0; i < count; i++) {
        s->snapshot[i] = 0;
        dev->ask[i] = DEV_SAVE | DEV_SLOT_BITS(index);
        dev->saving[i] = index;
    }
    dev_say("saving %s at frame %u\n", name, machines[0].last.frame);
    if (!recording) return;
    char path[sizeof ((DevSlot *)0)->name + 4];
    snprintf(path, sizeof path, "%s.dmo", name);
    if (demo_record_copy(recording, path)) dev_say("wrote %s\n", path);
    else dev_say("cannot write %s\n", path);
}

static void dev_load(Dev *dev, const char *name, Machine *machines, int count, Demo *recording,
                     Semantic **semantic, bool *semantic_any)
{
    if (!dev_forks(machines, count) || dev_busy(dev, count)) return;
    DevSlot *s = NULL;
    for (int i = 0; i < DEV_SLOTS && !s; i++)
        if (dev->slot[i].used && !strcmp(dev->slot[i].name, name)) s = &dev->slot[i];
    if (!s) {
        dev_say("no snapshot %s\n", name);
        return;
    }
    if (recording && !(s->marked && demo_record_rewind(recording, &s->mark))) {
        dev_say("cannot take the recording back to %s\n", name);
        return;
    }
    for (int i = 0; i < count; i++) {
        Machine *m = &machines[i];
        if (m->kind == MACHINE_G) {
            /* The live process goes; the snapshot forks the one that
             * takes the next ask. */
            kill(m->pid, SIGKILL);
            waitpid(m->pid, NULL, 0);
            kill(s->snapshot[i], SIGUSR1);
        } else {
            dev->ask[i] = DEV_LOAD | DEV_SLOT_BITS(s - dev->slot);
        }
        dev_restore_machine(m, &s->machine[i]);
    }
    dev->live = s->live;
    if (*semantic_any) {
        for (int c = 1; c < count; c++) {
            semantic_free(semantic[c]);
            semantic[c] = NULL;
        }
        *semantic_any = false;
        dev_say("semantic comparison stops at a load\n");
    }
    dev->loads++;
    dev_say("loaded %s: frame %u\n", name, machines[0].last.frame);
}
#endif

/* Picture differences so far, against the reference. */
static uint32_t dev_pictures_differ(const uint32_t *different, int count)
{
    uint32_t n = 0;
    for (int c = 1; c < count; c++) n += different[c];
    return n;
}

static bool dev_until_met(const Dev *dev, const Machine *machines, int count, Semantic *const *semantic,
                          const uint32_t *different)
{
    const Machine *ref = &machines[0];
    switch (dev->until) {
    case DEV_UNTIL_NONE:   return true;
    case DEV_UNTIL_FRAME:  return ref->last.frame >= dev->until_value;
    case DEV_UNTIL_RACE:   return ref->part == DEMO_RACE && ref->race_k >= dev->until_value;
    case DEV_UNTIL_SCREEN: return ref->last.screen == dev->until_value;
    case DEV_UNTIL_PHASE:  return ref->last.phase == dev->until_value;
    case DEV_UNTIL_MENU:   return ref->last.halt != 0;
    case DEV_UNTIL_FINISH: return ref->last.finishes != dev->until_value;
    case DEV_UNTIL_DIFFER:
        if (dev_pictures_differ(different, count) != dev->until_pictures) return true;
        for (int c = 1; c < count; c++) {
            if (!semantic[c]) continue;
            char note[64];
            semantic_note(semantic[c], note, sizeof note);
            /* A passing note counts updates; a failing one is in capitals. */
            if (strncmp(note, "semantic:", 9) && strcmp(note, dev->until_note[c])) return true;
        }
        return false;
    }
    abort();
}

/* `until COND [MAX]`, after the word. */
static bool dev_until_begin(Dev *dev, const char *args, const Machine *machines, int count,
                            Semantic *const *semantic, const uint32_t *different)
{
    static const struct { const char *name; DevUntil until; int base; } conds[] = {
        { "frame", DEV_UNTIL_FRAME, 0 }, { "race", DEV_UNTIL_RACE, 0 }, { "screen", DEV_UNTIL_SCREEN, 16 },
        { "phase", DEV_UNTIL_PHASE, 0 }, { "menu", DEV_UNTIL_MENU, -1 }, { "finish", DEV_UNTIL_FINISH, -1 },
        { "differ", DEV_UNTIL_DIFFER, -1 },
    };
    char cond[16];
    int used = 0;
    if (sscanf(args, " %15s%n", cond, &used) != 1) return false;
    const char *p = args + used;
    char *end;
    for (size_t i = 0; i < sizeof conds / sizeof conds[0]; i++) {
        if (strcmp(cond, conds[i].name)) continue;
        /* `finish` waits for the reference's next completed race. */
        uint32_t value = conds[i].until == DEV_UNTIL_FINISH ? machines[0].last.finishes : 0;
        if (conds[i].base >= 0) {
            value = (uint32_t)strtoul(p, &end, conds[i].base);
            if (end == p) return false;
            p = end;
        }
        unsigned long max = strtoul(p, &end, 0);
        dev->until = conds[i].until;
        dev->until_value = value;
        dev->until_left = end == p ? 100000 : max;
        dev->until_pictures = dev_pictures_differ(different, count);
        for (int c = 1; c < count; c++)
            if (semantic[c]) semantic_note(semantic[c], dev->until_note[c], sizeof dev->until_note[c]);
        snprintf(dev->until_text, sizeof dev->until_text, "%s", args + strspn(args, " "));
        return true;
    }
    return false;
}

/* Signals and FIFO commands, between turns. */
static void dev_turn(Dev *dev, Machine *machines, int count, Demo *recording, Semantic **semantic,
                     const ViewList *view, const Machine *classic_picture,
                     bool *semantic_any, const char *shot_dir, RGpu *r_gpu, uint32_t r_drawn_frame,
                     const uint32_t *different, bool *requested_r, bool *paused, bool *step, bool *running)
{
#ifndef SHIP_PROCESSES
    (void)recording;
    (void)semantic_any;
#endif
    const unsigned signals = dev_signals();
    if (signals & 1) {
        /* The brake: it stops a `step` or `until` and stays paused;
         * otherwise it toggles pause. */
        *paused = dev->steps || dev->until || !*paused;
        if (dev->steps || dev->until) dev_say("stopped\n");
        dev->steps = 0;
        dev->until = DEV_UNTIL_NONE;
        dev_say("%s at frame %u\n", *paused ? "paused" : "running", machines[0].last.frame);
    }
    if (signals & 2) {
        dev->autopilot = !dev->autopilot;
        dev_say("autopilot %s\n", dev->autopilot ? "on" : "off");
    }
    char line[512], word[16], arg[300];
    /* Commands after a `step` or `until` wait for it, so a script can queue
     * them. */
    while (!dev->steps && !dev->until && dev_command(line, sizeof line)) {
        const int n = sscanf(line, "%15s %299s", word, arg);
        unsigned value;
        int turns = 1;
        if (n < 1) continue;
        if (!strcmp(word, "pause")) {
            *paused = true;
            dev_say("paused at frame %u\n", machines[0].last.frame);
        } else if (!strcmp(word, "go")) {
            *paused = false;
        } else if (!strcmp(word, "step")) {
            *paused = true;
            dev->steps = n == 2 ? (unsigned)strtoul(arg, NULL, 0) : 1;
        } else if (!strcmp(word, "until")) {
            if (dev_until_begin(dev, line + 5, machines, count, semantic, different)) *paused = true;
            else dev_say("until what: %s\n", line);
        } else if (!strcmp(word, "echo")) {
            dev_say("%s\n", line + 4 + strspn(line + 4, " "));
        } else if (!strcmp(word, "pad") && sscanf(line, "pad %x %d", &value, &turns) >= 1) {
            dev->pad = value;
            dev->pad_turns = turns > 0 ? turns : -1;
        } else if (!strcmp(word, "autopilot") && n == 2) {
            dev->autopilot = !strcmp(arg, "on");
            dev_say("autopilot %s\n", dev->autopilot ? "on" : "off");
        } else if (!strcmp(word, "pickup") && n == 2 && sscanf(arg, "%u", &value) == 1 && value <= 15) {
            dev->pickup = value;
            dev_say("pickup %u\n", value);
        } else if (!strcmp(word, "warp") && n == 2 && sscanf(arg, "%u", &value) == 1 && value <= 15) {
            dev->warp = value;
            dev_say("warp %u\n", value);
        } else if (!strcmp(word, "unplug") && n == 2 && sscanf(arg, "%u", &value) == 1 && value <= 3) {
            dev->unplugged = value;
            dev_say("unplug %u\n", value);
        } else if (!strcmp(word, "rescue") && n == 2) {
            dev->rescue = !strcmp(arg, "on");
            dev_say("rescue %s\n", dev->rescue ? "on" : "off");
        } else if (!strcmp(word, "view") && n == 2 && (!strcmp(arg, "r") || !strcmp(arg, "c"))) {
            if (requested_r) *requested_r = arg[0] == 'r';
            dev_say(requested_r ? "view %s\n" : "view: only solo game runs with R switch\n", arg);
        } else if (!strcmp(word, "status")) {
            dev_say("%s%s%s%s\n", *paused ? "paused" : "running", dev->live ? ", live" : "",
                    dev->autopilot ? dev->warp ? ", autopilot, warp" : ", autopilot" : dev->pickup ? ", pickup" : "",
                    dev->unplugged ? ", unplugged" : "");
            for (int i = 0; i < count; i++) {
                const Machine *m = &machines[i];
                dev_say("[%c] frame %u phase %u screen %x race frame %u clock %u menu %u pad %04x\n", tag_of(m),
                        m->last.frame, m->last.phase, m->last.screen, m->race_k, m->last.race_clock, m->last.halt,
                        m->sent);
            }
            if (count > 1) dev_say("%u picture differences\n", dev_pictures_differ(different, count));
        } else if (!strcmp(word, "semantic")) {
            bool any = false;
            for (int c = 1; c < count; c++) {
                if (!semantic[c]) continue;
                any = true;
                semantic_report(semantic[c], stdout, false);
                if (dev_reply() && dev_reply() != stdout) semantic_report(semantic[c], dev_reply(), false);
            }
            if (!any) dev_say("no semantic comparison in this run\n");
            fflush(dev_reply());
        } else if (!strcmp(word, "peek") && n == 2) {
            int entity = -1;
            sscanf(line, "%*s %*s %d", &entity);
            unsigned rows = 0;
            for (int c = 1; c < count; c++)
                if (semantic[c] && dev_reply()) rows += semantic_peek(semantic[c], arg, entity, dev_reply());
            if (!rows) dev_say("peek %s: no rows\n", arg);
            fflush(dev_reply());
        } else if (!strcmp(word, "shot")) {
            const char *dir = n == 2 ? arg : shot_dir;
            for (int i = 0; i < count; i++)
                if (picture_on_view(view, -1, i) && machines[i].last.width &&
                    (machines[i].last.picture == LINK_PICTURE_RGB || machines[i].classic_rgb) &&
                    write_shot(dir, &machines[i], scanout_name(&machines[i])))
                    dev_say("wrote %s/%s-%u.png\n", dir, scanout_name(&machines[i]), machines[i].last.frame);
            if (classic_picture && classic_picture->last.width && write_shot(dir, classic_picture, "c"))
                dev_say("wrote %s/c-%u.png\n", dir, classic_picture->last.frame);
            if (r_gpu && r_drawn_frame && write_r_shot(r_gpu, dir, r_drawn_frame))
                dev_say("wrote %s/r-%u.png\n", dir, r_drawn_frame);
        } else if (!strcmp(word, "save") && n == 2) {
#ifndef SHIP_PROCESSES
            dev_say("fork-based snapshots need Linux or macOS\n");
#else
            dev_save(dev, arg, machines, count, recording);
#endif
        } else if (!strcmp(word, "load") && n == 2) {
#ifndef SHIP_PROCESSES
            dev_say("fork-based snapshots need Linux or macOS\n");
#else
            dev_load(dev, arg, machines, count, recording, semantic, semantic_any);
#endif
        } else if (!strcmp(word, "quit")) {
            *running = false;
        } else {
            dev_say("not a command: %s\n", line);
        }
    }
    if (dev->until) {
        if (dev_until_met(dev, machines, count, semantic, different)) {
            dev_say("%s: met at frame %u, race frame %u\n", dev->until_text, machines[0].last.frame, machines[0].race_k);
            dev->until = DEV_UNTIL_NONE;
        } else if (!dev->until_left) {
            dev_say("%s: not met; paused at frame %u\n", dev->until_text, machines[0].last.frame);
            dev->until = DEV_UNTIL_NONE;
        } else {
            dev->until_left--;
            *step = true;
        }
    }
    if (*paused && dev->steps) {
        *step = true;
        dev->steps--;
    }
}

/* The live pad's harness part: a held `pad`, and autopilot's or `pickup`'s
 * Circle pulses (two race frames on, two off) while the reference races. */
static uint32_t dev_live_pad(Dev *dev, const Machine *ref)
{
    uint32_t pad = dev->pad;
    if (dev->pad_turns > 0 && !--dev->pad_turns) dev->pad = 0;
    if ((dev->autopilot || dev->pickup) && ref->part == DEMO_RACE && ref->last.phase == PHASE_RACE && !ref->last.halt
        && ref->race_k >> 1 & 1)
        pad |= PAD_CIRCLE;
    return pad;
}

/* After a turn: the process answering, and the snapshot a save left. */
static void dev_received(Dev *dev, Machine *machines, int count)
{
    for (int i = 0; i < count; i++) {
        Machine *m = &machines[i];
        if (!m->asked) continue;
        if (m->last.pid) m->pid = (pid_t)m->last.pid;
        if (dev->saving[i] < 0 || dev->ask[i]) continue;
        DevSlot *s = &dev->slot[dev->saving[i]];
        s->snapshot[i] = (pid_t)m->last.snapshot;
        dev->saving[i] = -1;
        if (m->kind == MACHINE_G && !s->snapshot[i]) {
            fprintf(stderr, "[%c] dev: no snapshot came back\n", tag_of(m));
            abort();
        }
    }
}

static void dev_close(Dev *dev)
{
#ifdef SHIP_PROCESSES
    for (int i = 0; i < DEV_SLOTS; i++)
        for (int k = 0; k < DEV_MACHINES; k++)
            if (dev->slot[i].used && dev->slot[i].snapshot[k] > 0) kill(dev->slot[i].snapshot[k], SIGKILL);
#else
    (void)dev;
#endif
}
/* --- end dev ------------------------------------------------------------- */

static char replay_card[1024];
/* E stages its own cards. Each non-writing G needs independent images too,
 * so a save followed by a load works within that worker's session. */
static char snapshot_dir[1024], snapshot_files[2][2][1070];

static void remove_card_snapshots(void)
{
    for (unsigned worker = 0; worker < 2; ++worker)
        for (unsigned slot = 0; slot < 2; ++slot)
            if (*snapshot_files[worker][slot]) unlink(snapshot_files[worker][slot]);
    rmdir(snapshot_dir);
}

static bool prepare_card_image(const char *path, unsigned slot, bool snapshot_game, bool snapshot_mirror)
{
    uint8_t image[MC_SIZE];
    if (access(path, F_OK) == 0) {
        if (!mc_read(path, image)) return false;
    } else {
        if (errno != ENOENT) return false;
        mc_format(image);
        if (!mc_save(path, image)) return false;
    }
    for (unsigned worker = 0; worker < 2; ++worker) {
        if (!(worker ? snapshot_mirror : snapshot_game)) continue;
        char *copy = snapshot_files[worker][slot];
        snprintf(copy, sizeof snapshot_files[worker][slot], "%s/%u-" SHIP_CARD_FILENAME,
                 snapshot_dir, worker, slot + 1);
        if (!mc_save(copy, image)) return false;
    }
    return true;
}

static char replay_card_file[sizeof replay_card + sizeof CARD_GAME_FILE];

static void remove_replay_card(void)
{
    unlink(replay_card_file);
    rmdir(replay_card);
}

/* An empty directory of its own under the system's temporary directory. */
static bool make_temp_directory(char *dir, size_t size)
{
#ifdef _WIN32
    const char *temp = getenv("TEMP");
    if (!temp || snprintf(dir, size, "%s\\ship3out-XXXXXX", temp) >= (int)size)
        return false;
    return _mktemp(dir) && _mkdir(dir) == 0;
#else
#ifdef __SWITCH__
    /* The Switch has no temporary directory. */
    if (snprintf(dir, size, "sdmc:/switch/ship3out/replay-card-XXXXXX") >= (int)size) return false;
#elif defined(__ANDROID__)
    config_local_directory(dir, size, "replay-card-XXXXXX");
#else
    if (snprintf(dir, size, "/tmp/ship3out-XXXXXX") >= (int)size) return false;
#endif
    return mkdtemp(dir) != NULL;
#endif
}

#ifndef __EMSCRIPTEN__
static char isolated_data[1024];
#ifdef _WIN32
static HANDLE instance_file = INVALID_HANDLE_VALUE;
#endif

static void remove_isolated_data(void)
{
#ifdef _WIN32
    if (instance_file != INVALID_HANDLE_VALUE) CloseHandle(instance_file);
#endif
    if (!disc_discard_tree(isolated_data))
        fprintf(stderr, "Could not remove temporary data in %s\n", isolated_data);
}
#endif

static bool menu_has_back(const LinkFrame *frame)
{
    return frame->phase == PHASE_MENU || (frame->game_flags & LINK_GAME_WATCHING_RECORDING) ||
        (frame->phase == PHASE_RACE && (frame->halt == 1 || (frame->game_flags & LINK_GAME_RESULTS_MENU)));
}

#ifdef SHIP_TOUCH_PAD
#ifdef __ANDROID__
static float android_touch_left_gap(void)
{
    JNIEnv *env = SDL_GetAndroidJNIEnv();
    if (!env) return 0;
    if ((*env)->PushLocalFrame(env, 2) < 0) {
        (*env)->ExceptionClear(env);
        return 0;
    }
    jobject activity = SDL_GetAndroidActivity();
    jclass cls = activity ? (*env)->GetObjectClass(env, activity) : NULL;
    jmethodID method = cls ? (*env)->GetMethodID(env, cls, "horizontalPixelsPerInch", "()F") : NULL;
    float dpi = method ? (*env)->CallFloatMethod(env, activity, method) : 0;
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        dpi = 0;
    }
    (*env)->PopLocalFrame(env, NULL);
    return dpi > 0 && dpi < 2000 ? dpi * (5.0f / 25.4f) : 0;
}
#endif

static void layout_touch_pad(TouchPad *pad, SDL_Renderer *renderer, const LinkFrame *frame,
                             const Config *cfg, bool analog_available)
{
    int w, h;
    if (!SDL_GetRenderOutputSize(renderer, &w, &h)) return;
    SDL_Rect safe;
    if (!SDL_GetRenderSafeArea(renderer, &safe)) safe = (SDL_Rect){0, 0, w, h};
#ifdef __ANDROID__
    if (flex_top(h)) {
        const int bottom = SDL_max(SDL_GetAtomicInt(&android_flex_bottom), flex_top(h));
        if (bottom < h && safe.y < bottom) {
            safe.h = safe.y + safe.h - bottom;
            safe.y = bottom;
        }
    }
#endif
#ifdef __EMSCRIPTEN__
    const float scale = ship_web_touch_scale();
#else
    const float scale = SDL_GetWindowDisplayScale(SDL_GetRenderWindow(renderer));
#ifdef __ANDROID__
    if (w != pad->width || h != pad->height) pad->left_gap_px = android_touch_left_gap();
#endif
#endif
    touch_pad_configure(pad, w, h, safe, scale > 0 ? scale : 1,
                        menu_has_back(frame) || frame->phase == PHASE_ELSEWHERE,
                        cfg->touch_digital || !analog_available, cfg->touch_overlay);
}
#endif

/* A preset can select the other renderer. Never copy the departing renderer's
 * menu fields over the destination, even while its first picture is pending. */
static bool edit_video(Config *cfg, const LinkSettings *before, const LinkSettings *edit)
{
    const unsigned renderer = timing_profile(&cfg->view);
    VideoProfile *profile = &cfg->video[renderer];
    const bool locked = before->input_devices & LINK_INPUT_SIM_LOCKED;
    if (!locked && edit->video_preset != before->video_preset) {
        const VideoPreset preset = (VideoPreset)(edit->video_preset & ~VIDEO_HAS_CUSTOM);
        return config_select_preset(cfg, preset) == TIMING_R;
    }
    profile->aspect = (AspectMode)edit->aspect;
    profile->color = (ColourMode)edit->dither;
    profile->fps = (RFpsMode)edit->r_fps;
    profile->vsync = R_VSYNC_REQUIRED || !(edit->flags & LINK_SETTINGS_R_VSYNC_OFF);
    profile->input_lag_original = (edit->flags & LINK_SETTINGS_INPUT_LAG_ORIGINAL) != 0;
    if (!locked) profile->steps = (edit->flags & LINK_SETTINGS_SIM_MASK) >> LINK_SETTINGS_SIM_SHIFT;
    if (edit->draw_distance) profile->draw_distance = edit->draw_distance;
    if (edit->r_resolution != before->r_resolution) profile->resolution = edit->r_resolution;
    if (renderer == TIMING_R) profile->box = edit->r_box;
    config_remember_custom(cfg, renderer);
    return edit->flags & LINK_SETTINGS_PRESENTATION ? !(edit->flags & LINK_SETTINGS_PRESENTATION_ORIGINAL)
                                                    : renderer == TIMING_R;
}

static LinkSettings game_settings(const Config *cfg, unsigned box_limit, OsdMode osd_mode, bool turbo,
                                    bool fast_menu, bool live, bool presentation, unsigned pad_count)
{
    uint32_t inputs = LINK_INPUT_ACTION_MENU | LINK_INPUT_CONTROL_SETUP | LINK_INPUT_PLAYER_BRAKES |
        LINK_INPUT_DEVICE_LABELS | LINK_INPUT_ADAPTIVE_PORTS | LINK_INPUT_SPLIT_BINDINGS | LINK_INPUT_UNIFIED_BINDINGS |
        LINK_INPUT_PAIRED_AXES | LINK_INPUT_MAPPINGS | LINK_INPUT_COMPACT_MENU | LINK_INPUT_VIDEO_V3 |
        (live ? LINK_INPUT_RETAIL_TRIAL | (pad_count == 2 ? LINK_INPUT_PLAYER_MENU : 0) : 0);
#if defined(__SWITCH__) || defined(__ANDROID__)
    inputs |= LINK_INPUT_FIXED_DISPLAY;
#endif
    inputs |= LINK_INPUT_CLASSIC_OPTION;
#ifdef SHIP_TOUCH_PAD
    inputs |= LINK_INPUT_TOUCH | ((uint32_t)cfg->touch_overlay << LINK_INPUT_TOUCH_SHIFT) |
        (cfg->touch_digital ? LINK_INPUT_TOUCH_DIGITAL : 0);
#endif
    for (unsigned p = 0; p < 2; p++) {
        const unsigned brakes = (cfg->analog_airbrakes[p] ? LINK_BRAKE_ANALOG : 0) |
            (cfg->trigger_feedback[p] << LINK_BRAKE_FEEDBACK_SHIFT);
        inputs |= brakes << link_brake_shift(p);
    }
    const unsigned renderer = timing_profile(&cfg->view);
    const VideoProfile *profile = &cfg->video[renderer];
    LinkSettings settings = {
        .flags = LINK_SETTINGS_ENABLED | LINK_SETTINGS_CATEGORIES | LINK_SETTINGS_VIDEO_V2 | LINK_SETTINGS_MOVIE_OPTION |
                 LINK_SETTINGS_NAME_EDITOR | LINK_SETTINGS_GAME_MENU |
                 LINK_SETTINGS_MENU_BACK |
                 (cfg->language << LINK_SETTINGS_LANGUAGE_SHIFT) |
                 (presentation ? LINK_SETTINGS_PRESENTATION |
                     (cfg->view.cells[0].r ? 0 : LINK_SETTINGS_PRESENTATION_ORIGINAL) : 0) |
                 (fast_menu ? LINK_SETTINGS_FAST_MENU : 0) |
                 (cfg->view.cells[0].r ? LINK_SETTINGS_R_PROJECTION : 0) |
                 (cfg->fullscreen ? LINK_SETTINGS_FULLSCREEN : 0) |
                 (cfg->music ? LINK_SETTINGS_MUSIC : 0) |
                 (cfg->skip_movies ? LINK_SETTINGS_SKIP_MOVIES : 0) |
                 (turbo ? LINK_SETTINGS_TURBO : 0) | (cfg->recording == RECORD_AUTOSAVED ? LINK_SETTINGS_AUTO_RECORD : 0) |
                 (profile->vsync ? 0 : LINK_SETTINGS_R_VSYNC_OFF) |
                 (live ? LINK_SETTINGS_SIM_RATE | (profile->steps << LINK_SETTINGS_SIM_SHIFT) |
                         LINK_SETTINGS_INPUT_LAG |
                         (profile->input_lag_original ? LINK_SETTINGS_INPUT_LAG_ORIGINAL : 0) : 0),
        .scale = (uint32_t)cfg->scale, .aspect = profile->aspect, .dither = profile->color,
        .draw_distance = cfg->view.cells[0].classic || box_limit ? profile->draw_distance : 0,
        .r_resolution = cfg->view.cells[0].classic ? classic_scale(profile->resolution) : profile->resolution,
        .r_box = profile->box,
        .r_fps = profile->fps, .r_box_limit = box_limit,
        .video_preset = video_match(profile, renderer) | (cfg->has_custom[renderer] ? VIDEO_HAS_CUSTOM : 0),
        .input_devices = inputs | LINK_INPUT_RECORDING_MODES | (cfg->recording == RECORD_OFF ? LINK_INPUT_RECORDING_OFF : 0),
    };
    link_set_osd_mode(&settings, osd_mode);
    return settings;
}

enum { GPU_ADAPTERS_MAX = 2, GPU_ADAPTER_NAME_MAX = 256 };

typedef struct {
    char name[GPU_ADAPTER_NAME_MAX];
    bool low_power; /* SDL's only physical-device choice */
    SDL_GPUDevice *device;
} GpuAdapter;

/* SDL ranks devices itself; the low-power request is its only adapter choice.
 * There is no by-name selector, so the list has at most these two choices. */
static SDL_GPUDevice *create_gpu_device(bool low_power, bool hardware_only)
{
#if defined(__EMSCRIPTEN__) || defined(__SWITCH__) || defined(__ANDROID__)
    (void)hardware_only;
#endif
#ifdef __EMSCRIPTEN__
    (void)low_power; /* the browser owns the adapter */
    return SDL_CreateGPUDevice(R_SHADER_FORMATS, false, NULL);
#elif defined(__ANDROID__)
    (void)low_power;
    SDL_PropertiesID props = SDL_CreateProperties();
    if (!props) return NULL;
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, false);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN, true);
    /* Mali on the Pixel 6 lacks shaderClipDistance. R does not use it. */
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_CLIP_DISTANCE_BOOLEAN, false);
    SDL_GPUDevice *device = SDL_CreateGPUDeviceWithProperties(props);
    SDL_DestroyProperties(props);
    return device;
#elif defined(__SWITCH__)
    (void)low_power;
    return SDL_CreateGPUDevice(R_SHADER_FORMATS, false, NULL);
#else
    SDL_PropertiesID props = SDL_CreateProperties();
    if (!props) return NULL;
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, false);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_PRIVATE_BOOLEAN,
                           (R_SHADER_FORMATS & SDL_GPU_SHADERFORMAT_PRIVATE) != 0);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN,
                           (R_SHADER_FORMATS & SDL_GPU_SHADERFORMAT_SPIRV) != 0);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_DXBC_BOOLEAN,
                           (R_SHADER_FORMATS & SDL_GPU_SHADERFORMAT_DXBC) != 0);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_DXIL_BOOLEAN,
                           (R_SHADER_FORMATS & SDL_GPU_SHADERFORMAT_DXIL) != 0);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_MSL_BOOLEAN,
                           (R_SHADER_FORMATS & SDL_GPU_SHADERFORMAT_MSL) != 0);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_METALLIB_BOOLEAN,
                           (R_SHADER_FORMATS & SDL_GPU_SHADERFORMAT_METALLIB) != 0);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_PREFERLOWPOWER_BOOLEAN, low_power);
    /* A software Vulkan ICD can accept the device and fail during rendering.
     * Filter it before creating the renderer, even when just reserving R for F7. */
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_VULKAN_REQUIRE_HARDWARE_ACCELERATION_BOOLEAN,
                           hardware_only);
    SDL_GPUDevice *device = SDL_CreateGPUDeviceWithProperties(props);
    SDL_DestroyProperties(props);
    return device;
#endif
}

static const char *gpu_device_name(SDL_GPUDevice *device)
{
    const char *name = SDL_GetStringProperty(SDL_GetGPUDeviceProperties(device),
                                             SDL_PROP_GPU_DEVICE_NAME_STRING, NULL);
    return name && *name ? name : "unknown";
}

/* SDL only tells us which device it picked after it creates one.  Keep both of
 * its choices alive: Video Setup names them, and switching reuses them. */
static unsigned open_gpu_adapters(GpuAdapter *out, unsigned cap, bool hardware_only)
{
    if (!out || !cap) return 0;
#if defined(__EMSCRIPTEN__) || defined(__SWITCH__) || defined(__ANDROID__)
    /* Only one adapter is exposed to the game on these platforms. */
    SDL_zero(out[0]);
    out[0].device = create_gpu_device(false, hardware_only);
    if (!out[0].device) return 0;
    SDL_strlcpy(out[0].name, gpu_device_name(out[0].device), sizeof out[0].name);
    return 1;
#else
    unsigned count = 0;
    for (unsigned low_power = 0; low_power < 2 && count < cap; low_power++) {
        SDL_GPUDevice *device = create_gpu_device(low_power != 0, hardware_only);
        if (!device) continue;
        const char *name = gpu_device_name(device);
        bool duplicate = false;
        for (unsigned i = 0; i < count; i++)
            if (!SDL_strcmp(out[i].name, name)) { duplicate = true; break; }
        if (duplicate) {
            SDL_DestroyGPUDevice(device);
            continue;
        }
        SDL_zero(out[count]);
        SDL_strlcpy(out[count].name, name, sizeof out[count].name);
        out[count].low_power = low_power != 0;
        out[count].device = device;
        count++;
    }
    if (!count) SDL_SetError("no SDL GPU device could be created");
    return count;
#endif
}

static void destroy_gpu_adapters(GpuAdapter *adapters, unsigned *count)
{
    if (!adapters || !count) return;
    for (unsigned i = 0; i < *count; i++) {
        if (adapters[i].device) SDL_DestroyGPUDevice(adapters[i].device);
        adapters[i].device = NULL;
    }
    *count = 0;
}

/* The window owns one renderer at a time.  GPU devices are created once and
 * kept; switching only moves the renderer to the other device. */
static bool open_r_renderer(SDL_Window *window, SDL_GPUDevice *device,
                            SDL_Renderer **renderer, RGpu **r_gpu, int *texture_limit,
                            char name[GPU_ADAPTER_NAME_MAX])
{
    if (!device) {
        SDL_SetError("no GPU device");
        return false;
    }
    SDL_Renderer *new_renderer = SDL_CreateGPURenderer(device, window);
    RGpu *new_r = new_renderer ? r_gpu_create(new_renderer) : NULL;
    if (!new_renderer || !new_r) {
        if (new_r) r_gpu_destroy(new_r);
        if (new_renderer) SDL_DestroyRenderer(new_renderer);
        return false;
    }
    SDL_strlcpy(name, gpu_device_name(device), GPU_ADAPTER_NAME_MAX);
    *texture_limit = (int)SDL_GetNumberProperty(SDL_GetRendererProperties(new_renderer),
        SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER, 16384);
    SDL_SetRenderVSync(new_renderer, R_VSYNC_REQUIRED);
    *renderer = new_renderer;
    *r_gpu = new_r;
    return true;
}

/* Move R to the other SDL device choice from the Video Setup row.  A failed
 * switch restores the previous renderer so play continues. */
static bool switch_r_gpu(SDL_Window *window, GpuAdapter *adapters, unsigned count, unsigned index,
                         SDL_GPUDevice **gpu, SDL_Renderer **renderer, RGpu **r_gpu,
                         int *texture_limit, int *selected)
{
    if (index >= count || !adapters[index].device) return false;
    const int previous = *selected;
    char name[GPU_ADAPTER_NAME_MAX];
    r_gpu_destroy(*r_gpu);
    *r_gpu = NULL;
    menu_ink_clear(&classic_menu);
    menu_ink_clear(&remastered_menu);
    SDL_DestroyRenderer(*renderer);
    *renderer = NULL;
    *gpu = NULL;

    if (open_r_renderer(window, adapters[index].device, renderer, r_gpu,
                        texture_limit, name)) {
        *selected = (int)index;
        *gpu = adapters[index].device;
        const char *driver = SDL_GetGPUDeviceDriver(*gpu);
        log_printf(stdout, LOG_NEUTRAL, "R GPU: %s (%s)\n", name, driver ? driver : "unknown");
        return true;
    }
    log_printf(stderr, LOG_WARNING, "cannot use GPU adapter %u (%s): %s\n",
               index, adapters[index].name, SDL_GetError());
    const bool restore = previous >= 0 && (unsigned)previous < count && adapters[previous].device;
    if (!open_r_renderer(window, restore ? adapters[previous].device : NULL,
                         renderer, r_gpu, texture_limit, name)) {
        log_printf(stderr, LOG_DIFFERENCE, "cannot restore R's GPU device: %s\n", SDL_GetError());
        *selected = -1;
        return false;
    }
    *gpu = adapters[previous].device;
    *selected = previous;
    const char *driver = SDL_GetGPUDeviceDriver(*gpu);
    log_printf(stdout, LOG_NEUTRAL, "R GPU: %s (%s)\n", name, driver ? driver : "unknown");
    return false;
}

#ifndef __EMSCRIPTEN__
#ifdef _WIN32
static HANDLE activation_event;
#elif !defined(__ANDROID__) && !defined(__SWITCH__)
static volatile sig_atomic_t activation_requested;
static int instance_fd;
#ifdef SHIP_WAYLAND_ACTIVATION
enum { ACTIVATION_TOKEN_CAPACITY = 1024 };

static void activation_global(void *data, struct wl_registry *registry, uint32_t name,
                              const char *interface, uint32_t version)
{
    (void)version;
    if (!strcmp(interface, xdg_activation_v1_interface.name)) {
        struct xdg_activation_v1 **activation = data;
        *activation = wl_registry_bind(registry, name, &xdg_activation_v1_interface, 1);
    }
}

static void activation_removed(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data;
    (void)registry;
    (void)name;
}

static bool activate_with_launcher_token(SDL_Window *window)
{
    char token[ACTIVATION_TOKEN_CAPACITY];
    const ssize_t size = pread(instance_fd, token, sizeof token, 0);
    if (size < 2 || !*token || !memchr(token, '\0', (size_t)size)) return false;
    const SDL_PropertiesID props = SDL_GetWindowProperties(window);
    struct wl_display *display = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, NULL);
    struct wl_surface *surface = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, NULL);
    if (!display || !surface) return false;
    struct wl_event_queue *queue = wl_display_create_queue(display);
    if (!queue) return false;
    struct wl_registry *registry = wl_display_get_registry(display);
    struct xdg_activation_v1 *activation = NULL;
    if (registry) {
        static const struct wl_registry_listener listener = {activation_global, activation_removed};
        wl_proxy_set_queue((struct wl_proxy *)registry, queue);
        wl_registry_add_listener(registry, &listener, &activation);
        wl_display_roundtrip_queue(display, queue);
        wl_registry_destroy(registry);
    }
    const bool sent = activation != NULL;
    if (sent) {
        xdg_activation_v1_activate(activation, token, surface);
        xdg_activation_v1_destroy(activation);
    }
    wl_event_queue_destroy(queue);
    return sent;
}
#endif

static void request_activation(int signal)
{
    (void)signal;
    activation_requested = 1;
}
#endif

/* The OS releases ownership on exit, including after a crash. */
static int claim_instance(bool activate)
{
#if !defined(__ANDROID__) && !defined(__SWITCH__)
    char directory[1024], lock_path[sizeof directory + sizeof "instance.lock"];
    config_local_directory(directory, sizeof directory, "");
    if (!SDL_CreateDirectory(directory)) return -1;
    SDL_snprintf(lock_path, sizeof lock_path, "%sinstance.lock", directory);
#ifdef _WIN32
    /* Lock the file, not the spelling of the path. Directory junctions,
     * drive aliases and case differences must also share the focus event. */
    wchar_t wide[sizeof lock_path];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, lock_path, -1, wide, SDL_arraysize(wide))) return -1;
    instance_file = CreateFileW(wide, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (instance_file == INVALID_HANDLE_VALUE) return -1;
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(instance_file, &info)) return -1;
    char name[64];
    snprintf(name, sizeof name, "Local\\ship3out-focus-%08lx-%08lx%08lx",
             info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow);
    activation_event = CreateEventA(NULL, FALSE, FALSE, name);
    if (!activation_event) return -1;
    OVERLAPPED offset = {0};
    if (LockFileEx(instance_file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                   0, 1, 0, &offset)) return 1;
    if (GetLastError() != ERROR_LOCK_VIOLATION) return -1;
    return !activate || SetEvent(activation_event) ? 0 : -1;
#else
    instance_fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (instance_fd < 0) return -1;
    struct sigaction action = {.sa_handler = request_activation, .sa_flags = SA_RESTART};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGURG, &action, NULL) < 0) return -1;
    for (;;) {
        struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
        if (fcntl(instance_fd, F_SETLK, &lock) == 0) return 1;
        if (errno != EACCES && errno != EAGAIN) return -1;
        if (!activate) return 0;
        if (fcntl(instance_fd, F_GETLK, &lock) < 0) return -1;
        if (lock.l_type == F_UNLCK) continue;
        if (lock.l_pid <= 0) return -1;
#ifdef SHIP_WAYLAND_ACTIVATION
        const char *token = getenv("XDG_ACTIVATION_TOKEN");
        if (!token || strlen(token) >= ACTIVATION_TOKEN_CAPACITY) token = "";
        const size_t size = strlen(token) + 1;
        if (pwrite(instance_fd, token, size, 0) != (ssize_t)size) return -1;
#endif
        if (kill(lock.l_pid, SIGURG) == 0) return 0;
        if (errno != ESRCH) return -1;
    }
#endif
#else
    (void)activate;
    return 1; /* Android uses singleTask; Switch has one foreground app. */
#endif
}

void ship_poll_activation(SDL_Window *window)
{
#ifdef _WIN32
    if (!activation_event || WaitForSingleObject(activation_event, 0) != WAIT_OBJECT_0) return;
#elif !defined(__ANDROID__) && !defined(__SWITCH__)
    if (!activation_requested) return;
    activation_requested = 0;
#else
    return;
#endif
    if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) SDL_RestoreWindow(window);
#ifdef SHIP_WAYLAND_ACTIVATION
    if (activate_with_launcher_token(window)) return;
#endif
    if (!SDL_RaiseWindow(window))
        log_printf(stderr, LOG_WARNING, "could not focus the active window: %s\n", SDL_GetError());
}
#endif

int main(int argc, char **argv)
{
    Cli cli = {0};
    Config cfg;
    const int status = cli_parse(&cli, &cfg, argc, argv);
    if (status >= 0) return status;
    log_install();
#ifndef __EMSCRIPTEN__
    if (cli.isolated && !cli.data_dir && !cli.list_adapters) {
        if (!make_temp_directory(isolated_data, sizeof isolated_data)) {
            perror("isolated data directory");
            return 1;
        }
        if (!config_data_directory(isolated_data) || atexit(remove_isolated_data)) {
            remove_isolated_data();
            return 1;
        }
    }
    if (!cli.list_adapters) {
        const bool activate = !cli.import_image && !cli.headless;
        const int instance = claim_instance(activate);
        if (instance <= 0) {
            if (instance < 0) log_printf(stderr, LOG_DIFFERENCE, "could not acquire or activate the Ship3out instance\n");
            else if (!activate) {
                log_printf(stderr, LOG_DIFFERENCE, "Data directory already in use; command not run\n");
                return 1;
            }
            return instance < 0;
        }
    }
    const char *import_image = cli.import_image;
    if (import_image) {
        DiscImport job = {0};
        job.lock = SDL_CreateMutex();
        const bool ok = job.lock && disc_import(&job, import_image, cfg.assets);
        if (ok) {
            log_printf(stderr, LOG_NEUTRAL, "imported %s into %s\n", import_image, cfg.assets);
            DiscSource source = {.mode = DISC_SOURCE_EXTRACTED};
            if ((!job.zip && SDL_strlcpy(source.image, import_image, sizeof source.image) >= sizeof source.image) ||
                !disc_source_save(cfg.assets, &source))
                log_printf(stderr, LOG_WARNING, "could not remember the imported disc source\n");
        } else log_printf(stderr, LOG_DIFFERENCE, "import failed: %s\n", job.lock ? job.error : SDL_GetError());
        SDL_DestroyMutex(job.lock);
        return ok ? 0 : 1;
    }
#endif
    if (*cfg.video_driver) SDL_SetHint(SDL_HINT_VIDEO_DRIVER, cfg.video_driver);
    if (*cfg.audio_driver) SDL_SetHint(SDL_HINT_AUDIO_DRIVER, cfg.audio_driver);
#if defined(__linux__) && !defined(__ANDROID__)
    /* Don't let SDL retry software Vulkan for the setup window or CPU pictures.
     * A user-supplied SDL_RENDER_DRIVER takes precedence over these defaults. */
    if (!cli.headless) {
#ifdef __arm__
        SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER, "opengles2,opengl,software", SDL_HINT_DEFAULT);
#else
        SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER, "opengl,opengles2,software", SDL_HINT_DEFAULT);
#endif
    }
#endif
    char screenshots[1024], recordings[1024];
    config_local_directory(screenshots, sizeof screenshots, "screenshots");
    if (cli.recordings_dir) SDL_strlcpy(recordings, cli.recordings_dir, sizeof recordings);
    else config_local_directory(recordings, sizeof recordings, "recordings");
    const char *shot = cli.shot, *shot_dir = cli.shot_dir ? cli.shot_dir : screenshots;
    const char *record_path = cli.record, *play_path = cli.replay;
    const char *perf_path = cli.perf_csv, *desync_dir = cli.desync_dir, *dev_fifo = cli.dev_fifo;
    FrameRange *shot_frames = cli.ranges;
    const size_t shot_frame_n = cli.range_count;
    const unsigned long frames_wanted = cli.frames;
    const bool verbose = cli.verbose, force_legacy = cli.legacy, no_checkpoints = cli.no_verify;
    const unsigned race_view_defaults = cli.race_view;
    VideoProfile *const classic = &cfg.video[TIMING_C], *const r_profile = &cfg.video[TIMING_R];
    int classic_cell = -1;
    for (unsigned i = 0; i < cfg.view.cell_count; i++) {
        if (cfg.view.cells[i].classic) classic_cell = (int)i;
    }
    VideoProfile *profile = &cfg.video[timing_profile(&cfg.view)];
    bool turbo = cfg.turbo;

    if (cli.list_adapters) {
        bool video_ready = SDL_Init(SDL_INIT_VIDEO);
#ifndef __EMSCRIPTEN__
        if (!video_ready) {
            SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
            video_ready = SDL_Init(SDL_INIT_VIDEO);
        }
        if (!video_ready) {
            SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
            video_ready = SDL_Init(SDL_INIT_VIDEO);
        }
#endif
        if (!video_ready) {
            log_printf(stderr, LOG_DIFFERENCE, "SDL_Init: %s\n", SDL_GetError());
            return 1;
        }
        GpuAdapter adapters[GPU_ADAPTERS_MAX];
        unsigned count = open_gpu_adapters(adapters, GPU_ADAPTERS_MAX, !cli.headless);
        if (!count) {
            log_printf(stderr, LOG_DIFFERENCE, "no GPU adapters: %s\n", SDL_GetError());
            SDL_Quit();
            return 1;
        }
        for (unsigned i = 0; i < count; i++)
            printf("%u: %s\n", i, adapters[i].name);
        destroy_gpu_adapters(adapters, &count);
        SDL_Quit();
        return 0;
    }

    Demo *played = NULL, *recording = NULL;
    if (play_path) {
        char err[256];
        if (!(played = demo_load(play_path, err, sizeof err))) {
            log_printf(stderr, LOG_DIFFERENCE, "%s\n", err);
            return 1;
        }
    }
    const int card_state = demo_session(played);
    const bool exact_playback = card_state >= 0;
    const LinkOriginal played_original = demo_original(played);
    const LinkRaceSetup *race_setup = demo_race_setup(played);
    const bool race_demo = race_setup != NULL;
    const bool rerecord = exact_playback && record_path;
    if (rerecord && force_legacy) {
        log_printf(stderr, LOG_DIFFERENCE, "native replays require --record, not --record-legacy\n");
        demo_close(played);
        return 2;
    }
    /* dev: the harness */
    static Dev dev;
    for (int i = 0; i < DEV_MACHINES; i++) dev.saving[i] = -1;
    if (dev_fifo && !(dev.on = dev_listen(dev_fifo))) {
        log_printf(stderr, LOG_DIFFERENCE, "cannot listen on %s\n", dev_fifo);
        return 1;
    }

    char exe[1024];
    if (!machine_path(exe, sizeof exe)) {
        log_printf(stderr, LOG_DIFFERENCE, "cannot find the machines beside this program\n");
        return 1;
    }
#ifdef SHIP_PROCESSES
    signal(SIGPIPE, SIG_IGN); /* a machine process's socket may close first */
#endif
    enum { REF = 0, MAX_MACHINES = MACHINE_COUNT };
    /* The parser maps each display cell to its machine. Machine 0 leads. */
    Machine machines[MAX_MACHINES + 1] = { 0 };
    int count = (int)cfg.view.count;
    int e_machine = -1;
    for (int i = 0; i < count; i++) {
        machines[i].kind = cfg.view.machines[i];
        machines[i].name = machine_name(machines[i].kind);
        if (machines[i].kind == MACHINE_E) e_machine = i;
    }
    bool starts_bad = false;
    bool pair = count > 1;
    bool semantic_pair[MAX_MACHINES] = { false };
    char comparison[MAX_MACHINES][16];
    for (int i = 0; i < count; i++) comparison[i][0] = '\0';
    const bool decoupled = cli.decoupled;
    /* Every pair the window can still make is E against G, which is compared
     * by meaning rather than by the guest's raw bytes. */
    for (int c = 1; c < count; c++) semantic_pair[c] = !decoupled;
    for (int i = 0; i < count; i++)
        snprintf(comparison[i], sizeof comparison[i], "%s", pair && !decoupled ? "semantic" : "none");
    /* A list starts split; one cell has only one view.  Focus is a cell. */
    int focus = cfg.view.cell_count > 1 ? -1 : 0;
    const bool game_only = count == 1 && machines[REF].kind == MACHINE_G;
    const bool solo_game = game_only && cfg.view.cell_count == 1;
    const bool manual_native = record_path && !force_legacy && !play_path && solo_game;
    const bool record_legacy = record_path && !manual_native && !rerecord;
    /* Live solo game keeps both ports connected for menu mode changes.
     * CLI playback and legacy runs keep their recorded or configured ports. */
    const unsigned pad_count = played ? demo_pads(played) : solo_game && !record_legacy ? 2 : cfg.pads;
    setenv("SHIP3OUT_PADS", pad_count == 2 ? "2" : "1", 1);
    /* Field-indexed recordings run on PAL fields (see race_steps). Never
     * apply this constraint to the editable renderer profile. */
    if (force_legacy && profile->steps)
        log_printf(stderr, LOG_NEUTRAL, "--record-legacy uses Stock PAL; ignoring the detached simulation rate\n");
    if (record_legacy) {
        recording = demo_create(record_path);
        if (!recording) {
            log_printf(stderr, LOG_DIFFERENCE, "cannot write %s\n", record_path);
            return 1;
        }
        demo_record_pads(recording, pad_count);
    }
    /* R draws the machine its cell names, which is G. */
    int r_machine = -1;
    for (unsigned c = 0; c < cfg.view.cell_count; c++)
        if (cfg.view.cells[c].r) r_machine = (int)cfg.view.cells[c].machine;
    /* Keep Legacy's scanout with Classic: R can move its director camera
     * clear of walls. The second worker mirrors input, not cursors or sound.
     * Its unused RGB buffer holds the window's Classic presentation. */
    const bool dual_scene = r_machine >= 0 && classic_cell >= 0;
    Machine *classic_output = &machines[count];
    const Machine *classic_picture = NULL;
    /* The G whose race clock paces the window. */
    int sim_machine = -1;
    for (int i = 0; i < count && sim_machine < 0; i++)
        if (machines[i].kind == MACHINE_G) sim_machine = i;
#ifdef SHIP_PROCESSES
    /* F8 can activate at any point. Keep R separate from any PAL picture
     * the user sees or compares, even when Classic isn't displayed. */
    const bool mirror_r = r_machine >= 0 && (dual_scene || (pair && !decoupled) ||
        picture_on_view(&cfg.view, -1, sim_machine));
#else
    const bool mirror_r = false;
#endif
    Machine *const scene_source = mirror_r ? classic_output : sim_machine >= 0 ? &machines[sim_machine] : NULL;
    HeldPad held[HELD_PADS];
    unsigned held_n = 0;
    DecodedScene r_scene = { 0 };
    const bool check_classic = classic_cell >= 0 && classic->draw_distance == SCENE_DRAW_ORIGINAL &&
                               picture_on_view(&cfg.view, -1, sim_machine) && !decoupled;
    ClassicComparison classic_stats = {0};
    ClassicCache classic_cache = {0};
    DecodedScene *classic_scene = dual_scene ? calloc(1, sizeof *classic_scene) : &r_scene;
    if (!classic_scene) return 1;
    const bool solo_r = r_machine >= 0 && cfg.view.cell_count == 1;
    bool requested_r = solo_r, save_presentation = false;
    bool scene_pending = false;
    const bool r_traced = solo_game && r_trace_open(); /* dev: scenes are read without R presenting */
    const bool r_diagnostic = r_traced || getenv("SHIP3OUT_R_CHECK_PROJECTION") != NULL;
    if (solo_game) r_machine = REF; /* reserve a single G for either presentation */
    /* Even with verification off, refresh checks at their original requests. */
    const uint32_t demo_checks = played && (!no_checkpoints || rerecord) ? demo_check_count(played) : 0;
    uint32_t r_fields[3] = { 0, 0, 0 }, r_largest = 0, r_dropped = 0, r_shot_frame = UINT32_MAX;
    uint32_t r_drawn_frame = 0;
    uint64_t r_record_ns = 0, r_projection = 0, r_draw_ns = 0, r_bytes = 0, r_scene_rgb_bytes = 0;
    /* Music-off SPU state is reported separately, not part of acceptance.
     * The separate machines inherit the setting; an explicit environment
     * value wins over the config. */
    if (!cfg.music) setenv("SHIP3OUT_NO_MUSIC", "1", 0);
    /* The emulator's content lives outside the extracted assets: the core
     * boots the user's disc and BIOS, and the window only names them. */
    if (*cfg.disc) setenv("SHIP3OUT_DISC", cfg.disc, 1);
    if (*cfg.bios) setenv("SHIP3OUT_BIOS", cfg.bios, 1);
    if (*cfg.exe) setenv("SHIP3OUT_EXE", cfg.exe, 1);
    if (*cfg.core) setenv("SHIP3OUT_CORE", cfg.core, 1);
    setenv("SHIP3OUT_MUSIC", cfg.music ? "on" : "off", 1);
    /* Demos use no real cards. Live card ownership follows pane order, not the clock. */
    unsetenv("SHIP3OUT_CARD");
    unsetenv("SHIP3OUT_CARD_2");
    unsetenv("SHIP3OUT_CARD_AUTO");
    unsetenv("SHIP3OUT_MEMCARDS");
    unsetenv("SHIP3OUT_E_CARD_WRITE");
    if (exact_playback && !game_only) {
        log_printf(stderr, LOG_DIFFERENCE, "game recordings cannot play alongside the emulator\n");
        return 2;
    }
    const char *card = NULL;
    char card_dir[1024], card_file[2][1070];
    unsetenv("SHIP3OUT_TRIALS");
    if (game_only && !play_path && !record_path) {
        char directory[1024];
        config_local_directory(directory, sizeof directory, "timetrials");
        if (!cli.isolated && !cli.data_dir && (!SDL_CreateDirectory(directory) || access(directory, W_OK) != 0)) {
            const char *base = SDL_GetBasePath();
            snprintf(directory, sizeof directory, "%stimetrials", base ? base : "");
        }
        if (SDL_CreateDirectory(directory)) setenv("SHIP3OUT_TRIALS", directory, 1);
        else log_printf(stderr, LOG_WARNING, "%s: %s\n", directory, SDL_GetError());
    }
    if (!play_path && !record_path) {
        config_local_directory(card_dir, sizeof card_dir, "memcard");
        const bool e_writes = cfg.view.machines[cfg.view.cells[0].machine] == MACHINE_E;
        const bool mirror_writes = mirror_r && cfg.view.cells[0].r;
        const bool snapshot_game = (e_writes || mirror_writes) && sim_machine >= 0;
        bool available = SDL_CreateDirectory(card_dir);
        if (available && (snapshot_game || mirror_r)) {
            available = make_temp_directory(snapshot_dir, sizeof snapshot_dir);
            if (available && atexit(remove_card_snapshots)) {
                remove_card_snapshots();
                available = false;
            }
        }
        for (unsigned slot = 0; available && slot < 2; ++slot) {
            snprintf(card_file[slot], sizeof card_file[slot], "%s/" SHIP_CARD_FILENAME, card_dir, slot + 1);
            available = prepare_card_image(card_file[slot], slot, snapshot_game, mirror_r && !mirror_writes);
        }
        if (available) {
            if (sim_machine >= 0) {
                card = snapshot_game ? snapshot_files[0][0] : card_file[0];
                setenv("SHIP3OUT_CARD_2", snapshot_game ? snapshot_files[0][1] : card_file[1], 1);
            }
            if (e_writes) setenv("SHIP3OUT_E_CARD_WRITE", "1", 1);
            setenv("SHIP3OUT_MEMCARDS", card_dir, 1);
        } else log_printf(stderr, LOG_WARNING, "%s: could not prepare the memory cards\n", card_dir);
    } else if (exact_playback && (card_state & DEMO_CARD_MASK)) {
        if (!make_temp_directory(replay_card, sizeof replay_card)) {
            perror("native replay card");
            return 1;
        }
        card = replay_card;
        snprintf(replay_card_file, sizeof replay_card_file, "%s/%s", card, CARD_GAME_FILE);
        if (atexit(remove_replay_card)) {
            remove_replay_card();
            return 1;
        }
        if ((card_state & DEMO_CARD_MASK) == 2 && !demo_restore_card(played, replay_card_file)) {
            perror("restoring native replay card");
            return 1;
        }
    }
    if (card) setenv("SHIP3OUT_CARD", card, 1);
    uint32_t music_seed = exact_playback ? demo_music_seed(played) : 0;
    const bool capture_native = game_only && !play_path && !record_legacy;
    /* The song title is part of the picture. Shuffle unseeded autosaves
     * only when neither producing nor replaying picture checks. */
    if (capture_native || (race_demo && !music_seed && !rerecord && !demo_check_count(played))) {
        SDL_Time now = 0;
        SDL_GetCurrentTime(&now);
        uint64_t rng = (uint64_t)now ^ SDL_GetPerformanceCounter();
        music_seed = 0x12345678u ^ (SDL_rand_bits_r(&rng) & UINT16_MAX);
    }
    /* Native recordings reproduce the boot card policy as well as the input. */
    if (capture_native || (pair && card) || (exact_playback && (card_state & DEMO_CARD_AUTO)))
        setenv("SHIP3OUT_CARD_AUTO", "1", 1);
    if (rerecord) {
        recording = demo_rerecord(played);
        if (!recording) {
            log_printf(stderr, LOG_DIFFERENCE, "cannot initialize native rerecording\n");
            return 1;
        }
    }
    const bool capture_races = capture_native && solo_game && !manual_native;
    unsetenv("SHIP3OUT_RECORDINGS");
    if (capture_races) setenv("SHIP3OUT_RECORDINGS", recordings, 1);
    Demo *watched = NULL;
    bool watch_stopping = false;
    unsigned race_view = race_view_defaults;
    uint16_t watch_held = 0;
    Demo *race_rec = NULL, *completed_race = NULL;
    uint32_t save_status = 0;
    uint32_t race_loads = 0;
    bool race_paused = false;
    if (race_demo)
        for (int i = 0; i < count; i++) machines[i].cursor.settings = demo_settings(played);
    /* Only solo E uses the requested aspect; comparison cells stay 4:3. */
    if (count == 1 && machines[REF].kind == MACHINE_E && classic->aspect == ASPECT_16_9)
        setenv("goosestation_display_force_4_3_for_24bit", "zoom_16_9", 0);
    /* Core options keep the core's own names.  E's option lookup reads them
     * back from the environment, so the config controls the core directly. */
    for (unsigned i = 0; i < cfg.core_option_count; i++)
        setenv(cfg.core_options[i].key, cfg.core_options[i].value, 1);
    if (verbose) setenv("SHIP3OUT_VERBOSE", "1", 1);
#ifndef SHIP_PROCESSES
    const bool g_thread = true; /* no machine processes here */
#else
    /* Beside E, the window renders sound for the comparison on the SPU model
     * G would share as a thread. */
    bool g_thread = !cli.g_process;
    for (int i = 0; i < count; i++)
        if (machines[i].kind == MACHINE_E) g_thread = false;
#endif
#ifndef __EMSCRIPTEN__
    bool has_game = false;
    for (int i = 0; i < count; i++) has_game |= machines[i].kind == MACHINE_G;
    DiscSession disc = {0};
    const bool read_only_assets = cli.isolated || cli.headless;
    const int disc_start = disc_session_start(&disc, &cfg, has_game, e_machine >= 0, cli.play_image, read_only_assets);
    if (disc_start <= 0) return -disc_start;
    if (*disc.image ? setenv("SHIP3OUT_GAME_IMAGE", disc.image, 1)
                    : unsetenv("SHIP3OUT_GAME_IMAGE")) {
        log_printf(stderr, LOG_DIFFERENCE, "could not set the game disc image environment\n");
        return 1;
    }
    if (has_game && setenv("SHIP3OUT_MUSIC_ASSETS", disc.root, 1)) {
        log_printf(stderr, LOG_DIFFERENCE, "could not set the music folder environment\n");
        return 1;
    }
#endif
    if (e_machine >= 0 && !played) setenv("SHIP3OUT_E_DUALSHOCK", "1", 1);
    /* The two print the same lines, so only the first is let speak. */
    for (int i = 0; i < count; i++)
        if (!start_machine(&machines[i], exe, &cfg, i > 0, comparison[i], g_thread && machines[i].kind == MACHINE_G))
            return 1;
    classic_output->name = machine_name(MACHINE_G);
    classic_output->kind = MACHINE_G;
    if (mirror_r) {
        /* The primary G has inserted its cards before sending its hello. */
        if (card && !exact_playback) {
            const bool writes = cfg.view.cells[0].r;
            setenv("SHIP3OUT_CARD", writes ? card_file[0] : snapshot_files[1][0], 1);
            setenv("SHIP3OUT_CARD_2", writes ? card_file[1] : snapshot_files[1][1], 1);
        }
        if (!start_machine(scene_source, exe, &cfg, true, "none", false)) return 1;
    }

    music = cfg.music;

#ifdef __ANDROID__
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE, "Game", SDL_HINT_DEFAULT);
#endif
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) {
        log_printf(stderr, LOG_DIFFERENCE, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    r_profile_init();
#ifdef __SWITCH__
    /* Each of the two audren wave buffers spans two complete 5 ms quanta:
     * missing one wakeup need not interrupt the voice. */
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "480");
#else
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "256");
#endif
    SDL_AudioSpec spec = { SDL_AUDIO_S16LE, 2, LINK_RATE };
#ifdef SHIP_AUDIO_QUEUE_MS
    /* Use the native output clock; SDL resamples the PSX sources once. */
    spec.freq = 48000;
#endif
    device = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec);
    if (device) {
#ifdef SHIP_AUDIO_QUEUE_MS
        SDL_AudioSpec output;
        int samples;
        if (SDL_GetAudioDeviceFormat(device, &output, &samples))
            log_printf(stderr, LOG_NEUTRAL, "audio device: %s, %d Hz, %d channels, %d frames\n",
                       SDL_GetCurrentAudioDriver(), output.freq, output.channels, samples);
#endif
        SDL_ResumeAudioDevice(device);
    }
    else log_printf(stderr, LOG_DIFFERENCE, "SDL audio: %s\n", SDL_GetError());

    int win_w, win_h;
    window_size(&cfg, &win_w, &win_h);
    SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE;
    if (cli.headless) flags |= SDL_WINDOW_HIDDEN;
    if (cfg.fullscreen) flags |= SDL_WINDOW_FULLSCREEN;
#ifdef __SWITCH__
    /* Follow handheld/docked output, including operation-mode changes.
     * No EGL surface beside deko3d: SDL_GPU owns the screen's NWindow. */
    const bool handheld = appletGetOperationMode() == AppletOperationMode_Handheld;
    win_w = handheld ? 1280 : 1920;
    win_h = handheld ? 720 : 1080;
    flags = SDL_WINDOW_RESIZABLE;
    SDL_PropertiesID window_props = SDL_CreateProperties();
    SDL_SetStringProperty(window_props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "ship3out");
    SDL_SetNumberProperty(window_props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, win_w);
    SDL_SetNumberProperty(window_props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, win_h);
    SDL_SetNumberProperty(window_props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, (Sint64)flags);
    SDL_SetBooleanProperty(window_props, SDL_PROP_WINDOW_CREATE_EXTERNAL_GRAPHICS_CONTEXT_BOOLEAN, true);
    SDL_Window *window = window_props ? SDL_CreateWindowWithProperties(window_props) : NULL;
    SDL_DestroyProperties(window_props);
#else
    SDL_Window *window = SDL_CreateWindow("ship3out", win_w, win_h, flags);
#endif
    if (window) set_window_title(window, machines, &cfg.view, focus);
#if !defined(__EMSCRIPTEN__) && !defined(__ANDROID__) && !defined(__SWITCH__)
    if (window && !cli.headless) set_window_icon(window);
#endif
    /* Both solo game presentations share the window and the same running G. */
    SDL_GPUDevice *gpu = NULL;
    SDL_Renderer *renderer = NULL;
    RGpu *r_gpu = NULL;
    GpuAdapter adapters[GPU_ADAPTERS_MAX];
    unsigned adapter_count = 0;
    int selected_adapter = -1;
    int r_texture_limit = 0;
#ifdef __EMSCRIPTEN__
    const char *classic_renderer = "software";
#elif defined(__SWITCH__)
    const char *classic_renderer = "gpu";
#else
    const char *classic_renderer = NULL;
#endif
    if (window && r_machine >= 0) {
        const bool first_gpu_choice = cfg.gpu_adapter < 0;
        adapter_count = open_gpu_adapters(adapters, GPU_ADAPTERS_MAX, !cli.headless);
        int wanted = -1;
        if (adapter_count && cfg.gpu_adapter >= 0) {
            if ((unsigned)cfg.gpu_adapter < adapter_count) wanted = cfg.gpu_adapter;
            else {
                log_printf(stderr, LOG_WARNING, "gpu-adapter %d is unavailable; detected adapters:\n",
                           cfg.gpu_adapter);
                for (unsigned a = 0; a < adapter_count; a++)
                    log_printf(stderr, LOG_NEUTRAL, "  %u: %s\n", a, adapters[a].name);
                log_printf(stderr, LOG_WARNING, "using SDL's automatic choice\n");
            }
        } else if (adapter_count) {
            wanted = 0; /* SDL's default, normally the high-performance device */
        }
        char name[GPU_ADAPTER_NAME_MAX];
        bool opened = false;
        if (wanted >= 0) {
            opened = open_r_renderer(window, adapters[wanted].device,
                                     &renderer, &r_gpu, &r_texture_limit, name);
            if (!opened)
                log_printf(stderr, LOG_WARNING, "GPU adapter %d failed: %s; trying another device\n",
                           wanted, SDL_GetError());
        }
        if (!opened) {
            for (unsigned a = 0; a < adapter_count; a++) {
                if ((int)a == wanted) continue;
                if (open_r_renderer(window, adapters[a].device,
                                    &renderer, &r_gpu, &r_texture_limit, name)) {
                    wanted = (int)a;
                    opened = true;
                    break;
                }
            }
        }
        if (opened) {
            gpu = adapters[wanted].device;
            selected_adapter = wanted;
            const char *driver = SDL_GetGPUDeviceDriver(gpu);
            log_printf(stdout, LOG_NEUTRAL, "R GPU: %s (%s)\n", name, driver ? driver : "unknown");
            if (first_gpu_choice && !cli.no_save) {
                cfg.gpu_adapter = selected_adapter;
                config_save(&cfg);
            }
        }
        if (!r_gpu && solo_game && (!solo_r || !cli.headless)) {
            if (solo_r) {
                log_printf(stderr, LOG_WARNING, "Remastered unavailable: %s; using Classic\n", SDL_GetError());
                config_fallback_classic(&cfg);
                requested_r = false;
                classic_cell = 0;
                profile = classic;
                set_window_title(window, machines, &cfg.view, focus);
            }
            if (renderer) SDL_DestroyRenderer(renderer);
            renderer = NULL;
            destroy_gpu_adapters(adapters, &adapter_count);
            gpu = NULL;
            r_machine = -1;
            renderer = SDL_CreateRenderer(window, classic_renderer);
        }
    } else if (window) {
        renderer = SDL_CreateRenderer(window, classic_renderer);
    }
    if (!renderer || (r_machine >= 0 && !r_gpu)) {
        log_printf(stderr, LOG_DIFFERENCE, "SDL%s: %s\n", r_machine >= 0 ? " GPU, for R" : "", SDL_GetError());
        return 1;
    }
    if (!r_gpu)
        r_texture_limit = (int)SDL_GetNumberProperty(SDL_GetRendererProperties(renderer),
            SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER, 16384);
    if (!r_gpu && !cli.headless)
        log_printf(stdout, LOG_NEUTRAL, "SDL renderer: %s\n", SDL_GetRendererName(renderer));
    if (solo_game && profile->steps && !force_legacy) {
        if ((play_path && !exact_playback) || record_legacy)
            log_printf(stderr, LOG_NEUTRAL, "[G] Field-indexed demos use stock PAL; the live simulation rate does not apply\n");
        else if (verbose)
            log_printf(stderr, LOG_NEUTRAL, "[G] %u× PAL player clock (%s input lag)\n", profile->steps,
                       profile->input_lag_original ? "Original" : "Reduced");
    }
    const unsigned recording_steps = profile->steps;
    if (manual_native) {
        LinkSettings settings = game_settings(&cfg, requested_r ? R_SCALE_MAX : 0,
                                               cfg.osd_mode, turbo, requested_r, solo_game, r_gpu != NULL, pad_count);
        settings.input_devices |= LINK_INPUT_SIM_LOCKED;
        recording = demo_create(NULL);
        /* What G is asked to take at startup when the session is live solo. */
        const LinkOriginal original = cfg.view.cell_count == 1 ? cfg.original : (LinkOriginal){0};
        if (!recording || !demo_record_session(recording, &settings, &original, card, music_seed)) {
            log_printf(stderr, LOG_WARNING, "cannot initialize native recording\n");
            demo_close(recording);
            return 1;
        }
        demo_record_pads(recording, pad_count);
    }
    const int scene_machine = solo_game || classic_cell >= 0 ? sim_machine : r_machine;
    SDL_SetRenderVSync(renderer, R_VSYNC_REQUIRED);
    unsigned r_clamped_request = 0;
    int race_source_w = 512, race_source_h = 256;
    bool box_unavailable = false;

    const double frame_ns = (double)PSX_FRAME_PAL_NUM / PSX_FRAME_PAL_DEN * 1e9 / PSX_CPU_HZ;
    const size_t gamepad_slots = LINK_PAD_SLOTS;
    HostGamepad gamepads[LINK_PAD_SLOTS] = {0};
#ifdef SHIP_RELEASE
    StartupUpdate update = {0};
    /* The updater restarts without arguments and would switch profiles. */
    const bool update_supported = solo_game && !cli.data_dir && !cli.no_save && !record_path && !play_path &&
                                  ship_update_supported();
    if (update_supported) update.page = config_update_page(&cfg, time(NULL));
#endif
    HostRoute route = {0};
    HostKeyboards keyboards = {.distinct = keyboards_distinct()};
    bool keyboard_last[2] = {false, false};
    bool hotkey_held[LINK_HOTKEYS] = {0};
    uint32_t hotkey_release = 0; /* hotkeys that must be let go before they act again */
    MenuRepeat menu_held_repeat = {0};
    uint64_t advance_repeat = 0;
#ifdef SHIP_TOUCH_PAD
    TouchPad touch_pad = {0};
#endif
#ifndef __EMSCRIPTEN__
    MusicSetup music_setup = {0};
    if (has_game && !read_only_assets) music_setup_init(&music_setup, disc.root, cli.os_file_picker);
#endif
    InputRoute menu_route = {.port = 0};
    HostCapture capture = {0};
    bool capture_consumed = false;
    SDL_Scancode blocked_key = SDL_SCANCODE_UNKNOWN;
    uint64_t next_frame_ns = SDL_GetTicksNS();
    const uint64_t field_period = (uint64_t)frame_ns;
    uint64_t event_ticks = 0, event_ns = 0;
    uint64_t next_present_ns = 0, refresh = refresh_period(window);
#ifdef __EMSCRIPTEN__
    unsigned web_frame_seen = 0;
#endif
    RFpsMode r_fps = R_FPS_COUNT;
    bool r_paced = false, r_sync_requested = R_VSYNC_REQUIRED, r_vsync = R_VSYNC_REQUIRED, r_menu_pacing = false;
    unsigned r_catchup_fields = 0;
    unsigned long frames = 0;
    unsigned long race_samples = 0, player_substeps = 0;
    unsigned keyboard_steps = 0;
    uint16_t escape_button = 0;
    bool system_back_pending = false;
    MenuTouch menu_touch = {0};
    bool running = true, failed = false, paused = false, step = false;
    bool shot_failed = false; /* Keep playing and attempt the remaining scheduled shots. */
    OsdMode osd_mode = cfg.osd_mode;
    Osd osd = {0};
    /* A split view can present different pictures from the same machine. */
    RateRing pictures[VIEW_CELLS_MAX] = {0};
    uint32_t displayed[VIEW_CELLS_MAX] = {0};
    uint64_t last_race_present = 0;
    OsdMode presented_osd = OSD_OFF;
    uint64_t profiled_gpu_frame = 0;

    uint32_t compared[MAX_MACHINES] = { 0 }, different[MAX_MACHINES] = { 0 }, last_different[MAX_MACHINES] = { 0 };
    /* Picture divergence episodes per candidate, with one run-wide episode
     * number so two candidates that part at once keep distinct screenshots. */
    unsigned desyncs[MAX_MACHINES] = { 0 }, desync_episodes = 0;
    uint32_t desync_from[MAX_MACHINES] = { 0 };
    bool picture_diverged[MAX_MACHINES] = { false };
    /* A race menu (pause, quit, ...) is a menu: its pictures are not compared;
     * nor are the loading screen's while it stays on display into the race. */
    bool menu_up[MAX_MACHINES] = { false }, loading_up[MAX_MACHINES] = { false };
    uint32_t checks_seen[MAX_MACHINES] = { 0 }, checks_bad[MAX_MACHINES] = { 0 }, checks_menu[MAX_MACHINES] = { 0 };
    Semantic *semantic[MAX_MACHINES] = { NULL };
    bool semantic_any = false;
    for (int c = 1; c < count; c++) {
        if (!semantic_pair[c]) continue;
        static const SemMachine as_semantic[MACHINE_COUNT] = {
            [MACHINE_E] = SEM_MACHINE_E, [MACHINE_G] = SEM_MACHINE_G,
        };
        const SemMachine kinds[2] = { as_semantic[machines[REF].kind], as_semantic[machines[c].kind] };
        const char *const names[2] = { machines[REF].name, machines[c].name };
        char manifest[sizeof exe + sizeof cfg.assets + sizeof cfg.disc + sizeof cfg.exe + sizeof cfg.core + 384];
        snprintf(manifest, sizeof manifest,
                 "machine %s, assets %s, input %s, music %s, dither %d, disc %s, exe %s, core %s",
                 exe, cfg.assets, play_path ? play_path : "live", cfg.music ? "on" : "off",
                 (int)classic->color, cfg.disc, cfg.exe, cfg.core);
        if (!(semantic[c] = semantic_new(SEM_PROFILE_E_G, kinds, names, manifest))) return 1;
        semantic_any = true;
    }

    const char *phases = getenv("SHIP3OUT_PHASES"); /* the phase debug tool above */
    phase_on = phases && *phases && strcmp(phases, "0");

    char default_desync_dir[1024];
    if (semantic_any || check_classic) {
        if (!desync_dir) {
            if (snprintf(default_desync_dir, sizeof default_desync_dir, "%s/desync", shot_dir) >=
                (int)sizeof default_desync_dir - 32) {
                log_printf(stderr, LOG_DIFFERENCE, "comparison capture path is too long\n");
                return 1;
            }
            desync_dir = default_desync_dir;
        }
        if (semantic_any) wipe_shots(desync_dir);
        if (!SDL_CreateDirectory(desync_dir))
            log_printf(stderr, LOG_DIFFERENCE, "cannot create %s: %s\n", desync_dir, SDL_GetError());
    }

    bool text_mode = false; /* G has a text field up: SDL text input is on */
    TypedKeys typed = {0};
    PerfCapture perf = {0};
    uint64_t perf_replies = 0;
    if (perf_path && !(perf.file = fopen(perf_path, "w"))) {
        log_printf(stderr, LOG_DIFFERENCE, "cannot open %s for performance capture: %s\n", perf_path, strerror(errno));
        return 1;
    }
    /* OPAQUE DIAGNOSTIC BEGIN */
    perf.opaque = perf.file && r_profile_opaque_mode() != R_OPAQUE_OFF;
    /* OPAQUE DIAGNOSTIC END */
#ifdef __ANDROID__
    const Uint32 android_frame_event = SDL_RegisterEvents(1);
    SDL_SetAtomicInt(&android_display_event, android_frame_event);
    uint64_t android_frame_ns = 0;
    float android_rate = 0;
    bool android_rate_set = false;
#endif

#ifdef __ANDROID__
    ship_hint_join();
    uint64_t hint_start = SDL_GetTicksNS(), hint_wait = 0;
#endif
    while (running) {
#ifndef __EMSCRIPTEN__
        ship_poll_activation(window);
#endif
#ifdef __SWITCH__
        int present_ready = 1;
        if (r_paced) {
            /* Wait before sampling input, not after encoding a picture with old input.
             * If G is due first, run it and feed audio without queueing another draw. */
            const uint64_t now = SDL_GetTicksNS();
            const uint64_t timeout = paused ? field_period : next_frame_ns > now ? next_frame_ns - now : 0;
            present_ready = ship_switch_wait_present(SDL_GetGPURendererDevice(renderer), window, (Sint64)timeout);
            if (present_ready < 0) {
                log_printf(stderr, LOG_DIFFERENCE, "Switch presentation: %s\n", SDL_GetError());
                failed = true;
                break;
            }
            if (perf.file || osd_mode == OSD_FULL) osd_add(&osd, PERF_PRESENT, SDL_GetTicksNS() - now);
        }
#endif
        uint64_t perf_mark = SDL_GetTicksNS(), decode_ns = 0;
#ifdef SHIP_TOUCH_PAD
        if (!play_path) layout_touch_pad(&touch_pad, renderer, &machines[REF].last, &cfg, game_only && !record_legacy);
#endif
        bool escape_pressed = false;
        uint16_t watch_pressed = 0;
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
#ifdef __ANDROID__
            if (ev.type == android_frame_event) {
                android_frame_ns = ev.common.timestamp;
                continue;
            }
#endif
#ifndef __EMSCRIPTEN__
            if (music_setup_event(&music_setup, &ev)) continue;
#endif
            /* Spectator input is physical, independent of menu bindings
             * and of the controller stream supplied to the recorded race. */
            if (watched && ev.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
                if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_NORTH) watch_pressed |= PAD_TRIANGLE;
                if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_WEST) watch_pressed |= PAD_SQUARE;
                if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_START) watch_pressed |= PAD_START;
            }
            if (ev.type >= SDL_EVENT_WINDOW_FIRST && ev.type <= SDL_EVENT_WINDOW_LAST)
                last_race_present = 0;
            if (ev.type == SDL_EVENT_KEY_DOWN && ev.key.scancode == SDL_SCANCODE_ESCAPE &&
                !ev.key.repeat && blocked_key != SDL_SCANCODE_ESCAPE && !capture.target.op)
                escape_pressed = true;
#ifdef SHIP_TOUCH_PAD
            if (!play_path) touch_pad_physical_event(&touch_pad, &ev);
#endif
            if (ev.type == SDL_EVENT_KEY_DOWN || ev.type == SDL_EVENT_KEY_UP) {
                if (host_keyboard_event(&keyboards, &ev.key, SDL_GetKeyboardNameForID(ev.key.which))) continue;
            } else if (ev.type == SDL_EVENT_KEYBOARD_ADDED || ev.type == SDL_EVENT_KEYBOARD_REMOVED)
                keyboards.distinct = keyboards_distinct();
            if (ev.type == SDL_EVENT_WINDOW_FOCUS_LOST || ev.type == SDL_EVENT_WILL_ENTER_BACKGROUND ||
                ev.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED)
                menu_touch = (MenuTouch){0};
            if (ev.type == SDL_EVENT_QUIT) running = false;
            else if (!play_path && (ev.type == SDL_EVENT_FINGER_DOWN || ev.type == SDL_EVENT_FINGER_UP ||
                     ev.type == SDL_EVENT_FINGER_MOTION || ev.type == SDL_EVENT_FINGER_CANCELED)) {
                bool overlay = false;
#ifdef SHIP_TOUCH_PAD
                if (ev.type == SDL_EVENT_FINGER_DOWN && menu_touch.picture.view)
                    overlay = touch_pad_over_control(&touch_pad, &ev.tfinger);
#endif
                int w, h;
                if (solo_game && !record_legacy && SDL_GetRenderOutputSize(renderer, &w, &h) &&
                    menu_touch_event(&menu_touch, &ev.tfinger, w, h, overlay)) continue;
#ifdef SHIP_TOUCH_PAD
                touch_pad_event(&touch_pad, &ev.tfinger);
#endif
            }
#ifdef SHIP_TOUCH_PAD
            else if (ev.type == SDL_EVENT_WINDOW_FOCUS_LOST || ev.type == SDL_EVENT_WILL_ENTER_BACKGROUND) {
                touch_pad_cancel(&touch_pad);
                if (ev.type == SDL_EVENT_WILL_ENTER_BACKGROUND) clear_sound(machines, count);
            } else if (!play_path && (ev.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
                       ev.type == SDL_EVENT_WINDOW_SAFE_AREA_CHANGED)) {
                layout_touch_pad(&touch_pad, renderer, &machines[REF].last, &cfg, game_only && !record_legacy);
            }
#endif
            else if (ev.type == SDL_EVENT_KEY_UP && ev.key.scancode == blocked_key) {
                blocked_key = SDL_SCANCODE_UNKNOWN;
            } else if (ev.type == SDL_EVENT_KEY_DOWN && (ev.key.scancode == blocked_key ||
                       (capture.target.op && (ev.key.scancode == SDL_SCANCODE_ESCAPE || !capture.conflict)))) {
                if (ev.key.repeat || ev.key.scancode == blocked_key) continue;
                const SDL_Scancode key = ev.key.scancode;
                blocked_key = key;
                if (key == SDL_SCANCODE_ESCAPE) {
                    capture = (HostCapture){0};
                    capture_consumed = true;
                } else {
                    const HostInputs typing = {.cfg = &cfg, .pads = gamepads, .count = gamepad_slots,
                                               .route = &route, .keyboards = &keyboards};
                    if (host_capture_key(&capture, &cfg, &typing, ev.key.which, key)) {
                        capture_consumed = true;
                        if (!capture.target.op) config_save(&cfg);
                    }
                }
            } else if (text_mode && ev.type == SDL_EVENT_TEXT_INPUT) {
                for (const char *c = ev.text.text; *c; c++)
                    if (*c >= ' ' && *c < 0x7f) typed_push(&typed, (unsigned char)*c);
            } else if (text_mode && ev.type == SDL_EVENT_KEY_DOWN && text_scancode(ev.key.scancode)) {
                /* Characters arrive as text input; the rest of these keys is only edited here. */
                if (ev.key.scancode == SDL_SCANCODE_BACKSPACE) typed_push(&typed, '\b');
                else if (!ev.key.repeat && (ev.key.scancode == SDL_SCANCODE_RETURN ||
                                            ev.key.scancode == SDL_SCANCODE_KP_ENTER))
                    typed_push(&typed, '\n');
            } else if (ev.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN || ev.type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN) {
                /* Also when the system or the browser changes it (Esc). */
                cfg.fullscreen = ev.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN;
#ifdef __EMSCRIPTEN__
                if (cfg.fullscreen) {
                    /* SDL now knows fullscreen succeeded. Resize its canvas
                     * buffer too, not just the CSS fullscreen element. */
                    ship_web_resize_canvas();
                } else {
                    apply_window_size(window, &cfg);
                }
#endif
            } else if (ev.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED ||
                       ev.type == SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED) {
                refresh = refresh_period(window);
                next_present_ns = 0;
            } else if (ev.type == SDL_EVENT_GAMEPAD_ADDED) {
                size_t g = 0;
                while (g < gamepad_slots && gamepads[g].handle) g++;
                if (g == gamepad_slots) continue;
                SDL_Gamepad *handle = SDL_OpenGamepad(ev.gdevice.which);
                if (handle) {
                    host_gamepad_opened(&gamepads[g], handle, ev.gdevice.which);
                    host_route(&route, &cfg, gamepads, gamepad_slots);
                }
            } else if (ev.type == SDL_EVENT_GAMEPAD_REMOVED) {
                for (size_t g = 0; g < gamepad_slots; g++) {
                    HostGamepad *pad = &gamepads[g];
                    if (!pad->handle || pad->id != ev.gdevice.which) continue;
                    gamepad_rumble(pad, 0, 0);
                    gamepad_adaptive_airbrakes(pad, 0, 0);
                    SDL_CloseGamepad(pad->handle);
                    *pad = (HostGamepad){0};
                    break;
                }
            } else if (!capture.target.op) {
                host_rumble_source(keyboard_last, &cfg, &route, gamepads, gamepad_slots, &keyboards, &ev);
            }
        }
#ifdef __ANDROID__
        /* System Back is a UI action, not a keyboard input or a binding candidate. */
        if (ship_android_take_back()) {
            if (capture.target.op) {
                capture = (HostCapture){0};
                capture_consumed = true;
            } else {
                system_back_pending = true;
            }
        }
#endif
        host_route(&route, &cfg, gamepads, gamepad_slots);
        HostInputs inputs = {.cfg = &cfg, .pads = gamepads, .count = gamepad_slots, .route = &route,
                             .keyboards = &keyboards, .keys = SDL_GetKeyboardState(NULL), .blocked = blocked_key,
                             .text = text_mode, .watching_recording = watched != NULL};
        bool hotkey[LINK_HOTKEYS];
        for (unsigned h = 0; h < LINK_HOTKEYS; h++) {
            const bool down = host_map_held(&inputs, LINK_MAP_HOTKEYS, h);
            if (!down) hotkey_release &= ~(1u << h);
            const bool held = down && !(hotkey_release >> h & 1);
            hotkey[h] = held && !hotkey_held[h];
            hotkey_held[h] = held;
        }
        /* A capture takes every input. Whatever is down when it closes, including the input it just
         * mapped, stays inert until let go. */
        if (capture.target.op) hotkey_release = UINT32_MAX;
        if (hotkey[LINK_HOTKEY_SWITCH_RENDERER]) {
            if (cfg.view.cell_count > 1) {
                focus = focus + 1 == (int)cfg.view.cell_count ? -1 : focus + 1;
                set_window_title(window, machines, &cfg.view, focus);
                clear_sound(machines, count);
            } else if (solo_game && r_gpu) {
                requested_r = !requested_r;
                save_presentation = !cli.no_save && !play_path && !record_path;
            }
        }
        if (hotkey[LINK_HOTKEY_PAUSE]) {
            paused = !paused;
            if (paused) {
                printf("paused at frame %u\n", machines[REF].last.frame);
                clear_sound(machines, count);
            } else {
                printf("running\n");
            }
        }
        if (paused && hotkey_held[LINK_HOTKEY_FRAME_ADVANCE]) {
            /* Held, it repeats like a typed key. */
            const uint64_t now = SDL_GetTicksNS();
            if (hotkey[LINK_HOTKEY_FRAME_ADVANCE] || now >= advance_repeat) {
                ++keyboard_steps;
                advance_repeat = now + (hotkey[LINK_HOTKEY_FRAME_ADVANCE] ? 500 : 33) * SDL_NS_PER_MS;
            }
        }
        if (hotkey[LINK_HOTKEY_TURBO]) turbo = !turbo;
        if (hotkey[LINK_HOTKEY_OSD]) {
            cfg.osd_mode = osd_mode = osd_cycle(osd_mode, 1);
            if (!play_path && !record_path) config_save(&cfg);
        }
        if (hotkey[LINK_HOTKEY_FULLSCREEN]) set_fullscreen(window, &cfg, !cfg.fullscreen);
        if (hotkey[LINK_HOTKEY_SCREENSHOT]) {
            for (int i = 0; i < count; i++) {
                const Machine *m = &machines[i];
                if (m->last.width && picture_on_view(&cfg.view, focus, i) && write_shot(shot_dir, m, scanout_name(m)))
                    printf("wrote %s/%s-%u.png\n", shot_dir, scanout_name(m), m->last.frame);
            }
            if (classic_picture && (focus < 0 || focus == classic_cell) && write_shot(shot_dir, classic_picture, "c"))
                printf("wrote %s/c-%u.png\n", shot_dir, classic_picture->last.frame);
            if (r_gpu && (focus < 0 || cfg.view.cells[focus].r)
                && write_r_shot(r_gpu, shot_dir, machines[r_machine].last.frame))
                printf("wrote %s/r-%u.png\n", shot_dir, machines[r_machine].last.frame);
        }
        const bool profiling = perf.file || osd_mode == OSD_FULL;
        const bool switchable = solo_game && r_gpu;
        if (switchable && cfg.view.cells[0].r != requested_r) {
            Machine *m = &machines[REF];
            if (requested_r && scene_pending) {
                LinkAsk ask = {.scene_picture = LINK_PICTURE_FROZEN_SCENE};
                LinkFrame frozen;
                char error[160] = "cannot read the frozen Remastered picture";
                if (!io_full(m, &ask, sizeof ask, true) ||
                    !io_full(m, &frozen, sizeof frozen, false) ||
                    frozen.frame != m->last.frame || frozen.width != m->last.width ||
                    frozen.height != m->last.height || frozen.rgb24 != m->last.rgb24 ||
                    !receive_scene(m, &frozen, m->last.width, m->last.height) ||
                    !frozen.scene_bytes ||
                    !scene_read(&r_scene, m->scene, frozen.scene_bytes, 0, error, sizeof error)) {
                    log_printf(stderr, LOG_DIFFERENCE, "[R] %s at frame %u\n", error, m->last.frame);
                    failed = true;
                    break;
                }
                m->last.video = frozen.video;
                m->last.pause_picture = frozen.pause_picture;
                scene_pending = false;
                r_fields[r_scene.field.serial ? 1 : frozen.video ? 2 : 0]++;
                r_dropped = r_scene.field.dropped;
                r_record_ns += r_scene.field.record_ns;
                r_bytes += frozen.scene_bytes;
                if (frozen.scene_bytes > r_largest) r_largest = frozen.scene_bytes;
            }
            /* A Classic packet isn't a Remastered scene. Keep the current picture
             * until the new scene bank is ready, including across pause. */
            const bool ready = requested_r ? (r_scene.field.serial && !(r_scene.field.head.flags & SCENE_FIELD_CLASSIC)) || m->last.video
                : m->last.ok && m->last.width && m->last.height &&
                  (m->last.picture == LINK_PICTURE_RGB || paused);
            if (ready) {
                if (!requested_r && m->last.picture != LINK_PICTURE_RGB) {
                    LinkAsk ask = {.scene_picture = LINK_PICTURE_FROZEN_RGB};
                    if (!io_full(m, &ask, sizeof ask, true) ||
                        !receive_rgb(m, (size_t)m->last.width * m->last.height * 3)) {
                        log_printf(stderr, LOG_DIFFERENCE, "[G] cannot read the frozen Classic picture\n");
                        failed = true;
                        break;
                    }
                    m->last.picture = LINK_PICTURE_RGB;
                }
                cfg.view.cells[0] = (ViewCell){.r = requested_r, .classic = !requested_r};
                classic_cell = requested_r ? -1 : 0;
                classic_picture = NULL;
                profile = &cfg.video[timing_profile(&cfg.view)];
                set_window_title(window, machines, &cfg.view, focus);
                next_present_ns = event_ns = 0;
                r_scene.sample_ns = r_scene.span_ns = 0;
                last_race_present = 0;
                r_drawn_frame = 0;
                m->frames.n = 0;
                pictures[0].n = 0;
                m->tex_display = 0;
                if (save_presentation) config_save(&cfg);
                save_presentation = false;
            }
        }
        const bool use_r = r_gpu && (!solo_game || cfg.view.cells[0].r);
        const bool use_classic = classic_cell >= 0 && (!solo_game || !requested_r);
        const bool independent = use_r || use_classic;
        const int resolution_step = hotkey[LINK_HOTKEY_RESOLUTION_UP] - hotkey[LINK_HOTKEY_RESOLUTION_DOWN];
        if (use_classic && resolution_step && (!use_r || focus == classic_cell)) {
            const unsigned scale = classic_step_resolution(classic->resolution, resolution_step);
            if (scale != classic_scale(classic->resolution)) {
                classic->resolution = scale;
                config_remember_custom(&cfg, TIMING_C);
                if (!play_path && !record_path) config_save(&cfg);
            }
        } else if (use_r && (hotkey[LINK_HOTKEY_BOX] || resolution_step)) {
            SDL_FRect viewport = {0};
            const unsigned limit = r_view_box_limit(renderer, r_profile->aspect, race_source_w, race_source_h, r_texture_limit, &viewport);
            if (hotkey[LINK_HOTKEY_BOX]) {
                r_profile->box = r_next_box(r_profile->box, limit);
                if (r_profile->box && r_profile->resolution)
                    r_profile->resolution = r_box_raster(r_profile->resolution, r_profile->box, limit);
            }
            if (resolution_step && viewport.h > 0) {
                const float horizontal = 4 * viewport.h / (3 * viewport.w);
                const int grid = r_grid_width(r_profile->box ? race_source_w : 512, horizontal, r_texture_limit);
                const int height = r_profile->box ? race_source_h : 384;
                const unsigned max = r_profile->box ? limit : (unsigned)r_raster_limit(grid, height, r_texture_limit);
                const unsigned automatic = SDL_max(((int)viewport.w + grid - 1) / grid,
                                                   ((int)viewport.h + height - 1) / height);
                r_profile->resolution = r_hotkey_resolution(r_profile->resolution, r_profile->box, max, automatic, resolution_step);
            }
            config_remember_custom(&cfg, TIMING_R);
            if (!play_path && !record_path) config_save(&cfg);
        }
        const bool scene_capture = independent || switchable || r_traced;
        if (r_gpu) r_gpu_profile_enable(r_gpu, profiling && use_r);
        if (dev.on) /* dev: */
            dev_turn(&dev, machines, count, recording, semantic, &cfg.view, classic_picture, /* dev: */
                     &semantic_any, shot_dir, use_r ? r_gpu : NULL, r_drawn_frame, /* dev: */
                     different, switchable ? &requested_r : NULL, &paused, &step, &running); /* dev: */
        if (!running) break;
        Machine *const replay_host = &machines[REF];
        const LinkFrame *last = &replay_host->last;
        const bool watch_requested = capture_races && (last->game_flags & LINK_GAME_PLAY_RECORDING);
        if (watched && (last->game_flags & LINK_GAME_RECORDING_BROWSER) && !watch_requested) {
            demo_close(watched);
            watched = NULL;
            watch_stopping = false;
            race_view = race_view_defaults;
            watch_held = 0;
            replay_host->entered = false;
            replay_host->cursor = (DemoCursor){0};
            menu_route.port = -1; /* a held Cancel must not close the browser too */
        }
        if (watch_requested && replay_host->recording_name[0]) {
            char path[sizeof recordings + LINK_RECORDING_NAME], error[256];
            struct stat st;
            if (demo_recording_path(path, sizeof path, recordings, replay_host->recording_name) &&
                !stat(path, &st) && S_ISREG(st.st_mode)) {
                watched = demo_load(path, error, sizeof error);
                if (!watched) log_printf(stderr, LOG_WARNING, "%s\n", error);
                else if (!demo_race_setup(watched)) {
                    demo_close(watched);
                    watched = NULL;
                }
            }
            replay_host->recording_name[0] = 0;
            if (watched) {
                replay_host->entered = false;
                replay_host->cursor = (DemoCursor){.settings = demo_settings(watched)};
                clear_sound(machines, count);
            }
        }
        if (watched) {
            uint16_t buttons = dev.on ? dev.pad : 0;
#ifdef SHIP_TOUCH_PAD
            buttons |= touch_pad_sample(&touch_pad).buttons;
#endif
            watch_pressed |= buttons & ~watch_held;
            watch_held = buttons;
            const bool *keys = SDL_GetKeyboardState(NULL);
            const bool cancel_watch = ((buttons | watch_pressed) & PAD_START) || system_back_pending ||
                ((escape_pressed || keys[SDL_SCANCODE_ESCAPE]) && blocked_key != SDL_SCANCODE_ESCAPE);
            if (cancel_watch && !dev.on) paused = false;
            watch_stopping |= cancel_watch || (replay_host->entered && demo_over(watched, &replay_host->cursor));
        }
        if (!watched && last->phase != PHASE_RACE) race_view = race_view_defaults;
        const bool race_hotkeys = last->phase == PHASE_RACE && !last->halt &&
            !(last->game_flags & LINK_GAME_RESULTS_MENU) && !capture.target.op && !capture_consumed;
        if ((watched && (watch_pressed & PAD_TRIANGLE)) || (race_hotkeys && hotkey[LINK_HOTKEY_REPLAY_CAMERA]))
            race_view ^= LINK_RACE_DIRECTOR;
        if ((watched && (watch_pressed & PAD_SQUARE)) || (race_hotkeys && hotkey[LINK_HOTKEY_TOGGLE_HUD]))
            race_view ^= LINK_RACE_HIDE_HUD;
        const Demo *playback = watched ? watched : dev.live ? NULL : played; /* dev: live after the CLI demo */
        const bool playing = playback != NULL;
        const bool settings_available = !playing && !record_legacy && solo_game;
#ifdef SHIP_RELEASE
        update_poll(&update);
        if (update.restart) { running = false; break; }
#endif
        LinkAdapters adapter_prompt = {0};
        if (settings_available && r_gpu && adapter_count) {
            adapter_prompt.count = adapter_count;
            adapter_prompt.selected = selected_adapter >= 0 ? (uint32_t)selected_adapter : 0;
            for (unsigned a = 0; a < adapter_count; a++)
                SDL_strlcpy(adapter_prompt.names[a], adapters[a].name, LINK_ADAPTER_NAME);
        }
        const bool text_was = text_mode;
        const bool text_next = settings_available && (last->game_flags & LINK_GAME_TEXT);
        if (text_next != text_mode) {
            if (text_next) SDL_StartTextInput(window);
            else SDL_StopTextInput(window);
            text_mode = text_next;
            inputs.text = text_mode;
            typed.count = 0;
        }
        const bool action_menu = settings_available && (last->game_flags & LINK_GAME_ACTION_MENU);
        if (!action_menu) capture = (HostCapture){0};
        const uint64_t capture_now = SDL_GetTicksNS();
        if (capture.target.op && !capture.conflict && capture_now >= capture.deadline) capture = (HostCapture){0};
        if (host_capture_pads(&capture, &cfg, &inputs)) {
            capture_consumed = true;
            if (!capture.target.op) config_save(&cfg);
        }
        const bool menu_hints = settings_available &&
            ((last->phase == PHASE_MENU && (last->screen <= 3 || last->screen == 11 || last->screen == 20 ||
                                           last->screen == 22 || last->screen == LINK_SCREEN_RECORDINGS)) ||
             (last->phase == PHASE_RACE && last->halt == 1));
        LinkInputMenu input_menu;
        if (action_menu) host_input_menu(&input_menu, &inputs, &capture, capture_now);
        else if (menu_hints) host_input_menu(&input_menu, &inputs, NULL, 0);
#ifndef __EMSCRIPTEN__
        disc_session_tick(&disc);
        const uint32_t music_sources = music_setup_state(&music_setup);
        const uint8_t disc_status = settings_available ? disc.status : LINK_DISC_NONE;
        if (action_menu || menu_hints) input_menu.disc = disc_status;
#else
        const uint32_t music_sources = ship_web_music_sources();
        const uint8_t disc_status = LINK_DISC_NONE;
#endif
        const bool menu_back = menu_has_back(last);
        const bool in_menu = menu_back || last->phase == PHASE_ELSEWHERE;
        const unsigned menu_port = pad_count == 2 && (last->game_flags & LINK_GAME_MENU_PAD_2 ||
            (machines[REF].kind == MACHINE_E && last->phase == PHASE_MENU && last->screen == 7));
        const bool capturing = capture.target.op && !capture.conflict;
        /* Turbo also runs the harness's and the keyboard's steps while paused. */
        const bool fast = (!paused || step) && (turbo || (!capturing && hotkey_held[LINK_HOTKEY_FAST_FORWARD]));
        if (game_only || e_machine >= 0) {
            const LinkFrame *feedback_frame = e_machine >= 0 ? &machines[e_machine].last : last;
            const bool active = !watched && !paused && !fast && (game_only || !play_path) && feedback_frame->phase == PHASE_RACE &&
                !feedback_frame->halt && (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS);
            const uint64_t now = SDL_GetTicksNS();
            for (size_t g = 0; g < gamepad_slots; g++) {
                HostGamepad *pad = &gamepads[g];
                if (!pad->handle) continue;
                const int p = route.pads[0] >> g & 1 ? 0 : route.pads[1] >> g & 1 ? 1 : -1;
                gamepad_rumble(pad, active && p >= 0 && (unsigned)p < pad_count && !keyboard_last[p]
                                     ? feedback_frame->motors[p] : 0, now);
                unsigned triggers = 0;
                const unsigned feedback = game_only && p >= 0 && (unsigned)p < pad_count ? cfg.trigger_feedback[p] : 0;
                if (active && feedback && (last->game_flags & (LINK_GAME_DRIVING_1 << p))) {
                    for (unsigned b = RACE_BRAKE_LEFT; b <= RACE_BRAKE_RIGHT; b++)
                        for (unsigned s = 0; s < LINK_MAP_SLOTS; s++) {
                            const InputMapping m = cfg.map[p][b][s];
                            if (!host_map_pad(&inputs, m.device, g)) continue;
                            if (m.code == (PAD_BIND_AXIS | (SDL_GAMEPAD_AXIS_LEFT_TRIGGER + 1))) triggers |= 1;
                            if (m.code == (PAD_BIND_AXIS | (SDL_GAMEPAD_AXIS_RIGHT_TRIGGER + 1))) triggers |= 2;
                        }
                }
                gamepad_adaptive_airbrakes(pad, triggers ? feedback : 0, triggers);
            }
        }
        /* Live solo play: no field-indexed demo to keep on stock PAL. */
        const bool live_solo = solo_game && !playing && !record_legacy;
        /* Live decoupled play: G's detached race beside the others' PAL fields. */
        const bool live_decoupled = decoupled && sim_machine >= 0 && !playing && !record_path;
        const bool live_solo_r = live_solo && use_r && requested_r;
        /* A native recording's settings hold the rate each request went with;
         * its last word paces the window, and each request takes its own. */
        const bool replay_rate = playing && (exact_playback || watched);
        const unsigned race_steps = live_solo || live_decoupled ? (manual_native ? recording_steps : profile->steps)
            : replay_rate && sim_machine >= 0
            ? (machines[sim_machine].cursor.settings.flags & LINK_SETTINGS_SIM_MASK) >> LINK_SETTINGS_SIM_SHIFT : 0;
        /* A detached race runs on G's own deadlines in either presentation. */
        const bool paced = (independent || race_steps) && !fast;
        const bool race_sync = independent && !fast && profile->vsync;
        if (paced != r_paced || r_fps != profile->fps) {
            /* Changes to the presentation clock never rebase the PAL clock. */
            next_present_ns = 0;
            r_fps = profile->fps;
        }
        if (paced != r_paced) {
            r_paced = paced;
            r_scene.sample_ns = r_scene.span_ns = 0;
            next_frame_ns = SDL_GetTicksNS();
            event_ns = 0;
        }
        const uint64_t turn_ns = paced ? SDL_GetTicksNS() : 0;
        if (!paused) keyboard_steps = 0;
        const bool keyboard_step = keyboard_steps != 0;
        const bool force_present = step || keyboard_step;
        const bool hiding = demo_frame_hidden(playback, replay_host->entered, last);
        bool advance = force_present || (!paused && (!paced || hiding || turn_ns >= next_frame_ns));
        bool race_sample = false;
        bool capture_frame = false, final_frame = false, demo_finished = false;
        /* Sparse captures still need native draws for page feedback and glow
         * history. Only rasterize extra samples for pictures we actually save. */
        const bool sparse_classic = cli.headless && !dev.on && !perf.file && (shot_frame_n || shot);
        const int classic_limit = sparse_classic ? 0 : r_texture_limit;
        unsigned classic_raster = sparse_classic ? 1 : classic_scale(classic->resolution);
        uint64_t sample_ns = 0;
        if (paced) {
            /* The worker clock advances through unseen fields, the viewer's
             * clock does not. Don't schedule that gap again after resume. */
            if (paused || hiding) {
                next_frame_ns = turn_ns;
                r_scene.sample_ns = r_scene.span_ns = 0;
                event_ns = 0;
            } else if (advance) {
                if (turn_ns - next_frame_ns > 4 * field_period) {
                    next_frame_ns = turn_ns;
                    r_scene.sample_ns = r_scene.span_ns = 0;
                    event_ns = 0;
                }
                sample_ns = next_frame_ns;
                next_frame_ns += field_period;
            }
        }
        step = false;
        Machine *ref = &machines[REF];
        const Machine *sim = &machines[sim_machine >= 0 ? sim_machine : REF];
        const bool seek_sample = keyboard_step && race_steps && sim->last.next_event_ticks && !sim->last.halt;
        const bool was_menu = (live_solo_r || use_classic) && r_menu_picture(&machines[scene_machine].last);
        bool menu_picture = was_menu, menu_changed = false;
        const uint32_t previous_scene = r_scene.field.serial;
        const int16_t previous_offset[2] = {ref->last.screen_offset[0], ref->last.screen_offset[1]};
        phase_begin(); /* SHIP3OUT_PHASES: the pad is the first phase of the turn */
        if (!advance) {
            if (profiling) perf_mark = osd_split(&osd, PERF_INPUT, perf_mark);
            goto present;
        }
        const bool reduce_lag = (live_solo || live_decoupled) && !profile->input_lag_original;
        LinkSettings settings = {0};
        if (settings_available || (watched && watch_stopping)) {
            const unsigned box_limit = use_r
                ? r_view_box_limit(renderer, r_profile->aspect, race_source_w, race_source_h, r_texture_limit, NULL) : 0;
            settings = game_settings(&cfg, box_limit, osd_mode, turbo, live_solo_r || (watched && use_r && requested_r),
                                       live_solo || watched, solo_game && r_gpu, pad_count);
            if (manual_native && profile->steps != recording_steps) {
                settings.flags = (settings.flags & ~LINK_SETTINGS_SIM_MASK) | (recording_steps << LINK_SETTINGS_SIM_SHIFT);
                settings.video_preset = VIDEO_CUSTOM;
            }
#ifdef SHIP_RELEASE
            if (update_supported && settings_available)
                settings.flags |= LINK_SETTINGS_UPDATE_OPTION | (cfg.startup_updates > 0 ? LINK_SETTINGS_STARTUP_UPDATES : 0);
#endif
            if (live_solo && !capture_native) settings.flags |= LINK_SETTINGS_NO_AUTO_RECORD;
            if (manual_native) settings.input_devices |= LINK_INPUT_SIM_LOCKED;
        }
        uint8_t text[LINK_TEXT_KEYS] = {0};
        if (text_mode && typed.count) {
            const unsigned n = SDL_min(typed.count, (unsigned)LINK_TEXT_KEYS);
            memcpy(text, typed.key, n);
            typed.count -= n;
            memmove(typed.key, typed.key + n, typed.count);
        }
        const uint32_t finishes = ref->last.finishes;
        LinkControllers controllers = {0};
        uint32_t live = 0, e_digital = 0;
        if (!playing) {
            const bool game_pad = game_only && !record_legacy;
            if (e_machine >= 0) {
                for (size_t g = 0; g < gamepad_slots; g++)
                    if ((route.pads[0] | (pad_count == 2 ? route.pads[1] : 0)) >> g & 1)
                        host_e_controller_mode(&gamepads[g]);
            }
            const bool *down = SDL_GetKeyboardState(NULL);
            if ((!escape_pressed && !down[SDL_SCANCODE_ESCAPE]) || blocked_key == SDL_SCANCODE_ESCAPE) escape_button = 0;
            else if (!escape_button) escape_button = menu_back ? PAD_TRIANGLE : PAD_START;
            const uint16_t back = escape_button | (system_back_pending ? (menu_back ? PAD_TRIANGLE : PAD_START) : 0);
#ifdef SHIP_TOUCH_PAD
            const TouchSample touch = touch_pad_sample(&touch_pad);
#endif
            if (in_menu) {
                const bool text_keys = text_was || text_mode;
                inputs.blocked = blocked_key;
                uint16_t keys = host_menu_buttons(&inputs, true, false);
                /* Start confirms like Cross in menus with a way back; in a race the keyboard
                 * goes through the player's mappings, where Enter stays Start, never the throttle. */
                if (menu_back && keys & PAD_START) keys = (keys & ~PAD_START) | PAD_CROSS;
                uint16_t menu = (text_keys ? keys & TEXT_BUTTONS : keys) | back;
                menu |= host_menu_buttons(&inputs, false, true);
#ifdef SHIP_TOUCH_PAD
                menu |= touch.buttons;
#endif
                if (capture_consumed) menu_route.blocked |= menu;
                live = menu_repeat(&menu_held_repeat, route_buttons(&menu_route, menu_port, menu),
                                   SDL_GetTicksNS(), ref->last.frame);
                if (capturing) {
                    /* Escape is handled above; a capture can take every key and button. */
                    live = 0;
#ifdef SHIP_TOUCH_PAD
                    live |= (uint32_t)(touch.buttons & PAD_TRIANGLE) << (16 * menu_port);
#endif
                }
                if (text_keys) menu_route.blocked |= keys & ~TEXT_BUTTONS; /* typed keys stay unpressed until let go */
                /* The emulator owns pause in comparisons; its pause owner is private. */
                if (machines[REF].kind == MACHINE_E && pad_count == 2 && last->phase == PHASE_RACE)
                    live |= live << 16;
            } else {
                /* An Enter held from the menu's Cross must not turn into a Start press in the race. */
                if (menu_route.port >= 0 && blocked_key == SDL_SCANCODE_UNKNOWN)
                    blocked_key = down[SDL_SCANCODE_RETURN] ? SDL_SCANCODE_RETURN :
                        down[SDL_SCANCODE_KP_ENTER] ? SDL_SCANCODE_KP_ENTER : SDL_SCANCODE_UNKNOWN;
                menu_route.port = -1;
                menu_held_repeat = (MenuRepeat){0};
            }
            inputs.blocked = blocked_key;
            for (unsigned p = 0; p < pad_count; p++) {
                const size_t primary = route.primary[p];
                const HostGamepad *pad = primary != HOST_NO_PAD ? &gamepads[primary] : NULL;
                uint16_t brakes;
                const bool analog = e_machine >= 0 ? !(pad && pad->e_digital) : game_pad || !in_menu;
                if (pad && pad->e_digital) e_digital |= 1u << p;
                const uint16_t game = host_player_buttons(&inputs, p, analog,
                    settings_available && cfg.analog_airbrakes[p], &controllers.axes[p], &brakes);
                if (!in_menu) {
                    live |= (uint32_t)(game | (!p ? back : 0)) << (p * 16);
                    controllers.airbrakes |= (uint32_t)brakes << (p * 16);
                }
                if (in_menu && controllers.axes[p]) controllers.axes[p] = 0x80808080;
                if (game_pad && pad && SDL_GetBooleanProperty(SDL_GetGamepadProperties(pad->handle),
                                                                SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false))
                    controllers.rumble |= 1u << p;
            }
#ifdef SHIP_TOUCH_PAD
            if (!in_menu) {
                live |= touch.buttons;
                if (touch.steering || (touch.axes && !controllers.axes[0]))
                    controllers.axes[0] = (touch.axes & 0xffff0000u) |
                        (controllers.axes[0] ? controllers.axes[0] & 0xffffu : 0x8080u);
            }
#endif
        }
        system_back_pending = false;
        capture_consumed = false;
        if (dev.on && !playing) live |= dev_live_pad(&dev, ref); /* dev: */
        /* A pad action on this field wins; never replace an existing selection. */
        const bool can_tap = last->phase == PHASE_MENU || (last->phase == PHASE_RACE && last->halt == 1);
        const uint32_t menu_tap = !live && !capturing && !playing && can_tap ? menu_touch.pending : 0;
        menu_touch.pending = 0;

        phase_split(PHASE_DBG_INPUT);
        if (profiling) perf_mark = osd_split(&osd, PERF_INPUT, perf_mark);
        /* E is the oracle, so its seam is the gate.  A candidate may run at
         * that seam or behind it, but never ahead: G waits at each seam until
         * E has reached it.  (The previous minimum let either machine hold the
         * other back, which made E look as if its input had stopped.) */
        int met = ref->seam;
        bool lockstep = pair && !live_decoupled;
        for (int i = 0; i < count; i++)
            if (machines[i].seam != met || machines[i].part != DEMO_RACE) lockstep = false;
        uint32_t lowest_k = UINT32_MAX;
        for (int i = 0; i < count; i++)
            if (machines[i].race_k < lowest_k) lowest_k = machines[i].race_k;
        bool parked[MAX_MACHINES] = { false };
        bool holding[MAX_MACHINES] = { false }; /* parked at its line: asked after the reference */
        uint32_t legacy_pad = 0, legacy_dev = 0;
        LinkControllers legacy_controllers = {0};
        uint32_t recorded_word = 0;
        for (int i = 0; i < count; i++) {
            Machine *m = &machines[i];
            m->asked = m->seam <= met;
            /* A machine whose race update came a field early is a race frame
             * ahead; it waits once for the others. */
            if (lockstep && m->race_k > lowest_k) m->asked = false;
            if (!m->asked) continue;
            uint32_t pad = live;
            LinkControllers devices = controllers;
            bool race_actions = capture_native && !in_menu;
            /* The pad chosen on seeing the line is read before the first race
             * frame, as the recordings have it. */
            LinkPhase phase = (LinkPhase)m->last.phase;
            if (phase == PHASE_RACE && m->part == DEMO_RACE && m->last.frame == m->line_frame) phase = PHASE_ELSEWHERE;
            const bool menu_input = live_solo_r && ((phase == PHASE_MENU && m->last.screen != UINT32_MAX) ||
                                                   (phase == PHASE_RACE && m->last.halt == 1));
            /* Parked at an in-race restart, a machine spends the reference's
             * restart-setup turns with it; the reference takes no words there. */
            const bool restarting = phase == PHASE_LINE && m->part == DEMO_RACE;
            if (watched ? !m->entered || watch_stopping : playing && race_demo && !m->entered) {
                pad = 0;
                devices = (LinkControllers){0};
            } else if (replay_rate) {
                pad = demo_pad(watched ? watched : played, &m->cursor, phase, m->last.screen);
                devices = m->cursor.controllers;
                if (rerecord && !watched && i == REF)
                    recorded_word = demo_rerecord_field(recording, &m->cursor);
            } else if (m->catch_up) {
                pad = m->sent;
                devices = m->controllers;
                race_actions = m->sent_race_actions;
            } else if (m->settle > 0 && !menu_input) {
                pad = 0;
                devices = (LinkControllers){0};
                race_actions = false;
            } else if (playing) {
                pad = demo_pad(played, &m->cursor, phase, m->last.screen);
                devices = m->cursor.controllers;
            }
            /* dev: the harness bits.  They are state, applied at the race
             * update itself, so unlike the pad no machine takes them late. */
            uint32_t dev_bits = m->catch_up ? m->sent_dev
                              : playing ? (replay_rate || m->part == DEMO_RACE ? m->cursor.dev : 0)
                              : (dev.autopilot ? DEV_AUTOPILOT | DEV_WARP_BITS(dev.warp) : DEV_PICKUP_BITS(dev.pickup))
                                | (dev.rescue ? DEV_RESCUE : 0)
                                | (m->part == DEMO_RACE ? dev.unplugged * DEV_UNPLUG(0) : 0);
            /* Live decoupled race: G's pad, stamped with G's clock, is held
             * back so G's picture answers it when E's does (to be validated).
             * Measured input-to-picture lag: E averages 120.7 ms across its
             * 40 ms update. Reduced: R 20/9/13/13 ms at 1×/2×/4×/8×, classic
             * G 20/18/37/29. Original reads once per update, so it holds a
             * field plus whole updates: with the stock field's delay R answers
             * 70.5 ms before E (held 100, 9.5 late), Classic 40.2 (held 60). */
            const bool held_back = live_decoupled && race_steps && i == sim_machine && phase == PHASE_RACE;
            if (live_decoupled && i == sim_machine) {
                const uint64_t now = (uint64_t)m->last.instructions_hi << 32 | m->last.instructions_lo;
                if (held_n && now < held[(held_n - 1) % HELD_PADS].ticks) held_n = 0; /* a snapshot loaded */
                held[held_n++ % HELD_PADS] = (HeldPad){ now, pad, dev_bits & DEV_UNPLUG_MASK, devices };
            }
            if (held_back) {
                const uint64_t now = (uint64_t)m->last.instructions_hi << 32 | m->last.instructions_lo;
                const uint64_t held_ms = profile->input_lag_original ? (r_machine >= 0 ? 100 : 60)
                                       : r_machine >= 0 ? (race_steps == 1 ? 101 : race_steps == 2 ? 112 : 108)
                                                        : (race_steps <= 2 ? 101 : 88);
                const uint64_t lag = held_ms * PSX_CPU_HZ / 1000;
                const unsigned first = held_n > HELD_PADS ? held_n - HELD_PADS : 0;
                unsigned k = held_n - 1;
                while (k > first && held[k % HELD_PADS].ticks + lag > now) k--;
                const HeldPad *h = &held[k % HELD_PADS];
                pad = h->pad;
                devices = h->devices;
                dev_bits = (dev_bits & ~DEV_UNPLUG_MASK) | h->unplug;
            }
            /* Field-indexed tapes carry the shared input, not G's delayed
             * copy. Playback applies the machine's delay again. */
            if (record_legacy && i == REF) {
                legacy_pad = pad;
                legacy_controllers = devices;
                legacy_dev = dev_bits;
            }
            /* E reads the shared pad one PAL field later than G. Keep
             * that alignment for comparisons, legacy demos/recordings and
             * Original race input, but not for live solo R's menus. Native
             * recordings store the actual fields sent to G, replayed undelayed. */
            if (!held_back && !replay_rate && !m->catch_up &&
                ((!play_path && !record_legacy) || m->part != DEMO_BOOT) && m->kind != MACHINE_E) {
                uint32_t delayed = m->input_delay;
                const LinkControllers old_devices = m->delayed_controllers;
                const bool delayed_race_actions = m->delayed_race_actions;
                if (!m->last.race_tick) {
                    m->input_delay = pad;
                    m->delayed_controllers = devices;
                    m->delayed_race_actions = race_actions;
                }
                if (!reduce_lag && !menu_input) {
                    pad = delayed;
                    devices = old_devices;
                    race_actions = delayed_race_actions;
                }
                const uint32_t unplug = dev_bits & DEV_UNPLUG_MASK; /* dev: */
                if (!reduce_lag && !menu_input) dev_bits = (dev_bits & ~DEV_UNPLUG_MASK) | m->unplug_delay;
                if (!m->last.race_tick) m->unplug_delay = unplug;
            }
            m->catch_up = false;
            m->sent = pad;
            m->controllers = devices;
            m->sent_race_actions = race_actions;
            m->sent_dev = dev_bits; /* dev: */
            m->sent_phase = phase;
            m->sent_screen = m->last.screen;
            /* A machine parked before the line, or for a turn ahead of the
             * reference, takes its pad every turn, so the delay above holds
             * the previous field's when it is released. While the reference
             * waits, a candidate already level with its race clock waits too.
             * Parked ahead in a race it runs nothing; parked at its line it
             * holds there, running the field as retail runs setup fields. */
            const bool level = lockstep && i != REF && !ref->asked && m->last.race_clock != UINT32_MAX
                               && ref->last.race_clock != UINT32_MAX && m->last.race_clock >= ref->last.race_clock;
            parked[i] = i != REF && m->seam == met &&
                        (m->wait || level || (restarting ? ref->last.restarts <= m->last.restarts : phase == PHASE_LINE));
            holding[i] = parked[i] && phase == PHASE_LINE;
            m->wait = false;
            m->asked = !parked[i];
        }
        /* Only a resume word can leave a race tape's blind pause. Keep the
         * worker clock and pad history exact, but don't send those scenes or
         * rasterize Classic for them. Resume requests get the normal picture. */
        const bool blind_idle = solo_game && !paused && !watch_stopping && (watched || (playing && race_demo)) &&
            ref->last.phase == PHASE_RACE && ref->last.halt == 1 && !ref->cursor.resume;
        const bool scene_publish = r_diagnostic || (independent && !blind_idle);
        const uint32_t classic_distance = classic->draw_distance == SCENE_DRAW_ALL
            ? SCENE_DRAW_CLASSIC_FULL : SCENE_DRAW_CLASSIC;
        /* Original PAL Classic draws the checkpoint itself. Other presentations
         * need the game's scanout; only R can switch back to a frozen RGB view. */
        const bool classic_checkpoints = solo_game && use_classic && scene_publish && (record_path || demo_checks) &&
                                         classic_distance == SCENE_DRAW_CLASSIC && classic->fps == R_FPS_PAL;
        const bool retain_picture = (switchable && use_r) || ((record_path || demo_checks) && !classic_checkpoints);
        const uint32_t scene_picture = blind_idle && scene_capture ? LINK_PICTURE_NONE :
            !solo_game || !independent || (use_r && switchable && !requested_r) ? LINK_PICTURE_RGB :
            LINK_PICTURE_NONE;
        /* Decoupled: the others take a field only on the turn after G's
         * crossed one, so its detached race samples run between their fields. */
        if (live_decoupled && machines[sim_machine].asked && machines[sim_machine].last.race_tick)
            for (int i = 0; i < count; i++)
                if (i != sim_machine) machines[i].asked = false;
        /* The reference's line or restart, seen this turn, releases a parked
         * machine in the same turn: its start and first update run on the pad
         * the reference's first update reads. A machine holding at its line
         * is asked then too, holding on unless released. */
        bool release[MAX_MACHINES] = { false };
        for (int pass = 0; running && pass < 2; pass++) {
            if (pass) {
                /* E's start (8012324c) runs in its line turn, or in the turn
                 * before for a recorded `begun` start: G then takes its start
                 * and update-0 samples in that turn, with E's, and holds once
                 * more for the line. */
                const bool ref_start = ref->asked && ref->last.start_frame && ref->last.start_frame == ref->last.frame;
                const bool ref_line = ref->last.phase == PHASE_RACE && ref->part != DEMO_RACE;
                bool any = false;
                for (int i = 0; i < count; i++) {
                    const Machine *m = &machines[i];
                    const bool begun = ref_start && play_path && m->last.starts
                                       && demo_race_begun(played, m->last.starts - 1);
                    release[i] = parked[i] && (m->part == DEMO_RACE ? ref->last.restarts > m->last.restarts
                                                                    : ref_line || begun);
                    any = any || release[i] || holding[i];
                }
                if (!any) break;
            }
            for (int i = 0; running && i < count; i++) {
                Machine *m = &machines[i];
                if (pass ? !release[i] && !holding[i] : !m->asked) continue;
                m->asked = true;
                LinkOriginal original = {0};
                const uint32_t replayed = m->cursor.settings.flags;
                const unsigned steps = replay_rate ? (replayed & LINK_SETTINGS_SIM_MASK) >> LINK_SETTINGS_SIM_SHIFT
                                                   : race_steps;
                const bool early_race = replay_rate ? (replayed & LINK_SETTINGS_INPUT_LAG) &&
                                                      !(replayed & LINK_SETTINGS_INPUT_LAG_ORIGINAL)
                                                    : reduce_lag;
                if (playing && exact_playback) {
                    original = played_original;
                } else if (settings_available) {
                    original = cfg.original;
                    original.present |= LINK_ORIGINAL_KEEP;
                }
                const uint32_t watch_command = watched
                    ? (watch_requested ? LINK_RACE_ENTER | LINK_RACE_BROWSER |
                         (demo_pads(watched) == 2 ? LINK_RACE_SECOND_PAD : 0) : LINK_RACE_BLIND) |
                         (watch_stopping ? LINK_RACE_STOP : 0)
                    : watch_requested ? LINK_RACE_REJECT : 0;
                LinkAsk ask = { .pad = m->sent,
                                .controllers = m->controllers,
                                .start = play_path ? demo_race_start(played, m->starts) : (LinkStart){ 0 },
                                .late = play_path && demo_race_late(played, m->starts),
                                .begun = play_path && demo_race_begun(played, m->starts),
                                .early = play_path ? demo_race_early(played, m->starts) : LINK_EARLY_NONE,
                                .early_restart = play_path ? demo_restart_early(played, m->last.restarts + 1)
                                                           : LINK_EARLY_NONE,
                                .second = play_path ? demo_race_second(played, m->starts) : LINK_SECOND_NONE,
                                .second_restart = play_path ? demo_restart_second(played, m->last.restarts + 1)
                                                            : LINK_SECOND_NONE,
                                .spu_state = semantic_any && i == REF && m->part == DEMO_RACE && m->race_k == 0,
                                .dev = watched ? watch_stopping ? 0 : m->sent_dev &
                                    (DEV_AUTOPILOT | DEV_RESCUE | DEV_WARP_BITS(15) | DEV_PICKUP_BITS(15) | DEV_UNPLUG_MASK)
                                    : m->sent_dev | dev.ask[i], /* dev: */
                                .hold = pass && holding[i] && !release[i],
                                .e_digital = i == e_machine ? e_digital : 0,
                                .scene_distance = scene_capture && i == scene_machine ?
                                    (use_classic ? classic_distance : mirror_r ? 0 : r_profile->draw_distance) : 0,
                                .scene_picture = scene_picture,
                                .scene_flags = (early_race ? LINK_SCENE_EARLY_RACE : 0) |
                                               (live_solo_r ? LINK_SCENE_EARLY_PAUSE : 0) |
                                               (scene_capture && !scene_publish ? LINK_SCENE_DEFER : 0) |
                                               (retain_picture ? LINK_SCENE_RETAIN_PICTURE : 0) |
                                               (profiling ? LINK_SCENE_PROFILE : 0),
                                .race_steps = steps,
                                .music_seed = music_seed,
                                .music_sources = settings_available ? music_sources : 0,
#ifndef __EMSCRIPTEN__
                                .music_picker = settings_available ? music_setup.picker : (LinkMusicPicker){0},
#endif
#ifdef SHIP_RELEASE
                                .update = settings_available ? update.page : 0,
#endif
                                .menu_tap = playing ? m->cursor.menu_tap : menu_tap,
                                .settings = replay_rate && (!watch_stopping || watch_requested) ? m->cursor.settings : settings,
                                .input_menu = playing && exact_playback && m->cursor.input_menu ? *m->cursor.input_menu :
                                              action_menu || menu_hints ? input_menu : (LinkInputMenu){.disc = disc_status},
                                .original = original,
                                .race_demo = watch_command ? watch_command : race_demo && playing
                                    ? m->entered ? LINK_RACE_BLIND : m->last.ok ? 0 : LINK_RACE_ENTER
                                    : capture_races && !playing && cfg.recording != RECORD_OFF ? LINK_RACE_CAPTURE | save_status : 0,
                                .resume = playing && m->cursor.resume ? *m->cursor.resume : (LinkRaceResume){0},
                                .adapters = adapter_prompt };
                ask.race_demo |= race_view;
                dev.ask[i] = 0; /* dev: */
                memcpy(ask.text, playing ? m->cursor.text : text, sizeof ask.text);
                const bool enter = (ask.race_demo & LINK_RACE_ENTER) != 0;
                const LinkRaceSetup *setup = watched ? demo_race_setup(watched) : race_setup;
                const bool mirror = mirror_r && i == sim_machine;
                for (unsigned copy = 0; copy <= (unsigned)mirror; copy++) {
                    Machine *target = copy ? scene_source : m;
                    if (copy) {
                        ask.scene_distance = r_profile->draw_distance;
                        ask.scene_flags &= ~LINK_SCENE_CLASSIC_PAL;
                        ask.scene_picture = LINK_PICTURE_NONE;
                        ask.spu_state = 0;
                    }
                    if (use_r && target == scene_source && (mirror_r || !picture_on_view(&cfg.view, -1, sim_machine)))
                        ask.race_demo |= LINK_RACE_DIRECTOR_CLEARANCE;
                    if (ask.scene_distance == classic_distance && classic->fps == R_FPS_PAL)
                        ask.scene_flags |= LINK_SCENE_CLASSIC_PAL;
                    if (!io_full(target, &ask, sizeof ask, true) ||
                        (enter && (!io_full(target, (void *)setup, sizeof *setup, true) ||
                         !io_full(target, (void *)demo_race_ghost(watched ? watched : played), setup->ghost_bytes, true)))) {
                        log_printf(stderr, LOG_DIFFERENCE, "[%s] the machine went away\n", target->name);
                        running = false;
                        failed = true;
                        break;
                    }
                }
            }
            for (int i = 0; running && i < count; i++) {
                if (!(pass ? release[i] || holding[i] : machines[i].asked)) continue;
                if (!receive(&machines[i], route_for(&cfg.view, focus, i), playback, race_sync && !R_VSYNC_REQUIRED)) {
                    running = false;
                    failed = true;
                    continue;
                }
                if (mirror_r && i == sim_machine) {
                    const LinkFrame *a = &machines[i].last, *b = &scene_source->last;
                    char error[160] = "worker reply or clock mismatch";
                    /* Different camera visibility changes GPU work within a
                     * field. Match the input boundary (field and physics
                     * sample), not the cost of drawing up to that boundary. */
                    if (!receive(scene_source, ROUTE_MUTE, playback, false) ||
                        a->frame != b->frame || a->race_clock != b->race_clock ||
                        a->race_tick != b->race_tick || a->physics_steps != b->physics_steps ||
                        (dual_scene && !scene_read(classic_scene, machines[i].scene, a->scene_bytes,
                                                   sample_ns, error, sizeof error))) {
                        log_printf(stderr, LOG_DIFFERENCE,
                                   "[G] %s: frame %u/%u, race %u/%u, sample %u/%u, steps %u/%u (R)\n",
                                   error, a->frame, b->frame, a->race_clock, b->race_clock,
                                   a->race_tick, b->race_tick, a->physics_steps, b->physics_steps);
                        failed = true;
                        running = false;
                        break;
                    }
                }
                if ((race_demo || watched) && machines[i].last.phase == PHASE_LINE) machines[i].entered = true;
                if (perf.file && &machines[i] == sim) perf_replies++;
                if (profiling && machines[i].last.cpu_profile.samples) {
                    const LinkCpuProfile *p = &machines[i].last.cpu_profile;
                    osd_add(&osd, PERF_GAME, p->game_ns);
                    osd_add(&osd, PERF_GAME + 1, p->physics_ns);
                    osd_add(&osd, PERF_GAME + 2, p->graphics_ns);
                    osd_add(&osd, PERF_GAME + 3, p->raster_ns);
                    osd_add(&osd, PERF_GAME + 4, p->scene_ns);
                    osd_add(&osd, PERF_GAME + 5, p->audio_ns);
                    osd_add(&osd, PERF_GAME + 6, p->reply_ns);
                }
                if (settings_available && (machines[i].last.game_flags & LINK_GAME_EXIT)) {
                    running = false;
                    break;
                }
                const LinkInputCommand command = machines[i].last.input_command;
#ifdef SHIP_RELEASE
                if (settings_available && machines[i].last.phase == PHASE_MENU)
                    update_command(&update, &cfg, command.op);
#endif
#ifndef __EMSCRIPTEN__
                if (!read_only_assets && settings_available && machines[i].last.phase == PHASE_MENU &&
                    command.op >= LINK_DISC_EXTRACT && command.op <= LINK_DISC_CLEANUP)
                    disc_session_command(&disc, command.op);
#endif
                if (settings_available && menu_has_back(&machines[i].last)) {
#ifdef __EMSCRIPTEN__
                    if (command.op == LINK_MUSIC_ADD) ship_web_choose_music();
#else
                    if (!read_only_assets) music_setup_command(&music_setup, window, command);
#endif
                }
                if (settings_available && command.op && command.kind == LINK_BIND_MAP && command.port < LINK_MAP_PAGES &&
                    command.value < config_map_rows(command.port)) {
                    bool save = false;
                    switch (command.op) {
                    case LINK_BIND_RESET:
                        host_map_reset(&cfg, &inputs, command.port);
                        save = true;
                        break;
                    case LINK_BIND_BEGIN:
                        host_capture_begin(&capture, &command, &inputs, SDL_GetTicksNS());
                        break;
                    case LINK_BIND_CLEAR:
                        config_map_delete_newest(cfg.map[command.port][command.value]);
                        save = true;
                        break;
                    case LINK_BIND_ACCEPT:
                        if (capture.conflict && command.port == capture.target.port &&
                            command.value == capture.target.value) {
                            host_map_add(&cfg, &inputs, command.port, command.value, capture.candidate);
                            save = true;
                        }
                        capture = (HostCapture){0};
                        break;
                    case LINK_BIND_CANCEL: capture = (HostCapture){0}; break;
                    }
                    if (save) config_save(&cfg);
                }
                const LinkOriginal *kept = &machines[i].last.original;
                if (settings_available && (kept->present & LINK_ORIGINAL_ALL)) {
                    cfg.original = *kept;
                    cfg.original.present &= (1u << LINK_ORIGINAL_BUTTON) - 1;
                    config_save(&cfg);
                }
                const LinkSettings *edit = &machines[i].last.settings;
                if (settings_available && (edit->flags & LINK_SETTINGS_ENABLED)) {
                    const bool fullscreen = (edit->flags & LINK_SETTINGS_FULLSCREEN) != 0;
                    const bool resize = edit->scale != (uint32_t)cfg.scale;
                    cfg.scale = (int)edit->scale;
                    cfg.music = music = (edit->flags & LINK_SETTINGS_MUSIC) != 0;
                    cfg.skip_movies = (edit->flags & LINK_SETTINGS_SKIP_MOVIES) != 0;
#ifdef SHIP_RELEASE
                    if (update_supported && ((edit->flags ^ settings.flags) & LINK_SETTINGS_STARTUP_UPDATES))
                        cfg.startup_updates = (edit->flags & LINK_SETTINGS_STARTUP_UPDATES) != 0;
#endif
#ifdef SHIP_TOUCH_PAD
                    cfg.touch_overlay = link_touch_overlay(edit->input_devices);
                    cfg.touch_digital = (edit->input_devices & LINK_INPUT_TOUCH_DIGITAL) != 0;
#endif
                    cfg.language = (edit->flags & LINK_SETTINGS_LANGUAGE_MASK) >> LINK_SETTINGS_LANGUAGE_SHIFT;
                    for (unsigned p = 0; p < 2; p++) {
                        const unsigned brakes = link_settings_brakes(edit, p);
                        cfg.analog_airbrakes[p] = (brakes & LINK_BRAKE_ANALOG) != 0;
                        cfg.trigger_feedback[p] = brakes >> LINK_BRAKE_FEEDBACK_SHIFT;
                    }
                    cfg.osd_mode = osd_mode = link_osd_mode(edit);
                    cfg.recording = edit->input_devices & LINK_INPUT_RECORDING_OFF ? RECORD_OFF :
                        edit->flags & LINK_SETTINGS_AUTO_RECORD ? RECORD_AUTOSAVED : RECORD_ENABLED;
                    const unsigned previous_steps = profile->steps;
                    const ColourMode previous_color = classic->color;
                    const bool want_remastered = edit_video(&cfg, &settings, edit);
                    last_race_present = 0;
                    if (profile->steps != previous_steps) event_ns = 0;
                    if (classic->color != previous_color) machines[i].tex_display = 0;
                    if (want_remastered != cfg.view.cells[0].r) {
                        requested_r = want_remastered;
                        save_presentation = !cli.no_save;
                    }
                    if (fullscreen != cfg.fullscreen) set_fullscreen(window, &cfg, fullscreen);
                    else if (resize && !cfg.fullscreen) apply_window_size(window, &cfg);
                    config_save(&cfg);
                }
                if (settings_available && i == r_machine &&
                    machines[i].last.adapter_edit != LINK_ADAPTER_NONE) {
                    const unsigned wanted = machines[i].last.adapter_edit;
                    if (wanted < adapter_count && (int)wanted != selected_adapter) {
                        /* Every machine's picture texture belongs to the old renderer. */
                        for (int k = 0; k < count; k++) {
                            if (machines[k].texture) SDL_DestroyTexture(machines[k].texture);
                            machines[k].texture = NULL;
                            machines[k].tex_w = machines[k].tex_h = 0;
                        }
                        const bool switched = switch_r_gpu(window, adapters, adapter_count, wanted,
                                                           &gpu, &renderer, &r_gpu, &r_texture_limit,
                                                           &selected_adapter);
                        r_sync_requested = false;
                        if (switched && selected_adapter >= 0) {
                            cfg.gpu_adapter = selected_adapter;
                            config_save(&cfg);
                        } else if (!switched && !r_gpu) {
                            running = false;
                            failed = true;
                        }
                    }
                }
                if (i != sim_machine) continue;
                const LinkFrame *f = &machines[i].last;
                race_sample = f->race_tick != 0;
                race_samples += f->race_tick == LINK_RACE_CHECKPOINT;
                player_substeps += f->race_tick > LINK_RACE_CHECKPOINT;
                if (race_steps && sample_ns) {
                    if (f->next_event_ticks) {
                        const uint64_t ticks = ((uint64_t)f->instructions_hi << 32) | f->instructions_lo;
                        if (event_ns && ticks >= event_ticks) {
                            sample_ns = event_ns + (ticks - event_ticks) * 1000000000ull / PSX_CPU_HZ;
                        } else {
                            /* A field-only reply doesn't schedule the first detached event.
                             * Start that clock at the request that actually reached it. */
                            sample_ns = turn_ns;
                            r_scene.sample_ns = r_scene.span_ns = 0;
                        }
                        event_ns = sample_ns;
                        event_ticks = ticks;
                        next_frame_ns = sample_ns + (uint64_t)f->next_event_ticks * 1000000000ull / PSX_CPU_HZ;
                    } else {
                        event_ns = 0;
                    }
                }
                if (!scene_capture || i != scene_machine) continue;
                if (!scene_publish) {
                    scene_pending = true;
                    continue;
                }
                scene_pending = false;
                if ((!f->next_event_ticks || f->pause_picture) && r_scene.motion.head.type) {
                    r_scene.motion = (SceneRaceMotion){0};
                    ++r_scene.motion_version;
                }
                /* A pause scene is a menu picture, not an interpolation
                 * endpoint. Resume with a fresh pair of racing scenes. */
                const uint64_t scene_ns = live_solo_r && f->pause_picture ? 0 : sample_ns;
                char error[160] = "no scene section";
                const uint64_t decode_start = profiling ? SDL_GetTicksNS() : 0;
                f = &scene_source->last;
                if (!f->scene_bytes ||
                    !scene_read(&r_scene, scene_source->scene, f->scene_bytes, scene_ns, error, sizeof error)) {
                    log_printf(stderr, LOG_DIFFERENCE, "[G] scene decode: %s at frame %u\n", error, f->frame);
                    running = false;
                    failed = true;
                    continue;
                }
                if (profiling) decode_ns += SDL_GetTicksNS() - decode_start;
                r_trace_scene(&r_scene, f->race_clock); /* dev: */
                const bool scene = r_scene.field.serial != 0;
                r_fields[scene ? 1 : f->video ? 2 : 0]++;
                if (machines[i].last.picture == LINK_PICTURE_RGB) r_scene_rgb_bytes += (uint64_t)f->width * f->height * 3;
                if (scene && !(r_scene.field.head.flags & SCENE_FIELD_UI) && f->width && f->height) {
                    race_source_w = (int)f->width;
                    race_source_h = (int)f->height;
                }
                if (f->scene_bytes > r_largest) r_largest = f->scene_bytes;
                r_dropped = r_scene.field.dropped;
                r_record_ns += r_scene.field.record_ns;
                r_bytes += f->scene_bytes;
                r_projection += r_scene.field.projection_checks;
            }
        }
        if (!running) break;
        dev_received(&dev, machines, count); /* dev: */
        for (int i = 0; i < count; i++) {
            Machine *m = &machines[i];
            if (!m->asked || m->last.starts == m->starts) continue;
            uint32_t n = m->starts++;
            /* G reports only the count: it has no retail start words,
             * and takes the recorded page parity at race entry. */
            if (m->kind == MACHINE_G) continue;
            LinkStart got = m->last.start, want = play_path ? demo_race_start(played, n) : got;
            char text[DEMO_START_TEXT];
            demo_start_text(text, &got);
            printf("[%c] entered race %u with start %s\n", tag_of(m), n, text);
            if (!want.instructions_lo && !want.instructions_hi) {
                log_printf(stdout, LOG_WARNING, "[%c] demo: race %u's `sync race` has no start (E's entry): it runs on the machine's own clocks\n",
                           tag_of(m), n);
            } else {
                /* E has no guest instruction counter to compare with G's
                 * work clock; its words and its own recording still
                 * have to agree. */
                if (machines[REF].kind == MACHINE_E) {
                    got.instructions_lo = got.instructions_hi = 0;
                    want.instructions_lo = want.instructions_hi = 0;
                }
                if (!memcmp(&got, &want, sizeof got)) continue;
                if (m == ref && m->kind == MACHINE_E) {
                    /* The demo's start words are the recording machine's
                     * pre-race loading state. E is the oracle, so a
                     * different loading state is not an E failure. The race
                     * inputs and every semantic boundary after the line stay
                     * compared. */
                    demo_start_text(text, &want);
                    log_printf(stdout, LOG_WARNING,
                               "[%c] demo: race %u's recorded start words differ from E's pre-race state: %s\n",
                               tag_of(m), n, text);
                    continue;
                }
                starts_bad = true;
                demo_start_text(text, &want);
                log_printf(stdout, LOG_DIFFERENCE, "[%c] demo: race %u was not entered as recorded: start %s\n", tag_of(m), n, text);
            }
        }
        for (int c = 1; c < count; c++) {
            Semantic *sem = semantic[c];
            if (!sem) continue;
            const Machine *cand = &machines[c];
            for (int side = 0; side < 2; side++) {
                const Machine *m = side ? cand : ref;
                if (!m->asked) continue;
                semantic_feed(sem, side, m->semantic, m->last.semantic_bytes, stdout);
                /* Sound from the line on, keyed by the race's seam and its place in it. */
                if (m->part != DEMO_RACE) continue;
                if (!side && m->last.spu_state_bytes)
                    semantic_spu_state(sem, (uint32_t)m->seam, m->spu_state, m->last.spu_state_bytes, stdout);
                semantic_spu(sem, side, (uint32_t)m->seam, m->spu_writes, m->last.spu_writes, m->last.spu_uploads,
                             stdout);
                semantic_sound(sem, side, SEM_OUT_SAMPLES, (uint32_t)m->seam, m->pcm[SRC_SPU], m->last.spu_frames,
                               stdout);
                semantic_sound(sem, side, SEM_OUT_MUSIC, (uint32_t)m->seam, m->pcm[SRC_CD], m->last.cd_frames, stdout);
                semantic_sound(sem, side, SEM_OUT_MUSIC, (uint32_t)m->seam, m->pcm[SRC_XA], m->last.xa_frames, stdout);
            }
        }

        phase_split(PHASE_DBG_WAIT);
        if (profiling) {
            const uint64_t now = SDL_GetTicksNS();
            osd_add(&osd, PERF_DECODE, decode_ns);
            osd_add(&osd, PERF_MACHINE, now - perf_mark - decode_ns);
            perf_mark = now;
        }
        final_frame = !race_sample && frames + 1 == frames_wanted;
        capture_frame = shot_frame_n && scene_machine >= 0 && !race_sample && machines[scene_machine].asked &&
            in_frames(shot_frames, shot_frame_n, machines[scene_machine].last.frame);
        if (sparse_classic && (capture_frame || (shot && final_frame)))
            classic_raster = classic_scale(classic->resolution);
        /* Advance the PAL page and glow history even when presentation skips
         * a field. The window reuses this cached picture after verification. */
        if (classic_checkpoints && ref->asked && (classic_scene->field.head.flags & SCENE_FIELD_CLASSIC)) {
            if (!render_classic(&classic_cache, ref, classic_scene, 1, true, classic->color,
                                classic_raster, classic_limit)) {
                log_printf(stderr, LOG_DIFFERENCE, "cannot render Classic at G frame %u\n", ref->last.frame);
                failed = true;
                break;
            }
        }
        /* Compare each new Classic picture at its PAL endpoint, not
         * interpolated presents, repeated fields or shared RGB menus. */
        if (check_classic && sim->asked && (classic_scene->field.head.flags & SCENE_FIELD_CLASSIC) &&
            (classic_cache.serial != classic_scene->held || classic_cache.epoch != classic_scene->resource_epoch)) {
            const LinkFrame *f = &sim->last;
            if (!dual_scene) classic_output->last = *f;
            const uint64_t start = profiling ? SDL_GetTicksNS() : 0;
            const uint8_t *native;
            if (f->picture != LINK_PICTURE_RGB || !f->width || !f->height ||
                f->width != classic_output->last.width || f->height != classic_output->last.height ||
                !render_classic(&classic_cache, classic_output, classic_scene, 1, true, classic->color,
                                classic_raster, classic_limit) || !(native = native_picture(classic_output))) {
                log_printf(stderr, LOG_DIFFERENCE, "cannot compare L and C at G frame %u\n", f->frame);
                failed = true;
                break;
            }
            if (profiling) {
                const uint64_t elapsed = SDL_GetTicksNS() - start;
                osd_add(&osd, PERF_COMPOSE, elapsed);
                perf_mark += elapsed;
            }
            compare_classic(&classic_stats, sim, native, desync_dir);
        }
        for (int i = 0; i < count; i++) {
            Machine *m = &machines[i];
            if (!m->asked) continue;
            if (m->part != DEMO_RACE) continue;
            if (m->race_k == 0) {
                m->start_clock = m->last.race_clock;
                m->start_sounds = m->last.sound_updates;
                m->start_updates = m->last.updates;
                if (record_legacy && i == REF && !m->line_clock)
                    demo_record_first(recording, m->start_clock);
            }
            Demo *const early_out = record_legacy && i == REF ? recording : NULL;
            const Demo *const early_in = play_path && !exact_playback ? played : NULL;
            if (m->race_k == 1 && third_update_early(m->line_clock, m->start_clock, m->last.race_clock))
                race_early(m, early_out, early_in, 0, m->start_sounds);
            if (m->race_k == 1 && second_update_late(m->line_clock, m->start_clock, m->last.race_clock))
                race_second(m, early_out, early_in, 0, m->start_updates);
            if (m->last.restarts != m->restarts) {
                m->restarts = m->last.restarts;
                m->resuming = true;
                m->resume_k = m->race_k;
                m->resume_clock[0] = m->last.race_clock;
            } else if (m->resuming && m->race_k == m->resume_k + 1) {
                m->resume_clock[1] = m->last.race_clock;
                m->resume_sounds = m->last.sound_updates;
                m->resume_updates = m->last.updates;
            } else if (m->resuming && m->race_k == m->resume_k + 2) {
                m->resuming = false;
                if (third_update_early(m->resume_clock[0], m->resume_clock[1], m->last.race_clock))
                    race_early(m, early_out, early_in, m->restarts, m->resume_sounds);
                if (second_update_late(m->resume_clock[0], m->resume_clock[1], m->last.race_clock))
                    race_second(m, early_out, early_in, m->restarts, m->resume_updates);
            }
            /* The game updates every second field. When its first race update
             * comes one field after race frame 0 rather than two, this frame is
             * race frame 2 and the recording's word for it is never given. */
            if (m->race_k == 1 && m->last.race_clock != m->start_clock) {
                m->race_k = 2;
                printf("[%c] its first race update came a field early; this is race frame 2\n", tag_of(m));
                if (play_path && !exact_playback && !demo_skip(played, &m->cursor))
                    log_printf(stdout, LOG_DIFFERENCE, "[%c] demo: the recording changes input on the race frame skipped\n", tag_of(m));
                if (early_out) {
                    demo_record_dev(early_out, legacy_dev); /* dev: */
                    demo_record(early_out, m->sent_phase, m->sent_screen, legacy_pad, legacy_controllers);
                }
                continue;
            }
            /* Slowest waits, by race clock: its update count. A reference
             * ahead waits a turn, which leaves its input unmoved, and the
             * candidate runs it as an extra field on its last pad, as after a
             * restart whose setup time G does not model. A candidate ahead,
             * as when the reference's update 0 comes a field after its line,
             * is parked a turn: it takes that turn's word but runs nothing. */
            const uint32_t clock = m->last.race_clock, ref_clock = ref->last.race_clock;
            if (!lockstep || i == REF || !ref->asked || m->race_k != ref->race_k || m->last.restarts != ref->last.restarts
                || clock == UINT32_MAX || ref_clock == UINT32_MAX || clock == ref_clock)
                continue;
            if (clock < ref_clock) m->catch_up = true;
            else m->wait = true;
            printf("[%c] %s the reference's race clock at race frame %u; %s waits\n", tag_of(m),
                   m->catch_up ? "behind" : "ahead of", m->race_k, m->catch_up ? "the reference" : "it");
        }
        /* The race frame each picture shows; a machine held this turn still
         * shows its last. */
        uint32_t ref_k = ref->race_k - !ref->asked;

        phase_split(PHASE_DBG_SYNC);
        for (int i = 0; i < count; i++) {
            const Machine *m = &machines[i];
            if (!m->asked || !picture_on_view(&cfg.view, focus, i)
                || !in_frames(shot_frames, shot_frame_n, m->last.frame))
                continue;
            if (!write_shot(shot_dir, m, scanout_name(m))) shot_failed = true;
        }

        phase_split(PHASE_DBG_COMPARE);
        bool ref_racing = ref->asked && ref->part == DEMO_RACE && ref->sent_phase == PHASE_RACE;
        if (lockstep && !decoupled) {
            for (int c = 1; c < count; c++) {
                Machine *cand = &machines[c];
                uint32_t cand_k = cand->race_k - !cand->asked;
                if (ref_k != cand_k) continue;
                const bool menu = ref->last.halt || cand->last.halt;
                if (menu != menu_up[c]) {
                    menu_up[c] = menu;
                    log_printf(stdout, LOG_NEUTRAL, menu ? "%s or %s has a race menu up at race frame %u; pictures are not compared\n"
                                                        : "%s and %s left the race menu at race frame %u; comparing pictures again\n",
                               cand->name, ref->name, ref_k);
                }
                if (menu) continue;
                /* User-approved: after a load the display keeps the loading
                 * screen until the race's first picture is flipped to, and the
                 * two machines get there at different race frames. */
                const bool loading = ref->last.loading || cand->last.loading;
                if (loading != loading_up[c]) {
                    loading_up[c] = loading;
                    log_printf(stdout, LOG_NEUTRAL, loading ? "%s or %s shows the loading screen at race frame %u; pictures are not compared\n"
                                                           : "%s and %s show the race from race frame %u; comparing pictures\n",
                               cand->name, ref->name, ref_k);
                }
                if (loading) continue;
                bool same = ref->last.width == cand->last.width && ref->last.height == cand->last.height;
                const char *how = same ? "a different picture" : "a different size";
                if (same && (!verification_hash(ref) || !verification_hash(cand))) {
                    log_printf(stderr, LOG_DIFFERENCE, "cannot verify machine scanouts at race frame %u\n", ref_k);
                    failed = true;
                    break;
                }
                same = same && ref->hash == cand->hash;
                compared[c]++;
                if (semantic[c]) semantic_picture(semantic[c], (uint32_t)ref->seam, ref_k, same, stdout);
                if (!same) {
                    if (!different[c]++) {
                        log_printf(stdout, LOG_DIFFERENCE,
                                   "%s parted company with %s at race frame %u (frames %u and %u): %s\n",
                                   cand->name, ref->name, ref_k, ref->last.frame, cand->last.frame, how);
                    }
                    last_different[c] = ref_k;
                    if (!picture_diverged[c]) {
                        picture_diverged[c] = true;
                        desync_from[c] = ref_k;
                        desyncs[c]++;
                        desync_shoot(desync_dir, ++desync_episodes, ref, cand, ref_k);
                    }
                } else if (picture_diverged[c]) {
                    picture_diverged[c] = false;
                    log_printf(stdout, LOG_MATCH,
                               "%s and %s have the same picture again at race frame %u; desync %u spanned %u frames\n",
                               cand->name, ref->name, ref_k, desyncs[c], ref_k - desync_from[c]);
                }
            }
            if (failed) break;
        }
        if (record_legacy && ref->asked) {
            demo_record_dev(recording, legacy_dev); /* dev: */
            demo_record(recording, ref->sent_phase, ref->sent_screen, legacy_pad, legacy_controllers);
            /* Checks name the frame by race frame, which a field-early first
             * update puts one past the machine's own frame count. */
            if (ref_racing && ref->last.frame % DEMO_CHECK_EVERY == 0) {
                if (!verification_hash(ref)) { failed = true; break; }
                demo_record_check(recording, ref->line_frame + 1 + ref->race_k, ref->hash);
            }
        } else if (manual_native && ref->asked) {
            demo_record_input_menu(recording, action_menu || menu_hints ? &input_menu : NULL);
            recorded_word = menu_tap
                ? demo_record_menu_field(recording, ref->controllers, ref->sent_dev, &settings, text, menu_tap)
                : ref->sent_race_actions
                    ? demo_record_race_field(recording, ref->sent, ref->controllers, ref->sent_dev, &settings, text)
                : demo_record_field(recording, ref->sent, ref->controllers, ref->sent_dev, &settings, text);
        }
        /* Saved races without checks get the same cadence as live sessions.
         * Loading before the line consumes no native requests. */
        if (recorded_word && !demo_checks && !blind_idle &&
            (ref->last.finishes != finishes || (ref_racing && recorded_word % DEMO_CHECK_EVERY == 0))) {
            if (!verification_hash(ref)) { failed = true; break; }
            demo_record_check(recording, recorded_word, ref->hash);
        }
        /* Record each race from the field after its line
         * (or restart) to its finish. Quitting, restarting or a dev load
         * drops it unpublished. */
        if (capture_races && ref->asked && !watched) {
            if (cfg.recording == RECORD_OFF || ref->last.phase == PHASE_MENU || ref->last.race_setup || dev.loads != race_loads) {
                demo_close(completed_race);
                completed_race = NULL;
                save_status = 0;
                demo_close(race_rec);
                race_rec = NULL;
            }
            if (race_rec) {
                if (ref->last.resumed.update) demo_record_resume(race_rec, &ref->last.resumed);
                /* A paused request advances the game clock but menu navigation isn't driving. */
                if (race_paused)
                    demo_record_field(race_rec, 0, ref->controllers, ref->sent_dev, &settings, NULL);
                else if (ref->sent_race_actions)
                    demo_record_race_field(race_rec, ref->sent, ref->controllers, ref->sent_dev, &settings, NULL);
                else demo_record_field(race_rec, ref->sent, ref->controllers, ref->sent_dev, &settings, NULL);
                race_paused = ref->last.halt == 1;
                const bool completed = ref->last.finishes != finishes;
                if (completed) {
                    completed_race = race_rec;
                    save_status = LINK_RACE_SAVE_READY;
                    race_rec = NULL;
                }
            }
            if (completed_race && ((cfg.recording == RECORD_AUTOSAVED && save_status == LINK_RACE_SAVE_READY) ||
                                   (ref->last.game_flags & LINK_GAME_SAVE_RECORDING))) {
                char path[1100];
                if (SDL_CreateDirectory(recordings) && demo_publish(completed_race, recordings, path, sizeof path)) {
                    log_printf(stdout, LOG_MATCH, "recording saved: %s\n", path);
                    save_status = LINK_RACE_SAVED;
                    demo_close(completed_race);
                    completed_race = NULL;
                } else {
                    log_printf(stderr, LOG_WARNING, "could not write a race demo in %s\n", recordings);
                    save_status = LINK_RACE_SAVE_ERROR;
                }
            }
            if (cfg.recording != RECORD_OFF && ref->last.race_setup && (settings.flags & LINK_SETTINGS_ENABLED)) {
                race_rec = demo_create(NULL);
                if (race_rec && demo_record_race(race_rec, &settings, &ref->race_setup, ref->race_ghost)) {
                    demo_record_pads(race_rec, pad_count);
                    race_loads = dev.loads;
                    race_paused = false;
                } else {
                    log_printf(stderr, LOG_WARNING, "recording: cannot start a race demo\n");
                    demo_close(race_rec);
                    race_rec = NULL;
                }
            }
        }
        for (int i = 0; i < count; i++) {
            Machine *m = &machines[i];
            uint64_t want;
            if (!playing || !demo_checks || watched || !m->asked) continue;
            if (exact_playback) {
                if (!demo_check(played, &m->cursor, m->cursor.words, &want)) continue;
            } else {
                if (m->part != DEMO_RACE || m->sent_phase != PHASE_RACE ||
                    !demo_check(played, &m->cursor, m->race_k, &want)) continue;
            }
            if (!exact_playback && m->last.halt) {
                checks_menu[i]++;
                continue;
            }
            checks_seen[i]++;
            if (!verification_hash(m)) {
                log_printf(stderr, LOG_DIFFERENCE, "[%c] missing classic picture hash at frame %u\n",
                           tag_of(m), m->last.frame);
                checks_bad[i]++;
                continue;
            }
            if (rerecord && i == REF) demo_record_check(recording, recorded_word, m->hash);
            if (!no_checkpoints && want != m->hash && !checks_bad[i]++)
                log_printf(stdout, LOG_DIFFERENCE, "[%c] demo: does not match the recording at race frame %u (frame %u)\n", tag_of(m), m->race_k,
                       m->last.frame);
        }

        /* Race frames count racing turns: restart setup, whose length is the
         * machine's own, is not one, as the setup before the line is not. */
        for (int i = 0; i < count; i++) {
            Machine *m = &machines[i];
            const bool racing = m->part == DEMO_RACE && m->last.phase == PHASE_RACE;
            if (!m->asked) {
                /* Parked ahead, it spends this race frame with the reference. */
                if (parked[i] && racing) m->race_k++;
                continue;
            }
            /* A candidate catching up repeats this race frame next turn. */
            if (racing && !m->catch_up && !m->last.race_tick) m->race_k++;
            LinkPhase phase = (LinkPhase)m->last.phase;
            bool to_race = phase == PHASE_RACE && m->part != DEMO_RACE;
            bool to_menu = phase == PHASE_MENU && m->part == DEMO_RACE;
            if (!to_race && !to_menu && m->part == DEMO_BOOT) {
                if (m->settle > 0) to_menu = --m->settle == 0;
                else if (m->settle < 0 && phase == PHASE_MENU) m->settle = MENU_SETTLE;
            }
            if (!to_race && !to_menu) continue;
            DemoPart part = to_race ? DEMO_RACE : DEMO_MENU;
            m->seam++;
            m->part = part;
            m->race_k = 0;
            m->resuming = false;
            if (to_race) {
                m->line_frame = m->last.frame;
                m->line_clock = m->last.race_clock;
                printf("[%c] reached the line on its frame %u\n", tag_of(m), m->last.frame);
            } else {
                printf("[%c] is at the menu on its frame %u\n", tag_of(m), m->last.frame);
            }
            if (play_path && !exact_playback) demo_enter(played, &m->cursor, part);
            if (record_legacy && i == REF) {
                demo_record_part(recording, part, m->last.frame, m->last.race_clock,
                                 m->kind == MACHINE_E && m->starts ? &m->last.start : NULL);
                /* E's start (8012324c) runs in its line turn or, when the
                 * first update's work before its clock crosses a blank, the
                 * turn before. Earlier is not modelled. */
                if (to_race && m->last.start_frame && m->last.start_frame != m->last.frame) {
                    if (m->last.start_frame + 1 != m->last.frame) {
                        fprintf(stderr, "[%c] race start on frame %u, %u frames before its line: not modelled\n",
                                tag_of(m), m->last.start_frame, m->last.frame - m->last.start_frame);
                        abort();
                    }
                    demo_record_begun(recording);
                }
            }
        }
        int seam_now = ref->seam;
        if (pair && seam_now > met) {
            const Machine *odd = NULL;
            for (int i = 1; i < count; i++)
                if (machines[i].part != ref->part) { odd = &machines[i]; break; }
            if (odd)
                log_printf(stdout, LOG_DIFFERENCE, "%s and %s went different ways at seam %d\n",
                           ref->name, odd->name, ref->seam);
            else if (ref->part == DEMO_RACE)
                printf(decoupled ? "at the line; side by side, not compared\n"
                       : count == 2 ? "both at the line; comparing every frame\n"
                                    : "all at the line; comparing every frame\n");
            else
                printf(count == 2 ? "both at the menu; carrying on\n"
                                  : "all at the menu; carrying on\n");
            /* The clock each machine reached the line with is pre-race state,
             * so its difference is part of the pre-race reporting. */
        }
        demo_finished = play_path && !dev.on && demo_over(played, &ref->cursor);
        if (demo_finished) {
            final_frame = true;
            if (shot) classic_raster = classic_scale(classic->resolution);
            else if (!capture_frame) running = false;
        }
        if (play_path && demo_over(played, &ref->cursor) && dev.on && !dev.live) { /* dev: */
            dev.live = paused = true;
            dev_say("%s is used up at frame %u; paused, taking live input\n", play_path, ref->last.frame);
        }

        if (running && !demo_finished && !paused && demo_frame_hidden(playback, ref->entered, &ref->last)) {
            if (profiling) osd_split(&osd, PERF_ANALYSIS, perf_mark);
            continue;
        }
        menu_picture = (live_solo_r || use_classic) && r_menu_picture(&machines[scene_machine].last);
        menu_changed = menu_picture && (!was_menu || previous_scene != r_scene.field.serial ||
                                        previous_offset[0] != ref->last.screen_offset[0] ||
                                        previous_offset[1] != ref->last.screen_offset[1]);
        if (keyboard_step) {
            /* A VBlank may precede the next physics event. Service its pad,
             * audio and textures, but don't spend the key press on it. */
            if (seek_sample && !race_sample && sim->last.next_event_ticks && !sim->last.halt &&
                frames + 1 != frames_wanted) {
                ++frames;
                if (profiling) osd_split(&osd, PERF_ANALYSIS, perf_mark);
                continue;
            }
            --keyboard_steps;
        }
        if (paced && !paused && running && !menu_changed && r_catchup_fields < 2 && !shot_frame_n &&
            !final_frame && SDL_GetTicksNS() >= next_frame_ns) {
            /* Bound catch-up in PAL fields, not detached substeps. One
             * VSync wait can leave more than two substeps due. */
            r_catchup_fields += !race_sample;
            frames += !race_sample;
            phase_split(PHASE_DBG_PRESENT);
            if (profiling) osd_split(&osd, PERF_ANALYSIS, perf_mark);
            continue;
        }

    present:;
        if (profiling) perf_mark = osd_split(&osd, PERF_ANALYSIS, perf_mark);
        r_catchup_fields = 0;
        /* Present changed menus on this turn, without a race cap or (where
         * controllable) SDL's VSync queue. Refresh idle menus for window/overlay changes. */
        const bool sync = R_VSYNC_REQUIRED || (race_sync && !menu_picture);
        if (sync != r_sync_requested || menu_picture != r_menu_pacing) {
            next_present_ns = 0;
            r_menu_pacing = menu_picture;
            if (sync != r_sync_requested) {
                r_sync_requested = sync;
                r_vsync = SDL_SetRenderVSync(renderer, sync ? 1 : 0) && sync;
            }
        }
        uint64_t present_period = 0;
        bool display_paced = false;
        uint64_t blend_ns = turn_ns;
#ifdef __ANDROID__
        float target_rate = 0;
        if (paced && independent && !menu_picture) {
            if (r_fps == R_FPS_DISPLAY) {
                if (android_frame_event) target_rate = -1;
            } else {
                const uint64_t cap = r_present_period(r_fps, field_period, refresh, r_vsync);
                if (cap) target_rate = (float)((double)SDL_NS_PER_SECOND / cap);
            }
        }
        if (target_rate != android_rate) {
            android_rate = target_rate;
            android_rate_set = android_set_frame_rate(target_rate);
            android_frame_ns = 0;
            next_present_ns = 0;
        }
        display_paced = android_rate_set && target_rate < 0;
        if (display_paced && android_frame_ns) blend_ns = android_frame_ns;
#endif
#ifdef __EMSCRIPTEN__
        const unsigned web_frame = ship_web_presentation_frame();
        /* Don't block simulation on refresh; only coalesce canvas submissions. */
        if (web_frame_seen == web_frame && !force_present && !shot_frame_n) {
            emscripten_sleep(1);
            goto next_turn;
        }
#endif
        if (paced) {
            if (!display_paced)
                present_period = menu_picture || !independent ? field_period : r_present_period(r_fps, field_period, refresh, r_vsync);
            if (!display_paced && !present_period && (paused || (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED)))
                present_period = refresh;
            const uint64_t now = SDL_GetTicksNS();
#ifdef __SWITCH__
            if (!present_ready && !force_present && !capture_frame && !final_frame) goto next_turn;
#endif
#ifdef __ANDROID__
            if (display_paced) {
                /* Use the newest pulse, not one submission for every missed refresh. */
                if (!android_frame_ns && !force_present && !capture_frame && !final_frame) goto next_turn;
                android_frame_ns = 0;
            }
#endif
            if (menu_changed) {
                next_present_ns = now + present_period;
            } else if (present_period && now < next_present_ns) {
                if (!force_present && !capture_frame && !final_frame)
                    goto next_turn;
            } else if (present_period) {
                /* Keep a steady deadline, but do not burst missed presentations. */
                if (!next_present_ns || now - next_present_ns >= present_period)
                    next_present_ns = now;
                next_present_ns += present_period;
            }
        }
#ifdef __EMSCRIPTEN__
        web_frame_seen = web_frame;
#endif
        int ow, oh;
        SDL_GetRenderOutputSize(renderer, &ow, &oh);
        /* Only a single, unobscured race picture can stand in for the whole
         * window. Keep a heartbeat for diagnostics and don't busy-loop when
         * an uncapped renderer relies on Present for pacing. */
        const LinkFrame *visible = &sim->last;
        bool race_window = solo_game && visible->phase == PHASE_RACE && !visible->loading &&
            !visible->halt && !visible->rgb24 && !visible->menu_view && !visible->menu_glyphs &&
            visible->screen_offset[0] == previous_offset[0] && visible->screen_offset[1] == previous_offset[1] &&
            !menu_picture && !menu_changed && !paused && !force_present && !shot_frame_n &&
            osd_mode != OSD_CURRENT && (!paced || present_period) &&
            (!use_r || (r_scene.field.serial && !(r_scene.field.head.flags & SCENE_FIELD_UI)));
#ifdef SHIP_TOUCH_PAD
        if (!playing || flex_top(oh)) race_window = false;
#endif
        const bool defer_clear = race_window && last_race_present && presented_osd == osd_mode &&
            SDL_GetTicksNS() - last_race_present < 100 * SDL_NS_PER_MS;
        if (!defer_clear) {
            SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
            SDL_RenderClear(renderer);
        }
        const int cell_count = (int)cfg.view.cell_count;
        const bool responsive = solo_game && cfg.view.cells[0].r;
        const AspectMode aspect = cell_count > 1 ? ASPECT_4_3 : responsive ? r_profile->aspect : classic->aspect;
        SDL_FRect panes[VIEW_CELLS_MAX], cells[VIEW_CELLS_MAX];
        bool shown[VIEW_CELLS_MAX] = { false };
        bool fresh[VIEW_CELLS_MAX] = { false };
        bool r_drawn = false;
        classic_menu.picture = remastered_menu.picture = NULL;
        const uint32_t previous_menu_view = menu_touch.picture.view;
        menu_touch.picture.view = 0;
        for (int c = 0; c < cell_count; c++) shown[c] = focus < 0 || focus == c;
        classic_picture = NULL;
        double blend = 1;
        if (independent) {
            r_scene.remastered.hud_clock_ms = 0;
            const bool paced_blend = paced && r_fps != R_FPS_PAL && r_scene.span_ns;
            r_scene.remastered.road_paced = paced_blend;
            if (paced_blend) {
                /* Non-player state still interpolates between PAL checkpoints. */
                const uint64_t elapsed = blend_ns > r_scene.sample_ns ? blend_ns - r_scene.sample_ns : 0;
                if (elapsed < r_scene.span_ns) blend = (double)elapsed / r_scene.span_ns;
                if (race_steps == 1)
                    r_scene.remastered.hud_clock_ms = SDL_min(SCENE_HUD_TICK_MS - 1, (uint32_t)(blend * SCENE_HUD_TICK_MS));
            }
            /* PAL 2X-8X: state captured once per PAL update (cameras without
             * live motion, resolved models, scenery) follows the published
             * substep, from the previous PAL scene to this one, also when
             * stepping or unpaced. Paced, the clock picks within the substep. */
            if (r_scene.motion.steps > 1 && r_scene.previous) {
                const double low = (double)r_scene.motion.phase / r_scene.motion.steps;
                const double high = (r_scene.motion.phase + 1.0) / r_scene.motion.steps;
                blend = paced_blend ? SDL_clamp(blend, low, high) : low;
            }
        }
        for (int c = 0; c < cell_count && running; c++) {
            if (!shown[c]) continue;
            SDL_FRect cell = focus >= 0 ? (SDL_FRect){ 0, 0, (float)ow, (float)oh }
                                        : (SDL_FRect){ c * (float)ow / cell_count, 0, (float)ow / cell_count, (float)oh };
            if ((focus >= 0 || cell_count == 1) && flex_top(oh)) cell.h = (float)flex_top(oh);
            panes[c] = cell;
            Machine *m = &machines[cfg.view.cells[c].machine];
            if (!cfg.view.cells[c].r) {
                const bool replay = c == classic_cell;
                if (replay && dual_scene) m = classic_output;
                const bool classic_scene_ready = replay && (classic_scene->field.head.flags & SCENE_FIELD_CLASSIC);
                if (classic_scene_ready) {
                    if (!solo_game && !dual_scene) {
                        classic_output->last = m->last;
                        m = classic_output;
                    }
                    /* Keep comparison and display on the same PAL glow history,
                     * even when the window interpolates between endpoints. */
                    const bool pal = classic->fps == R_FPS_PAL;
                    if (!render_classic(&classic_cache, m, classic_scene, pal ? 1 : blend,
                                        check_classic || pal, classic->color, classic_raster, classic_limit)) {
                        log_printf(stderr, LOG_DIFFERENCE, "[C] cannot present Classic scene %u at frame %u (%ux%u)\n",
                                   classic_scene->held,m->last.frame,m->last.width,m->last.height);
                        failed = true; running = false; break;
                    }
                } else if (replay) {
                    classic_cache.serial = 0;
                }
                if (replay) {
                    classic_picture = m;
                    if (capture_frame && !write_shot(shot_dir, m, "c"))
                        shot_failed = true;
                    if (classic_scene_ready && sparse_classic) continue;
                }
                /* The race draws into the other page until PutDispEnv. Outside
                 * that path (notably the startup logo), VRAM can change in place. */
                const LinkFrame *f = &m->last;
                const uint32_t page = !classic_scene_ready && m->kind == MACHINE_G && f->phase == PHASE_RACE &&
                    !f->loading && !f->rgb24 && f->display_serial != UINT32_MAX ? f->display_serial : 0;
                const bool upload = classic_scene_ready ? classic_cache.dirty : !page || page != m->tex_display;
                const AspectMode framing = aspect == ASPECT_OFF ? ASPECT_4_3 : aspect;
                cells[c] = fit(cell, framing);
                if (defer_clear) {
                    if (!upload) goto next_turn;
                    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
                    SDL_RenderClear(renderer);
                }
                if (draw(renderer, m, cells[c], framing,
                         solo_game && !playing && !record_legacy ? &menu_touch.picture : NULL, upload, page)) {
                    fresh[c] = classic_scene_ready ? classic_cache.dirty : f->display_serial != displayed[c];
                    displayed[c] = f->display_serial;
                    if (classic_scene_ready) classic_cache.dirty = false;
                } else if (classic_scene_ready) {
                    log_printf(stderr, LOG_DIFFERENCE, "[C] cannot display Classic picture: %s\n", SDL_GetError());
                    failed = true;
                    running = false;
                }
                continue;
            }
            m = scene_source;
            const bool scene = r_scene.field.serial != 0;
            const bool menu = scene && (r_scene.field.head.flags & SCENE_FIELD_UI);
            const bool video = !scene && m->last.video;
            const bool world = scene && !menu;
            const SDL_FRect viewport = fit(cell, aspect);
            const AspectMode still_aspect = responsive && video &&
                (aspect == ASPECT_16_9 || (aspect == ASPECT_OFF && cell.w * 9 >= cell.h * 16))
                ? ASPECT_16_9 : ASPECT_4_3;
            const SDL_FRect at = world ? viewport : fit(viewport, still_aspect);
            cells[c] = (SDL_FRect){ SDL_floorf(at.x), SDL_floorf(at.y), (float)(int)at.w, (float)(int)at.h };
            if (cells[c].w < 1 || cells[c].h < 1) continue;
            if (responsive && menu && at.w < viewport.w) {
                const uint8_t *rgb = r_scene.views[0].view.clear;
                SDL_SetRenderDrawColor(renderer, rgb[0], rgb[1], rgb[2], 255);
                SDL_RenderFillRect(renderer, &viewport);
            }
            /* The R cell is already black until a picture is submitted. */
            if (!scene && !video) {
                r_drawn_frame = 0;
                continue;
            }
            /* Relative to retail 4:3 framing, change horizontal FOV only. */
            const float horizontal = responsive && world ? (4 * cells[c].h) / (3 * cells[c].w) : 1;
            const uint64_t r_start = SDL_GetTicksNS();
            if (profiling) {
                osd_add(&osd, PERF_COMPOSE, r_start - perf_mark);
                perf_mark = r_start;
            }
            int w = SDL_min((int)cells[c].w, r_texture_limit);
            int h = SDL_min((int)cells[c].h, r_texture_limit), factor = 1;
            const int source_w = (int)m->last.width, source_h = (int)m->last.height;
            SDL_FRect source;
            const bool cropped = video && movie_crop(&m->last, still_aspect, &source);
            if (world && source_w && source_h && (r_profile->resolution || r_profile->box)) {
                const int box_w = r_profile->box ? r_grid_width(source_w, horizontal, r_texture_limit) : 0;
                const int box_limit = box_w ? SDL_min(R_SCALE_MAX, 2 * r_raster_limit(box_w, source_h, r_texture_limit)) : 0;
                if (r_profile->box && r_profile->box <= (unsigned)box_limit / 2) {
                    const unsigned output = r_profile->box;
                    unsigned raster = r_profile->resolution;
                    if (!raster) {
                        raster = SDL_max((w + box_w - 1) / box_w, (h + source_h - 1) / source_h);
                        raster = (raster + output - 1) / output * output;
                    }
                    factor = (int)(r_box_raster(raster, output, box_limit) / output);
                    w = box_w * (int)output;
                    h = source_h * (int)output;
                    box_unavailable = false;
                } else {
                    if (r_profile->box && !box_unavailable)
                        log_printf(stderr, LOG_WARNING, "[R] Cannot downsample to %ux: needs at least %ux raster, GPU fits %dx\n",
                                   r_profile->box, 2 * r_profile->box, box_limit);
                    box_unavailable = r_profile->box != 0;
                    if (r_profile->resolution) {
                        const int base_w = r_grid_width(512, horizontal, r_texture_limit), base_h = 384;
                        const unsigned limit = r_raster_limit(base_w, base_h, r_texture_limit);
                        const unsigned raster = SDL_min(r_profile->resolution, limit);
                        if (raster < r_profile->resolution && r_clamped_request != r_profile->resolution)
                            log_printf(stderr, LOG_DIFFERENCE, "[R] %ux raster limited to %ux by GPU texture size\n",
                                       r_profile->resolution, limit);
                        r_clamped_request = raster < r_profile->resolution ? r_profile->resolution : 0;
                        w = base_w * (int)raster;
                        h = base_h * (int)raster;
                    }
                }
            }
            SDL_Texture *picture = scene ? r_gpu_draw(r_gpu, &r_scene, blend, w, h, factor, r_texture_limit, r_profile->color,
                                                      source_w, source_h, horizontal)
                                         : r_gpu_video(r_gpu, m->video_version, m->video, source_w, source_h, m->video_pitch);
            r_draw_ns += SDL_GetTicksNS() - r_start;
            if (profiling) perf_mark = osd_split(&osd, PERF_RENDER, perf_mark);
            if (profiling) {
                const RProfile *p = r_gpu_profile(r_gpu);
                for (unsigned stage = 0; stage < R_CPU_STAGES; ++stage)
                    osd_add(&osd, PERF_R + stage, (uint64_t)(p->cpu_ms[stage] * 1e6));
                osd_add(&osd, PERF_R + R_CPU_STAGES, (uint64_t)(p->cpu_total_ms * 1e6));
                if (p->gpu_state == R_GPU_READY && p->gpu_frame != profiled_gpu_frame) {
                    profiled_gpu_frame = p->gpu_frame;
                    for (unsigned stage = 0; stage < R_GPU_STAGES; ++stage)
                        osd_sample(&osd, PERF_GPU + stage, (uint64_t)(p->gpu_ms[stage] * 1e6));
                    osd_sample(&osd, PERF_GPU + R_GPU_STAGES, (uint64_t)(p->gpu_total_ms * 1e6));
                }
            }
            if (!picture) {
                log_printf(stderr, LOG_DIFFERENCE, "[R] cannot draw: %s\n", SDL_GetError());
                running = false;
                failed = true;
                continue;
            }
            if (defer_clear) {
                if (r_gpu_profile(r_gpu)->cache_reused) goto next_turn;
                SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
                SDL_RenderClear(renderer);
            }
            r_drawn_frame = m->last.frame;
            r_drawn |= render_picture(renderer, picture, cropped ? &source : NULL, cells[c],
                                      cells[c], &m->last, responsive && world);
            fresh[c] = r_drawn && !r_gpu_profile(r_gpu)->cache_reused;
            if (scene && (m->last.menu_glyphs || m->last.menu_view)) {
                SDL_FRect layout = responsive && world ? fit(cells[c], ASPECT_4_3) : cells[c];
                layout.x += SDL_clamp(m->last.screen_offset[0], -16, 16) * (responsive && world ? 4 * cells[c].h / 3 : cells[c].w) / source_w;
                layout.y += SDL_clamp(m->last.screen_offset[1], -16, 16) * cells[c].h / source_h;
                menu_ink_draw(&remastered_menu, renderer, picture, cells[c], layout, &m->last, m->menu);
                if (solo_game && !playing && !record_legacy)
                    menu_touch_picture(&menu_touch.picture, cells[c], layout, &m->last, m->menu);
            }
            if (advance && !race_sample && machines[r_machine].asked && m->last.frame != r_shot_frame && in_frames(shot_frames, shot_frame_n, m->last.frame)) {
                r_shot_frame = m->last.frame;
                if (!write_r_shot(r_gpu, shot_dir, m->last.frame)) shot_failed = true;
            }
        }
        if (osd_mode == OSD_CURRENT && running) {
            char note[96], state_line[MAX_MACHINES][80] = { { 0 } },
                 picture_line[MAX_MACHINES][48] = { { 0 } };
            for (int c = 1; c < count; c++) {
                if (semantic[c]) semantic_note(semantic[c], state_line[c], sizeof state_line[c]);
                if (!compared[c]) snprintf(picture_line[c], sizeof picture_line[c], "PICTURES NOT COMPARED");
                else if (picture_diverged[c])
                    snprintf(picture_line[c], sizeof picture_line[c], "DESYNC AT RACE %u - %u DESYNC%s",
                             desync_from[c], desyncs[c], desyncs[c] == 1 ? "" : "S");
                else if (desyncs[c])
                    snprintf(picture_line[c], sizeof picture_line[c], "SYNCED - %u DESYNC%s",
                             desyncs[c], desyncs[c] == 1 ? "" : "S");
                else
                    snprintf(picture_line[c], sizeof picture_line[c], "SYNCED");
            }
            for (int c = 0; c < cell_count; c++) {
                if (!shown[c]) continue;
                const int i = (int)cfg.view.cells[c].machine;
                const int info = i > REF ? i : (focus >= 0 && count > 1 ? 1 : -1);
                const char *state = info > 0 ? state_line[info] : NULL;
                const double fps = machines[i].last.display_serial == UINT32_MAX ? -1 :
                                   rate_hz(&pictures[c], SDL_GetTicksNS());
                if (cfg.view.cells[c].r) {
                    if (r_scene.field.serial)
                        snprintf(note, sizeof note, "R - SCENE %u, %u VIEW%s", r_scene.held,
                                 r_scene.view_count, r_scene.view_count == 1 ? "" : "S");
                    else
                        snprintf(note, sizeof note, "R - %s", machines[i].last.video ? "VIDEO" : "BLANK");
                    const char *lines[] = { note, state };
                    if (r_drawn) overlay(renderer, cells[c], &machines[i], fps, 'R', lines, 2);
                    continue;
                }
                cell_note(note, sizeof note, &machines[i], slowest_other(machines, count, i), paused, turbo);
                const char *lines[] = { note, state, info > 0 ? picture_line[info] : NULL };
                overlay(renderer, panes[c], &machines[i], fps, cell_tag(&cfg.view, machines, c), lines, 3);
            }
        }
        if (osd_mode > OSD_CURRENT && running) {
            for (int c = 0; c < cell_count; c++) {
                if (!shown[c]) continue;
                const bool remastered = cfg.view.cells[c].r;
                const Machine *m = &machines[cfg.view.cells[c].machine];
                const uint64_t now = SDL_GetTicksNS();
                OsdRow rows[OSD_ROWS] = {
                    {"CPU host (elapsed)", osd.ms[PERF_INPUT] + osd.ms[PERF_DECODE] + osd.ms[PERF_ANALYSIS] +
                                 osd.ms[PERF_RENDER] + osd.ms[PERF_COMPOSE], OSD_CPU, true},
                    {"Input / events", osd.ms[PERF_INPUT], OSD_CPU, false},
                    {"Scene decode", osd.ms[PERF_DECODE], OSD_CPU, false},
                    {"Checks / recording", osd.ms[PERF_ANALYSIS], OSD_CPU, false},
                    {"R render submission", osd.ms[PERF_RENDER], OSD_CPU, false},
                    {"Window / OSD", osd.ms[PERF_COMPOSE], OSD_CPU, false},
                    {"CPU game (active elapsed)", osd.ms[PERF_GAME] + osd.ms[PERF_GAME + 1] +
                        osd.ms[PERF_GAME + 2] + osd.ms[PERF_GAME + 3] +
                        osd.ms[PERF_GAME + 4] + osd.ms[PERF_GAME + 5] + osd.ms[PERF_GAME + 6], OSD_CPU, true},
                    {"Game / SDK", osd.ms[PERF_GAME], OSD_CPU, false},
                    {"Physics", osd.ms[PERF_GAME + 1], OSD_CPU, false},
                    {"Game draw preparation", osd.ms[PERF_GAME + 2], OSD_CPU, false},
                    {"Classic raster", osd.ms[PERF_GAME + 3], OSD_CPU, false},
                    {"Scene recording", osd.ms[PERF_GAME + 4], OSD_CPU, false},
                    {"Audio", osd.ms[PERF_GAME + 5], OSD_CPU, false},
                    {"Reply / autosave", osd.ms[PERF_GAME + 6], OSD_CPU, false},
                    {"Host hand-off / idle", -1, OSD_WAIT, true},
                    {"Machine roundtrip", osd.ms[PERF_MACHINE], OSD_WAIT, false},
                    {"Present / GPU queue", osd.ms[PERF_PRESENT], OSD_WAIT, false},
                    {"Frame pacing", osd.ms[PERF_PACE], OSD_WAIT, false},
                };
                unsigned row_count = 18;
                char detail[192] = "", gpu_status[192] = "";
                if (remastered && r_gpu) {
                    const RProfile *p = r_gpu_profile(r_gpu);
                    static const char *const cpu_labels[R_CPU_STAGES] = {
                        "Resources / targets", "Track / model update", "Effects / sorting", "Upload preparation",
                        "Command encoding", "Box resolve encoding", "Driver submit"
                    };
                    static const char *const gpu_labels[R_GPU_STAGES] = {
                        "Upload / transfers", "Opaque / geometry", "Depth copies", "Translucency / effects",
                        "Box resolve", "Other / barriers"
                    };
                    double total = 0;
                    for (unsigned stage = 0; stage < R_CPU_STAGES; ++stage) total += osd.ms[PERF_R + stage];
                    rows[row_count++] = (OsdRow){"CPU R (within host)", osd.ms[PERF_R + R_CPU_STAGES], OSD_CPU, true};
                    for (unsigned stage = 0; stage < R_CPU_STAGES; ++stage)
                        rows[row_count++] = (OsdRow){cpu_labels[stage], osd.ms[PERF_R + stage], OSD_CPU, false};
                    rows[row_count++] = (OsdRow){"Other / query polling",
                        SDL_max(0, osd.ms[PERF_R + R_CPU_STAGES] - total), OSD_CPU, false};
                    const bool ready = p->gpu_state == R_GPU_READY;
                    rows[row_count++] = (OsdRow){"GPU R (timed draws)",
                        ready ? osd.ms[PERF_GPU + R_GPU_STAGES] : -1, OSD_GPU, true};
                    for (unsigned stage = 0; stage < R_GPU_STAGES; ++stage)
                        rows[row_count++] = (OsdRow){gpu_labels[stage],
                            ready ? osd.ms[PERF_GPU + stage] : -1, OSD_GPU, false};
                    if (!ready) snprintf(gpu_status, sizeof gpu_status, "GPU: %s", p->gpu_reason);
                    else snprintf(gpu_status, sizeof gpu_status, "GPU age %llu; skipped %llu%s",
                                  (unsigned long long)p->gpu_age, (unsigned long long)p->gpu_dropped,
                                  p->cache_reused ? "; cached" : "");
                    char resolution[16] = "Auto", box[16] = "Off";
                    if (r_profile->resolution) snprintf(resolution, sizeof resolution, "%ux", r_profile->resolution);
                    if (r_profile->box) snprintf(box, sizeof box, "%ux", r_profile->box);
                    snprintf(detail, sizeof detail, "Resolution %s  Downsample to %s\n%dx%d -> %dx%d\nTiles %u  Passes %u  Depth %u",
                             resolution, box,
                             p->raster_w, p->raster_h, p->output_w, p->output_h,
                             p->tiles, p->render_passes, p->depth_copies);
                } else {
                    snprintf(gpu_status, sizeof gpu_status, "GPU: timings require Remastered");
                    if (c == classic_cell && classic_picture && classic_picture->classic_rgb)
                        snprintf(detail, sizeof detail, "Resolution %ux\n%ux%u", classic_cache.scale,
                                 classic_cache.width * classic_cache.scale, classic_cache.height * classic_cache.scale);
                }
                const OsdInfo info = {
                    .tag = {cell_tag(&cfg.view, machines, c)},
                    .frame = m->last.frame,
                    .fps = m->last.display_serial == UINT32_MAX ? -1 : rate_hz(&pictures[c], now),
                    .physics_hz = m->kind == MACHINE_G ? rate_hz(&m->physics, now) : -1,
                    .fields = osd_mode == OSD_FULL ? rate_hz(&m->frames, now) : 0,
                    .budget_ms = present_period / 1e6, .turbo = fast, .vsync = r_vsync,
                    .rows = rows, .row_count = row_count, .detail = detail, .gpu_status = gpu_status,
                };
                osd_draw(renderer, panes[c], osd_mode, &osd, &info);
            }
        }
#ifdef SHIP_TOUCH_PAD
        if (!playing) touch_pad_draw(&touch_pad, renderer);
#endif
        if (profiling) perf_mark = osd_split(&osd, PERF_COMPOSE, perf_mark);
#ifdef __ANDROID__
        const uint64_t present_start = SDL_GetTicksNS();
#endif
        const bool presented = SDL_RenderPresent(renderer);
        last_race_present = 0;
#ifdef __ANDROID__
        hint_wait += SDL_GetTicksNS() - present_start;
#endif
        if (!presented) menu_touch.picture.view = 0;
        if (menu_touch.picture.view != previous_menu_view) menu_touch.pressed = 0;
        if (profiling) perf_mark = osd_split(&osd, PERF_PRESENT, perf_mark);
        if (presented) {
            const uint64_t now = SDL_GetTicksNS();
            if (race_window) last_race_present = now;
            presented_osd = osd_mode;
            for (int c = 0; c < cell_count; ++c)
                if (fresh[c]) rate_push(&pictures[c], now);
            if (perf.file && !perf_capture_sample(&perf, &osd, now, present_period, &sim->last,
                                                  perf_replies, race_steps, fast, r_vsync,
                                                  r_drawn ? r_gpu_profile(r_gpu) : NULL)) {
                log_printf(stderr, LOG_DIFFERENCE, "performance capture stopped: %s\n", SDL_GetError());
                running = false;
                failed = true;
            }
            osd_present(&osd, now);
        }
#ifdef __EMSCRIPTEN__
        /* Let the browser present and dispatch input even when simulation is paused. */
        emscripten_sleep(0);
#endif

    next_turn:
        if (advance && !race_sample && ++frames == frames_wanted) running = false;
        if (demo_finished) running = false;
        if (profiling) perf_mark = osd_split(&osd, PERF_COMPOSE, perf_mark);

#ifdef __ANDROID__
        /* Work since the last pacing wait, catch-up turns included, less
         * the swap chain's wait. Turbo has no deadline; a short target
         * keeps it boosted. */
        uint64_t hint_target = fast ? field_period / 8 : field_period;
        const uint64_t paced_period = display_paced ? refresh : present_period;
        if (paced && paced_period && paced_period < hint_target) hint_target = paced_period;
        const uint64_t hint_work = SDL_GetTicksNS() - hint_start;
        ship_hint_report(hint_target, hint_work > hint_wait ? hint_work - hint_wait : 1);
#endif
        if (paced) {
#ifdef __ANDROID__
            if (display_paced && running) {
                /* Wake for either the display or the next independent simulation deadline. */
                const uint64_t now = SDL_GetTicksNS();
                const uint64_t until = paused ? now + field_period : next_frame_ns;
                if (now < until) {
                    const uint64_t delay = SDL_min(until - now, field_period);
                    if (delay >= SDL_NS_PER_MS)
                        SDL_WaitEventTimeout(NULL, (int)(delay / SDL_NS_PER_MS));
                    else
                        SDL_DelayPrecise(delay);
                }
            } else
#endif
            if (present_period) {
                const uint64_t until = paused ? next_present_ns : SDL_min(next_present_ns, next_frame_ns);
                const uint64_t now = SDL_GetTicksNS();
                if (now < until) {
#ifdef __EMSCRIPTEN__
                    emscripten_sleep((until - now + 999999) / 1000000);
#else
                    SDL_DelayPrecise(until - now);
#endif
                }
            }
        } else {
            const uint64_t now = SDL_GetTicksNS();
            if (fast) next_frame_ns = now;
            else if (now < next_frame_ns) {
#ifdef __EMSCRIPTEN__
                emscripten_sleep((next_frame_ns - now + 999999) / 1000000);
#else
                SDL_DelayNS(next_frame_ns - now);
#endif
            }
            else if (now - next_frame_ns > 4 * field_period) next_frame_ns = now;
            next_frame_ns += field_period;
        }
        phase_split(PHASE_DBG_PRESENT);
#ifdef __ANDROID__
        hint_start = SDL_GetTicksNS();
        hint_wait = 0;
#endif
        if (profiling) osd_split(&osd, PERF_PACE, perf_mark);
    }
#ifdef __ANDROID__
    SDL_SetAtomicInt(&android_display_event, 0);
    if (android_rate_set) android_set_frame_rate(0);
#endif
    if (perf.file && !perf_capture_close(&perf)) {
        log_printf(stderr, LOG_DIFFERENCE, "cannot write performance capture %s\n", perf_path);
        failed = true;
    }

    phase_report();
    if (shot) {
        const ViewCell *cell = &cfg.view.cells[focus >= 0 ? focus : 0];
        const Machine *picture = cell->classic && classic_picture ? classic_picture : &machines[cell->machine];
        if (cell->r) {
            if (!r_gpu || !r_gpu_shot(r_gpu, shot)) {
                log_printf(stderr, LOG_DIFFERENCE, "cannot write %s: %s\n", shot,
                           r_gpu ? SDL_GetError() : "R is unavailable");
                shot_failed = true;
            }
        } else if (!write_rgb_shot(shot, picture)) {
            log_printf(stderr, LOG_DIFFERENCE, "cannot write %s\n", shot);
            shot_failed = true;
        }
    }
    for (int i = 0; i < count; i++) {
        const LinkFrame *f = &machines[i].last;
        printf("[%c] %u frames, %llu %s\n", tag_of(&machines[i]), f->frame,
               (unsigned long long)f->instructions_lo | (unsigned long long)f->instructions_hi << 32,
               machines[i].kind == MACHINE_G ? "PAL clock ticks" : "core ticks");
    }
    if (r_fields[0] || r_fields[1] || r_fields[2]) {
        printf("[G] %u scene fields, %u video, %u blank; %llu scene bytes, max %u; recorder %.1f ms; R draw submission %.1f ms;"
               " %u scenes dropped; %llu projections checked; %llu scanout RGB bytes while recording scenes\n",
               r_fields[1], r_fields[2], r_fields[0], (unsigned long long)r_bytes, r_largest, r_record_ns / 1e6, r_draw_ns / 1e6,
               r_dropped, (unsigned long long)r_projection, (unsigned long long)r_scene_rgb_bytes);
    }
    if (race_samples) printf("[G] %lu independent gameplay ticks\n", race_samples);
    if (player_substeps) printf("[G] %lu intermediate player physics steps\n", player_substeps);
    for (int c = 1; c < count; c++) {
        if (compared[c] && !different[c])
            log_printf(stdout, LOG_MATCH, "%s vs %s: %u race frames compared, identical throughout\n",
                       machines[REF].name, machines[c].name, compared[c]);
        else if (compared[c])
            log_printf(stdout, LOG_DIFFERENCE,
                       "%s vs %s: %u race frames compared, %u different, the last at race frame %u\n",
                       machines[REF].name, machines[c].name, compared[c], different[c], last_different[c]);
    }
    if (check_classic) {
        if (classic_stats.different)
            log_printf(stdout, LOG_DIFFERENCE, "L vs C: %u pictures compared, %u different, total differing pixels: %llu\n",
                       classic_stats.compared, classic_stats.different, (unsigned long long)classic_stats.pixels);
        else if (classic_stats.compared)
            log_printf(stdout, LOG_MATCH, "L vs C: %u pictures compared, identical throughout\n", classic_stats.compared);
        else log_printf(stdout, LOG_NEUTRAL, "L vs C: no Classic pictures to compare\n");
    }
    bool semantic_ok = true;
    for (int c = 1; c < count; c++)
        if (semantic[c]) {
            semantic_finish(semantic[c], stdout);
            semantic_report(semantic[c], stdout, verbose);
            semantic_ok = semantic_ok && semantic_passed(semantic[c]);
            semantic_free(semantic[c]);
        }
    bool replay_ok = true;
    if (play_path) {
        for (int i = 0; i < count; i++) {
            const uint32_t reached = checks_seen[i] + checks_menu[i];
            if (reached != demo_checks || !demo_over(played, &machines[i].cursor))
                log_printf(stdout, LOG_DIFFERENCE, "[%c] demo: incomplete playback -- %u of %u checkpoints reached, %u mismatching\n",
                       tag_of(&machines[i]), reached, demo_checks, checks_bad[i]);
            else if (no_checkpoints)
                printf("[%c] demo: completed input playback (picture verification disabled)\n", tag_of(&machines[i]));
            else if (!demo_checks)
                printf("[%c] demo: completed input playback (no picture checkpoints recorded)\n", tag_of(&machines[i]));
            else if (!checks_seen[i])
                log_printf(stdout, LOG_DIFFERENCE, "[%c] demo: verified nothing -- no checkpoint was reached\n", tag_of(&machines[i]));
            else if (!checks_bad[i])
                log_printf(stdout, LOG_MATCH, "[%c] demo: %u checkpoints, all matching the recording (%u under a race menu)\n",
                       tag_of(&machines[i]), checks_seen[i], checks_menu[i]);
            else
                log_printf(stdout, LOG_DIFFERENCE, "[%c] demo: %u of %u checkpoints do not match the recording (%u under a race menu)\n",
                       tag_of(&machines[i]), checks_bad[i], checks_seen[i], checks_menu[i]);
        }
        for (int i = 0; i < count; i++)
            if (machines[i].cursor.skipped)
                log_printf(stdout, LOG_DIFFERENCE, "[%c] demo: went off the rails -- %u held buttons dropped on screens it went past\n",
                       tag_of(&machines[i]), machines[i].cursor.skipped);
        for (int i = 0; i < count; i++)
            replay_ok = replay_ok && (!demo_checks || checks_seen[i]) && checks_seen[i] + checks_menu[i] == demo_checks
                      && demo_over(played, &machines[i].cursor)
                      && !checks_bad[i] && !machines[i].cursor.skipped;
        /* The semantic profile holds the pictures (video.picture) itself. */
        replay_ok = replay_ok && !starts_bad;
        replay_ok = replay_ok && semantic_ok;
    }
    if ((manual_native || (rerecord && replay_ok)) && !failed) {
        if (demo_record_copy(recording, record_path))
            log_printf(stdout, LOG_MATCH, "recorded: %s\n", record_path);
        else {
            log_printf(stderr, LOG_DIFFERENCE, "cannot write %s\n", record_path);
            failed = true;
        }
    }
    demo_close(played);
    demo_close(watched);
    demo_close(recording);
    demo_close(race_rec);
    demo_close(completed_race);
    free(shot_frames);
#ifndef __EMSCRIPTEN__
    disc_session_stop(&disc);
#endif

    dev_close(&dev); /* dev: */
    for (int i = 0; i <= count; i++) {
        if (machines[i].thread) stop_thread(&machines[i], failed);
#ifdef SHIP_PROCESSES
        else if (i < count || mirror_r) stop_process(&machines[i], failed);
#endif
        if (machines[i].texture) SDL_DestroyTexture(machines[i].texture);
        free(machines[i].rgb);
        free(machines[i].video);
        free(machines[i].semantic);
        free(machines[i].spu_writes);
        free(machines[i].spu_state);
        free(machines[i].scene);
        free(machines[i].menu);
        free(machines[i].race_ghost);
        for (int s = 0; s < SRC_COUNT; s++) free(machines[i].pcm[s]);
    }
    for (size_t g = 0; g < gamepad_slots; g++) {
        HostGamepad *pad = &gamepads[g];
        if (!pad->handle) continue;
        gamepad_rumble(pad, 0, 0);
        gamepad_adaptive_airbrakes(pad, 0, 0);
        SDL_CloseGamepad(pad->handle);
    }
    r_gpu_destroy(r_gpu);
    scene_free(&r_scene);
    if (dual_scene) {
        scene_free(classic_scene);
        free(classic_scene);
    }
    classic_present_free(classic_cache.renderer);
    free(classic_cache.native);
    menu_ink_clear(&classic_menu);
    menu_ink_clear(&remastered_menu);
    r_trace_close(); /* dev: */
#ifndef __EMSCRIPTEN__
    music_setup_close(&music_setup);
#endif
    SDL_DestroyRenderer(renderer);
    destroy_gpu_adapters(adapters, &adapter_count);
    r_profile_quit();
    SDL_DestroyWindow(window);
#ifdef SHIP_RELEASE
    if (update.worker) {
        int result;
        SDL_WaitThread(update.worker, &result);
#ifndef __ANDROID__
        if (update.page == UPDATE_INSTALLING && result == 0) update.restart = true;
#endif
        update.worker = NULL;
    }
#endif
    SDL_Quit();
#ifdef SHIP_RELEASE
    if (update.restart) {
#if !defined(_WIN32) && !defined(__ANDROID__)
        close(instance_fd); /* Let the replacement claim the window before this process exits. */
#endif
        return ship_update_restart();
    }
#endif
    return failed || shot_failed || !replay_ok || classic_stats.different ? 1 : 0;
}
