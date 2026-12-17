#include "cli.h"
#include "wipe/platform.h"
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_version.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(__EMSCRIPTEN__) && !defined(__ANDROID__) && !defined(__SWITCH__)
#define DESKTOP_CLI
#endif

typedef enum { GENERAL, GRAPHICS, GAME, INPUT, RECORDING, DEBUG } Topic;
static const char *const topics[] = {"general", "graphics", "game", "input", "recording", "debug"};

typedef enum {
    SETTING, VIDEO, REMASTERED, BINDING, HELP, ALL, VERSION, CONFIG, NO_CONFIG, NO_SAVE,
    DATA, ISOLATED, PRINT, VERBOSE, ASSETS, IMPORT, IMAGE, PICKER,
    RENDERER, PRESET, FULLSCREEN, WINDOWED, ADAPTERS, LANGUAGE, SKIP, RECORD, LEGACY,
    REPLAY, VERIFY_OFF, POLICY, RECORDINGS, CAMERA, HUD, TURBO, HEADLESS, FRAMES,
    SHOT, RANGES, SHOTS, CSV, VIEW, COMPARE, DESYNC, PROCESS, DEV, VIDEO_SIZE
} Kind;

typedef struct {
    Topic topic;
    Kind kind;
    const char *name, *value, *description;
    char shortcut;
    bool common;
} Option;

/* NULL value means a switch, brackets denote an optional operand. Only
 * SETTING and the explicitly listed binding families reach the config parser. */
#define OPT(group, kind, name, value, description) {group, kind, name, value, description, 0, false}
#define SET(group, name, value, description) OPT(group, SETTING, name, value, description)
#define COLOR "auto|16bit|16bit-dithered|32bit"
#define ASPECT "auto|4:3|16:9"
#define FPS "display|pal|60|120|144|240|uncapped"
#define BOOL "on|off"
static const Option options[] = {
    {GENERAL, HELP, "help", "[TOPIC]", "Show common options or a topic", 'h', true},
    {GENERAL, ALL, "help-all", NULL, "Show all options", 0, true},
    {GENERAL, VERSION, "version", NULL, "Show build information", 0, true},
    {GENERAL, CONFIG, "config", "FILE", "Read settings from this file without saving", 0, true},
    OPT(GENERAL, NO_CONFIG, "no-config", NULL, "Start from defaults without saving"),
    OPT(GENERAL, NO_SAVE, "no-save", NULL, "Do not write settings"),
    OPT(GENERAL, DATA, "data-dir", "DIR", "Independent profile: settings, assets, saves and captures"),
#ifdef DESKTOP_CLI
    {GENERAL, ISOLATED, "isolated", NULL, "Default settings; temporary data unless --data-dir is set", 0, true},
#endif
    OPT(GENERAL, PRINT, "print-config", NULL, "Print resolved settings and paths, then exit"),
    {GENERAL, VERBOSE, "verbose", NULL, "Extra reports and diagnostics", 'v', false},
    OPT(GENERAL, ASSETS, "assets", "DIR", "Extracted game folder (or pass ASSETS)"),
#ifndef __EMSCRIPTEN__
    {GENERAL, IMPORT, "import", "FILE", "Extract CUE/BIN, CHD or ZIP to ASSETS and exit", 0, true},
    {GENERAL, IMAGE, "disc-image", "FILE", "Play a CUE or CHD for this session", 0, true},
#endif
    {GRAPHICS, PRESET, "preset", "NAME", "classic, improved, modern, remastered, ridiculous", 0, true},
    {GRAPHICS, RENDERER, "renderer", "classic|remastered", "Keep the renderer's saved settings", 0, true},
    {GRAPHICS, FULLSCREEN, "fullscreen", NULL, "Start fullscreen", 'f', true},
    {GRAPHICS, WINDOWED, "windowed", NULL, "Start windowed", 'w', true},
    SET(GRAPHICS, "window-scale", "1..4", "Window size in multiples of 512x384"),
    SET(GRAPHICS, "c-resolution", "1x..16x", "Classic internal resolution (1x is native)"),
    OPT(GRAPHICS, REMASTERED, "resolution", "auto|1x..32x", "Remastered internal resolution"),
    OPT(GRAPHICS, REMASTERED, "downsample", "off|1x..32x", "Remastered output scale after box filtering"),
    OPT(GRAPHICS, VIDEO, "draw-distance", "original|full", "Classic and Remastered track visibility"),
    OPT(GRAPHICS, VIDEO, "aspect", ASPECT, "Display aspect ratio"),
    OPT(GRAPHICS, VIDEO, "color", COLOR, "Color depth and dithering"),
    OPT(GRAPHICS, VIDEO, "fps", FPS, "Presentation frame limit"),
#if !defined(__EMSCRIPTEN__)
    OPT(GRAPHICS, VIDEO, "vsync", BOOL, "Synchronize with display refresh"),
#endif
    OPT(GRAPHICS, VIDEO, "sim-rate", "stock|1x..8x", "Stock PAL or detached updates per PAL tick"),
    OPT(GRAPHICS, VIDEO, "input-lag", "original|reduced", "Live solo input timing"),
    SET(GRAPHICS, "gpu-adapter", "INDEX", "GPU index from --list-gpu-adapters"),
    OPT(GRAPHICS, ADAPTERS, "list-gpu-adapters", NULL, "List GPUs and exit"),
    SET(GRAPHICS, "overlay", "off|fps|graph|detailed", "Performance overlay (F1)"),
    OPT(GAME, LANGUAGE, "language", "ask|de|fr|en|it|es", "Startup language"),
    OPT(GAME, SKIP, "skip-movies", "[on|off]", "Skip startup movies and logo"),
    SET(GAME, "music", BOOL, "CD music and movie sound"),
    SET(GAME, "music-volume", "0..100", "Soundtrack volume"),
    SET(GAME, "sfx-volume", "0..100", "Effects volume"),
    SET(GAME, "music-track", "shuffle|2..", "Music track"),
    SET(GAME, "sound", "stereo|mono", "Audio mode"),
    SET(GAME, "game-view", "internal|external|cockpit", "Starting camera"),
    SET(GAME, "opponents", "off|4|8|12", "Race opponents"),
    SET(GAME, "weapons", BOOL, "Race weapons"),
    SET(GAME, "checkpoints", BOOL, "Race checkpoints, not replay verification"),
    SET(GAME, "flip-tracks", BOOL, "Flip tracks"),
    SET(GAME, "split-screen", "horizontal|vertical", "Two-player layout"),
    SET(GAME, "race-aspect", "4:3|16:9", "Original game aspect"),
    SET(GAME, "screen-x", "-16..16", "Horizontal offset"),
    SET(GAME, "screen-y", "-16..16", "Vertical offset"),
    SET(GAME, "player-1-name", "NAME", "Player 1, up to 8 characters"),
    SET(GAME, "player-2-name", "NAME", "Player 2, up to 8 characters"),
    SET(INPUT, "pads", "1|2", "Emulator, comparisons and legacy runs; replay uses recorded count"),
    SET(INPUT, "port-1-analog-airbrakes", BOOL, "Player 1 proportional airbrakes"),
    SET(INPUT, "port-2-analog-airbrakes", BOOL, "Player 2 proportional airbrakes"),
    SET(INPUT, "port-1-trigger-feedback", "off|light|strong", "Player 1 DualSense trigger resistance"),
    SET(INPUT, "port-2-trigger-feedback", "off|light|strong", "Player 2 DualSense trigger resistance"),
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
    SET(INPUT, "touch-overlay", "auto|on|off", "On-screen controls"),
    SET(INPUT, "touch-steering", "analog|digital", "Touch steering"),
#endif
    {RECORDING, RECORD, "record", "FILE", "Record a solo session or refresh a native replay's pictures", 0, true},
    OPT(RECORDING, LEGACY, "record-legacy", "FILE", "Record Stock PAL inputs for any view"),
    {RECORDING, REPLAY, "replay", "FILE", "Play recorded input, verify pictures and exit", 0, true},
#ifdef SHIP_VIDEO
    {RECORDING, VIDEO_SIZE, "video-resolution", "WIDTHxHEIGHT", "Render and record at an even size from 256x144 to 3840x2160", 0, true},
#endif
    OPT(RECORDING, VERIFY_OFF, "no-verify", NULL, "Skip replay picture checks, not input completion"),
    OPT(RECORDING, POLICY, "recording", "ask|auto|off", "Prompt, autosave or disable race captures"),
    OPT(RECORDING, RECORDINGS, "recordings-dir", "DIR", "Override the race recording directory"),
    OPT(RECORDING, CAMERA, "director-camera", BOOL, "Director camera (F8, default off)"),
    OPT(RECORDING, HUD, "hud", BOOL, "Race HUD (F9, default on)"),
    OPT(RECORDING, SHOT, "screenshot", "FILE.png", "Final frame of the focused or first view"),
    OPT(RECORDING, RANGES, "screenshot-at", "FRAMES", "Capture views at PAL fields, e.g. 800,1000-1010"),
    OPT(RECORDING, SHOTS, "screenshot-dir", "DIR", "Destination for scheduled and manual captures"),
    OPT(DEBUG, CSV, "profile-csv", "FILE", "Write frame timings independently of the overlay"),
    OPT(DEBUG, FRAMES, "frames", "N", "Stop after N advances (positive decimal)"),
    OPT(DEBUG, TURBO, "turbo", "[on|off]", "Run as fast as possible"),
#ifdef DESKTOP_CLI
    OPT(DEBUG, HEADLESS, "headless", NULL, "Run without a visible window or audio output"),
#endif
#ifdef SHIP_PROCESSES
    OPT(DEBUG, VIEW, "view", "LIST", "Comma-separated emulator, legacy, classic, remastered (e,l,c,r)"),
    OPT(DEBUG, PROCESS, "g-process", NULL, "Run G separately for harness save/load"),
    SET(DEBUG, "disc", "FILE", "Emulator disc image"),
    SET(DEBUG, "bios", "PATH", "Emulator BIOS file or directory"),
    SET(DEBUG, "core", "FILE", "GooseStation debug core"),
    SET(DEBUG, "exe", "FILE", "Emulator boot executable"),
#else
    OPT(DEBUG, VIEW, "view", "LIST", "legacy, classic or remastered (l,c,r); combine l with either"),
#endif
    OPT(DEBUG, COMPARE, "compare", "auto|off", "Compare compatible views or display only"),
    SET(DEBUG, "c-color", COLOR, "Classic color override"),
    SET(DEBUG, "r-color", COLOR, "Remastered color override"),
    SET(DEBUG, "c-aspect", ASPECT, "Classic aspect override"),
    SET(DEBUG, "r-aspect", ASPECT, "Remastered aspect override"),
    OPT(DEBUG, DESYNC, "desync-dir", "DIR", "Comparison captures (default: screenshots/desync)"),
    OPT(DEBUG, DEV, "dev", "FIFO", "Developer control channel"),
    SET(DEBUG, "video-driver", "NAME", "SDL video backend"),
    SET(DEBUG, "audio-driver", "NAME", "SDL audio backend"),
#ifndef __EMSCRIPTEN__
    OPT(DEBUG, PICKER, "os-file-picker", NULL, "System folder picker for Add Music"),
#endif
};
#define COUNT(a) (sizeof(a) / sizeof *(a))

static int help(const char *topic, bool all)
{
    int selected = -1;
    if (topic) {
        for (size_t i = 0; i < COUNT(topics); ++i)
            if (!strcmp(topic, topics[i])) selected = (int)i;
        if (selected < 0) {
            fprintf(stderr, "Unknown help topic '%s'. See --help.\n", topic);
            return 2;
        }
    }
    puts("Usage: ship3out [ASSETS] [OPTIONS]\nASSETS is an extracted game folder. Options override settings for this run.");
    int last = -1;
    for (size_t i = 0; i < COUNT(options); i++) {
        const Option *o = &options[i];
        if (!all && (topic ? selected != (int)o->topic : !o->common)) continue;
        if (last != (int)o->topic) {
            last = o->topic;
            printf("\n%s:\n", topics[last]);
        }
        char label[96];
        snprintf(label, sizeof label, "--%s%s%s", o->name, o->value ? " " : "", o->value ? o->value : "");
        if (o->shortcut) printf("  -%c, ", o->shortcut);
        else printf("      ");
        printf("%-30s %s\n", label, o->description);
        if (o->topic == INPUT && options[i + 1].topic != INPUT) config_print_bindings(stdout);
    }
    puts("\nTopics: general, graphics, game, input, recording, debug. Use --help TOPIC.\n"
         "Examples: ship3out --preset improved -f\n"
         "          ship3out --replay race.dmo --director-camera on --hud off --no-verify");
    return 0;
}

/* Only run spelling suggestions on errors. */
static unsigned distance(const char *a, const char *b)
{
    unsigned row[64];
    const size_t n = strlen(b);
    if (n >= COUNT(row) || strlen(a) >= COUNT(row)) return 64;
    for (size_t j = 0; j <= n; j++) row[j] = (unsigned)j;
    for (; *a; a++) {
        unsigned diagonal = row[0]++;
        for (size_t j = 1; j <= n; j++) {
            const unsigned replace = diagonal + (*a != b[j - 1]);
            const unsigned insert = 1 + (row[j] < row[j - 1] ? row[j] : row[j - 1]);
            diagonal = row[j];
            row[j] = replace < insert ? replace : insert;
        }
    }
    return row[n];
}

static bool decimal(const char **text, unsigned long *out)
{
    if (**text < '0' || **text > '9') return false;
    char *end;
    errno = 0;
    *out = strtoul(*text, &end, 10);
    *text = end;
    return !errno;
}

static bool ranges(Cli *cli, const char *s)
{
    size_t count = 1;
    for (const char *p = s; *p; p++) count += *p == ',';
    FrameRange *r = calloc(count, sizeof *r);
    if (!r) return false;
    for (size_t i = 0; i < count; ++i) {
        unsigned long lo, hi;
        if (!decimal(&s, &lo) || lo > UINT32_MAX) goto invalid;
        hi = lo;
        if (*s == '-') {
            s++;
            if (!decimal(&s, &hi) || hi > UINT32_MAX || hi < lo) goto invalid;
        }
        r[i] = (FrameRange){(uint32_t)lo, (uint32_t)hi};
        if (*s != (i + 1 == count ? '\0' : ',')) goto invalid;
        s++;
    }
    free(cli->ranges);
    cli->ranges = r;
    cli->range_count = count;
    return true;
invalid:
    free(r);
    return false;
}

typedef struct {
    const Option *option;
    const char *value;
    char key[64];
} Argument;

static const Option *lookup(const char *arg, char key[64])
{
    static const Option binding = OPT(INPUT, BINDING, "binding", "DEV INPUT", "See --help input");
    if (arg[1] != '-') {
        if (arg[1] && !arg[2])
            for (size_t i = 0; i < COUNT(options); i++)
                if (options[i].shortcut == arg[1]) return &options[i];
    } else {
        const size_t n = strcspn(arg + 2, "=");
        if (n && n < 64) {
            memcpy(key, arg + 2, n);
            key[n] = 0;
            for (size_t i = 0; i < COUNT(options); i++)
                if (!strcmp(key, options[i].name)) return &options[i];
            if (!strncmp(key, "port-1-map-", 11) || !strncmp(key, "port-2-map-", 11) ||
                !strncmp(key, "menu-", 5) || !strncmp(key, "hotkey-", 7)) return &binding;
        }
    }
    fprintf(stderr, "Unknown option '%s'.", arg);
    const char *hint = NULL;
    unsigned best = 3;
    if (*key) for (size_t i = 0; i < COUNT(options); i++) {
        unsigned d = distance(key, options[i].name);
        if (d < best) { hint = options[i].name; best = d; }
    }
    if (hint) fprintf(stderr, " Did you mean --%s?", hint);
    fprintf(stderr, " See --help.\n");
    return NULL;
}

static int error(const char *message)
{
    fprintf(stderr, "%s\n", message);
    return 2;
}

static int invalid(const Argument *a)
{
    const Option *o = a->option;
    fprintf(stderr, "Invalid value '%s' for --%s: expected %s (%s)\n", a->value,
            o->kind == BINDING ? a->key : o->name, o->value, o->description);
    return 2;
}

/* Literal alternatives in the table are also the CLI vocabulary. File
 * settings accept additional spellings that aren't public options. */
static bool valid_operand(const Option *o, const char *v)
{
    const char *spec = o->value;
    if (o->kind == TURBO || o->kind == SKIP) spec = BOOL;
    const bool classic = !strcmp(o->name, "c-resolution");
    if (classic || !strcmp(o->name, "resolution") || !strcmp(o->name, "downsample")) {
        const bool box = !strcmp(o->name, "downsample");
        if (!classic && !strcmp(v, box ? "off" : "auto")) return true;
        unsigned long scale;
        return *v != '0' && decimal(&v, &scale) && !strcmp(v, "x") &&
               scale <= (classic ? CLASSIC_SCALE_MAX : R_SCALE_MAX);
    }
    if (!strcmp(o->name, "window-scale")) return v[0] >= '1' && v[0] <= '0' + SCALE_MAX && !v[1];
    if (!strcmp(o->name, "sim-rate")) return true; /* Parsed as stock|Nx below. */
    if (!strcmp(o->name, "music-track") && !strcmp(v, "shuffle")) return true;
    if (strstr(spec, "..") || !strcmp(spec, "INDEX")) {
        if (*v == '-' && *spec == '-') v++;
        unsigned long number;
        return decimal(&v, &number) && !*v;
    }
    if (!strchr(spec, '|')) return true;
    const size_t n = strlen(v);
    for (;;) {
        const size_t length = strcspn(spec, "|");
        if (length == n && !memcmp(spec, v, n)) return true;
        if (!spec[length]) return false;
        spec += length + 1;
    }
}

static bool boolean_word(const char *s)
{
    return !strcmp(s, "on") || !strcmp(s, "off") || !strcmp(s, "yes") || !strcmp(s, "no") ||
           !strcmp(s, "true") || !strcmp(s, "false") || !strcmp(s, "1") || !strcmp(s, "0");
}

/* Decode operands once. Defer settings until the final config, view and
 * preset are known, without changing argv or treating filenames as flags. */
static int parse(Cli *cli, Config *cfg, int argc, char **argv, Argument *settings)
{
    static const Option assets = OPT(GENERAL, ASSETS, "assets", "DIR", "Extracted game folder");
    static const char *const presets[] = {NULL, "classic", "improved", "modern", "remastered", "ridiculous"};
    bool positional = false, no_config = false, have_assets = false, launch = false;
    bool video_driver = false;
    const char *renderer = NULL;
    VideoPreset preset = 0;
    ViewList view = {0};
    size_t count = 0;
    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!positional && !strcmp(arg, "--")) { positional = true; continue; }
        Argument *a = &settings[count];
        a->key[0] = 0;
        const bool path = positional || arg[0] != '-';
        const Option *o = path ? &assets : lookup(arg, a->key);
        if (!o) return 2;
        const char *v = path ? arg : strchr(arg, '=');
        if (!path && v) {
            if (!o->value) { fprintf(stderr, "--%s does not take a value\n", o->name); return 2; }
            ++v;
        } else if (!path && o->value) {
            const char *next = i + 1 < argc ? argv[i + 1] : NULL;
            if (o->kind == HELP) {
                if (next && *next != '-') v = argv[++i];
            } else if (*o->value == '[') {
                v = next && boolean_word(next) ? argv[++i] : "on";
            } else if (next && (*next != '-' || (next[1] >= '0' && next[1] <= '9'))) v = argv[++i];
        }
        if (o->value && o->kind != HELP && (!v || !*v)) {
            fprintf(stderr, "--%s requires %s\n", o->name, o->value);
            return 2;
        }
        a->option = o;
        a->value = v;
        if (v && !valid_operand(o, v)) return invalid(a);
        switch (o->kind) {
        case CONFIG: case NO_CONFIG: case NO_SAVE: case DATA: case ISOLATED:
        case PRINT: case VERBOSE: case IMPORT: case ADAPTERS: case ASSETS:
            break;
        default:
            if (!strcmp(o->name, "video-driver")) video_driver = true;
            else launch = true;
            break;
        }
        switch (o->kind) {
        case HELP: case ALL: return help(v, o->kind == ALL);
        case VERSION:
#ifdef SHIP_RELEASE
            printf("Ship3out release %d", SHIP_RELEASE);
#else
            printf("Ship3out development build");
#endif
            printf(" (SDL %d.%d.%d, %zu-bit", SDL_MAJOR_VERSION, SDL_MINOR_VERSION, SDL_MICRO_VERSION, sizeof(void *) * 8);
#ifdef SHIP_PROCESSES
            printf(", emulator support");
#endif
            puts(")");
            return 0;
        case CONFIG: cli->config = v; break;
        case NO_CONFIG: no_config = true; break;
        case NO_SAVE: cli->no_save = true; break;
        case DATA: cli->data_dir = v; break;
        case ISOLATED: cli->isolated = true; break;
        case PRINT: cli->print_config = true; break;
        case VERBOSE: cli->verbose = true; break;
        case ASSETS:
            if (have_assets) return error("Specify ASSETS or --assets only once");
            have_assets = true;
            count++;
            break;
        case IMPORT:
            if (cli->import_image) return error("Specify --import only once");
            cli->import_image = v;
            break;
        case IMAGE: cli->play_image = v; break;
        case PICKER: cli->os_file_picker = true; break;
        case RENDERER:
            renderer = v;
            break;
        case PRESET:
            preset = 0;
            for (size_t p = 1; p < COUNT(presets); p++) if (!strcmp(v, presets[p])) preset = (VideoPreset)p;
            if (!preset) return invalid(a);
            break;
        case VIEW: if (!view_from_text(v, &view)) return invalid(a); break;
        case ADAPTERS: cli->list_adapters = true; break;
        case RECORD: case LEGACY:
            if (cli->record && cli->legacy != (o->kind == LEGACY)) return error("--record and --record-legacy conflict");
            cli->record = v;
            cli->legacy = o->kind == LEGACY;
            break;
        case REPLAY: cli->replay = v; break;
#ifdef SHIP_VIDEO
        case VIDEO_SIZE: {
            unsigned long w, h;
            if (!decimal(&v, &w) || *v++ != 'x' || !decimal(&v, &h) || *v ||
                w < 256 || w > 3840 || h < 144 || h > 2160 || ((w | h) & 1))
                return invalid(a);
            video_width = (int)w;
            video_height = (int)h;
            break;
        }
#endif
        case VERIFY_OFF: cli->no_verify = true; break;
        case RECORDINGS: cli->recordings_dir = v; break;
        case CAMERA: case HUD: {
            const bool hud = o->kind == HUD;
            const unsigned flag = hud ? LINK_RACE_HIDE_HUD : LINK_RACE_DIRECTOR;
            if (!strcmp(v, hud ? "off" : "on")) cli->race_view |= flag;
            else cli->race_view &= ~flag;
            break;
        }
        case HEADLESS: cli->headless = true; break;
        case FRAMES: if (!decimal(&v, &cli->frames) || *v || !cli->frames) return invalid(a); break;
        case SHOT: cli->shot = v; break;
        case RANGES: if (!ranges(cli, v)) return invalid(a); break;
        case SHOTS: cli->shot_dir = v; break;
        case CSV: cli->perf_csv = v; break;
        case COMPARE:
            if (strcmp(v, "off") && strcmp(v, "auto")) return invalid(a);
            cli->decoupled = !strcmp(v, "off");
            break;
        case DESYNC: cli->desync_dir = v; break;
        case PROCESS: cli->g_process = true; break;
        case DEV: cli->dev_fifo = v; break;
        default: count++; break;
        }
    }
    if (cli->no_verify && !cli->replay) return error("--no-verify requires --replay");
    if (cli->config && (no_config || cli->isolated)) return error("--config conflicts with --no-config or --isolated");
    if (cli->isolated && cli->import_image) return error("--isolated cannot import assets");
    if ((cli->import_image && (launch || video_driver || cli->list_adapters || cli->print_config)) ||
        (cli->list_adapters && (launch || have_assets || cli->print_config)))
        return error("--import and --list-gpu-adapters are separate actions; do not combine with game launch or --print-config");
    if (cli->recordings_dir && strlen(cli->recordings_dir) >= 1024) return error("--recordings-dir path too long");
    const bool temporary = cli->isolated && !cli->data_dir;
    no_config |= cli->isolated;
    cli->no_save |= no_config || cli->config || cli->headless;
    config_defaults(cfg);
    if (cli->data_dir) {
        if (!config_data_directory(cli->data_dir)) return error("Invalid --data-dir path");
        /* An isolated run can borrow the installed game read-only when
         * its persistent data folder has no assets of its own. */
        char assets[sizeof cfg->assets];
        config_local_directory(assets, sizeof assets, "assets");
        if (!cli->isolated || SDL_GetPathInfo(assets, NULL)) strcpy(cfg->assets, assets);
    }
    if (cli->config ? !config_load_required(cfg, cli->config) : !no_config && !config_load(cfg, config_load_path())) return 1;
    /* Custom is a user profile, not a snapshot of temporary launch options. */
    config_remember_custom(cfg, TIMING_C);
    config_remember_custom(cfg, TIMING_R);
    const Config saved = *cfg;
    if (preset) {
        const bool classic = preset == VIDEO_CLASSIC || preset == VIDEO_IMPROVED;
        const char *target = classic ? "classic" : "remastered";
        if (renderer && strcmp(renderer, target)) return error("--preset and --renderer select different renderers");
        renderer = target;
        cfg->video[classic ? TIMING_C : TIMING_R] = video_preset(preset);
    }
    if (renderer) {
        if (view.cell_count && (view.cell_count != 1 || view.cells[0].classic != !strcmp(renderer, "classic") ||
                                view.cells[0].r != !strcmp(renderer, "remastered")))
            return error("--view conflicts with the selected renderer or preset");
        view_from_text(renderer, &view);
    }
    if (view.cell_count) cfg->view = view;
    bool shown[2] = {false};
    bool classic_shown = false;
    for (unsigned i = 0; i < cfg->view.cell_count; i++) {
        shown[cfg->view.cells[i].r ? TIMING_R : TIMING_C] = true;
        classic_shown |= cfg->view.cells[i].classic;
    }
    if (cli->decoupled && cfg->view.cell_count < 2) return error("--compare off requires multiple views");
    const bool solo_game = cfg->view.cell_count == 1 && cfg->view.machines[0] == MACHINE_G;
    if (cli->race_view && !solo_game)
        return error("--director-camera on and --hud off require a solo game view (--view l, c or r)");
    bool detached_request = false;
    for (size_t i = 0; i < count; ++i) {
        const Argument *a = &settings[i];
        const Option *o = a->option;
        const char *key = o->name, *v = a->value;
        if (o->kind == FULLSCREEN || o->kind == WINDOWED) {
            cfg->fullscreen = o->kind == FULLSCREEN;
            continue;
        }
        if (o->kind == LANGUAGE) {
            static const char *const codes[] = {"ask", "de", "fr", "en", "it", "es"};
            unsigned lang = 0;
            while (lang < COUNT(codes) && strcmp(v, codes[lang])) lang++;
            if (lang == COUNT(codes)) return invalid(a);
            cfg->language = lang;
            continue;
        }
        if (o->kind == POLICY) {
            if (!strcmp(v, "ask")) v = "enabled";
            else if (!strcmp(v, "auto")) v = "autosaved";
            else if (strcmp(v, "off")) return invalid(a);
        }
        if (o->kind == BINDING) key = a->key;
        if (!strcmp(key, "window-scale")) key = "scale";
        if (o->kind == VIDEO || o->kind == REMASTERED) {
            const bool timing = !strcmp(key, "fps") || !strcmp(key, "vsync") || !strcmp(key, "sim-rate");
            const bool distance_option = !strcmp(key, "draw-distance");
            if (distance_option && !classic_shown && !shown[TIMING_R])
                return error("--draw-distance requires Classic or Remastered");
            if (o->kind == REMASTERED && !shown[TIMING_R]) {
                fprintf(stderr, "--%s requires Remastered\n", key);
                return 2;
            }
            char steps[2] = {0};
            if (!strcmp(key, "sim-rate")) {
                if (!strcmp(v, "stock")) steps[0] = '0';
                else if (v[0] >= '1' && v[0] <= '8' && v[1] == 'x' && !v[2]) steps[0] = v[0];
                else return invalid(a);
                key = "sim-steps";
                v = steps;
                detached_request = steps[0] != '0';
            }
            if (!strcmp(key, "downsample")) key = "box";
            for (unsigned id = 0; id < 2; id++) {
                if (timing ? id != timing_profile(&cfg->view) : !shown[id]) continue;
                if (o->kind == REMASTERED && id != TIMING_R) continue;
                if (distance_option && id == TIMING_C && !classic_shown) continue;
                char qualified[48];
                snprintf(qualified, sizeof qualified, "%c-%s", id == TIMING_C ? 'c' : 'r', key);
                if (!config_set(cfg, qualified, v)) return invalid(a);
            }
        } else if (!config_set(cfg, key, v)) return invalid(a);
    }
    if (detached_request && !cli->legacy) {
        if (cli->record && !solo_game)
            return error("--sim-rate with --record needs a solo game view (--view l, c or r)");
        /* Every valid multi-view list includes G: only E is not a game view. */
        if (!solo_game && !cli->decoupled)
            return error("--sim-rate needs a solo game view (--view l, c or r), or --compare off with G");
    }
#ifdef __EMSCRIPTEN__
    /* Only a key press or click lets the page take the screen. */
    cfg->fullscreen = false;
#elif defined(__ANDROID__)
    cfg->fullscreen = true;
#endif
    if (cli->headless) {
        cfg->fullscreen = false;
        if (!*cfg->video_driver) {
            if (!shown[TIMING_R]) strcpy(cfg->video_driver, "dummy");
#if defined(__linux__) || defined(__FreeBSD__)
            /* SDL's dummy backend has no GPU surface. Prefer the native
             * hidden window when a display exists, headless Vulkan otherwise. */
            else if (!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY")) strcpy(cfg->video_driver, "offscreen");
#endif
        }
        strcpy(cfg->audio_driver, "dummy");
    }
    if (cli->print_config) {
        char data[1024], shots[1024], recordings[1024];
        config_local_directory(data, sizeof data, "");
        config_local_directory(shots, sizeof shots, "screenshots");
        config_local_directory(recordings, sizeof recordings, "recordings");
        printf("config = %s\ndata-dir = %s\nassets = %s\nsave-settings = %s\nview = ",
               no_config ? "(none)" : cli->config ? cli->config : config_load_path(),
               temporary ? "(temporary)" : data, cfg->assets, cli->no_save ? "off" : "on");
        for (unsigned i = 0; i < cfg->view.cell_count; i++) {
            const ViewCell *cell = &cfg->view.cells[i];
            printf("%s%s", i ? "," : "", cell->classic ? "classic" : cell->r ? "remastered" :
                   cfg->view.machines[cell->machine] == MACHINE_E ? "emulator" : "legacy");
        }
        printf("\nscreenshot-dir = %s\nrecordings-dir = %s\ncompare = %s\nhud = %s\ndirector-camera = %s\n",
               cli->shot_dir ? cli->shot_dir : temporary ? "(temporary)/screenshots" : shots,
               cli->recordings_dir ? cli->recordings_dir : temporary ? "(temporary)/recordings" : recordings,
               cli->decoupled ? "off" : "auto", cli->race_view & LINK_RACE_HIDE_HUD ? "off" : "on",
               cli->race_view & LINK_RACE_DIRECTOR ? "on" : "off");
        config_print(cfg, stdout);
        return 0;
    }
    config_session(&saved, cfg, cli->no_save);
    return -1;
}

int cli_parse(Cli *cli, Config *cfg, int argc, char **argv)
{
    Argument *settings = calloc(argc ? (size_t)argc : 1, sizeof *settings);
    if (!settings) return 1;
    const int status = parse(cli, cfg, argc, argv, settings);
    free(settings);
    if (status >= 0) free(cli->ranges);
    return status;
}
