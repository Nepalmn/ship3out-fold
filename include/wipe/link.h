/* The window and a machine talk over fd 3 of the machine.  The window asks for
 * one frame at a time; the machine answers with a LinkFrame, then the picture
 * (width * height RGB bytes, if carried) and the frame's sound as 16-bit stereo: SPU and
 * CD at LINK_RATE, then the movie's XA at its own rate, then the semantic
 * samples the frame took (wipe/semantic.h), then for semantic runs the
 * frame's SPU register writes (LinkSpuWrite), when asked the SPU state the
 * frame started from (spu_state_save), then the scene section
 * (wipe/scene.h) and new decoded video rows if present. The link uses
 * fixed-width fields so the layout does not depend on pointer width.
 *
 * Before the first frame the machine sends one hello byte: LINK_EMULATOR_HELLO
 * from E, LINK_GAME_HELLO from G. Only semantic runs attach probes and send
 * semantic samples. Between frames the machine is blocked on the next ask. */
#ifndef WIPE_LINK_H
#define WIPE_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LINK_FD 3
#define LINK_RATE 44100
#define LINK_GAME_HELLO 'M' /* fixed wire byte */
#define LINK_EMULATOR_HELLO 'E'

#define LINK_RAM_BYTES    0x200000u

/* The $ra a guest function called from native code returns to. */
#define LINK_NATIVE_RETURN 0xFFFFFFF8u

/* PHASE_LINE: parked before a race start or an in-race restart. Until the
 * reference reaches that line, the host asks it after the reference each turn
 * with `hold` set, and it spends the field as retail spends its setup fields:
 * blank handlers, pad polls and sound ticks run, game code waits. The turn
 * the reference reaches the line, its ask clears `hold`. */
typedef enum { PHASE_ELSEWHERE, PHASE_MENU, PHASE_RACE, PHASE_LINE } LinkPhase;

/* What a race session's first start setup (80123060) is entered with: the
 * machine clock and the game state its blank handler keeps (LINK_START_AT).
 * A recording keeps E's.  Loading before it may take any time, so no machine
 * idles to it; G takes only the display page parity, which every
 * loading-screen flip toggles. */
#define LINK_START_WORDS 8
#define LINK_START_AT { \
    0x801d59e8u, /* poll clock */ \
    0x80175d48u, 0x80175d4cu, 0x80175d50u, /* pad ring: read, write, published */ \
    0x80175d58u, /* polls since the last pad record */ \
    0x8017f118u, 0x80173328u, /* fields since the last flip; a flip to wait for */ \
    0x80175cb0u, /* display list buffer index; page parity (80175cb2) above it */ \
}
#define LINK_START_PAGE 7 /* the word holding the page parity in its upper half */

typedef struct {
    uint32_t instructions_lo, instructions_hi;
    uint32_t word[LINK_START_WORDS];
} LinkStart;

enum {
    LINK_SETTINGS_ENABLED = 1u << 0,
    LINK_SETTINGS_FULLSCREEN = 1u << 1,
    LINK_SETTINGS_MUSIC = 1u << 2,
    LINK_SETTINGS_OVERLAY = 1u << 3,
    LINK_SETTINGS_TURBO = 1u << 4,
    LINK_SETTINGS_AUTO_RECORD = 1u << 5,
    LINK_SETTINGS_R_VSYNC_OFF = 1u << 6,
    LINK_SETTINGS_INPUT_LAG = 1u << 7, /* show the row; older demos did not have it */
    LINK_SETTINGS_INPUT_LAG_ORIGINAL = 1u << 8,
    LINK_SETTINGS_CATEGORIES = 1u << 9,
    LINK_SETTINGS_FAST_MENU = 1u << 10, /* fast menu timing, including on exact replay */
    LINK_SETTINGS_VIDEO_V2 = 1u << 11, /* current video rows; keep old exact demo menus intact */
    LINK_SETTINGS_MOVIE_OPTION = 1u << 12, /* keep older exact demo menu rows intact */
    LINK_SETTINGS_SKIP_MOVIES = 1u << 13,
    LINK_SETTINGS_R_PROJECTION = 1u << 14, /* R owns projection; older recordings also used this to hide Race Aspect */
    LINK_SETTINGS_SIM_RATE = 1u << 15, /* show Simulation Rate in new solo-R menus */
    LINK_SETTINGS_NO_AUTO_RECORD = 1u << 16,
    /* Include the selected rate in recorded menu state without changing the demo format. */
    LINK_SETTINGS_SIM_SHIFT = 17,
    LINK_SETTINGS_SIM_MASK = 0xfu << LINK_SETTINGS_SIM_SHIFT,
    LINK_SETTINGS_PRESENTATION = 1u << 21,
    LINK_SETTINGS_PRESENTATION_ORIGINAL = 1u << 22,
    LINK_SETTINGS_NAME_EDITOR = 1u << 23, /* retain older recordings' per-character menu */
    LINK_SETTINGS_LANGUAGE_SHIFT = 24,
    LINK_SETTINGS_LANGUAGE_MASK = 7u << LINK_SETTINGS_LANGUAGE_SHIFT, /* zero asks on boot */
    LINK_SETTINGS_GAME_MENU = 1u << 27, /* main-menu Exit and new controller rows */
    LINK_SETTINGS_ANALOG_AIRBRAKES = 1u << 28,
    LINK_SETTINGS_ADAPTIVE_SHIFT = 29,
    LINK_SETTINGS_ADAPTIVE_MASK = 3u << LINK_SETTINGS_ADAPTIVE_SHIFT,
};
/* New cancel/quit behavior is recorded with the other game menu settings. */
#define LINK_SETTINGS_MENU_BACK UINT32_C(0x80000000)
/* With LINK_INPUT_PLAYER_BRAKES, trigger feedback lives in input_devices,
 * freeing its legacy flag bits for the startup-update row and its value. */
#define LINK_SETTINGS_UPDATE_OPTION (1u << 29)
#define LINK_SETTINGS_STARTUP_UPDATES (1u << 30)
enum { LINK_INPUT_DEVICE_MASK = 3, LINK_INPUT_DEVICE_BITS = 2, LINK_INPUT_DEVICE_SELECT = 1u << 4 };
/* New controller menus have their own layout and exact-replay state. The
 * previous layouts still use the selector word above. */
#define LINK_INPUT_ACTION_MENU (1u << 5)
/* The Control Setup layout changes row positions, not the recorded inputs. */
#define LINK_INPUT_CONTROL_SETUP (1u << 6)
/* This layout places a three-bit brake setting on each port. */
enum {
    LINK_INPUT_PLAYER_BRAKES = 1u << 7,
    LINK_BRAKE_OPTIONS_SHIFT = 8,
    LINK_BRAKE_OPTIONS_BITS = 3,
    LINK_BRAKE_OPTIONS_MASK = 7,
    LINK_BRAKE_ANALOG = 1,
    LINK_BRAKE_FEEDBACK_SHIFT = 1,
    LINK_BRAKE_FEEDBACK_MASK = 3u << LINK_BRAKE_FEEDBACK_SHIFT,
};
#define LINK_INPUT_BRAKE_VALUES (UINT32_C(0x3f) << LINK_BRAKE_OPTIONS_SHIFT)
/* Device-named binding hints are part of the exact menu picture. */
#define LINK_INPUT_DEVICE_LABELS (1u << 14)
/* Older exact recordings always showed the trigger feedback row. */
#define LINK_INPUT_ADAPTIVE_PORTS (1u << 15)
#define LINK_INPUT_SPLIT_BINDINGS (1u << 16)
#define LINK_INPUT_UNIFIED_BINDINGS (1u << 17)
#define LINK_INPUT_RETAIL_TRIAL (1u << 18) /* keep stock PAL trial controls replay-compatible */
#define LINK_INPUT_PAIRED_AXES (1u << 19)
#define LINK_INPUT_SIM_LOCKED (1u << 20) /* a named G recording keeps its startup rate */
/* The host's screen is the window (Switch): no display-mode or scale rows.
 * Kept here because the settings flags word is full. */
#define LINK_INPUT_FIXED_DISPLAY (1u << 21)
typedef enum {
    TOUCH_OVERLAY_AUTO, TOUCH_OVERLAY_ON, TOUCH_OVERLAY_OFF, TOUCH_OVERLAY_COUNT,
} TouchOverlay;
#define LINK_INPUT_TOUCH (1u << 22)
#define LINK_INPUT_TOUCH_DIGITAL (1u << 23)
#define LINK_INPUT_TOUCH_SHIFT 24
#define LINK_INPUT_TOUCH_POLICY (3u << LINK_INPUT_TOUCH_SHIFT)
#define LINK_INPUT_TOUCH_OPTIONS (LINK_INPUT_TOUCH_DIGITAL | LINK_INPUT_TOUCH_POLICY)

static inline TouchOverlay link_touch_overlay(uint32_t inputs)
{
    return (TouchOverlay)((inputs & LINK_INPUT_TOUCH_POLICY) >> LINK_INPUT_TOUCH_SHIFT);
}

typedef enum { OSD_OFF, OSD_CURRENT, OSD_FPS, OSD_GRAPH, OSD_FULL, OSD_MODES } OsdMode;

/* Keep the recorded mode numbers; the developer overlay is not a UI choice. */
static inline OsdMode osd_cycle(OsdMode mode, int direction)
{
    do {
        mode = (OsdMode)(((int)mode + OSD_MODES + direction) % OSD_MODES);
    } while (mode == OSD_CURRENT);
    return mode;
}

/* Zero retains the On/Off menu in older exact recordings. */
#define LINK_INPUT_OSD_SHIFT 26
#define LINK_INPUT_OSD_MASK (7u << LINK_INPUT_OSD_SHIFT)
#define LINK_INPUT_CLASSIC_OPTION (1u << 29)
/* Retired: Classic in Background. Recordings made with it set still play. */
#define LINK_INPUT_RETIRED_CLASSIC_BACKGROUND (1u << 30)
/* One mapping page per player plus hotkey and menu pages: up to three
 * mappings per action from any device. Older recordings keep the old pages. */
#define LINK_INPUT_MAPPINGS (1u << 31)
/* In mapping layouts the low selector bits are unused. Older exact recordings
 * retain their original menu rows and snapshot indices. */
#define LINK_INPUT_COMPACT_MENU 1u
/* New video rows and automatic race aspect. Keep the old layout on exact replay. */
#define LINK_INPUT_VIDEO_V3 (1u << 1)
/* Switch player modes in the menus without changing the connected ports. */
#define LINK_INPUT_PLAYER_MENU (1u << 2)
#define LINK_INPUT_RECORDING_MODES (1u << 3) /* only in mapping layouts */
#define LINK_INPUT_RECORDING_OFF (1u << 4)

static inline bool link_video_v3(uint32_t inputs)
{
    return (inputs & (LINK_INPUT_MAPPINGS | LINK_INPUT_VIDEO_V3)) == (LINK_INPUT_MAPPINGS | LINK_INPUT_VIDEO_V3);
}

static inline bool link_player_menu(uint32_t inputs)
{
    return (inputs & (LINK_INPUT_MAPPINGS | LINK_INPUT_PLAYER_MENU)) == (LINK_INPUT_MAPPINGS | LINK_INPUT_PLAYER_MENU);
}

typedef enum {
    RACE_UP, RACE_DOWN, RACE_LEFT, RACE_RIGHT, RACE_PAUSE,
    RACE_ACCELERATE, RACE_FIRE, RACE_VIEW, RACE_DROP, RACE_BRAKE_LEFT,
    RACE_BRAKE_RIGHT, RACE_HYPERTHRUST, RACE_REAR_VIEW, RACE_ACTIONS,
} RaceAction;
enum { LINK_BIND_KEY, LINK_BIND_PAD, LINK_BIND_AXIS, LINK_BIND_KINDS };
enum { LINK_BIND_GAMEPAD = LINK_BIND_KINDS, LINK_BIND_STICK, LINK_BIND_COMMAND_KINDS };
/* LINK_BIND_STICK names the positive action of a full axis: RACE_DOWN or RACE_RIGHT. */
enum { LINK_PAD_AUTO, LINK_PAD_NONE, LINK_PAD_FIRST, LINK_PAD_SLOTS = 16 };
enum { LINK_CAPTURE_IDLE, LINK_CAPTURE_WAIT, LINK_CAPTURE_CONFLICT };
enum {
    LINK_BIND_BEGIN = 1, LINK_BIND_RESET, LINK_BIND_CANCEL, LINK_BIND_ACCEPT, LINK_PAD_CHOOSE, LINK_BIND_CLEAR,
};
enum { LINK_DISC_EXTRACT = 32, LINK_DISC_CANCEL, LINK_DISC_CLEANUP };
enum { LINK_UPDATE_ENABLE = 40, LINK_UPDATE_DISABLE, LINK_UPDATE_CHECK, LINK_UPDATE_INSTALL, LINK_UPDATE_DISMISS };
/* Zero: normal startup. Positive: verified release number available. */
enum { UPDATE_CONSENT = -1, UPDATE_DUE = -2, UPDATE_CHECKING = -3, UPDATE_INSTALLING = -4, UPDATE_FAILED = -5 };
/* MOVE's value is a LINK_MUSIC_STEP_*, PICK's a visible row; both carry the picker revision as kind. */
enum { LINK_MUSIC_ADD = 35, LINK_MUSIC_MOVE, LINK_MUSIC_PICK, LINK_MUSIC_BACK, LINK_MUSIC_REMOVE };
enum { LINK_MUSIC_STEP_UP, LINK_MUSIC_STEP_DOWN, LINK_MUSIC_STEP_PAGE_UP, LINK_MUSIC_STEP_PAGE_DOWN };
enum { LINK_MUSIC_PICK_ROWS = 11, LINK_MUSIC_PICK_LABEL = 256 };
/* Where Remove Music is: in a copy, whose files it deletes, or in a linked folder, which it takes out of the playlist. */
enum { LINK_MUSIC_REMOVE_COPY = 1, LINK_MUSIC_REMOVE_LINK };
/* The host owns the folder list and the selection; only the visible rows cross the link. */
typedef struct {
    uint32_t count, first, selected; /* rows in the list (0 when closed), label[0]'s row, focused row */
    /* revision changes with the list; choosing: the confirmation (Copy / Play, or Remove);
     * removing: 0 for Add Music, else LINK_MUSIC_REMOVE_* */
    uint8_t revision, choosing, removing, reserved;
    char folder[LINK_MUSIC_PICK_LABEL];
    char label[LINK_MUSIC_PICK_ROWS][LINK_MUSIC_PICK_LABEL];
} LinkMusicPicker;
enum {
    LINK_MUSIC_UNAVAILABLE, LINK_MUSIC_READY, LINK_MUSIC_BUSY,
    LINK_MUSIC_ADDED, LINK_MUSIC_EMPTY, LINK_MUSIC_ERROR,
    LINK_MUSIC_REMOVING, LINK_MUSIC_REMOVED, LINK_MUSIC_NONE_ADDED, LINK_MUSIC_REMOVE_ERROR,
    LINK_MUSIC_BAD_ZIP, LINK_MUSIC_ZIP_EMPTY,
};
enum {
    LINK_DISC_NONE, LINK_DISC_IMAGE, LINK_DISC_EXTRACTED, LINK_DISC_EXTRACTED_NEXT,
    LINK_DISC_CLEANUP_NEXT, LINK_DISC_EXTRACT_FAILED, LINK_DISC_CLEANUP_FAILED,
    LINK_DISC_CANCELLING, LINK_DISC_PROGRESS, /* 0 through 100 added to this value */
};
/* LINK_INPUT_MAPPINGS pages. A player page's rows are RaceAction then the two stick rows. */
enum { LINK_MAP_PLAYER_1, LINK_MAP_PLAYER_2, LINK_MAP_HOTKEYS, LINK_MAP_MENU, LINK_MAP_PAGES };
enum { LINK_MAP_PITCH = RACE_ACTIONS, LINK_MAP_STEER, LINK_MAP_PLAYER_ACTIONS };
typedef enum {
    LINK_HOTKEY_PAUSE, LINK_HOTKEY_FRAME_ADVANCE, LINK_HOTKEY_TURBO, LINK_HOTKEY_FAST_FORWARD,
    LINK_HOTKEY_SWITCH_RENDERER, LINK_HOTKEY_OSD, LINK_HOTKEY_FULLSCREEN, LINK_HOTKEY_SCREENSHOT,
    LINK_HOTKEY_REPLAY_CAMERA, LINK_HOTKEY_TOGGLE_HUD, LINK_HOTKEY_BOX,
    LINK_HOTKEY_RESOLUTION_DOWN, LINK_HOTKEY_RESOLUTION_UP, LINK_HOTKEYS,
} LinkHotkey;
typedef enum {
    LINK_MENU_UP, LINK_MENU_DOWN, LINK_MENU_LEFT, LINK_MENU_RIGHT, LINK_MENU_CONFIRM, LINK_MENU_BACK,
    LINK_MENU_START, LINK_MENU_CANCEL, LINK_MENU_DELETE, LINK_MENU_PREVIOUS, LINK_MENU_NEXT, LINK_MENU_ACTIONS,
} LinkMenuAction;
enum { LINK_MAP_ROWS = LINK_MAP_PLAYER_ACTIONS, LINK_MAP_SLOTS = 3 };
_Static_assert((int)LINK_HOTKEYS <= (int)LINK_MAP_ROWS && (int)LINK_MENU_ACTIONS <= (int)LINK_MAP_ROWS,
               "every page fits the rows");
/* port: LINK_MAP_* page; value: the row. LINK_BIND_CLEAR deletes the newest mapping. */
enum { LINK_BIND_MAP = LINK_BIND_COMMAND_KINDS };
typedef struct {
    uint8_t op, port, kind, value; /* for PAD_CHOOSE: kind is the list revision, value is the choice */
} LinkInputCommand;
enum { LINK_INPUT_LABEL = 20, LINK_PAD_LABEL = 24 };
/* Byte-only wire format. Exact recordings store changes to this snapshot,
 * not SDL device IDs or the host's key and button codes. */
typedef struct {
    uint8_t choice[2], active[2]; /* LINK_PAD_* or LINK_PAD_FIRST + live slot */
    uint8_t status, port, kind, action;
    uint8_t devices_revision, adaptive_ports; /* one capability bit per assigned port */
    uint8_t capture_seconds, disc;   /* seconds left to capture; LINK_DISC_* source status */
    char candidate[LINK_INPUT_LABEL];
    char devices[LINK_PAD_SLOTS][LINK_PAD_LABEL];
    char labels[2][LINK_BIND_AXIS][RACE_ACTIONS][LINK_INPUT_LABEL];
    char clear[2][LINK_INPUT_LABEL], cancel[2][LINK_INPUT_LABEL];
    char axis_labels[2][RACE_ACTIONS][LINK_INPUT_LABEL];
    /* LINK_INPUT_MAPPINGS: per page, row and slot, the input's label or "" when empty.
     * Rows are the page's action indices; slots run oldest to newest. */
    char map_labels[LINK_MAP_PAGES][LINK_MAP_ROWS][LINK_MAP_SLOTS][LINK_INPUT_LABEL];
} LinkInputMenu;

typedef enum {
    VIDEO_CLASSIC = 1, VIDEO_IMPROVED, VIDEO_MODERN, VIDEO_REMASTERED, VIDEO_RIDICULOUS, VIDEO_CUSTOM,
} VideoPreset;
enum { VIDEO_HAS_CUSTOM = 1u << 8 };

typedef struct {
    uint32_t flags, scale, aspect, dither, draw_distance, r_resolution, r_box;
    uint32_t r_fps;            /* RFpsMode */
    uint32_t r_box_limit;      /* largest raster scale on the box grid; 0 in older demos */
    uint32_t input_devices;   /* control layout and per-port brake settings, or legacy input selectors */
    uint32_t video_preset;    /* VideoPreset | VIDEO_HAS_CUSTOM; zero keeps the recorded pre-preset layout */
} LinkSettings;

static inline OsdMode link_osd_mode(const LinkSettings *settings)
{
    const unsigned encoded = (settings->input_devices & LINK_INPUT_OSD_MASK) >> LINK_INPUT_OSD_SHIFT;
    if (encoded) return (OsdMode)(encoded - 1);
    return settings->flags & LINK_SETTINGS_OVERLAY ? OSD_CURRENT : OSD_OFF;
}

static inline void link_set_osd_mode(LinkSettings *settings, OsdMode mode)
{
    settings->input_devices = (settings->input_devices & ~LINK_INPUT_OSD_MASK) |
        ((unsigned)(mode + 1) << LINK_INPUT_OSD_SHIFT);
    settings->flags = (settings->flags & ~LINK_SETTINGS_OVERLAY) |
        (mode == OSD_OFF ? 0 : LINK_SETTINGS_OVERLAY);
}

static inline unsigned link_brake_shift(unsigned port)
{
    return LINK_BRAKE_OPTIONS_SHIFT + port * LINK_BRAKE_OPTIONS_BITS;
}

static inline unsigned link_settings_brakes(const LinkSettings *settings, unsigned port)
{
    if (settings->input_devices & LINK_INPUT_PLAYER_BRAKES)
        return (settings->input_devices >> link_brake_shift(port)) & LINK_BRAKE_OPTIONS_MASK;
    const unsigned feedback = (settings->flags & LINK_SETTINGS_ADAPTIVE_MASK) >> LINK_SETTINGS_ADAPTIVE_SHIFT;
    return ((settings->flags & LINK_SETTINGS_ANALOG_AIRBRAKES) ? LINK_BRAKE_ANALOG : 0) |
           (feedback << LINK_BRAKE_FEEDBACK_SHIFT);
}

/* The window's live SDL GPU device list, shown and cycled by Video Setup.
 * Names are SDL's own; count 0 hides the row. */
enum { LINK_ADAPTERS_MAX = 8, LINK_ADAPTER_NAME = 64 };
typedef struct {
    uint32_t count, selected; /* selected indexes names */
    char names[LINK_ADAPTERS_MAX][LINK_ADAPTER_NAME];
} LinkAdapters;
#define LINK_ADAPTER_NONE UINT32_MAX

/* The game's own options, as its Audio, Video and Game Setup rows and the
 * pause menu edit them: retail roster bytes, Flip Tracks, player names and
 * the digital button rows. `present` has a bit per field given. Live solo
 * play keeps them in ship3out.cfg: the window asks with them, G takes
 * the present ones once at startup, and with LINK_ORIGINAL_KEEP it reports
 * them all in the field one changes. */
enum {
    LINK_ORIGINAL_MUSIC_VOLUME,   /* 0..100 */
    LINK_ORIGINAL_SFX_VOLUME,     /* 0..100 */
    LINK_ORIGINAL_MONO,           /* 0 stereo, 1 mono */
    LINK_ORIGINAL_MUSIC_TRACK,    /* playlist index; 1 shuffles */
    LINK_ORIGINAL_VIEW,           /* 0 internal, 1 external, 2 cockpit */
    LINK_ORIGINAL_OPPONENTS,      /* 1 (off), 4, 8 or 12 */
    LINK_ORIGINAL_WEAPONS,
    LINK_ORIGINAL_CHECKPOINTS,
    LINK_ORIGINAL_FLIP_TRACKS,
    LINK_ORIGINAL_SPLIT_VERTICAL,
    LINK_ORIGINAL_WIDESCREEN,     /* the retail race aspect */
    LINK_ORIGINAL_OFFSET_X,       /* screen position, retail 0..32, default 16 */
    LINK_ORIGINAL_OFFSET_Y,       /* retail 2..34, default 18 */
    LINK_ORIGINAL_VALUES,
    LINK_ORIGINAL_NAME = LINK_ORIGINAL_VALUES,         /* + player */
    LINK_ORIGINAL_BUTTON = LINK_ORIGINAL_NAME + 2,     /* + player * 8 + Controller Setup row */
    LINK_ORIGINAL_FIELDS = LINK_ORIGINAL_BUTTON + 16,
};
#define LINK_ORIGINAL_ALL ((UINT32_C(1) << LINK_ORIGINAL_FIELDS) - 1)
#define LINK_ORIGINAL_KEEP (UINT32_C(1) << 31)
_Static_assert(LINK_ORIGINAL_FIELDS <= 31, "LinkOriginal.present has one bit per field and KEEP");
typedef struct {
    uint32_t present;
    uint8_t  value[16];       /* indexed below LINK_ORIGINAL_VALUES */
    uint16_t buttons[2][8];   /* PAD_* mask per player and Controller Setup row; 0 unbound */
    char     names[2][12];    /* up to 8 characters */
} LinkOriginal;

/* High bytes occupy previously zero reserved bytes: retain tape and link layout. */
_Static_assert(LINK_ORIGINAL_VALUES == 13, "original music track extension overlaps options");
static inline uint32_t link_original_music_track(const LinkOriginal *o)
{
    return o->value[LINK_ORIGINAL_MUSIC_TRACK] | (uint32_t)o->value[13] << 8 |
           (uint32_t)o->value[14] << 16 | (uint32_t)o->value[15] << 24;
}

static inline void link_original_set_music_track(LinkOriginal *o, uint32_t track)
{
    o->value[LINK_ORIGINAL_MUSIC_TRACK] = (uint8_t)track;
    o->value[13] = (uint8_t)(track >> 8);
    o->value[14] = (uint8_t)(track >> 16);
    o->value[15] = (uint8_t)(track >> 24);
}

enum {
    LINK_GAME_EXIT = 1u << 0,
    LINK_GAME_DRIVING_1 = 1u << 1,
    LINK_GAME_DRIVING_2 = 1u << 2,
    LINK_GAME_MENU_PAD_2 = 1u << 3,
    LINK_GAME_RESULTS_MENU = 1u << 4,
    LINK_GAME_TEXT = 1u << 5, /* a text field is up: the window sends typed keys, not letter buttons */
    LINK_GAME_ACTION_MENU = 1u << 6, /* Controller settings need the host's snapshot */
    LINK_GAME_RECORDING_BROWSER = 1u << 7,
    LINK_GAME_PLAY_RECORDING = 1u << 8, /* a recording basename follows the menu */
    LINK_GAME_WATCHING_RECORDING = 1u << 9,
    LINK_GAME_SAVE_RECORDING = 1u << 10,
};
enum { LINK_RECORDING_NAME = 256, LINK_SCREEN_RECORDINGS = 44 };

/* LinkAsk.text: the keys typed into that field since the last, in order and
 * zero after the last: printable ASCII, 8 for Backspace, 10 for Enter. */
enum { LINK_TEXT_KEYS = 8 };

enum { LINK_PICTURE_RGB, LINK_PICTURE_HASH, LINK_PICTURE_NONE,
       /* Ask only, never steps: raw Legacy RGB or a scene-only LinkFrame. */
       LINK_PICTURE_FROZEN_RGB, LINK_PICTURE_FROZEN_SCENE, LINK_PICTURE_CHECKPOINT };
enum { LINK_VIDEO_NONE, LINK_VIDEO_HELD, LINK_VIDEO_NEW };
enum {
    LINK_SCENE_EARLY_RACE = 1u << 0,
    LINK_SCENE_EARLY_PAUSE = 1u << 1,
    LINK_SCENE_CLASSIC_PAL = 1u << 2, /* Present only flipped scenes, without substep motion. */
    LINK_SCENE_DEFER = 1u << 3, /* Keep capturing scenes, but do not publish them on this turn. */
    LINK_SCENE_PROFILE = 1u << 4, /* G CPU phase timings in LinkFrame.cpu_profile. */
    LINK_SCENE_RETAIN_PICTURE = 1u << 5, /* Frozen view switches and exact scanout checkpoints. */
};
enum { LINK_RACE_CHECKPOINT = 1, LINK_RACE_DEFAULT_STEPS = 4, LINK_RACE_MAX_STEPS = 8 };

/* LinkAsk.early/early_restart: the third update started the field after the
 * second, which either drew in the first update's field (SAME) or in the
 * field after it (NEXT). Retail decides both by CPU and GPU time. */
enum { LINK_EARLY_NONE, LINK_EARLY_SAME, LINK_EARLY_NEXT };
/* LinkAsk.second/second_restart: the second update started the field after
 * the first update's next, the field passing after its sample (CLOCK) or
 * before it (SAMPLE); the third kept its field. Retail decides it by CPU time. */
enum { LINK_SECOND_NONE, LINK_SECOND_CLOCK, LINK_SECOND_SAMPLE };

static inline uint64_t link_picture_hash(const uint8_t *rgb, size_t bytes)
{
    /* A digit short of the textbook FNV-64 basis, as every recorded check is. */
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < bytes; i++) hash = (hash ^ rgb[i]) * 0x100000001b3ull;
    return hash;
}

typedef struct {
    uint32_t axes[2];         /* right X/Y, left X/Y from low to high byte; 0 for digital */
    uint32_t rumble;          /* bit per port with two motors */
    uint32_t airbrakes;       /* two bytes (L2, R2) per port, scaled to 0..255 */
} LinkControllers;

/* Binding index is one-based across both ports; commands are one-shot. */
enum { LINK_KEY_INDEX_MASK = 0xff, LINK_KEY_CAPTURE = 1u << 8, LINK_KEY_RESET = 1u << 9 };
typedef struct {
    uint32_t binding;
    char name[20];
} LinkKeyLabel;

/* Restore the control edges and dimmer on the specified pause update;
 * a button held through resume must not become a new press. */
typedef struct {
    uint32_t update, held, controls[2];
    int32_t dim, dim_step;
} LinkRaceResume;

typedef struct {
    uint32_t pad;             /* port 0's buttons; port 1's in the upper half */
    LinkControllers controllers;
    LinkStart start;          /* the next start as the reference had it, or zero */
    uint32_t late;            /* the reference's next race had its first update the field after its line */
    uint32_t begun;           /* the reference's next race started (8012324c) the field before its line */
    uint32_t early;           /* LINK_EARLY_*: the reference's next race had its third update the field after its second */
    uint32_t early_restart;   /* the same for its next in-race restart */
    uint32_t second;          /* LINK_SECOND_*: the reference's next race had its second update a field late */
    uint32_t second_restart;  /* the same for its next in-race restart */
    uint32_t spu_state;       /* send the SPU state this frame starts from */
    uint32_t dev;             /* dev: DEV_* bits (wipe/dev.h) */
    uint32_t hold;            /* parked at PHASE_LINE: spend this field there (G only) */
    uint32_t e_digital;       /* live DualShock analog button: bit per port in digital mode */
    uint32_t scene_distance;  /* SCENE_DRAW_* or a legacy radius; 0 disables recording */
    uint32_t scene_picture;   /* scanout LINK_PICTURE_* request, independent of scene presentation */
    uint32_t scene_flags;     /* LINK_SCENE_* options */
    uint32_t race_steps;      /* live solo play: 0 field-paced, 1 independent PAL, >1 subdivided */
    uint32_t music_seed;     /* G's boot playlist RNG state; 0 uses the PAL counter */
    uint32_t music_sources;  /* LINK_MUSIC_* in the low byte; source revision in the upper bits */
    uint32_t menu_tap;        /* presented menu view << 8 | one-based target */
    uint32_t race_demo;       /* LINK_RACE_* request bits */
    int32_t update;           /* live startup only, never part of a recording */
    LinkRaceResume resume;
    uint8_t  text[LINK_TEXT_KEYS]; /* keys typed into a text field; live solo play only */
    LinkSettings settings;    /* live game settings; flags 0 when unavailable */
    LinkKeyLabel key_label;   /* display name of the selected keyboard binding */
    LinkOriginal original;    /* options G takes at startup, or present 0 */
    LinkAdapters adapters;    /* the window's live GPU adapter list */
    LinkInputMenu input_menu;
    LinkMusicPicker music_picker;
} LinkAsk;

/* One SPU register halfword as written: `reg` is the offset from 0x1F801C00,
 * `at` the instructions into the frame.  A byte write is the halfword it
 * leaves. */
typedef struct {
    uint32_t at;
    uint16_t reg, value;
} LinkSpuWrite;

/* Retail glyph silhouettes and picture-space layout for the output UI pass. */
enum { LINK_MENU_GLYPHS = 512, LINK_MENU_SHAPES = 64, LINK_MENU_ROWS = 16 };
/* FRONT_* repeat the three styles in the front end's dark-on-light palette. */
enum {
    LINK_MENU_NORMAL, LINK_MENU_SELECTED, LINK_MENU_MUTED,
    LINK_MENU_FRONT_NORMAL, LINK_MENU_FRONT_SELECTED, LINK_MENU_FRONT_MUTED, LINK_MENU_STYLES
};
typedef struct {
    uint32_t row[LINK_MENU_ROWS];
    uint8_t width, reserved[3];
} LinkMenuShape;
typedef struct {
    uint16_t x, y;
    uint8_t w, h, shape, style;
} LinkMenuGlyph;
enum { LINK_MENU_TARGETS = 32 };
typedef struct { int16_t x, y, w, h; } LinkMenuTarget;

typedef struct {
    LinkMenuTarget targets[LINK_MENU_TARGETS];
    uint32_t view;            /* 0: no touch targets on this picture */
    LinkMenuShape shapes[LINK_MENU_SHAPES];
    LinkMenuGlyph glyphs[LINK_MENU_GLYPHS];
} LinkMenu;

static inline size_t link_menu_bytes(unsigned glyphs, unsigned view)
{
    return glyphs ? offsetof(LinkMenu, glyphs) + glyphs * sizeof(LinkMenuGlyph)
                  : view ? offsetof(LinkMenu, shapes) : 0;
}

/* G's exclusive, additive active-service elapsed nanoseconds per ask.
 * These are not CPU utilization or GPU execution times. Transport waits and
 * all time suspended between game-stack resumes are excluded. `samples` is
 * 1 for a profiled normal reply, 0 when unrequested, frozen or from E.
 * Each duration saturates at UINT32_MAX rather than wrapping on a slow load.
 * game: other game/SDK work; physics: race simulation/rules/effects;
 * graphics: game-side draw preparation/presentation; raster: execution of
 * GP0 lists, regardless of which phase dispatched them;
 * scene: measured recorder work and motion snapshots; audio: SPU/CD mixing
 * and reply audio extraction; reply: ask setup, autosave, scanout/hash/packing.
 * Non-draw SDK callbacks outside a draw scope remain in game. */
typedef struct {
    uint32_t samples;
    uint32_t game_ns, physics_ns, graphics_ns, raster_ns, scene_ns, audio_ns, reply_ns;
} LinkCpuProfile;

typedef struct {
    uint32_t ok;              /* 0: the machine stopped, `detail` says why */
    uint32_t frame;           /* frames run so far, this one included */
    uint32_t phase;           /* LinkPhase */
    uint32_t screen;          /* the front-end screen, for keying menu input */
    uint32_t race_clock;
    uint32_t width, height;
    uint32_t rgb24;           /* 24-bit PSX scanout, used for FMV framing */
    uint32_t picture;         /* LINK_PICTURE_* carried; width and height are always valid */
    uint32_t hash_lo, hash_hi; /* scanout pixel hash when picture == LINK_PICTURE_HASH */
    uint32_t spu_frames, cd_frames, xa_frames, xa_rate, xa_serial;
    uint32_t instructions_lo, instructions_hi; /* G: its own PAL clock ticks */
    uint32_t sp;              /* the guest's $sp */
    uint32_t semantic_bytes;  /* the frame's semantic samples (wipe/semantic.h), sent after the sound */
    uint32_t starts;          /* race sessions started so far */
    LinkStart start;          /* what the last one started with */
    uint32_t start_frame;     /* the frame its first start (8012324c) ran in; 0 from G */
    uint32_t restarts;        /* in-race restarts whose race has begun */
    uint32_t halt;            /* countdown 801d1b3e: nonzero while a race menu (pause, quit, ...) holds the race */
    uint32_t pause_picture;   /* the scanout or published scene came from the pause menu */
    uint32_t race_tick;       /* 0: PAL field; 1: checkpoint; >1: player substep */
    uint32_t physics_steps;   /* G: completed race physics steps in this reply, not presentation samples */
    uint32_t display_serial;  /* PutDispEnv generation; UINT32_MAX if E cannot observe it */
    uint32_t next_event_ticks; /* virtual CPU clocks until the next R/SDK event, or 0 for PAL pacing */
    uint32_t finishes;        /* G: completed races, not quits or restarts */
    uint16_t motors[2];       /* small motor low byte (on/off), large motor high byte (level) */
    uint32_t loading;         /* nonzero while the picture on display was queued by the loading screen */
    uint32_t sound_updates;   /* E: sound updates (8012115c) run this frame; 0 from G */
    uint32_t updates;         /* E: race update samples (80123250) run this frame; 0 from G */
    int16_t  screen_offset[2]; /* screen position relative to the retail default */
    uint32_t spu_writes;      /* LinkSpuWrite records sent after the semantic samples */
    uint32_t spu_uploads;     /* DMA transfers into sound RAM this frame */
    uint32_t spu_state_bytes; /* the asked SPU state, sent after the writes, or 0 */
    uint32_t pid;             /* dev: the process answering, which a load replaces */
    uint32_t snapshot;        /* dev: the process parked by this frame's DEV_SAVE, or 0 */
    uint32_t scene_bytes;     /* the scene section, sent after the SPU state, or 0 */
    uint32_t menu_glyphs;     /* menu outline packet, sent after scene and video */
    uint32_t menu_view;       /* nonzero also carries the menu packet without glyphs */
    uint32_t video;           /* LINK_VIDEO_*: independently decoded R picture */
    uint32_t video_pitch;     /* bytes per RGB row for LINK_VIDEO_NEW, sent after the scene */
    uint32_t game_flags;
    uint32_t race_setup;      /* 1: a LinkRaceSetup and its optional ghost follow the menu */
    LinkRaceResume resumed;
    LinkSettings settings;    /* a menu edit this field, or all zero */
    LinkOriginal original;    /* the game's options in the field they change, or present 0 */
    uint32_t adapter_edit;   /* a Video Setup adapter cycle, or LINK_ADAPTER_NONE */
    uint32_t key_binding;    /* selected binding and optional LINK_KEY_* command */
    LinkInputCommand input_command;
    LinkCpuProfile cpu_profile;
    char     detail[160];
} LinkFrame;

_Static_assert(sizeof(LinkAsk) == (28 + LINK_START_WORDS) * 4 + sizeof(LinkSettings) + sizeof(LinkKeyLabel) +
               sizeof(LinkOriginal) + sizeof(LinkAdapters) + sizeof(LinkInputMenu) + sizeof(LinkRaceResume) +
               sizeof(LinkMusicPicker),
               "LinkAsk must not pad");
_Static_assert(sizeof(LinkFrame) == (51 + LINK_START_WORDS) * 4 + sizeof(LinkSettings) + sizeof(LinkOriginal) +
               sizeof(LinkInputCommand) + sizeof(LinkCpuProfile) + sizeof(LinkRaceResume) + 160, "LinkFrame must not pad");
_Static_assert(sizeof(LinkOriginal) == 76, "LinkOriginal must not pad");
_Static_assert(sizeof(LinkInputMenu) == 12 + LINK_INPUT_LABEL + LINK_PAD_SLOTS * LINK_PAD_LABEL +
                               (2 * LINK_BIND_KINDS * RACE_ACTIONS + 4) * LINK_INPUT_LABEL +
                               LINK_MAP_PAGES * LINK_MAP_ROWS * LINK_MAP_SLOTS * LINK_INPUT_LABEL,
               "byte-only controller snapshot");
_Static_assert(sizeof(LinkSpuWrite) == 8, "LinkSpuWrite must not pad");
_Static_assert(sizeof(LinkCpuProfile) == 8 * 4, "LinkCpuProfile must not pad");

#define LINK_MAX_W 1024
#define LINK_MAX_H 512
#define LINK_MAX_AUDIO 4096
#define LINK_MAX_SEMANTIC 0x100000u
#define LINK_MAX_SPU_WRITES 0x10000u
#define LINK_MAX_SPU_STATE 0x100000u
#define LINK_MAX_SCENE     0x400000u

/* A local race's choices and reproducibility data, sent only at its line
 * (when requested) or in the first ask to enter it. The .dmo spells these
 * fields out; the wire layout is not a file format. */
enum { LINK_RACE_SINGLE = 1, LINK_RACE_TRIAL, LINK_RACE_TOURNAMENT, LINK_RACE_CHALLENGE };
enum { LINK_RACE_CLASSIC, LINK_RACE_WIPEOUT, LINK_RACE_PROTOTYPE };
enum { LINK_RACE_NO_TEAM = 8, LINK_RACE_ROUNDS = 8 };
enum {
    LINK_RACE_BOOSTED = 1, LINK_RACE_STRONG_PADS = 2, LINK_RACE_REDRAW = 4,
    LINK_RACE_MARKERS = 8, LINK_RACE_DETACHED_GHOST = 16,
    LINK_RACE_RULES = 31,
};
enum {
    LINK_TRIAL_IMAGE_BYTES = 16384, LINK_TRIAL_POSE_BYTES = 28, LINK_TRIAL_MAX_POSES = 2000000,
    LINK_TRIAL_MAX_BYTES = LINK_TRIAL_IMAGE_BYTES + LINK_TRIAL_POSE_BYTES * LINK_TRIAL_MAX_POSES,
};
typedef struct {
    uint32_t mode, league, speed, track, team[2], entrants;
    uint32_t round, challenge_kind, challenge_slot, rules;
    uint32_t grid_seed, master_seed, pickup_seed, query_seed, effects_seed;
    uint32_t page, pal_phase; /* display page and fractional PAL phase at the line */
    LinkOriginal original;  /* the game's actual options, not its card */
    uint32_t ghost_bytes;    /* standard trial image followed by zero or more trial poses */
} LinkRaceSetup;
_Static_assert(sizeof(LinkRaceSetup) == 19 * 4 + sizeof(LinkOriginal),
               "LinkRaceSetup must not pad");

/* BLIND resumes recorded pauses without menu input. ENTER carries a setup
 * and optional ghost. BROWSER selects in-session entry rather than boot;
 * SECOND_PAD is the recorded pad count for that race only. */
enum {
    LINK_RACE_BLIND = 1, LINK_RACE_ENTER = 2, LINK_RACE_CAPTURE = 4,
    LINK_RACE_BROWSER = 8, LINK_RACE_SECOND_PAD = 16, LINK_RACE_STOP = 32,
    LINK_RACE_REJECT = 64,
    LINK_RACE_SAVE_READY = 128, LINK_RACE_SAVED = 256, LINK_RACE_SAVE_ERROR = 512,
    LINK_RACE_DIRECTOR = 1024,
    LINK_RACE_HIDE_HUD = 2048,
    LINK_RACE_DIRECTOR_CLEARANCE = 4096, /* Only the Remastered pane can move off the authored path. */
};

#endif
