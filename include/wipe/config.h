/* Settings: ship3out.cfg, then command-line overrides. */
#ifndef WIPE_CONFIG_H
#define WIPE_CONFIG_H

#include "wipe/gpu.h"
#include "wipe/link.h"

#include <stdbool.h>
#include <stdio.h>

#define SCALE_DEFAULT 2
#define SCALE_MAX 4
#define SCALE_RECORDED_MAX 8
#define CLASSIC_SCALE_MAX 16
#define R_SCALE_MAX 32

/* The browser compositor owns swap timing; a canvas cannot opt out. */
#ifdef __EMSCRIPTEN__
#define R_VSYNC_REQUIRED 1
#else
#define R_VSYNC_REQUIRED 0
#endif

static inline unsigned classic_scale(unsigned resolution)
{
    return resolution ? resolution : 1;
}

/* Don't wrap from native straight to the most expensive software raster. */
static inline unsigned classic_step_resolution(unsigned resolution, int direction)
{
    const unsigned scale = classic_scale(resolution);
    if (direction < 0) return scale > 1 ? scale - 1 : 1;
    return scale < CLASSIC_SCALE_MAX ? scale + 1 : CLASSIC_SCALE_MAX;
}

/* A box resolve keeps the requested output scale. The caller has already
 * checked that at least a 2x2 box fits the internal raster. */
static inline unsigned r_box_raster(unsigned raster, unsigned box, unsigned limit)
{
    unsigned factor = raster / box;
    if (factor < 2) factor = 2;
    if (factor > limit / box) factor = limit / box;
    return box * factor;
}

/* Hotkey presets only; the settings menu also allows intermediate box sizes. */
static inline unsigned r_next_box(unsigned box, unsigned limit)
{
    for (unsigned next = 1; next <= 8 && next <= limit / 2; next *= 2)
        if (next > box) return next;
    return 0;
}

static inline unsigned r_step_resolution(unsigned raster, unsigned box, unsigned limit, int direction)
{
    if (!box || !limit) return (raster + R_SCALE_MAX + 1 + direction) % (R_SCALE_MAX + 1);
    if (box > limit / 2) return raster;
    const unsigned factor = raster ? r_box_raster(raster, box, limit) / box : 0;
    if (direction > 0)
        return !factor ? 2 * box : factor < limit / box ? (factor + 1) * box : 0;
    return !factor ? limit / box * box : factor > 2 ? (factor - 1) * box : 0;
}

static inline unsigned r_hotkey_resolution(unsigned raster, unsigned box, unsigned limit, unsigned automatic, int direction)
{
    if (box > limit / 2) return raster;
    const unsigned step = box ? box : 1, min = box ? 2 * box : 1, max = limit / step * step;
    if (direction < 0 && raster <= min) return 0;
    if (!raster) raster = (automatic + step - 1) / step * step;
    raster = raster < min ? min : raster > max ? max : raster / step * step;
    return direction < 0 ? (raster > min ? raster - step : min) : (raster < max ? raster + step : max);
}

#define CARD_GAME_FILE "BESCES-02845Game"
#define CARD_GAME_BYTES 16384u

typedef enum { ASPECT_4_3, ASPECT_16_9, ASPECT_OFF } AspectMode;

static inline bool link_race_widescreen(const LinkSettings *settings, bool retail_wide)
{
    if (settings->flags & LINK_SETTINGS_R_PROJECTION) return false;
    return link_video_v3(settings->input_devices) ? settings->aspect == ASPECT_16_9 : retail_wide;
}

typedef enum { R_FPS_DISPLAY, R_FPS_PAL, R_FPS_60, R_FPS_120, R_FPS_144, R_FPS_240,
               R_FPS_UNCAPPED, R_FPS_COUNT } RFpsMode;
typedef enum { INPUT_AUTO, INPUT_KEYBOARD, INPUT_CONTROLLER, INPUT_DEVICE_COUNT } InputDevice;
typedef enum {
    KEY_BIND_UP, KEY_BIND_DOWN, KEY_BIND_LEFT, KEY_BIND_RIGHT, KEY_BIND_START, KEY_BIND_SELECT,
    KEY_BIND_CROSS, KEY_BIND_CIRCLE, KEY_BIND_SQUARE, KEY_BIND_TRIANGLE,
    KEY_BIND_L1, KEY_BIND_R1, KEY_BIND_L2, KEY_BIND_R2, KEY_BIND_COUNT,
} KeyBinding;
/* An axis code retains the direction in which it was moved; a stick row's code is the whole axis. */
enum { PAD_BIND_AXIS = 0x100, PAD_BIND_NEGATIVE = 0x200, PAD_BIND_CODE = 0xff };
enum { CONTROLLER_ID_SIZE = 52 };
/* Mapping devices: any keyboard, any controller, each player's automatic controller, then config devices. */
enum { MAP_NONE, MAP_KEYBOARD, MAP_PAD_ANY, MAP_PAD_1, MAP_PAD_2, MAP_DEVICE_FIRST };
enum { CONFIG_MAP_DEVICES = 32, CONFIG_DEVICE_ID = 64 };
/* A scancode for keyboards; PAD_BIND_* for controllers. */
typedef struct {
    uint8_t  device;
    uint16_t code;
} InputMapping;
/* A named keyboard (SDL's name) or one controller (HostGamepad identity). Empty id: unused. */
typedef struct {
    bool keyboard;
    char id[CONFIG_DEVICE_ID];
    char label[LINK_PAD_LABEL];
} MapDevice;
/* E is the GooseStation emulator (the reference); G is the game machine. */
typedef enum { MACHINE_E, MACHINE_G, MACHINE_COUNT } MachineKind;
/* Legacy, Classic and Remastered share G. Machine 0 is the oracle;
 * Classic comparisons with E always use E, independent of display order. */
#define VIEW_MACHINES_MAX MACHINE_COUNT
#define VIEW_CELLS_MAX (MACHINE_COUNT + 2)
typedef struct {
    unsigned machine; /* index into ViewList.machines */
    bool     r;       /* drawn by R instead of the machine's own picture */
    bool     classic; /* replay G's scene packets instead of showing Legacy */
} ViewCell;
typedef struct {
    MachineKind machines[VIEW_MACHINES_MAX];
    unsigned    count;
    ViewCell    cells[VIEW_CELLS_MAX];
    unsigned    cell_count;
} ViewList;

/* Diagnostic --view lists are command-line only, never saved settings. */
bool view_from_text(const char *value, ViewList *out);

typedef struct {
    RFpsMode fps;
    unsigned steps; /* 0 stock PAL, otherwise detached PAL multiplier */
    ColourMode color;
    AspectMode aspect;
    bool vsync, input_lag_original;
    unsigned draw_distance; /* SCENE_DRAW_ORIGINAL or SCENE_DRAW_ALL */
    unsigned resolution;    /* Classic: native multiple (0 = 1x); R: 512x384 multiple (0 = auto) */
    unsigned box;           /* R only: 0 off, or box-filtered output scale */
} VideoProfile;

/* Only named presets have fixed values; Custom belongs to each renderer. */
VideoProfile video_preset(VideoPreset preset);
VideoPreset video_match(const VideoProfile *profile, unsigned renderer);

enum { TIMING_C, TIMING_R };
static inline unsigned timing_profile(const ViewList *view)
{
    for (unsigned c = 0; c < view->cell_count; c++)
        if (view->cells[c].classic) return TIMING_C;
    return view->cell_count == 1 && view->machines[0] == MACHINE_G && !view->cells[0].r ? TIMING_C : TIMING_R;
}

/* A libretro core option.  The key is the core's own name (goosestation_*);
 * ship3out does not interpret the value, it passes both through to E. */
#define CONFIG_CORE_OPTIONS_MAX 32
typedef struct {
    char key[64];
    char value[128];
} ConfigCoreOption;

typedef struct {
    char       assets[1024];
    char       disc[1024];       /* E's content: the user's .cue/.chd */
    char       bios[1024];       /* E's BIOS directory (or a BIOS file) */
    char       exe[1024];        /* E's boot executable; empty uses the imported SCES_028.45 */
    char       core[1024];       /* the GooseStation libretro core */
    ConfigCoreOption core_options[CONFIG_CORE_OPTIONS_MAX];
    unsigned   core_option_count;
    int        scale;          /* 1..SCALE_MAX times 512x384 at window creation or on change */
    ViewList   view;           /* --view e,l: what runs, first is the oracle */
    VideoProfile video[2], custom[2]; /* active and last custom values by TIMING_* */
    bool       has_custom[2];
    bool       fullscreen;
    bool       music;
    bool       skip_movies;
    bool       analog_airbrakes[2];
    unsigned   trigger_feedback[2]; /* 0 = Off, 1 = Light, 2 = Strong */
    unsigned   language;       /* 0 asks on boot; otherwise retail language index + 1 */
    int        startup_updates; /* -1 ask, 0 disabled, 1 enabled */
    int64_t    last_update_check;
    OsdMode    osd_mode;
    bool       turbo;
    TouchOverlay touch_overlay;
    bool       touch_digital;
    enum { RECORD_ENABLED, RECORD_AUTOSAVED, RECORD_OFF } recording;
    unsigned   pads;           /* controllers plugged in, 1 or 2 (split-screen) */
    InputMapping map[LINK_MAP_PAGES][LINK_MAP_ROWS][LINK_MAP_SLOTS]; /* slots oldest to newest */
    MapDevice  map_devices[CONFIG_MAP_DEVICES]; /* MAP_DEVICE_FIRST + index */
    uint8_t    map_set[LINK_MAP_PAGES][LINK_MAP_ROWS]; /* rows the file has set, replacing their defaults */
    uint8_t    legacy_pad[2]; /* device for the old per-port pad keys */
    int        gpu_adapter;    /* index from --list-gpu-adapters, or -1 for SDL's choice */
    char       video_driver[32];  /* empty: the SDL default */
    char       audio_driver[32];  /* empty: the SDL default */
    LinkOriginal original;     /* the game's own options; only the present ones are kept */
} Config;

static inline int config_update_page(const Config *cfg, int64_t now)
{
    if (cfg->startup_updates < 0) return UPDATE_CONSENT;
    if (!cfg->startup_updates) return 0;
    return now < cfg->last_update_check || now - cfg->last_update_check > 3 * 3600 ? UPDATE_DUE : 0;
}

void config_defaults(Config *cfg);
unsigned config_map_rows(unsigned page);
void config_print_bindings(FILE *out);
void config_map_reset(Config *cfg, unsigned page);
bool config_map_keyboard(const Config *cfg, unsigned device);
/* The device entry for a keyboard name or controller identity, added if new; MAP_NONE when full. */
unsigned config_map_device(Config *cfg, bool keyboard, const char *id, const char *label);
/* Append, dropping the oldest when all slots are full. */
void config_map_add(InputMapping row[LINK_MAP_SLOTS], InputMapping mapping);
void config_map_delete_newest(InputMapping row[LINK_MAP_SLOTS]);

const char *config_pad_name(uint16_t code, bool *negative);
bool config_key_bindable(unsigned scancode);
const char *machine_name(MachineKind kind);
/* ship3out.cfg in the selected profile, otherwise the platform config directory. */
const char *config_default_path(void);
const char *config_load_path(void);
/* Set the data and config root directly, or pass NULL to restore platform defaults. */
bool config_data_directory(const char *path);
void config_local_directory(char *out, size_t size, const char *leaf);
/* Resolves a completed game asset import. `out` may be `root`. */
bool config_resolve_assets(const char *root, char *out, size_t size);
/* Snapshot the file and launch settings before any in-game edits. */
void config_session(const Config *saved, const Config *launched, bool no_save);
/* Use Classic for this launch without changing the saved presentation. */
void config_fallback_classic(Config *cfg);
/* An explicit menu selection edits the whole profile. The host switches to
 * the returned renderer at the next frame boundary. */
unsigned config_select_preset(Config *cfg, VideoPreset preset);
void config_remember_custom(Config *cfg, unsigned renderer);
void config_print(const Config *cfg, FILE *out);
bool config_save(const Config *cfg);
/* A missing file is not an error; a bad line is reported and skipped.  False
 * only when the file exists and cannot be read. */
bool config_load(Config *cfg, const char *path);
/* As above, but a missing explicit file is an error too. */
bool config_load_required(Config *cfg, const char *path);
/* One setting by its file name; false if the key or value is not one. */
bool config_set(Config *cfg, const char *key, const char *value);

#endif
