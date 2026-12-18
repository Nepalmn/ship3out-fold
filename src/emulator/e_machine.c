/* The E machine: GooseStation's libretro core, driven a frame at a time by the
 * window over LINK_FD.
 *
 *   ship3out-machine-e ASSETS DITHER e semantic|none
 *
 * The content is the user's disc (SHIP3OUT_DISC) and BIOS directory
 * (SHIP3OUT_BIOS); the core is SHIP3OUT_CORE. Music off mutes CD audio in the
 * core, exactly as G mutes its CD mixer. The core's own SPU stream is sent as
 * the frame's SPU sound. For semantic runs the core's RAM and BIOS RNG are
 * read at the guest extractor's lifecycle PCs, and the frame's SPU
 * writes and starting device state are sent for the shared renderer.
 */
#define _GNU_SOURCE
#include "libretro_min.h"
#include "e_card.h"
#include "wipe/dev.h"
#include "wipe/gpu.h"
#include "wipe/link.h"
#include "wipe/log.h"
#include "wipe/semantic.h"
#include "wipe/semantic_guest.h"
#include "wipe/spu.h"

#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define SHIP_ARRAY  0x801d7038u
#define SHIP_BYTES  (364u * 15)
#define RACE_CLOCK  0x80173ae8u
#define GAME_STATE  0x80194b90u
#define PBP_INDEX   0x801e9808u
#define FE_SCREEN   0x801757b0u
#define FE_PAGES    0x801d1bd4u
#define FE_TRACK_GROUP_CURSOR 0x28c0eu /* page 43, title.field_48 */
#define FE_QUIT     0x801757a8u /* MainFeLoop's exit flag; frontend open clears it */
#define COUNTDOWN   0x801d1b3cu /* CountdownState; its byte 2 (801d1b3e) is halt */
#define RACE_MODE   0x801973ccu /* 1: live play, not a recorded one */
#define RACERS      0x801910e0u /* Racer[15], 0x3a4 bytes each */
#define RACER_COUNT 0x80198628u /* u16 */

/* The retail controller poll copies the two live port records into its
 * history ring.  The core's serial pad transfer updates those records a field
 * or two after the host pad, while the frontend already holds G's shared pad
 * one field.  At the poll's entry, after the transfer and before the copy,
 * write the previous field's pad so E and G see the same input phase. */
#define CONTROLLER_POLL_PC 0x8011ff98u
#define CONTROLLER_PORT0   0x801d5438u
#define CONTROLLER_PORT1   0x801d5460u /* PadInitDirect's second buffer, port 0's + 0x28 */
static uint32_t bridge_pad; /* the pad sent on the previous field; port 1 in the upper half */
static uint32_t bridge_axes[2]; /* stick bytes from that same field */
static uint32_t bridge_unplugged; /* dev: DEV_UNPLUG bits sent on the previous field */
static LinkPhase bridge_phase = PHASE_ELSEWHERE;

/* Which queued picture came from the loading screen. The barrier (800eed98)
 * queues a display command at the queue head 8017f11c from 800eedc8; vblank
 * (800edfc8) flips to slot (tail 8017f120 + 1) & 7 at 800ee060. A picture is
 * the loading screen's when the loading word 80178350 was set as it queued. */
#define QUEUE_PC   0x800eedc8u
#define FLIP_PC    0x800ee060u
#define PUT_DISP_ENV_PC 0x8015d74cu /* also used by movies, outside the frame queue */
#define QUEUE_HEAD 0x8017f11cu
#define QUEUE_TAIL 0x8017f120u
#define LOADING    0x80178350u
/* ship_sound_update: once per presented picture in a race. */
#define SOUND_UPDATE_PC 0x8012115cu
static uint32_t sound_updates, updates; /* this frame's, and its race update samples (80123250) */
static uint32_t display_serial;
static uint8_t queued_loading[8], shown_loading;

static void *core;
static void (*core_init)(void);
static void (*core_deinit)(void);
static void (*core_set_environment)(retro_environment_t);
static void (*core_set_video_refresh)(retro_video_refresh_t);
static void (*core_set_audio_sample)(retro_audio_sample_t);
static void (*core_set_audio_sample_batch)(retro_audio_sample_batch_t);
static void (*core_set_input_poll)(retro_input_poll_t);
static void (*core_set_input_state)(retro_input_state_t);
static bool (*core_load_game)(const struct retro_game_info *);
static void (*core_unload_game)(void);
static void (*core_run)(void);
static void (*core_get_system_av_info)(struct retro_system_av_info *);
static void *(*core_get_memory_data)(unsigned);
static size_t (*core_get_memory_size)(unsigned);
static void (*core_spu_take)(uint64_t *, uint32_t *, uint32_t *, const uint32_t **, uint32_t *);
static uint64_t (*core_audio_ticks)(void);
static void (*core_spu_registers)(uint16_t *, uint32_t);
static uint32_t (*core_spu_ram)(uint8_t *, uint32_t);
static void (*core_bios_rand)(uint32_t *, uint32_t *);
static void (*core_set_pc_probe)(void (*)(uint32_t, void *), void *, const uint32_t *, uint32_t);
static size_t (*core_serialize_size)(void);              /* dev: snapshots */
static bool (*core_serialize)(void *, size_t);           /* dev: */
static bool (*core_unserialize)(const void *, size_t);   /* dev: */

static const char *system_dir = ".";
static const char *save_dir = "build/goose-save";
static ECardMount cards;

static void close_cards(void)
{
    e_card_unmount(&cards);
}
static bool music_on = true;
static ColourMode dither_mode;
static bool shutdown_requested;
static struct retro_system_av_info av_info;

static uint8_t *ram;
static size_t ram_size;
static uint8_t rgb[LINK_MAX_W * LINK_MAX_H * 3];
static uint32_t video_width, video_height;
static int16_t pcm[LINK_MAX_AUDIO * 2];
static uint32_t pcm_frames;
static uint32_t held;       /* port 0 low half, port 1 high half */
static bool second_pad;     /* SHIP3OUT_PADS=2: port 1 is connected */
static bool live_dualshock;
static uint32_t core_digital, core_toggle;
static uint32_t core_unplugged; /* dev: DEV_UNPLUG bits the core's ports are set to */
static uint32_t core_axes[2];
static uint16_t core_motors[2];
static bool options_changed;
static LinkSpuWrite spu_writes[LINK_MAX_SPU_WRITES];
static uint32_t spu_write_n;
static bool spu_writes_lost;
static uint8_t *spu_state;
static uint32_t served_frames;
static uint32_t starts;
static LinkStart last_start;
static bool start_armed;
static uint32_t restarts;
static bool restart_setup; /* an in-race 80123060 whose race has not begun */
static bool start_pending; /* a session's first 80123060 whose 8012324c has not run */
static uint32_t start_frame; /* the frame that 8012324c ran in */
static bool semantic_run;
static bool trace_seams;
static const char *log_level = "Info";
static bool log_level_given;
static char override_link[1200];

static bool copy_file(const char *from, const char *to)
{
    FILE *in = fopen(from, "rb");
    if (!in) return false;
    FILE *out = fopen(to, "wb");
    if (!out) { fclose(in); return false; }
    char buf[65536];
    bool ok = true;
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0)
        if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
    if (ferror(in)) ok = false;
    fclose(in);
    if (fclose(out) != 0) ok = false;
    if (!ok) unlink(to);
    return ok;
}

static const char *option_value(const char *key)
{
    /* E forwards its physical mode shortcut using otherwise unmapped L3/R3. */
    if (live_dualshock && !strcmp(key, "goosestation_analog_toggle_combo")) return "l3+r3";
    if (live_dualshock && !strcmp(key, "goosestation_analog_force_on_reset")) return "false";
    /* The window exports configured goosestation_* options under these exact
     * names; an explicit config value wins over the frontend's default. */
    const char *configured = getenv(key);
    if (configured && *configured) return configured;
    if (!strcmp(key, "goosestation_renderer")) return "Software";
    if (!strcmp(key, "goosestation_crop_mode")) return "Borders";
    if (!strcmp(key, "goosestation_cpu_execution_mode")) return "Interpreter";
    if (!strcmp(key, "goosestation_memory_card_1_type")) return cards.inserted[0] ? "Shared" : "None";
    if (!strcmp(key, "goosestation_memory_card_2_type")) return cards.inserted[1] ? "Shared" : "None";
    if (!strcmp(key, "goosestation_controller_1_type"))
        return core_unplugged & DEV_UNPLUG(0) ? "None" : live_dualshock ? "AnalogController" : "DigitalController";
    if (!strcmp(key, "goosestation_controller_2_type"))
        return !second_pad || (core_unplugged & DEV_UNPLUG(1)) ? "None" :
            live_dualshock ? "AnalogController" : "DigitalController";
    if (!strcmp(key, "goosestation_bios_fast_boot")) return "true";
    if (!strcmp(key, "goosestation_bios_fast_forward_boot")) return "true";
    if (!strcmp(key, "goosestation_8mb_ram")) return "false";
    if (!strcmp(key, "goosestation_cdrom_mute_cd_audio")) return music_on ? "false" : "true";
    /* Loading time is outside the race contract. The disc still provides the
     * same sectors; only the drive's service time is shortened. Reads and
     * seeks use the core's "Maximum (Instant)" (0): the next sector comes
     * once the previous one was read out. A fixed factor (8x) can land an
     * INT1 between libcd's header and data transfers of a sector, so the data
     * transfer gets the next sector: NFE.PB after the attract race was
     * corrupted that way. */
    if (!strcmp(key, "goosestation_cd_read_speedup")) return "0";
    if (!strcmp(key, "goosestation_cd_seek_speedup")) return "0";
    if (!strcmp(key, "goosestation_cdrom_readahead_sectors")) return "64";
    if (!strcmp(key, "goosestation_cdrom_disable_speedup_on_mdec")) return "false";
    /* Info keeps the guest's TTY lines and the core's warnings; the per-sector
     * CDROM lines are Dev and never reach the frontend. */
    if (!strcmp(key, "goosestation_log_level")) return log_level;
    if (!strcmp(key, "goosestation_bios_tty_logging")) return "true";
    if (!strcmp(key, "goosestation_dithering_mode")) {
        switch (dither_mode) {
        case COLOUR_TRUNCATE: return "TrueColor";
        case COLOUR_TRUE: return "TrueColorFull";
        default: return "Unscaled";
        }
    }
    return NULL;
}

static void core_log(int level, const char *fmt, ...)
{
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    /* The core maps its Warning to RETRO_LOG_DEBUG, so suppressing DEBUG would
     * hide real warnings as well as the per-sector CDROM lines.  Ask for Info
     * and drop the boot chatter, keeping the guest's TTY and everything
     * Warning maps to.  SHIP3OUT_CORE_LOG asks for the unfiltered stream. */
    if (!log_level_given && level == RETRO_LOG_INFO && !strstr(line, "] TTY: ")) return;
    fputs(line, stderr);
}

static bool set_rumble(unsigned port, enum retro_rumble_effect effect, uint16_t strength)
{
    if (port > 1 || (port && !second_pad)) return false;
    if (effect == RETRO_RUMBLE_STRONG)
        core_motors[port] = (core_motors[port] & 0xffu) | (strength & 0xff00u);
    else if (effect == RETRO_RUMBLE_WEAK)
        core_motors[port] = (core_motors[port] & 0xff00u) | (strength != 0);
    else return false;
    return true;
}

static bool environment(unsigned cmd, void *data)
{
    switch (cmd) {
    case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
        *(const char **)data = system_dir;
        return true;
    case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
        *(const char **)data = save_dir;
        return true;
    case RETRO_ENVIRONMENT_GET_CORE_ASSETS_DIRECTORY:
        *(const char **)data = system_dir;
        return true;
    case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
        ((struct retro_log_callback *)data)->log = core_log;
        return true;
    case RETRO_ENVIRONMENT_GET_VARIABLE: {
        struct retro_variable *var = data;
        const char *value = option_value(var->key);
        var->value = value;
        return value != NULL;
    }
    case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
        *(bool *)data = options_changed;
        options_changed = false;
        return true;
    case RETRO_ENVIRONMENT_SET_VARIABLES:
        return true;
    case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
        *(unsigned *)data = 0;
        return true;
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS:
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL:
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY:
        return true;
    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
        return *(const int *)data == RETRO_PIXEL_FORMAT_XRGB8888;
    case RETRO_ENVIRONMENT_GET_CAN_DUPE:
        *(bool *)data = true;
        return true;
    case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
        av_info = *(const struct retro_system_av_info *)data;
        return true;
    case RETRO_ENVIRONMENT_SET_GEOMETRY:
        av_info.geometry = *(const struct retro_game_geometry *)data;
        return true;
    case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
    case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
    case RETRO_ENVIRONMENT_SET_MEMORY_MAPS:
    case RETRO_ENVIRONMENT_SET_SUPPORT_ACHIEVEMENTS:
    case RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL:
    case RETRO_ENVIRONMENT_SET_ROTATION:
    case RETRO_ENVIRONMENT_SET_MESSAGE:
        return true;
    case RETRO_ENVIRONMENT_GET_LANGUAGE:
        *(unsigned *)data = 0;
        return true;
    case RETRO_ENVIRONMENT_GET_INPUT_DEVICE_CAPABILITIES:
        *(uint64_t *)data = (1u << RETRO_DEVICE_JOYPAD) | (1u << RETRO_DEVICE_ANALOG);
        return true;
    case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS:
        return false;
    case RETRO_ENVIRONMENT_GET_OVERSCAN:
        *(bool *)data = false;
        return true;
    case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER:
        return false;
    case RETRO_ENVIRONMENT_SET_HW_RENDER:
        return false;
    case RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE:
        ((struct retro_rumble_interface *)data)->set_rumble_state = set_rumble;
        return true;
    case RETRO_ENVIRONMENT_GET_SENSOR_INTERFACE:
    case RETRO_ENVIRONMENT_GET_CAMERA_INTERFACE:
    case RETRO_ENVIRONMENT_GET_LOCATION_INTERFACE:
    case RETRO_ENVIRONMENT_GET_VFS_INTERFACE:
        return false;
    case RETRO_ENVIRONMENT_GET_USERNAME:
        *(const char **)data = "ship3out";
        return true;
    case RETRO_ENVIRONMENT_SHUTDOWN:
        shutdown_requested = true;
        return true;
    default:
        return false;
    }
}

static void video_refresh(const void *data, unsigned width, unsigned height, size_t pitch)
{
    if (!data) {
        if (width && height) { video_width = width; video_height = height; }
        return;
    }
    if (width > LINK_MAX_W) width = LINK_MAX_W;
    if (height > LINK_MAX_H) height = LINK_MAX_H;
    video_width = width;
    video_height = height;
    for (unsigned y = 0; y < height; y++) {
        const uint8_t *row = (const uint8_t *)data + y * pitch;
        uint8_t *out = rgb + (size_t)y * width * 3;
        for (unsigned x = 0; x < width; x++) {
            out[x * 3 + 0] = row[x * 4 + 2];
            out[x * 3 + 1] = row[x * 4 + 1];
            out[x * 3 + 2] = row[x * 4 + 0];
        }
    }
}

static void audio_sample(int16_t left, int16_t right)
{
    if (pcm_frames >= LINK_MAX_AUDIO) return;
    pcm[pcm_frames * 2] = left;
    pcm[pcm_frames * 2 + 1] = right;
    pcm_frames++;
}

static size_t audio_batch(const int16_t *data, size_t frames)
{
    size_t keep = frames < LINK_MAX_AUDIO - pcm_frames ? frames : LINK_MAX_AUDIO - pcm_frames;
    if (keep) {
        memcpy(pcm + pcm_frames * 2, data, keep * sizeof *pcm * 2);
        pcm_frames += (uint32_t)keep;
    }
    return frames;
}

static void input_poll(void) {}

static int16_t input_state(unsigned port, unsigned device, unsigned index, unsigned id)
{
    if (port > 1 || (port && !second_pad)) return 0;
    if (device == RETRO_DEVICE_ANALOG) {
        if (!core_axes[port] || id > RETRO_DEVICE_ID_ANALOG_Y ||
            (index != RETRO_DEVICE_INDEX_ANALOG_LEFT && index != RETRO_DEVICE_INDEX_ANALOG_RIGHT)) return 0;
        const unsigned shift = (index == RETRO_DEVICE_INDEX_ANALOG_LEFT ? 16 : 0) + id * 8;
        const int axis = (int)((core_axes[port] >> shift) & 255u) - 128;
        return axis < 0 ? axis * 256 : axis * 32767 / 127;
    }
    if (index || device != RETRO_DEVICE_JOYPAD) return 0;
    const uint16_t pad = (uint16_t)(port ? held >> 16 : held);
    switch (id) {
    case RETRO_DEVICE_ID_JOYPAD_SELECT: return (pad & 0x0001u) != 0;
    case RETRO_DEVICE_ID_JOYPAD_START:  return (pad & 0x0008u) != 0;
    case RETRO_DEVICE_ID_JOYPAD_UP:     return (pad & 0x0010u) != 0;
    case RETRO_DEVICE_ID_JOYPAD_RIGHT:  return (pad & 0x0020u) != 0;
    case RETRO_DEVICE_ID_JOYPAD_DOWN:   return (pad & 0x0040u) != 0;
    case RETRO_DEVICE_ID_JOYPAD_LEFT:   return (pad & 0x0080u) != 0;
    case RETRO_DEVICE_ID_JOYPAD_L2:     return (pad & 0x0100u) != 0;
    case RETRO_DEVICE_ID_JOYPAD_R2:     return (pad & 0x0200u) != 0;
    case RETRO_DEVICE_ID_JOYPAD_L:      return (pad & 0x0400u) != 0;
    case RETRO_DEVICE_ID_JOYPAD_R:      return (pad & 0x0800u) != 0;
    case RETRO_DEVICE_ID_JOYPAD_X:      return (pad & 0x1000u) != 0;
    /* libretro's B is the south face button and A the east one; on the
     * PlayStation those are Cross and Circle.  The core maps Cross to B and
     * Circle to A (goosestation-libretro/main.cpp), so this has to agree. */
    case RETRO_DEVICE_ID_JOYPAD_B:      return (pad & 0x4000u) != 0;
    case RETRO_DEVICE_ID_JOYPAD_A:      return (pad & 0x2000u) != 0;
    case RETRO_DEVICE_ID_JOYPAD_Y:      return (pad & 0x8000u) != 0;
    case RETRO_DEVICE_ID_JOYPAD_L3:
    case RETRO_DEVICE_ID_JOYPAD_R3: return (core_toggle >> port) & 1u;
    default: return 0;
    }
}

static bool transfer(void *data, size_t bytes, bool writing)
{
    uint8_t *p = data;
    while (bytes) {
        ssize_t n = writing ? send(LINK_FD, p, bytes, MSG_NOSIGNAL) : read(LINK_FD, p, bytes);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        bytes -= (size_t)n;
    }
    return true;
}

static uint32_t peek(uint32_t addr)
{
    if (!ram || addr < 0x80000000u) return 0;
    uint32_t at = addr - 0x80000000u;
    if (at + 4 > ram_size) return 0;
    return (uint32_t)ram[at] | (uint32_t)ram[at + 1] << 8 | (uint32_t)ram[at + 2] << 16 |
           (uint32_t)ram[at + 3] << 24;
}

/* phase_of's: the race clock the menu left, and whether a race has begun since. */
static uint32_t menu_clock = 0xFFFFFFFFu;
static bool racing;

static LinkPhase phase_of(void)
{
    uint32_t clock = peek(RACE_CLOCK);
    /* Challenge publish (800ce1c8) sets phase 8 inside the menu; screen 10
     * keeps taking input until X sets the exit flag. */
    const uint32_t state = peek(GAME_STATE);
    if (state == 0x63 || (state == 8 && peek(FE_QUIT) == 0)) {
        menu_clock = clock;
        racing = false;
        /* Screen 1 is a real front-end screen and X advances it.  It is part
         * of the same sequence on E and G (1, 0, 3, 0x2b, 4, 5, 6); do not
         * hide it from the demo cursor. */
        return peek(PBP_INDEX) == 0xFFFFFFFFu ? PHASE_MENU : PHASE_ELSEWHERE;
    }
    /* From a session's entry (8012268c) to its start setup it loads. A next
     * round or course enters straight from the last race, whose clock and
     * ships stay put until the new line. */
    if (start_armed) {
        menu_clock = clock;
        racing = false;
        return PHASE_ELSEWHERE;
    }
    uint32_t ships = peek(SHIP_ARRAY);
    if (ships >= 0x80000000u && ships - 0x80000000u + SHIP_BYTES <= ram_size &&
        clock != 0xFFFFFFFFu && (racing || clock != menu_clock)) {
        racing = true;
        return PHASE_RACE;
    }
    return PHASE_ELSEWHERE;
}

static uint32_t e_rand_state(void *context)
{
    (void)context;
    uint32_t state = 0, draws = 0;
    if (core_bios_rand) core_bios_rand(&state, &draws);
    return state;
}

static uint32_t e_rand_draws(void *context)
{
    (void)context;
    uint32_t state = 0, draws = 0;
    if (core_bios_rand) core_bios_rand(&state, &draws);
    return draws;
}

static void at_start(uint32_t pc)
{
    static const uint32_t at[LINK_START_WORDS] = LINK_START_AT;
    if (pc == SEM_PC_SESSION_ENTER) { start_armed = true; restart_setup = start_pending = false; return; }
    /* A restart returns to the start setup within the session; its race
     * begins at the first 8012324c after it. */
    if (pc == SEM_PC_START && restart_setup) { restart_setup = false; restarts++; return; }
    if (pc == SEM_PC_START && start_pending) { start_pending = false; start_frame = served_frames + 1; return; }
    if (pc != SEM_PC_START_SETUP) return;
    if (!start_armed) { restart_setup = true; return; }
    start_armed = false;
    start_pending = true;
    starts++;
    uint64_t ticks = core_audio_ticks ? core_audio_ticks() : 0;
    last_start = (LinkStart){ (uint32_t)ticks, (uint32_t)(ticks >> 32), { 0 } };
    for (unsigned i = 0; i < LINK_START_WORDS; i++) last_start.word[i] = peek(at[i]);
}

/* Align the race's controller record with G's previous-field sample. Menus
 * use the core's current pad; in a race the recording's stick sample
 * supplies the 0x73 controller ID and four axis bytes. An unplugged port
 * keeps the core's record. */
static void bridge_controller_record(void)
{
    for (unsigned port = 0; port < (second_pad ? 2u : 1u); port++) {
        uint16_t pressed = (uint16_t)~(port ? bridge_pad >> 16 : bridge_pad);
        uint32_t at = (port ? CONTROLLER_PORT1 : CONTROLLER_PORT0) - 0x80000000u;
        const uint32_t axes = bridge_axes[port];
        if (!ram || at + (axes ? 8u : 4u) > ram_size) return;
        if (bridge_unplugged & DEV_UNPLUG(port)) continue;
        ram[at + 0] = 0x00;
        ram[at + 1] = axes ? 0x73 : 0x41;
        ram[at + 2] = (uint8_t)pressed;
        ram[at + 3] = (uint8_t)(pressed >> 8);
        if (axes)
            for (unsigned i = 0; i < 4; ++i) ram[at + 4 + i] = (uint8_t)(axes >> (8 * i));
    }
}

/* Completed races, as G counts them (machine_main.c's race loop): once the
 * race is over (801d1b3d == 2) in live play, no type-zero racer (+0x00 == 0)
 * still racing (+0x58 status 0) and one finished (1, 2 or 5). */
static uint32_t finishes;
static void count_finish(void)
{
    static bool counted;
    if (ram[COUNTDOWN + 1 - 0x80000000u] != 2) {
        counted = false;
        return;
    }
    if (counted || peek(RACE_MODE) != 1) return;
    bool any = false, active = false;
    const unsigned count = peek(RACER_COUNT) & 0xffff;
    for (unsigned i = 0; i < count && i < 15; i++) {
        const uint8_t *racer = ram + RACERS - 0x80000000u + i * 0x3a4u;
        if (racer[0]) continue;
        active |= racer[0x58] == 0;
        any |= racer[0x58] == 1 || racer[0x58] == 2 || racer[0x58] == 5;
    }
    if (active) return;
    counted = true;
    finishes += any;
}

static void poke(uint32_t addr, uint32_t v)
{
    const uint32_t at = addr - 0x80000000u;
    if (addr < 0x80000000u || at + 4 > ram_size) abort();
    for (unsigned i = 0; i < 4; i++) ram[at + i] = (uint8_t)(v >> 8 * i);
}

/* SCES_028.45: override the call, not the stored driving camera or the
 * recording mode. Change the draw branches before the interpreter fetches
 * them. Each uses its original delay slot and skip destination. */
#define VIEW_BEGIN_PC 0x80124054u
#define VIEW_END_PC   0x801243a8u
static uint32_t requested_view;
static struct RaceView {
    uint32_t active, flags_address, cockpit;
} race_view;

static void race_view_update(void)
{
    static const struct { uint32_t flag, pc, original, override; } sites[] = {
        { LINK_RACE_DIRECTOR, 0x801237bc, 0x0040f809, 0x0c03cbfd }, /* jalr v0 -> jal 800f2ff4 */
        { LINK_RACE_DIRECTOR, 0x801468e4, 0x1083000c, 0x1000000c }, /* replay exhaust glow */
        { LINK_RACE_HIDE_HUD, 0x8012406c, 0x1460001b, 0x1000001b }, /* instruments */
        { LINK_RACE_HIDE_HUD, 0x8012424c, 0x10620018, 0x10000018 }, /* lock and target marker */
        { LINK_RACE_HIDE_HUD, 0x8012433c, 0x1060000a, 0x1000000a }, /* ship indicators */
    };
    const uint32_t changed = requested_view ^ race_view.active;
    if (changed) {
        for (size_t i = 0; i < sizeof sites / sizeof *sites; ++i) {
            if (!(changed & sites[i].flag)) continue;
            const bool enable = requested_view & sites[i].flag;
            if (peek(sites[i].pc) != (enable ? sites[i].original : sites[i].override)) {
                fprintf(stderr, "[E] unexpected race instruction at %08x\n", sites[i].pc);
                abort();
            }
            poke(sites[i].pc, enable ? sites[i].override : sites[i].original);
        }
        race_view.active = requested_view;
    }
    /* Anchor the opening flyby to the grid, not a mid-race F8 press. */
    if ((race_view.active & LINK_RACE_DIRECTOR) && peek(0x8017f9a0u) == UINT32_MAX)
        poke(0x8017f9a0u, 0);
}

/* --- dev: harness autopilot and snapshots (wipe/dev.h) ------------------- */
#define DEV_PLAYER 0x8019be44u /* the primary racer: its ship is DAT_801d7038[it] */
static uint32_t dev_bits;

/* At the top of a race update, port 0's ship holding nothing and not on
 * autopilot gets pickup 1 (`pickup`: its N); firing it is the game's own
 * work.  On autopilot, `warp` moves it that many sections on. */
static void dev_autopilot(void)
{
    const uint32_t ships = peek(SHIP_ARRAY), player = peek(DEV_PLAYER);
    if (ships < 0x80000000u || player >= 15) return;
    const uint32_t at = ships - 0x80000000u + player * 364u;
    if (at + 364u > ram_size) return;
    const int16_t autopilot = (int16_t)(ram[at + DEV_SHIP_AUTOPILOT] | ram[at + DEV_SHIP_AUTOPILOT + 1] << 8);
    const unsigned pickup = dev_bits & DEV_AUTOPILOT ? DEV_PICKUP_AUTOPILOT : DEV_PICKUP(dev_bits);
    if (ram[at + DEV_SHIP_PICKUP] == 0 && autopilot == 0) ram[at + DEV_SHIP_PICKUP] = (uint8_t)pickup;
    const unsigned warp = DEV_WARP(dev_bits);
    if (warp && autopilot > 0) {
        const uint32_t ship = ships + player * 364u, from = peek(ship + DEV_SHIP_SECTION);
        uint32_t to = from;
        for (unsigned i = 0; i < warp; i++) to = peek(to + DEV_SECTION_NEXT);
        if (from < 0x80000000u || to < 0x80000000u) abort();
        for (uint32_t c = 0; c < 12; c += 4) {
            poke(ship + DEV_SHIP_POSITION + c,
                     peek(ship + DEV_SHIP_POSITION + c) + peek(to + DEV_SECTION_POSITION + c) - peek(from + DEV_SECTION_POSITION + c));
            poke(ship + DEV_SHIP_VELOCITY + c, 0);
        }
        poke(ship + DEV_SHIP_SECTION, to);
    }
}

/* `rescue`: at the top of a race update, port 0's ship under the player
 * handler takes the physics step's own rescue install (800f04e8). */
static void dev_rescue(void)
{
    const uint32_t ships = peek(SHIP_ARRAY), player = peek(DEV_PLAYER);
    if (ships < 0x80000000u || player >= 15) return;
    const uint32_t ship = ships + player * 364u;
    if (ship - 0x80000000u + 364u > ram_size || peek(ship + DEV_SHIP_HANDLER) != DEV_HANDLER_PLAYER) return;
    const uint32_t racer = DEV_RACERS + player * DEV_RACER_BYTES, at = ship - 0x80000000u;
    poke(ship + DEV_SHIP_HANDLER, DEV_HANDLER_RESCUE);
    poke(ship + DEV_SHIP_FLAGS, peek(ship + DEV_SHIP_FLAGS) | 1u);
    poke(ship + DEV_SHIP_TIMER, 500);
    ram[at + DEV_SHIP_THRUST] = ram[at + DEV_SHIP_THRUST + 1] = 0;
    ram[racer - 0x80000000u + DEV_RACER_STATE] = 2;
    ram[racer - 0x80000000u + DEV_RACER_RESCUE] = 0;
    ram[racer - 0x80000000u + DEV_RACER_RESCUE + 1] = 4;
}

typedef struct {
    void     *core;
    struct RaceView view;
    size_t    size;
    uint32_t  bridge_pad, bridge_unplugged, served_frames, starts, restarts, start_frame, menu_clock;
    uint32_t  bridge_axes[2];
    uint16_t  motors[2];
    uint32_t  digital, toggle;
    LinkPhase bridge_phase;
    LinkStart last_start;
    bool      start_armed, restart_setup, start_pending, racing;
    uint8_t   queued_loading[8], shown_loading;
} DevSnapshot;
static DevSnapshot dev_slots[DEV_SLOTS];

static void dev_save(unsigned slot)
{
    DevSnapshot *s = &dev_slots[slot];
    const size_t size = core_serialize_size ? core_serialize_size() : 0;
    void *grown = size ? realloc(s->core, size) : NULL;
    if (!grown || !core_serialize(grown, size)) {
        fprintf(stderr, "[E] dev: the core cannot save a state\n");
        abort();
    }
    s->core = grown;
    s->view = race_view;
    s->size = size;
    s->bridge_pad = bridge_pad;
    memcpy(s->bridge_axes, bridge_axes, sizeof bridge_axes);
    memcpy(s->motors, core_motors, sizeof s->motors);
    s->digital = core_digital;
    s->toggle = core_toggle;
    s->bridge_unplugged = bridge_unplugged;
    s->served_frames = served_frames;
    s->starts = starts;
    s->restarts = restarts;
    s->start_frame = start_frame;
    s->menu_clock = menu_clock;
    s->bridge_phase = bridge_phase;
    s->last_start = last_start;
    s->start_armed = start_armed;
    s->restart_setup = restart_setup;
    s->start_pending = start_pending;
    s->racing = racing;
    memcpy(s->queued_loading, queued_loading, sizeof queued_loading);
    s->shown_loading = shown_loading;
}

static void dev_load(unsigned slot)
{
    const DevSnapshot *s = &dev_slots[slot];
    if (!s->core || !core_unserialize(s->core, s->size)) {
        fprintf(stderr, "[E] dev: cannot load snapshot %u\n", slot);
        abort();
    }
    race_view = s->view;
    bridge_pad = s->bridge_pad;
    memcpy(bridge_axes, s->bridge_axes, sizeof bridge_axes);
    options_changed |= core_unplugged != s->bridge_unplugged;
    core_unplugged = s->bridge_unplugged;
    memcpy(core_axes, s->bridge_axes, sizeof core_axes);
    memcpy(core_motors, s->motors, sizeof core_motors);
    core_digital = s->digital;
    core_toggle = s->toggle;
    bridge_unplugged = s->bridge_unplugged;
    served_frames = s->served_frames;
    starts = s->starts;
    restarts = s->restarts;
    start_frame = s->start_frame;
    menu_clock = s->menu_clock;
    bridge_phase = s->bridge_phase;
    last_start = s->last_start;
    start_armed = s->start_armed;
    restart_setup = s->restart_setup;
    start_pending = s->start_pending;
    racing = s->racing;
    memcpy(queued_loading, s->queued_loading, sizeof queued_loading);
    shown_loading = s->shown_loading;
}
/* --- end dev ------------------------------------------------------------- */

static void at_pc(uint32_t pc, void *context)
{
    (void)context;
    at_start(pc);
    if (pc == SOUND_UPDATE_PC) sound_updates++;
    if (pc == PUT_DISP_ENV_PC) display_serial++;
    if (pc == SEM_PC_UPDATE) updates++;
    if (pc == CONTROLLER_POLL_PC && bridge_phase == PHASE_RACE)
        bridge_controller_record();
    if (pc == QUEUE_PC) queued_loading[peek(QUEUE_HEAD) & 7] = peek(LOADING) != 0;
    if (pc == FLIP_PC) shown_loading = queued_loading[(peek(QUEUE_TAIL) + 1) & 7];
    if (semantic_run) semantic_guest_probe(pc, served_frames);
    if (pc == SEM_PC_UPDATE) race_view_update();
    if (race_view.active & LINK_RACE_DIRECTOR) {
        /* Hide the cockpit only while this view draws. F8 must return
         * to the player's chosen perspective, including internal view. */
        if (pc == VIEW_BEGIN_PC) {
            const unsigned ship = peek(peek(0x801a5840u) + 1) & 0xff;
            if (ship >= SEM_GUEST_SHIP_COUNT) abort();
            race_view.flags_address = peek(SHIP_ARRAY) + ship * SEM_GUEST_SHIP_BYTES + 0xe4;
            const uint32_t flags = peek(race_view.flags_address);
            race_view.cockpit = flags & 0x10004u;
            if (race_view.cockpit) poke(race_view.flags_address, flags & ~0x10004u);
        } else if (pc == VIEW_END_PC && race_view.cockpit) {
            poke(race_view.flags_address, peek(race_view.flags_address) | race_view.cockpit);
            race_view.cockpit = 0;
        }
    }
    /* dev: after the update's sample, as G grants after its own */
    if (pc == SEM_PC_UPDATE && (dev_bits & DEV_AUTOPILOT || DEV_PICKUP(dev_bits))) dev_autopilot();
    if (pc == SEM_PC_UPDATE && dev_bits & DEV_RESCUE) dev_rescue();
}

static bool load_core(const char *path)
{
    core = dlopen(path, RTLD_NOW);
    if (!core) {
        fprintf(stderr, "[E] cannot load core %s: %s\n", path, dlerror());
        return false;
    }
#define SYM(name, field)                                                                                \
    do {                                                                                               \
        *(void **)(&field) = dlsym(core, name);                                                         \
        if (!(field)) { fprintf(stderr, "[E] core has no %s\n", name); return false; }                  \
    } while (0)
    SYM("retro_init", core_init);
    SYM("retro_deinit", core_deinit);
    SYM("retro_set_environment", core_set_environment);
    SYM("retro_set_video_refresh", core_set_video_refresh);
    SYM("retro_set_audio_sample", core_set_audio_sample);
    SYM("retro_set_audio_sample_batch", core_set_audio_sample_batch);
    SYM("retro_set_input_poll", core_set_input_poll);
    SYM("retro_set_input_state", core_set_input_state);
    SYM("retro_load_game", core_load_game);
    SYM("retro_unload_game", core_unload_game);
    SYM("retro_run", core_run);
    SYM("retro_get_system_av_info", core_get_system_av_info);
    SYM("retro_get_memory_data", core_get_memory_data);
    SYM("retro_get_memory_size", core_get_memory_size);
#undef SYM
    *(void **)(&core_spu_take) = dlsym(core, "retro_goose_spu_take");
    *(void **)(&core_audio_ticks) = dlsym(core, "retro_goose_audio_ticks");
    *(void **)(&core_spu_registers) = dlsym(core, "retro_goose_spu_registers");
    *(void **)(&core_spu_ram) = dlsym(core, "retro_goose_spu_ram");
    *(void **)(&core_bios_rand) = dlsym(core, "retro_goose_bios_rand");
    *(void **)(&core_set_pc_probe) = dlsym(core, "retro_goose_set_pc_probe");
    *(void **)(&core_serialize_size) = dlsym(core, "retro_serialize_size"); /* dev: */
    *(void **)(&core_serialize) = dlsym(core, "retro_serialize");           /* dev: */
    *(void **)(&core_unserialize) = dlsym(core, "retro_unserialize");       /* dev: */
    return true;
}

static void build_spu_state(void)
{
    static uint8_t sound_ram[512u * 1024u];
    uint16_t regs[256];
    core_spu_registers(regs, 256);
    spu_reset();
    for (unsigned i = 0; i < 256; i++) spu_write_reg(0x1f801c00u + i * 2u, regs[i]);
    /* The state is a starting point, not a key-on event: no voice starts just
     * because the other machine's live register had KON set. */
    spu_write_reg(0x1f801d88u, 0);
    spu_write_reg(0x1f801d8au, 0);
    spu_write_reg(0x1f801d8cu, 0);
    spu_write_reg(0x1f801d8eu, 0);
    if (core_spu_ram) {
        core_spu_ram(sound_ram, sizeof sound_ram);
        spu_write_ram(0, sound_ram, sizeof sound_ram);
    }
    spu_state_save(spu_state);
}

int main(int argc, char **argv)
{
    if (argc != 5 || strcmp(argv[3], "e") ||
        (strcmp(argv[4], "none") && strcmp(argv[4], "semantic"))) {
        fprintf(stderr, "usage: ship3out-machine-e ASSETS DITHER e none|semantic (started by ship3out)\n");
        return 2;
    }
    const bool semantic = strcmp(argv[4], "semantic") == 0;
    semantic_run = semantic;
    trace_seams = getenv("SHIP3OUT_TRACE_SEAMS") != NULL;
    const char *requested_log = getenv("SHIP3OUT_CORE_LOG");
    if (requested_log && *requested_log) {
        log_level = !strcmp(requested_log, "debug") ? "Dev" : "Info";
        log_level_given = true;
    }
    log_name("e");
    log_install();

    const char *disc = getenv("SHIP3OUT_DISC");
    const char *bios = getenv("SHIP3OUT_BIOS");
    const char *core_path = getenv("SHIP3OUT_CORE");
    music_on = !getenv("SHIP3OUT_MUSIC") || strcmp(getenv("SHIP3OUT_MUSIC"), "off") != 0;
    const char *pads = getenv("SHIP3OUT_PADS");
    if (pads && strcmp(pads, "1") && strcmp(pads, "2")) {
        fprintf(stderr, "[E] SHIP3OUT_PADS must be 1 or 2, not \"%s\"\n", pads);
        abort();
    }
    second_pad = pads && !strcmp(pads, "2");
    live_dualshock = getenv("SHIP3OUT_E_DUALSHOCK") != NULL;
    core_digital = second_pad ? 3u : 1u;
    dither_mode = (ColourMode)atoi(argv[2]);
    static char bios_dir[1024];
    if (bios && *bios) {
        snprintf(bios_dir, sizeof bios_dir, "%s", bios);
        struct stat st;
        if (stat(bios_dir, &st) == 0 && !S_ISDIR(st.st_mode)) {
            char *slash = strrchr(bios_dir, '/');
            if (slash) *slash = '\0';
        }
        system_dir = bios_dir;
    }
    if (!disc || !*disc) {
        fprintf(stderr, "[E] no disc: set `disc` in the config or pass --disc\n");
        return 1;
    }
    if (!core_path || !*core_path) {
        fprintf(stderr, "[E] no core: set `core` in the config\n");
        return 1;
    }
    /* Frame-locked minting: both machines produce one frame's sound per call,
     * which is what makes the PCM streams directly comparable. */    setenv("GOOSE_AUDIO_LOCK", "1", 1);

    /* The extracted executable is the same program the disc boots. Running it
     * over the mounted disc skips the BIOS/disc boot path without changing the
     * game, and keeps the disc available for its data and audio. A file with
     * no executable extension is copied to a temporary .exe name; the bytes
     * are unchanged, and SHIP3OUT_EXE can name a hacked executable. */
    const char *requested_exe = getenv("SHIP3OUT_EXE");
    char exe_path[1024];
    int exe_len = requested_exe && *requested_exe
                      ? snprintf(exe_path, sizeof exe_path, "%s", requested_exe)
                      : *argv[1] ? snprintf(exe_path, sizeof exe_path, "%s/files/SCES_028.45", argv[1]) : 0;
    if (exe_len > 0 && (size_t)exe_len < sizeof exe_path && access(exe_path, R_OK) == 0) {
        int link_len = snprintf(override_link, sizeof override_link,
                                "/tmp/ship3out-e-%ld.exe", (long)getpid());
        if (link_len > 0 && (size_t)link_len < sizeof override_link &&
            copy_file(exe_path, override_link))
            setenv("GOOSE_EXE_OVERRIDE", override_link, 1);
    }
    if (!load_core(core_path)) return 1;
    const char *card_dir = getenv("SHIP3OUT_MEMCARDS");
    for (unsigned i = 0; card_dir && i < 2; i++) {
        const char *option = getenv(i ? "goosestation_memory_card_2_type" : "goosestation_memory_card_1_type");
        cards.inserted[i] = !option || !*option || !strcmp(option, "Shared");
    }
    const bool card_snapshot = getenv("SHIP3OUT_E_CARD_WRITE") == NULL;
    const char *mounted = card_dir ? e_card_mount(&cards, card_dir, card_snapshot) : NULL;
    if (card_dir && !mounted) {
        fprintf(stderr, "[E] could not mount the configured memory cards\n");
        return 1;
    }
    if (mounted) save_dir = mounted;
    if (*cards.work) {
        if (atexit(close_cards)) { close_cards(); return 1; }
    }

    core_set_environment(environment);
    core_set_video_refresh(video_refresh);
    core_set_audio_sample(audio_sample);
    core_set_audio_sample_batch(audio_batch);
    core_set_input_poll(input_poll);
    core_set_input_state(input_state);
    core_init();
    struct retro_system_info info = { 0 };
    void (*get_info)(struct retro_system_info *) = dlsym(core, "retro_get_system_info");
    if (get_info) get_info(&info);
    struct retro_game_info game = { .path = disc };
    if (!core_load_game(&game)) {
        fprintf(stderr, "[E] the core could not load %s (BIOS %s)\n", disc, system_dir);
        return 1;
    }
    core_get_system_av_info(&av_info);
    ram = core_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
    ram_size = core_get_memory_size(RETRO_MEMORY_SYSTEM_RAM);
    if (!ram || ram_size < LINK_RAM_BYTES) {
        fprintf(stderr, "[E] the core exposed no 2 MB system RAM\n");
        return 1;
    }
    if (semantic) {
        if (!core_spu_take || !core_audio_ticks || !core_spu_registers || !core_spu_ram || !core_set_pc_probe) {
            fprintf(stderr, "[E] this core lacks the semantic taps; rebuild goosestation debug\n");
            return 1;
        }
        spu_state = malloc(spu_state_size());
        if (!spu_state) {
            fprintf(stderr, "[E] out of memory\n");
            return 1;
        }
        const SemGuestSource source = {
            .ram = ram, .ram_size = (uint32_t)ram_size,
            .bios_rand_state = e_rand_state, .bios_rand_draws = e_rand_draws,
        };
        semantic_guest_use(&source);
    }
    if (core_set_pc_probe) {
        /* The input bridge, race timing and view controls also need these
         * probes outside semantic runs. GooseStation uses the interpreter. */
        static const uint32_t pcs[] = {
            SEM_PC_SESSION_ENTER, SEM_PC_START_SETUP, SEM_PC_START, SEM_PC_UPDATE, SEM_PC_SESSION_EXIT,
            CONTROLLER_POLL_PC, QUEUE_PC, FLIP_PC, SOUND_UPDATE_PC, PUT_DISP_ENV_PC,
            VIEW_BEGIN_PC, VIEW_END_PC,
        };
        core_set_pc_probe(at_pc, NULL, pcs, sizeof pcs / sizeof *pcs);
    }

    char hello = LINK_EMULATOR_HELLO;
    if (!transfer(&hello, 1, true)) return 1;

    LinkAsk ask;
    while (!shutdown_requested && transfer(&ask, sizeof ask, false)) {
        held = ask.pad;
        requested_view = ask.race_demo & (LINK_RACE_DIRECTOR | LINK_RACE_HIDE_HUD);
        if (requested_view && !core_set_pc_probe) {
            fprintf(stderr, "[E] director camera and HUD controls require a core with PC probes\n");
            return 1;
        }
        dev_bits = ask.dev;                                       /* dev: */
        if (ask.dev & (DEV_SAVE | DEV_LOAD) && DEV_SLOT(ask.dev) >= DEV_SLOTS) abort(); /* dev: */
        if (ask.dev & DEV_SAVE) dev_save(DEV_SLOT(ask.dev));     /* dev: */
        if (ask.dev & DEV_LOAD) dev_load(DEV_SLOT(ask.dev));     /* dev: */
        if (!second_pad && (held >> 16 || ask.controllers.axes[1] || ask.dev & DEV_UNPLUG(1))) {
            fprintf(stderr, "[E] port 1 input without a second pad\n");
            abort();
        }
        if (ask.hold) { /* E never reports PHASE_LINE, so it is never held */
            fprintf(stderr, "[E] held at a line it does not report\n");
            abort();
        }
        uint32_t toggle = 0;
        for (unsigned port = 0; port < (second_pad ? 2u : 1u); ++port) {
            const uint32_t unplug = DEV_UNPLUG(port), bit = 1u << port;
            if ((ask.dev ^ core_unplugged) & unplug) {
                options_changed = true;
                core_motors[port] = 0;
                core_digital |= bit; /* a new DualShock resets in digital mode */
            }
            core_axes[port] = ask.controllers.axes[port];
            if (live_dualshock && !(ask.dev & unplug) && !(core_toggle & bit) &&
                ((ask.e_digital ^ core_digital) & bit)) {
                toggle |= bit;
                core_digital ^= bit;
            }
        }
        core_unplugged = ask.dev & DEV_UNPLUG_MASK;
        core_toggle = toggle;
        pcm_frames = 0;
        sound_updates = updates = 0;
        spu_write_n = 0;
        spu_writes_lost = false;
        uint32_t state_bytes = 0;
        if (semantic && ask.spu_state && spu_state) {
            build_spu_state();
            state_bytes = (uint32_t)spu_state_size();
        }

        const bool loading_card = bridge_phase == PHASE_MENU && peek(FE_SCREEN) == 42;
        core_run();

        const LinkPhase phase = phase_of();
        /* Successful boot load goes straight to the title, skipping the
         * language menu rebuild that normally selects Wipeout 3 over Classic. */
        if (loading_card && phase == PHASE_MENU && peek(FE_SCREEN) == 0) {
            const uint32_t pages = peek(FE_PAGES) - 0x80000000u;
            if (pages < ram_size - FE_TRACK_GROUP_CURSOR)
                ram[pages + FE_TRACK_GROUP_CURSOR] = 0;
        }
        if (phase == PHASE_RACE) count_finish();
        /* at_pc reads these during the next field's poll. */
        bridge_pad = held;
        memcpy(bridge_axes, ask.controllers.axes, sizeof bridge_axes);
        bridge_unplugged = ask.dev & DEV_UNPLUG_MASK; /* dev: */
        bridge_phase = phase;

        if (trace_seams) {
            static LinkPhase last_phase = PHASE_ELSEWHERE;
            static uint32_t last_screen, last_pad;
            uint32_t screen = peek(FE_SCREEN);
            if (phase != last_phase || screen != last_screen || held != last_pad)
                fprintf(stderr,
                        "[E] seam frame=%u phase=%u screen=%08x state=%08x pbp=%08x "
                        "clock=%08x ships=%08x pad=%04x\n",
                        served_frames + 1, phase, screen, peek(GAME_STATE), peek(PBP_INDEX),
                        peek(RACE_CLOCK), peek(SHIP_ARRAY), held);
            last_phase = phase;
            last_screen = screen;
            last_pad = held;
        }
        LinkFrame frame = {
            .ok = 1,
            .frame = ++served_frames,
            .display_serial = core_set_pc_probe ? display_serial : UINT32_MAX,
            .phase = phase,
            .screen = peek(FE_SCREEN),
            .race_clock = peek(RACE_CLOCK),
            .width = video_width,
            .height = video_height,
            .spu_frames = pcm_frames,
            .instructions_lo = core_audio_ticks ? (uint32_t)core_audio_ticks() : 0,
            .instructions_hi = core_audio_ticks ? (uint32_t)(core_audio_ticks() >> 32) : 0,
            .starts = starts,
            .start = last_start,
            .start_frame = start_frame,
            .restarts = restarts,
            .halt = peek(COUNTDOWN) >> 16 & 0xff,
            .finishes = finishes,
            .motors = {core_motors[0], core_motors[1]},
            .loading = shown_loading,
            .sound_updates = sound_updates,
            .updates = updates,
            .spu_uploads = 0,
            .spu_state_bytes = state_bytes,
            .adapter_edit = LINK_ADAPTER_NONE,
            .pid = (uint32_t)getpid(), /* dev: */
        };
        uint8_t sem[LINK_MAX_SEMANTIC];
        uint32_t sem_n = 0;
        if (semantic) {
            sem_n = (uint32_t)semantic_guest_take(sem, sizeof sem);
            frame.semantic_bytes = sem_n;
            uint64_t hash = 0;
            uint32_t writes = 0, mix_frames = 0, log_n = 0;
            const uint32_t *log = NULL;
            core_spu_take(&hash, &writes, &mix_frames, &log, &log_n);
            for (uint32_t i = 0; i < log_n; i++) {
                if (spu_write_n == LINK_MAX_SPU_WRITES) { spu_writes_lost = true; break; }
                spu_writes[spu_write_n++] = (LinkSpuWrite){
                    .at = i,
                    .reg = (uint16_t)(log[i] & 0xffffu),
                    .value = (uint16_t)(log[i] >> 16),
                };
            }
            frame.spu_writes = spu_write_n;
            if (spu_writes_lost) {
                frame.ok = 0;
                snprintf(frame.detail, sizeof frame.detail,
                         "more than %u SPU register writes in a frame", LINK_MAX_SPU_WRITES);
            }
        }
        if (!transfer(&frame, sizeof frame, true)) break;
        if (frame.width && frame.height && !transfer(rgb, (size_t)frame.width * frame.height * 3, true)) break;
        if (frame.spu_frames && !transfer(pcm, (size_t)frame.spu_frames * 4, true)) break;
        if (sem_n && !transfer(sem, sem_n, true)) break;
        if (frame.spu_writes && !transfer(spu_writes, (size_t)frame.spu_writes * sizeof *spu_writes, true)) break;
        if (state_bytes && !transfer(spu_state, state_bytes, true)) break;
    }
    if (core_set_pc_probe) core_set_pc_probe(NULL, NULL, NULL, 0);
    core_unload_game();
    core_deinit();
    dlclose(core);
    if (override_link[0]) unlink(override_link);
    if (mounted && !card_snapshot && !e_card_commit(&cards, card_dir)) {
        fprintf(stderr, "[E] could not save memory cards: %s; remaining images in %s\n", strerror(errno), mounted);
        cards.work[0] = 0; /* Keep the staged saves for recovery. */
        return 1;
    }
    return 0;
}
